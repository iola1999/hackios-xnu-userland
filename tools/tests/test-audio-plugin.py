#!/usr/bin/env python3
"""Call the complete production HAL plugin with host device and clock stubs.

This checks PCM format, write results, clock generations and speaker statistics.
It does not load the plugin into coreaudiod or access audio hardware.
"""
from pathlib import Path
import json
import os
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = Path(os.environ.get('AUDIO_PLUGIN_SOURCE', ROOT / 'userland/src/services/audio_plugin.c'))

HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "annibale_audio.h"

static uint64_t fake_ticks = 1000000;
static bool device_available = true;
static int write_mode, device_writes;
static unsigned ioctl_vol_calls, ioctl_route_calls;
static uint32_t last_vol_below, last_vol_muted, last_route;
static size_t last_bytes;
static unsigned char last_samples[64];

static int fake_open(const char *path, int flags, ...) {
    (void)path; (void)flags;
    if (!device_available) { errno = ENOENT; return -1; }
    return 10;
}
static int fake_close(int fd) { (void)fd; return 0; }
static int fake_ioctl(int fd, unsigned long request, ...) {
    (void)fd;
    if (request == ANNIBALE_AUDIO_SET_VOLUME) {
        va_list ap;
        va_start(ap, request);
        const struct annibale_audio_volume *v = va_arg(ap, const struct annibale_audio_volume *);
        va_end(ap);
        ioctl_vol_calls++;
        last_vol_below = v->below;
        last_vol_muted = v->muted;
    }
    if (request == ANNIBALE_AUDIO_SET_ROUTE) {
        va_list ap;
        va_start(ap, request);
        const struct annibale_audio_route *r = va_arg(ap, const struct annibale_audio_route *);
        va_end(ap);
        ioctl_route_calls++;
        last_route = r->route;
    }
    return 0;
}
static const int16_t mic_pcm[3] = { 1000, -2000, 3000 };
static int16_t mic_stream[32];
static size_t mic_stream_len, mic_stream_pos, mic_stream_chunk;
static bool mic_has_samples, mic_use_stream;
static ssize_t fake_read(int fd, void *buffer, size_t count) {
    (void)fd;
    if (mic_use_stream) {
        size_t avail = (mic_stream_len - mic_stream_pos) * sizeof(int16_t);
        if (avail == 0) { errno = EAGAIN; return -1; }
        size_t n = count < avail ? count : avail;
        if (mic_stream_chunk > 0 && n > mic_stream_chunk * sizeof(int16_t)) {
            n = mic_stream_chunk * sizeof(int16_t);
        }
        memcpy(buffer, mic_stream + mic_stream_pos, n);
        mic_stream_pos += n / sizeof(int16_t);
        return (ssize_t)n;
    }
    if (!mic_has_samples) { errno = EAGAIN; return -1; }
    size_t n = count < sizeof(mic_pcm) ? count : sizeof(mic_pcm);
    memcpy(buffer, mic_pcm, n);
    return (ssize_t)n;
}
static ssize_t fake_write(int fd, const void *buffer, size_t count) {
    if (fd == STDERR_FILENO) return (ssize_t)count;
    assert(fd == 10 && count <= sizeof(last_samples));
    device_writes++;
    last_bytes = count;
    memcpy(last_samples, buffer, count);
    if (write_mode == 1) { errno = EIO; return -1; }
    if (write_mode == 2) return 8;
    if (write_mode == 3) return 10;
    return (ssize_t)count;
}
static uint64_t fake_absolute_time(void) { return fake_ticks; }
static kern_return_t fake_timebase_info(mach_timebase_info_t value) {
    value->numer = 625; value->denom = 12;
    return KERN_SUCCESS;
}
#define open fake_open
#define close fake_close
#define ioctl fake_ioctl
#define read fake_read
#define write fake_write
#define mach_absolute_time fake_absolute_time
#define mach_timebase_info fake_timebase_info
SOURCE_INCLUDE
#undef open
#undef close
#undef ioctl
#undef read
#undef write
#undef mach_absolute_time
#undef mach_timebase_info

static AudioServerPlugInDriverRef plugin;
static const int16_t pcm[12] = { -32768, 32767, -2000, 2000, -1, 1, 0, 0, 101, -101, 1234, -1234 };
static struct { AudioObjectID obj; UInt32 sel, scope, elem; } prop_notes[32];
static unsigned prop_note_count;

static OSStatus fake_props_changed(AudioServerPlugInHostRef h, AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress *addrs) {
    (void)h;
    for (UInt32 i = 0; i < n && prop_note_count < 32; i++) {
        prop_notes[prop_note_count].obj = obj;
        prop_notes[prop_note_count].sel = addrs[i].mSelector;
        prop_notes[prop_note_count].scope = addrs[i].mScope;
        prop_notes[prop_note_count].elem = addrs[i].mElement;
        prop_note_count++;
    }
    return 0;
}
static const AudioServerPlugInHostInterface fake_host = { .PropertiesChanged = fake_props_changed };

static void setup(void) {
    plugin = AnnibaleAudio_Create(NULL, kAudioServerPlugInTypeUUID);
    assert(plugin != NULL);
    assert((*plugin)->Initialize(plugin, &fake_host) == 0);
}
static void start(AudioObjectID device) {
    assert((*plugin)->StartIO(plugin, device, 1) == 0);
}
static void stop(AudioObjectID device) {
    assert((*plugin)->StopIO(plugin, device, 1) == 0);
}
static UInt64 timestamp(Float64 *sample, UInt64 *host_ticks) {
    UInt64 seed;
    assert((*plugin)->GetZeroTimeStamp(plugin, OBJECT_SPEAKER, 1, sample, host_ticks, &seed) == 0);
    return seed;
}
static OSStatus output(void) {
    return (*plugin)->DoIOOperation(plugin, OBJECT_SPEAKER, OBJECT_SPEAKER_OUTPUT, 1,
        kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)pcm, NULL);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "missing_device")) device_available = false;
    setup();
    start(OBJECT_SPEAKER);
    if (!strcmp(argv[1], "write_full")) {
        assert(output() == 0);
        assert(written == 6 && refused == 0 && device_writes == 1);
        assert(last_bytes == sizeof(pcm) && !memcmp(last_samples, pcm, sizeof(pcm)));
    } else if (!strcmp(argv[1], "write_error")) {
        write_mode = 1;
        assert(output() != 0);
        assert(written == 6 && refused == 6 && device_writes == 1);
    } else if (!strcmp(argv[1], "short_write") || !strcmp(argv[1], "unaligned_short_write")) {
        write_mode = !strcmp(argv[1], "short_write") ? 2 : 3;
        assert(output() != 0);
        assert(written == 6 && refused == 4 && device_writes == 1);
    } else if (!strcmp(argv[1], "missing_device")) {
        assert(output() != 0);
        assert(written == 6 && refused == 6 && device_writes == 0);
    } else if (!strcmp(argv[1], "clock_restart")) {
        Float64 sample; UInt64 host_ticks;
        UInt64 first = timestamp(&sample, &host_ticks);
        fake_ticks += 3 * 16384 * 400;
        assert(timestamp(&sample, &host_ticks) == first && sample == 3 * 16384);
        stop(OBJECT_SPEAKER);
        fake_ticks += 12345;
        start(OBJECT_SPEAKER);
        assert(timestamp(&sample, &host_ticks) != first);
        assert(sample == 0 && host_ticks == fake_ticks);
    } else if (!strcmp(argv[1], "shared_clock")) {
        Float64 sample; UInt64 host_ticks;
        UInt64 first = timestamp(&sample, &host_ticks);
        UInt64 origin = host_ticks;
        fake_ticks += 4 * 16384 * 400 + 111;
        start(OBJECT_SPEAKER);
        assert(timestamp(&sample, &host_ticks) == first && sample == 4 * 16384);
        assert(host_ticks == origin + 4 * 16384 * 400);
        stop(OBJECT_SPEAKER);
        assert(timestamp(&sample, &host_ticks) == first && sample == 4 * 16384);
    } else if (!strcmp(argv[1], "speaker_statistics")) {
        assert(output() == 0 && written == 6);
        start(OBJECT_ACTUATOR);
        assert(written == 6 && refused == 0);
        stop(OBJECT_ACTUATOR);
        assert(written == 6 && refused == 0);
    } else if (!strcmp(argv[1], "pcm_format")) {
        AudioObjectPropertyAddress address = { kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, 0 };
        AudioStreamBasicDescription format = {0}; UInt32 size = sizeof(format);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_SPEAKER_OUTPUT, 1, &address, 0, NULL,
            sizeof(format), &size, &format) == 0);
        assert(size == sizeof(format) && format.mSampleRate == 48000);
        assert(format.mFormatID == kAudioFormatLinearPCM);
        assert(format.mFormatFlags == (kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked));
        assert(format.mChannelsPerFrame == 2 && format.mBitsPerChannel == 16);
        assert(format.mBytesPerFrame == 4 && format.mBytesPerPacket == 4 && format.mFramesPerPacket == 1);
    } else if (!strcmp(argv[1], "volume_scope_and_notify")) {
        /* initialize() synced initial full-scale volume (0 dB, unmuted) to kernel */
        assert(ioctl_vol_calls == 1 && last_vol_below == 0 && last_vol_muted == 0);
        AudioObjectPropertyAddress vol_in = { kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeInput, 0 };
        AudioObjectPropertyAddress mute_in = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeInput, 0 };
        AudioObjectPropertyAddress vol_out = { kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 0 };
        AudioObjectPropertyAddress mute_out = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 };
        Boolean settable = true;
        assert(!(*plugin)->HasProperty(plugin, OBJECT_SPEAKER, 1, &vol_in));
        assert(!(*plugin)->HasProperty(plugin, OBJECT_SPEAKER, 1, &mute_in));
        assert((*plugin)->IsPropertySettable(plugin, OBJECT_SPEAKER, 1, &vol_in, &settable) == kAudioHardwareUnknownPropertyError);
        assert((*plugin)->HasProperty(plugin, OBJECT_SPEAKER, 1, &vol_out));
        assert((*plugin)->IsPropertySettable(plugin, OBJECT_SPEAKER, 1, &vol_out, &settable) == 0 && settable);
        /* Set 0.50 scalar on Output scope -> -24.0 dB (below=192, muted=0) + notifies both volume control and speaker */
        Float32 half = 0.50f;
        prop_note_count = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER, 1, &vol_out, 0, NULL, sizeof(half), &half) == 0);
        assert(ioctl_vol_calls == 2 && last_vol_below == 192 && last_vol_muted == 0);
        assert(prop_note_count == 5);
        assert(prop_notes[0].obj == OBJECT_SPEAKER_VOLUME && prop_notes[0].sel == kAudioLevelControlPropertyScalarValue);
        assert(prop_notes[1].obj == OBJECT_SPEAKER_VOLUME && prop_notes[1].sel == kAudioLevelControlPropertyDecibelValue);
        assert(prop_notes[2].obj == OBJECT_SPEAKER && prop_notes[2].sel == kAudioDevicePropertyVolumeScalar && prop_notes[2].scope == kAudioObjectPropertyScopeOutput);
        assert(prop_notes[3].obj == OBJECT_SPEAKER && prop_notes[3].sel == PROP_VIRTUAL_MASTER_VOL && prop_notes[3].scope == kAudioObjectPropertyScopeOutput);
        assert(prop_notes[4].obj == OBJECT_SPEAKER && prop_notes[4].sel == kAudioDevicePropertyVolumeDecibels && prop_notes[4].scope == kAudioObjectPropertyScopeOutput);
        /* Set mute -> kernel muted=1 + notifies OBJECT_SPEAKER mute in Output scope */
        UInt32 muted = 1;
        prop_note_count = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER, 1, &mute_out, 0, NULL, sizeof(muted), &muted) == 0);
        assert(ioctl_vol_calls == 3 && last_vol_below == 192 && last_vol_muted == 1);
        assert(prop_note_count == 1 && prop_notes[0].obj == OBJECT_SPEAKER && prop_notes[0].sel == kAudioDevicePropertyMute && prop_notes[0].scope == kAudioObjectPropertyScopeOutput);
        /* Unmute and set 0.0 -> muted=1; set 1.0 -> below=0, muted=0 */
        muted = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER, 1, &mute_out, 0, NULL, sizeof(muted), &muted) == 0);
        assert(ioctl_vol_calls == 4 && last_vol_muted == 0);
        Float32 zero = 0.0f, full = 1.0f;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER, 1, &vol_out, 0, NULL, sizeof(zero), &zero) == 0);
        assert(ioctl_vol_calls == 5 && last_vol_below == 384 && last_vol_muted == 1);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER, 1, &vol_out, 0, NULL, sizeof(full), &full) == 0);
        assert(ioctl_vol_calls == 6 && last_vol_below == 0 && last_vol_muted == 0);
    } else if (!strcmp(argv[1], "actuator_physical_device")) {
        /* The actuator is the physical device "Actuator" that VirtualAudio wraps (Device_Actuator_Aspen);
         * the UID "VirtualAudioDevice_Actuator" belongs to VirtualAudio's own haptics VAD. */
        AudioObjectPropertyAddress uidd = { kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0 };
        CFStringRef want_uid = CFSTR("Actuator");
        AudioObjectID dev_id = 0;
        UInt32 size = sizeof(dev_id);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_PLUGIN, 1, &uidd, sizeof(want_uid), &want_uid, sizeof(dev_id), &size, &dev_id) == 0);
        assert(size == sizeof(dev_id) && dev_id == OBJECT_ACTUATOR);
        want_uid = CFSTR("VirtualAudioDevice_Actuator");
        dev_id = 99;
        size = sizeof(dev_id);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_PLUGIN, 1, &uidd, sizeof(want_uid), &want_uid, sizeof(dev_id), &size, &dev_id) == 0);
        assert(size == sizeof(dev_id) && dev_id == 0);
        AudioObjectPropertyAddress uid_addr = { kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, 0 };
        CFStringRef uid = NULL;
        size = sizeof(uid);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_ACTUATOR, 1, &uid_addr, 0, NULL, sizeof(uid), &size, &uid) == 0);
        assert(uid != NULL && CFEqual(uid, CFSTR("Actuator")));
        CFRelease(uid);

        /* no VAD properties on the physical device or its stream: the ports are VirtualAudio's */
        const UInt32 vad_selectors[] = { 'dacp', 'ptyp', 'cust' };
        for (size_t i = 0; i < sizeof(vad_selectors) / sizeof(vad_selectors[0]); i++) {
            AudioObjectPropertyAddress a = { vad_selectors[i], kAudioObjectPropertyScopeGlobal, 0 };
            assert(!(*plugin)->HasProperty(plugin, OBJECT_ACTUATOR, 1, &a));
            assert(!(*plugin)->HasProperty(plugin, OBJECT_ACTUATOR_OUTPUT, 1, &a));
        }
        /* initialize() starts no thread and announces nothing */
        assert(prop_note_count == 0);

        /* 'ssrc' / 'ssc#' (Global, Output, Input) and 'mute' / 'vold' (Output) */
        AudioObjectPropertyAddress ssrc_in = { kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput, 0 };
        UInt32 src = 0;
        size = sizeof(src);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_ACTUATOR, 1, &ssrc_in, 0, NULL, sizeof(src), &size, &src) == 0);
        assert(size == sizeof(UInt32) && src == PORT_TYPE_ACTUATOR);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_ACTUATOR, 1, &ssrc_in, 0, NULL, sizeof(src), &src) == 0);

        AudioObjectPropertyAddress mute_out = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 };
        AudioObjectPropertyAddress vold_out = { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 0 };
        UInt32 mval = 99;
        Float32 dval = -1.0f;
        size = sizeof(mval);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_ACTUATOR, 1, &mute_out, 0, NULL, sizeof(mval), &size, &mval) == 0 && mval == 0);
        size = sizeof(dval);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_ACTUATOR, 1, &vold_out, 0, NULL, sizeof(dval), &size, &dval) == 0 && dval == 0.0f);

        /* HAL device properties queried by audiomxd on OBJECT_ACTUATOR */
        const struct { UInt32 sel; UInt32 expect; } u32_props[] = {
            { kAudioDevicePropertyClockAlgorithm, kAudioDeviceClockAlgorithmRaw },
            { kAudioDevicePropertyClockIsStable, 1 },
            { PROP_DEVICE_SISO, 0 },
            { PROP_DEVICE_EXSM, 0 },
            { PROP_DEVICE_DRTE, 0 },
            { PROP_DEVICE_AUTO, 0 },
        };
        for (size_t i = 0; i < sizeof(u32_props) / sizeof(u32_props[0]); i++) {
            AudioObjectPropertyAddress a = { u32_props[i].sel, kAudioObjectPropertyScopeGlobal, 0 };
            UInt32 v = 0xdeadbeefu;
            size = sizeof(v);
            assert((*plugin)->GetPropertyData(plugin, OBJECT_ACTUATOR, 1, &a, 0, NULL, sizeof(v), &size, &v) == 0);
            assert(size == sizeof(UInt32) && v == u32_props[i].expect);
        }
        AudioObjectPropertyAddress accs = { PROP_DEVICE_ACCS, kAudioObjectPropertyScopeGlobal, 0 };
        CFArrayRef accs_arr = NULL;
        size = sizeof(accs_arr);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_ACTUATOR, 1, &accs, 0, NULL, sizeof(accs_arr), &size, &accs_arr) == 0);
        assert(size == sizeof(accs_arr) && accs_arr != NULL && CFGetTypeID(accs_arr) == CFArrayGetTypeID());
        CFRelease(accs_arr);
    } else if (!strcmp(argv[1], "actuator_one_channel")) {
        /* the actuator's stream is stereo; the kernel gets the louder channel of each buffer, mono */
        const int16_t left[6] = { -32768, -2000, -1, 0, 101, 1234 }, right_loud[12] = { 0, 30000, 0, -400, 0, 0, 0, 0, 0, 0, 0, 0 };
        assert((*plugin)->DoIOOperation(plugin, OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT, 1,
            kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)pcm, NULL) == 0);
        assert(device_writes == 1 && last_bytes == sizeof(left) && !memcmp(last_samples, left, sizeof(left)));
        assert((*plugin)->DoIOOperation(plugin, OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT, 1,
            kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)right_loud, NULL) == 0);
        const int16_t right[6] = { 30000, -400, 0, 0, 0, 0 };
        assert(device_writes == 2 && last_bytes == sizeof(right) && !memcmp(last_samples, right, sizeof(right)));
        /* 'vold' scales what is written; 'mute' writes nothing */
        AudioObjectPropertyAddress vold_out = { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 0 };
        AudioObjectPropertyAddress mute_out = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 };
        Float32 half_db = -6.0206f;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_ACTUATOR, 1, &vold_out, 0, NULL, sizeof(half_db), &half_db) == 0);
        assert((*plugin)->DoIOOperation(plugin, OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT, 1,
            kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)right_loud, NULL) == 0);
        const int16_t *scaled = (const int16_t *)(const void *)last_samples;
        assert(device_writes == 3 && scaled[0] == 15000 && scaled[1] == -200);
        UInt32 muted = 1;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_ACTUATOR, 1, &mute_out, 0, NULL, sizeof(muted), &muted) == 0);
        assert((*plugin)->DoIOOperation(plugin, OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT, 1,
            kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)pcm, NULL) == 0);
        assert(device_writes == 3);
    } else if (!strcmp(argv[1], "codec_four_mics")) {
        /* VirtualAudio refuses play-and-record unless 'MCCs' covers the four data sources it opens */
        AudioObjectPropertyAddress fmt = { kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeInput, 0 };
        AudioStreamBasicDescription asbd;
        UInt32 size = sizeof(asbd);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC_INPUT, 1, &fmt, 0, NULL, sizeof(asbd), &size, &asbd) == 0);
        assert(asbd.mChannelsPerFrame == 4 && asbd.mBytesPerFrame == 8);
        AudioObjectPropertyAddress mccs = { PROP_CODEC_MAX_CHANNELS, kAudioObjectPropertyScopeGlobal, 0 };
        CFDictionaryRef info = NULL;
        size = sizeof(info);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &mccs, 0, NULL, sizeof(info), &size, &info) == 0);
        assert(size == sizeof(info) && info != NULL && CFGetTypeID(info) == CFDictionaryGetTypeID());
        int max = 0;
        CFNumberRef n = CFDictionaryGetValue(info, CFSTR("MaxInputChannelCount"));
        assert(n != NULL && CFNumberGetValue(n, kCFNumberIntType, &max) && max == 4);
        CFRelease(info);
        AudioObjectPropertyAddress cust = { kAudioObjectPropertyCustomPropertyInfoList, kAudioObjectPropertyScopeGlobal, 0 };
        AudioServerPlugInCustomPropertyInfo custom[2];
        size = sizeof(custom);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &cust, 0, NULL, sizeof(custom), &size, custom) == 0);
        assert(size == sizeof(custom[0]) && custom[0].mSelector == 'MCCs' && custom[0].mPropertyDataType == 'plst');
        AudioObjectPropertyAddress ssrc = { kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput, 0 };
        const UInt32 four[4] = { 'imic', 'smic', 'fmic', 'lmic' };
        UInt32 back[8] = { 0 };
        prop_note_count = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, sizeof(four), four) == 0);
        size = sizeof(back);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, sizeof(back), &size, back) == 0);
        assert(size == sizeof(four) && !memcmp(back, four, sizeof(four)));
        assert(prop_note_count == 2 && prop_notes[0].obj == OBJECT_CODEC && prop_notes[0].sel == 'ssrc');
        const UInt32 unknown_source = 'xmic', five[5] = { 'imic', 'smic', 'fmic', 'lmic', 'emic' };
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, 4, &unknown_source) != 0);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, sizeof(five), five) != 0);
        /* the kernel's one channel goes to all four, and what it does not give is silence */
        int16_t frames[4 * 4];
        memset(frames, 0x55, sizeof(frames));
        start(OBJECT_CODEC);
        mic_has_samples = true;
        assert((*plugin)->DoIOOperation(plugin, OBJECT_CODEC, OBJECT_CODEC_INPUT, 1,
            kAudioServerPlugInIOOperationReadInput, 4, NULL, frames, NULL) == 0);
        for (int f = 0; f < 4; f++)
            for (int c = 0; c < 4; c++)
                assert(frames[f * 4 + c] == (f < 3 ? mic_pcm[f] : 0));
        stop(OBJECT_CODEC);
    } else if (!strcmp(argv[1], "receiver_route")) {
        AudioObjectPropertyAddress term = { kAudioStreamPropertyTerminalType, kAudioObjectPropertyScopeGlobal, 0 };
        AudioObjectPropertyAddress mute_out = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 };
        AudioObjectPropertyAddress vol_out = { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 0 };
        UInt32 u = 0, size = sizeof(u);
        Float32 db = -1.0f;
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER_OUTPUT, 1, &term, 0, NULL, sizeof(u), &size, &u) == 0);
        assert(size == sizeof(u) && u == 'rcvr');
        size = sizeof(db);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &vol_out, 0, NULL, sizeof(db), &size, &db) == 0);
        assert(size == sizeof(db) && db == 0.0f);
        start(OBJECT_RECEIVER);
        ioctl_route_calls = 0;
        device_writes = 0;
        assert((*plugin)->DoIOOperation(plugin, OBJECT_RECEIVER, OBJECT_RECEIVER_OUTPUT, 1,
            kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)pcm, NULL) == 0);
        assert(ioctl_route_calls == 1 && last_route == ANNIBALE_AUDIO_ROUTE_RECEIVER);
        assert(device_writes == 1 && last_bytes == sizeof(pcm));
        u = 1;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &mute_out, 0, NULL, sizeof(u), &u) == 0);
        assert(receiver_muted == 1 && last_vol_muted == 1);
        u = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &mute_out, 0, NULL, sizeof(u), &u) == 0);
        assert(receiver_muted == 0);
        assert(output() == 0);
        assert(ioctl_route_calls == 2 && last_route == ANNIBALE_AUDIO_ROUTE_SPEAKER);
        stop(OBJECT_RECEIVER);
    } else if (!strcmp(argv[1], "element_boundaries")) {
        /* Device_Receiver_Aspen probes output elements 1, 2, 4 ('pspk' duplicate speaker port) and 5 ('phac').
         * None of those may exist; only main (0) and receiver ('prec', element 3) output volume/mute exist. */
        const UInt32 bad_receiver_elems[] = { 1, 2, 4, 5, 99 };
        const UInt32 out_sels[] = {
            kAudioDevicePropertyMute, kAudioDevicePropertyVolumeScalar,
            PROP_VIRTUAL_MASTER_VOL, kAudioDevicePropertyVolumeDecibels,
            kAudioDevicePropertyVolumeRangeDecibels,
        };
        Boolean settable = true;
        UInt32 u = 1, size = 0;
        Float32 f = 0.25f;
        for (size_t i = 0; i < sizeof(bad_receiver_elems) / sizeof(bad_receiver_elems[0]); i++) {
            for (size_t j = 0; j < sizeof(out_sels) / sizeof(out_sels[0]); j++) {
                AudioObjectPropertyAddress a = { out_sels[j], kAudioObjectPropertyScopeOutput, bad_receiver_elems[i] };
                assert(!(*plugin)->HasProperty(plugin, OBJECT_RECEIVER, 1, &a));
                assert((*plugin)->IsPropertySettable(plugin, OBJECT_RECEIVER, 1, &a, &settable) == kAudioHardwareUnknownPropertyError);
                size = sizeof(u);
                assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &a, 0, NULL, sizeof(u), &size, &u) == kAudioHardwareUnknownPropertyError);
                assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &a, 0, NULL, sizeof(u), &u) == kAudioHardwareUnknownPropertyError);
            }
        }
        assert(receiver_muted == 0 && receiver_volume == 1.0f);

        /* Non-volume device metadata on OBJECT_RECEIVER and all properties on other objects require element 0. */
        AudioObjectPropertyAddress rx_uid_e3 = { kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, 3 };
        AudioObjectPropertyAddress rx_mute_in_e3 = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeInput, 3 };
        assert(!(*plugin)->HasProperty(plugin, OBJECT_RECEIVER, 1, &rx_uid_e3));
        assert(!(*plugin)->HasProperty(plugin, OBJECT_RECEIVER, 1, &rx_mute_in_e3));

        const struct { AudioObjectID obj; UInt32 sel, scope; } main_only[] = {
            { OBJECT_PLUGIN, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal },
            { OBJECT_SPEAKER, kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput },
            { OBJECT_SPEAKER, kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput },
            { OBJECT_SPEAKER, kAudioDevicePropertyVolumeRangeDecibels, kAudioObjectPropertyScopeOutput },
            { OBJECT_SPEAKER_OUTPUT, kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal },
            { OBJECT_SPEAKER_VOLUME, kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal },
            { OBJECT_RECEIVER_OUTPUT, kAudioStreamPropertyTerminalType, kAudioObjectPropertyScopeGlobal },
            { OBJECT_RECEIVER_VOLUME, kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal },
            { OBJECT_HAWKING, kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal },
            { OBJECT_ACTUATOR, kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput },
            { OBJECT_CODEC, kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput },
            { OBJECT_CODEC, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal },
            { OBJECT_CODEC, kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal },
            { OBJECT_CODEC_INPUT, kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal },
            { OBJECT_CODEC_SOURCE, kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal },
        };
        for (size_t i = 0; i < sizeof(main_only) / sizeof(main_only[0]); i++) {
            for (UInt32 elem = 1; elem <= 4; elem++) {
                AudioObjectPropertyAddress bad = { main_only[i].sel, main_only[i].scope, elem };
                assert(!(*plugin)->HasProperty(plugin, main_only[i].obj, 1, &bad));
            }
            AudioObjectPropertyAddress ok = { main_only[i].sel, main_only[i].scope, 0 };
            assert((*plugin)->HasProperty(plugin, main_only[i].obj, 1, &ok));
        }

        /* After rejecting elements 1/2/4/5, element 3 ('prec') on OBJECT_RECEIVER reads/writes and notifies elements 0 and 3. */
        AudioObjectPropertyAddress rx_range_e3 = { kAudioDevicePropertyVolumeRangeDecibels, kAudioObjectPropertyScopeOutput, 3 };
        AudioValueRange range = { 0, 0 };
        size = sizeof(range);
        assert((*plugin)->HasProperty(plugin, OBJECT_RECEIVER, 1, &rx_range_e3));
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_range_e3, 0, NULL, sizeof(range), &size, &range) == 0);
        assert(size == sizeof(range) && range.mMinimum == -48.0 && range.mMaximum == 0.0);

        AudioObjectPropertyAddress rx_vold_e3 = { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 3 };
        AudioObjectPropertyAddress rx_volm_e0 = { kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 0 };
        Float32 minus24 = -24.0f;
        prop_note_count = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_vold_e3, 0, NULL, sizeof(minus24), &minus24) == 0);
        size = sizeof(f);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_volm_e0, 0, NULL, sizeof(f), &size, &f) == 0);
        assert(f == 0.50f);
        assert(prop_note_count == 8);
        assert(prop_notes[2].obj == OBJECT_RECEIVER && prop_notes[2].sel == kAudioDevicePropertyVolumeScalar && prop_notes[2].elem == 0);
        assert(prop_notes[5].obj == OBJECT_RECEIVER && prop_notes[5].sel == kAudioDevicePropertyVolumeScalar && prop_notes[5].elem == 3);
        assert(prop_notes[7].obj == OBJECT_RECEIVER && prop_notes[7].sel == kAudioDevicePropertyVolumeDecibels && prop_notes[7].elem == 3);

        AudioObjectPropertyAddress rx_mute_e3 = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 3 };
        AudioObjectPropertyAddress rx_mute_e0 = { kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 };
        u = 1;
        prop_note_count = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_mute_e3, 0, NULL, sizeof(u), &u) == 0);
        u = 0;
        size = sizeof(u);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_mute_e0, 0, NULL, sizeof(u), &size, &u) == 0 && u == 1);
        assert(prop_note_count == 2);
        assert(prop_notes[0].obj == OBJECT_RECEIVER && prop_notes[0].sel == kAudioDevicePropertyMute && prop_notes[0].elem == 0);
        assert(prop_notes[1].obj == OBJECT_RECEIVER && prop_notes[1].sel == kAudioDevicePropertyMute && prop_notes[1].elem == 3);
    } else if (!strcmp(argv[1], "codec_siri_16k_rate_switch")) {
        /* VirtualAudio intersects 'nsr#' on OBJECT_CODEC with 'sfma'/'pfta' on OBJECT_CODEC_INPUT,
         * switches Borealis ('vspd') to 16 kHz when idle, and switches back to 48 kHz when shared. */
        AudioObjectPropertyAddress nsr_list = { kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal, 0 };
        AudioObjectPropertyAddress nsrt = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, 0 };
        AudioObjectPropertyAddress sfma = { kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal, 0 };
        AudioObjectPropertyAddress pfta = { kAudioStreamPropertyAvailablePhysicalFormats, kAudioObjectPropertyScopeGlobal, 0 };
        AudioObjectPropertyAddress sfmt = { kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, 0 };
        AudioObjectPropertyAddress pft = { kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, 0 };

        UInt32 size = 0;
        AudioValueRange ranges[4] = {0};
        assert((*plugin)->GetPropertyDataSize(plugin, OBJECT_CODEC, 1, &nsr_list, 0, NULL, &size) == 0);
        assert(size == 3 * sizeof(AudioValueRange));
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &nsr_list, 0, NULL, sizeof(ranges), &size, ranges) == 0);
        assert(size == 3 * sizeof(AudioValueRange));
        assert(ranges[0].mMinimum == 16000.0 && ranges[0].mMaximum == 16000.0);
        assert(ranges[1].mMinimum == 24000.0 && ranges[1].mMaximum == 24000.0);
        assert(ranges[2].mMinimum == 48000.0 && ranges[2].mMaximum == 48000.0);
        /* Partial reads truncate on element boundaries; too-small buffers fail with BadPropertySizeError. */
        size = 0;
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &nsr_list, 0, NULL, sizeof(AudioValueRange) + 4, &size, ranges) == 0);
        assert(size == sizeof(AudioValueRange) && ranges[0].mMinimum == 16000.0);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &nsr_list, 0, NULL, 8, &size, ranges) == kAudioHardwareBadPropertySizeError);

        AudioStreamRangedDescription vdescs[4] = {0}, pdescs[4] = {0};
        assert((*plugin)->GetPropertyDataSize(plugin, OBJECT_CODEC_INPUT, 1, &sfma, 0, NULL, &size) == 0);
        assert(size == 3 * sizeof(AudioStreamRangedDescription));
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC_INPUT, 1, &sfma, 0, NULL, sizeof(vdescs), &size, vdescs) == 0);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC_INPUT, 1, &pfta, 0, NULL, sizeof(pdescs), &size, pdescs) == 0);
        for (unsigned i = 0; i < 3; i++) {
            assert(vdescs[i].mFormat.mSampleRate == ranges[i].mMinimum);
            assert(vdescs[i].mSampleRateRange.mMinimum == ranges[i].mMinimum);
            assert(vdescs[i].mSampleRateRange.mMaximum == ranges[i].mMaximum);
            assert(vdescs[i].mFormat.mChannelsPerFrame == 4 && vdescs[i].mFormat.mBytesPerFrame == 8);
            assert(!memcmp(&vdescs[i], &pdescs[i], sizeof(vdescs[i])));
        }

        /* Speaker stays fixed at 48 kHz and rejects 16 kHz; Codec rejects 44.1 kHz. */
        Float64 r16 = 16000.0, r24 = 24000.0, r44 = 44100.0, r48 = 48000.0, cur = 0.0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER, 1, &nsrt, 0, NULL, sizeof(r16), &r16) == kAudioDeviceUnsupportedFormatError);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(r44), &r44) == kAudioDeviceUnsupportedFormatError);

        /* Switch Codec to 16 kHz via 'nsrt': notifies device 'nsrt' and stream 'sfmt'+'pft ', and updates ASBD. */
        prop_note_count = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(r16), &r16) == 0);
        assert(prop_note_count == 3);
        assert(prop_notes[0].obj == OBJECT_CODEC && prop_notes[0].sel == kAudioDevicePropertyNominalSampleRate && prop_notes[0].elem == 0);
        assert(prop_notes[1].obj == OBJECT_CODEC_INPUT && prop_notes[1].sel == kAudioStreamPropertyVirtualFormat && prop_notes[1].elem == 0);
        assert(prop_notes[2].obj == OBJECT_CODEC_INPUT && prop_notes[2].sel == kAudioStreamPropertyPhysicalFormat && prop_notes[2].elem == 0);
        size = sizeof(cur);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(cur), &size, &cur) == 0 && cur == 16000.0);
        AudioStreamBasicDescription asbd = {0};
        size = sizeof(asbd);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC_INPUT, 1, &sfmt, 0, NULL, sizeof(asbd), &size, &asbd) == 0);
        assert(asbd.mSampleRate == 16000.0 && asbd.mChannelsPerFrame == 4);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC_INPUT, 1, &pft, 0, NULL, sizeof(asbd), &size, &asbd) == 0);
        assert(asbd.mSampleRate == 16000.0);

        /* Clock pacing at 16 kHz: 1 frame = 1200 ticks (3x 48 kHz's 400 ticks), while Speaker stays at 400 ticks/frame. */
        start(OBJECT_CODEC);
        Float64 c_sample = -1, s_sample = -1;
        UInt64 c_ticks = 0, s_ticks = 0, c_seed1 = 0, c_seed2 = 0;
        assert((*plugin)->GetZeroTimeStamp(plugin, OBJECT_CODEC, 1, &c_sample, &c_ticks, &c_seed1) == 0);
        UInt64 c_origin = c_ticks;
        fake_ticks += (UInt64)3 * 16384 * 400; /* 3 periods at 48 kHz == 1 period at 16 kHz */
        assert((*plugin)->GetZeroTimeStamp(plugin, OBJECT_CODEC, 1, &c_sample, &c_ticks, &c_seed2) == 0);
        assert(c_seed2 == c_seed1 && c_sample == 16384.0 && c_ticks == c_origin + (UInt64)16384 * 1200);
        s_sample = -1;
        timestamp(&s_sample, &s_ticks);
        assert(s_sample == 3.0 * 16384.0);

        /* 3:1 decimation with partial non-multiple kernel read() remainder preserved across I/O cycles. */
        const int16_t raw9[9] = { 300, 600, 900, 1200, 1500, 1800, -300, -600, -900 };
        memcpy(mic_stream, raw9, sizeof(raw9));
        mic_stream_len = 9;
        mic_stream_pos = 0;
        mic_stream_chunk = 5; /* Cycle 1 gets 5 raw samples (1 frame + 2 rem); cycle 2 gets 4 raw samples (+2 rem = 2 frames) */
        mic_use_stream = true;
        int16_t out_buf[2 * 4];
        memset(out_buf, 0x55, sizeof(out_buf));
        assert((*plugin)->DoIOOperation(plugin, OBJECT_CODEC, OBJECT_CODEC_INPUT, 1,
            kAudioServerPlugInIOOperationReadInput, 2, NULL, out_buf, NULL) == 0);
        for (int c = 0; c < 4; c++) {
            assert(out_buf[0 * 4 + c] == 600);
            assert(out_buf[1 * 4 + c] == 0);
        }
        memset(out_buf, 0x55, sizeof(out_buf));
        assert((*plugin)->DoIOOperation(plugin, OBJECT_CODEC, OBJECT_CODEC_INPUT, 1,
            kAudioServerPlugInIOOperationReadInput, 2, NULL, out_buf, NULL) == 0);
        for (int c = 0; c < 4; c++) {
            assert(out_buf[0 * 4 + c] == 1500);
            assert(out_buf[1 * 4 + c] == -600);
        }

        /* Live switch to 24 kHz (2:1 decimation + clock seed bump) and back to 48 kHz. */
        asbd.mSampleRate = r24;
        fake_ticks += 5000;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC_INPUT, 1, &sfmt, 0, NULL, sizeof(asbd), &asbd) == 0);
        assert((*plugin)->GetZeroTimeStamp(plugin, OBJECT_CODEC, 1, &c_sample, &c_ticks, &c_seed2) == 0);
        assert(c_seed2 != c_seed1 && c_sample == 0.0 && c_ticks == fake_ticks);
        const int16_t raw4[4] = { 100, 300, -32768, -32768 };
        memcpy(mic_stream, raw4, sizeof(raw4));
        mic_stream_len = 4;
        mic_stream_pos = 0;
        mic_stream_chunk = 0;
        assert((*plugin)->DoIOOperation(plugin, OBJECT_CODEC, OBJECT_CODEC_INPUT, 1,
            kAudioServerPlugInIOOperationReadInput, 2, NULL, out_buf, NULL) == 0);
        for (int c = 0; c < 4; c++) {
            assert(out_buf[0 * 4 + c] == 200);
            assert(out_buf[1 * 4 + c] == -32768);
        }
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(r48), &r48) == 0);
        size = sizeof(cur);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(cur), &size, &cur) == 0 && cur == 48000.0);
        stop(OBJECT_CODEC);
    } else if (!strcmp(argv[1], "diagnostic_visibility")) {
        /* UNKNOWN_TOLD=256 prevents late Codec/Actuator probes from being truncated after 64 entries. */
        assert(UNKNOWN_TOLD == 256);
        unsigned start_unknown = unknown_count;
        for (UInt32 i = 0; i < 80; i++) {
            AudioObjectPropertyAddress unk = { 0x78303030u + i, kAudioObjectPropertyScopeGlobal, 0 };
            assert(!(*plugin)->HasProperty(plugin, OBJECT_CODEC, 1, &unk));
        }
        assert(unknown_count == start_unknown + 80);
        /* Repeat probe deduplicates without inflating unknown_count. */
        AudioObjectPropertyAddress dup_unk = { 0x78303030u, kAudioObjectPropertyScopeGlobal, 0 };
        assert(!(*plugin)->HasProperty(plugin, OBJECT_CODEC, 1, &dup_unk));
        assert(unknown_count == start_unknown + 80);

        /* SetPropertyData rejections are recorded with deduplication on (object, sel, scope, elem, status). */
        unsigned rej0 = set_reject_count;
        AudioObjectPropertyAddress nsrt = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, 0 };
        Float64 r44 = 44100.0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(r44), &r44) == kAudioDeviceUnsupportedFormatError);
        assert(set_reject_count == rej0 + 1 && codec_rate_reject_logged == 1);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &nsrt, 0, NULL, sizeof(r44), &r44) == kAudioDeviceUnsupportedFormatError);
        assert(set_reject_count == rej0 + 1 && codec_rate_reject_logged == 2);

        AudioObjectPropertyAddress ssrc = { kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput, 0 };
        const UInt32 bad_src = 'xmic', four[4] = { 'imic', 'smic', 'fmic', 'lmic' };
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, sizeof(bad_src), &bad_src) == kAudioHardwareIllegalOperationError);
        assert(set_reject_count == rej0 + 2);
        unsigned src_logs0 = codec_source_logged;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, sizeof(four), four) == 0);
        assert(codec_source_logged == src_logs0 + 1);
        /* Identical repeat write does not emit redundant source change log. */
        assert((*plugin)->SetPropertyData(plugin, OBJECT_CODEC, 1, &ssrc, 0, NULL, sizeof(four), four) == 0);
        assert(codec_source_logged == src_logs0 + 1);
    } else return 2;
    stop(OBJECT_SPEAKER);
    puts("audio plugin case passed");
    return 0;
}
'''


class AudioPluginTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = Path(os.environ.get('AUDIO_PLUGIN_TEST_OUT', ROOT / 'out/audio-plugin-test'))
        cls.directory.mkdir(parents=True, exist_ok=True)
        harness = cls.directory / 'audio-plugin-host.c'
        harness.write_text(HARNESS.replace('SOURCE_INCLUDE', '#include ' + json.dumps(str(SOURCE.resolve()))))
        cls.binary = cls.directory / 'audio-plugin-host'
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        '-I', str(ROOT / 'userland/src/services'), '-framework', 'CoreFoundation',
                        str(harness), '-o', str(cls.binary)], check=True)

    def test_production_interface(self):
        cases = ('pcm_format', 'write_full', 'write_error', 'short_write', 'unaligned_short_write',
                 'missing_device', 'clock_restart', 'shared_clock', 'speaker_statistics',
                 'volume_scope_and_notify', 'actuator_physical_device', 'actuator_one_channel', 'codec_four_mics',
                 'receiver_route', 'element_boundaries', 'codec_siri_16k_rate_switch', 'diagnostic_visibility')
        for case in cases:
            with self.subTest(case=case):
                result = subprocess.run([str(self.binary), case], capture_output=True, text=True, timeout=5)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
