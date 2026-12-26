#!/usr/bin/env python3
"""Host tests for input26 Tarc temperature HID service (P10 T2) using real Darwin IOKit."""
from pathlib import Path
import subprocess
import sys
import tempfile

if sys.platform != "darwin":
    print("SKIP: requires Darwin IOKit")
    sys.exit(77)

SOURCE = Path(__file__).resolve().parents[2] / "userland/src/services"
CHECK = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <mach/mach_time.h>

static uint64_t mock_ticks;
static uint64_t fixture_mach_absolute_time(void) { return mock_ticks; }
static int fixture_open(const char *, int, ...);
static int fixture_ioctl(int, unsigned long, ...);
static int fixture_close(int);

#define mach_absolute_time fixture_mach_absolute_time
#define open fixture_open
#define ioctl fixture_ioctl
#define close fixture_close
#define main input26_main
#include "input26_service.c"
#undef main
#undef open
#undef ioctl
#undef close
#undef mach_absolute_time

extern uint32_t IOHIDEventGetType(IOHIDEventRef event);
extern uint64_t IOHIDEventGetTimeStamp(IOHIDEventRef event);
extern double IOHIDEventGetFloatValue(IOHIDEventRef event, uint32_t field);
extern CFIndex IOHIDEventGetIntegerValue(IOHIDEventRef event, uint32_t field);

CFTypeRef IOHIDServiceClientGetRegistryID(IOHIDServiceClientRef service) {
    (void)service;
    return NULL;
}
void input26_mag_start(IOHIDEventSystemClientRef c) { (void)c; }
void input26_mag_poll(void) {}
void input26_mag_set_report_interval(int64_t i) { (void)i; }
IOHIDEventRef input26_mag_copy_event(uint32_t t) { (void)t; return NULL; }

static struct annibale_thermal_snapshot_v1 wire_snap;
static int wire_errno;
static unsigned ioctl_calls;

static int fixture_open(const char *path, int flags, ...) {
    (void)flags;
    assert(strcmp(path, ANNIBALE_SENSORS_DEVICE) == 0);
    return 42;
}
static int fixture_close(int fd) {
    assert(fd == 42);
    return 0;
}
static int fixture_ioctl(int fd, unsigned long op, ...) {
    assert(fd == 42 && op == ANNIBALE_SENSORS_GET_THERMAL_V1);
    ioctl_calls++;
    if (wire_errno != 0) {
        errno = wire_errno;
        return -1;
    }
    va_list ap;
    va_start(ap, op);
    memcpy(va_arg(ap, void *), &wire_snap, sizeof(wire_snap));
    va_end(ap);
    return 0;
}

struct tarc_capture {
    const struct virtual_service_callbacks *cb;
    void *target;
    void *refcon;
    IOHIDServiceClientRef service;
    unsigned registrations;
    unsigned dispatches;
    uint64_t last_ts;
    double last_temp;
};
static struct tarc_capture tarc;

static int dict_int(CFDictionaryRef d, CFStringRef k) {
    CFNumberRef n = CFDictionaryGetValue(d, k);
    int v = -1;
    assert(n != NULL && CFGetTypeID(n) == CFNumberGetTypeID());
    assert(CFNumberGetValue(n, kCFNumberIntType, &v));
    return v;
}

IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef c,
    CFDictionaryRef attrs, const struct virtual_service_callbacks *cb, void *target, void *ctx)
{
    (void)c;
    CFStringRef product = CFDictionaryGetValue(attrs, CFSTR("Product"));
    assert(product != NULL && CFEqual(product, CFSTR("Tarc")));
    assert(dict_int(attrs, CFSTR("PrimaryUsagePage")) == 0xff00);
    assert(dict_int(attrs, CFSTR("PrimaryUsage")) == 5);
    assert(dict_int(attrs, CFSTR("DeviceUsagePage")) == 0xff00);
    assert(dict_int(attrs, CFSTR("DeviceUsage")) == 5);
    CFArrayRef pairs = CFDictionaryGetValue(attrs, CFSTR("DeviceUsagePairs"));
    assert(pairs != NULL && CFArrayGetCount(pairs) == 1);
    CFDictionaryRef pair = CFArrayGetValueAtIndex(pairs, 0);
    assert(dict_int(pair, CFSTR("DeviceUsagePage")) == 0xff00);
    assert(dict_int(pair, CFSTR("DeviceUsage")) == 5);
    assert(CFEqual(CFDictionaryGetValue(attrs, CFSTR("Built-In")), kCFBooleanTrue));
    assert(CFEqual(CFDictionaryGetValue(attrs, CFSTR("Transport")), CFSTR("SPI")));
    assert(CFEqual(CFDictionaryGetValue(attrs, CFSTR("Manufacturer")), CFSTR("annibale")));

    tarc.cb = cb;
    tarc.target = target;
    tarc.refcon = ctx;
    tarc.service = (IOHIDServiceClientRef)&tarc;
    tarc.registrations++;
    cb->setProperty(target, ctx, tarc.service, CFSTR("DeviceOpenedByEventSystem"), kCFBooleanTrue);
    return tarc.service;
}

Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef ev) {
    assert(service == tarc.service && ev != NULL);
    assert(IOHIDEventGetType(ev) == HID_EVENT_TYPE_TEMPERATURE);
    assert(IOHIDEventGetIntegerValue(ev, FIELD_IS_BUILT_IN) == 1);
    tarc.last_ts = IOHIDEventGetTimeStamp(ev);
    tarc.last_temp = IOHIDEventGetFloatValue(ev, FIELD_TEMPERATURE_LEVEL);
    tarc.dispatches++;
    return true;
}

static uint64_t ms_to_ticks(uint64_t ms) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    return (ms * 1000000ULL) * base.denom / base.numer;
}

int main(void)
{
    IOHIDEventSystemClientRef fake_client = (IOHIDEventSystemClientRef)CFSTR("client");

    /* 1. Direct Darwin IOKit round-trip for type 15 temperature event (41.2 C and -1.0 C). */
    uint64_t sample_ts = ms_to_ticks(5000);
    IOHIDEventRef ev = create_thermal_event(sample_ts, 412);
    assert(ev != NULL);
    assert(IOHIDEventGetType(ev) == 15);
    assert(IOHIDEventGetTimeStamp(ev) == sample_ts);
    assert(fabs(IOHIDEventGetFloatValue(ev, 0x000f0000u) - 41.2) < 0.01);
    assert(IOHIDEventGetIntegerValue(ev, FIELD_IS_BUILT_IN) == 1);
    CFRelease(ev);

    ev = create_thermal_event(sample_ts + 7, -10);
    assert(ev != NULL && IOHIDEventGetType(ev) == 15);
    assert(fabs(IOHIDEventGetFloatValue(ev, 0x000f0000u) - (-1.0)) < 0.01);
    CFRelease(ev);

    /* 2. Partial group valid (GPU missing) must NOT register Tarc. */
    mock_ticks = ms_to_ticks(10000);
    wire_snap = (struct annibale_thermal_snapshot_v1){
        .version = 1, .size = 88, .sequence = 1, .captured_at = mock_ticks,
        .peak_at = { mock_ticks, mock_ticks, 0 },
        .peak_deci_c = { 380, 412, 0 },
        .valid_groups = 0x3,
        .raw_mask = { 0x2, 0x2, 0 },
    };
    poll_thermal(fake_client);
    assert(tarc.registrations == 0 && thermal_service == NULL);

    /* 3. Complete fresh snapshot registers Tarc once; default ReportInterval=0 does NOT actively dispatch. */
    uint64_t t_cpu0 = ms_to_ticks(9950);
    uint64_t t_cpu1 = ms_to_ticks(9980);
    uint64_t t_gpu  = ms_to_ticks(9960);
    wire_snap.sequence = 2;
    wire_snap.valid_groups = 0x7;
    wire_snap.peak_at[0] = t_cpu0; wire_snap.peak_deci_c[0] = 390; wire_snap.raw_mask[0] = 0x2;
    wire_snap.peak_at[1] = t_cpu1; wire_snap.peak_deci_c[1] = 412; wire_snap.raw_mask[1] = 0x2;
    wire_snap.peak_at[2] = t_gpu;  wire_snap.peak_deci_c[2] = 405; wire_snap.raw_mask[2] = 0x2;
    poll_thermal(fake_client);
    assert(tarc.registrations == 1 && tarc.dispatches == 0);

    /* 4. On-demand copyEvent returns 41.2 C with exact winning peak_at (not mock_ticks); wrong type returns NULL. */
    mock_ticks = ms_to_ticks(10050); /* still within 200 ms of all 3 groups */
    ev = tarc.cb->copyEvent(tarc.target, tarc.refcon, tarc.service, HID_EVENT_TYPE_TEMPERATURE, NULL, 0);
    assert(ev != NULL && IOHIDEventGetType(ev) == 15);
    assert(IOHIDEventGetTimeStamp(ev) == t_cpu1);
    assert(fabs(IOHIDEventGetFloatValue(ev, 0x000f0000u) - 41.2) < 0.01);
    CFRelease(ev);
    assert(tarc.cb->copyEvent(tarc.target, tarc.refcon, tarc.service, HID_EVENT_TYPE_ALS, NULL, 0) == NULL);

    /* 5. Staleness boundary (> 200 ms on any group): copyEvent immediately returns NULL and does not fake timestamp. */
    mock_ticks = ms_to_ticks(10151); /* cpu0 age = 201 ms > 200 ms */
    assert(tarc.cb->copyEvent(tarc.target, tarc.refcon, tarc.service, HID_EVENT_TYPE_TEMPERATURE, NULL, 0) == NULL);

    /* 6. Recovery + tie-breaking (raw beats cached at identical temp) + monotonic timestamp guard. */
    mock_ticks = ms_to_ticks(10300);
    wire_snap.sequence = 3;
    wire_snap.captured_at = mock_ticks;
    wire_snap.peak_at[0] = ms_to_ticks(10250); wire_snap.peak_deci_c[0] = 450; wire_snap.raw_mask[0] = 0; wire_snap.cached_mask[0] = 0x2;
    wire_snap.peak_at[1] = ms_to_ticks(10290); wire_snap.peak_deci_c[1] = 450; wire_snap.raw_mask[1] = 0x4; wire_snap.cached_mask[1] = 0;
    wire_snap.peak_at[2] = ms_to_ticks(10280); wire_snap.peak_deci_c[2] = 420; wire_snap.raw_mask[2] = 0x2; wire_snap.cached_mask[2] = 0;
    ev = tarc.cb->copyEvent(tarc.target, tarc.refcon, tarc.service, HID_EVENT_TYPE_TEMPERATURE, NULL, 0);
    assert(ev != NULL && IOHIDEventGetTimeStamp(ev) == ms_to_ticks(10290));
    assert(fabs(IOHIDEventGetFloatValue(ev, 0x000f0000u) - 45.0) < 0.01);
    CFRelease(ev);

    /* Hotspot switches to a cached older timestamp (10260 < 10290): must hold and NOT regress tarc_at. */
    wire_snap.sequence = 4;
    wire_snap.peak_at[0] = ms_to_ticks(10260); wire_snap.peak_deci_c[0] = 460; wire_snap.raw_mask[0] = 0; wire_snap.cached_mask[0] = 0x2;
    wire_snap.peak_at[1] = ms_to_ticks(10290); wire_snap.peak_deci_c[1] = 440; wire_snap.raw_mask[1] = 0x4;
    poll_thermal(fake_client);
    assert(cached_thermal.tarc_at == ms_to_ticks(10290));

    /* 7. ReportInterval validation: reject non-number / negative; clamp positive us to max(100ms, ceil(us/1000)). */
    assert(!tarc.cb->setProperty(tarc.target, tarc.refcon, tarc.service, CFSTR("ReportInterval"), CFSTR("bad")));
    int neg = -1000;
    CFNumberRef n_neg = CFNumberCreate(NULL, kCFNumberIntType, &neg);
    assert(!tarc.cb->setProperty(tarc.target, tarc.refcon, tarc.service, CFSTR("ReportInterval"), n_neg));
    CFRelease(n_neg);
    assert(atomic_load(&thermal_report_interval_ms) == 0);

    int small_us = 50000; /* 50 ms -> clamped to 100 ms */
    CFNumberRef n_small = CFNumberCreate(NULL, kCFNumberIntType, &small_us);
    assert(tarc.cb->setProperty(tarc.target, tarc.refcon, tarc.service, CFSTR("ReportInterval"), n_small));
    CFRelease(n_small);
    assert(atomic_load(&thermal_report_interval_ms) == 100);

    int odd_us = 250001; /* ceil(250001/1000) = 251 ms */
    CFNumberRef n_odd = CFNumberCreate(NULL, kCFNumberIntType, &odd_us);
    assert(tarc.cb->setProperty(tarc.target, tarc.refcon, tarc.service, CFSTR("ReportInterval"), n_odd));
    CFRelease(n_odd);
    assert(atomic_load(&thermal_report_interval_ms) == 251);

    /* Active dispatch fires once for a fresh newer timestamp, then suppresses duplicate timestamp. */
    mock_ticks = ms_to_ticks(10600);
    wire_snap.sequence = 5;
    wire_snap.captured_at = mock_ticks;
    wire_snap.peak_at[0] = ms_to_ticks(10580); wire_snap.peak_deci_c[0] = 420; wire_snap.raw_mask[0] = 0x2;
    wire_snap.peak_at[1] = ms_to_ticks(10590); wire_snap.peak_deci_c[1] = 475; wire_snap.raw_mask[1] = 0x4;
    wire_snap.peak_at[2] = ms_to_ticks(10570); wire_snap.peak_deci_c[2] = 410; wire_snap.raw_mask[2] = 0x2;
    poll_thermal(fake_client);
    assert(tarc.dispatches == 1 && tarc.last_ts == ms_to_ticks(10590) && fabs(tarc.last_temp - 47.5) < 0.01);
    poll_thermal(fake_client); /* same timestamp -> no duplicate dispatch */
    assert(tarc.dispatches == 1);

    /* Setting ReportInterval=0 stops active dispatch. */
    int zero = 0;
    CFNumberRef n_zero = CFNumberCreate(NULL, kCFNumberIntType, &zero);
    assert(tarc.cb->setProperty(tarc.target, tarc.refcon, tarc.service, CFSTR("ReportInterval"), n_zero));
    CFRelease(n_zero);
    assert(atomic_load(&thermal_report_interval_ms) == 0);
    mock_ticks = ms_to_ticks(11000);
    wire_snap.sequence = 6;
    wire_snap.peak_at[0] = wire_snap.peak_at[1] = wire_snap.peak_at[2] = mock_ticks;
    wire_snap.peak_deci_c[1] = 500;
    poll_thermal(fake_client);
    assert(tarc.dispatches == 1);

    /* 8. ENOTTY permanently disables thermal branch for this boot without retrying ioctl. */
    wire_errno = ENOTTY;
    unsigned before_enotty = ioctl_calls;
    poll_thermal(fake_client);
    assert(thermal_disabled && ioctl_calls == before_enotty + 1);
    poll_thermal(fake_client);
    assert(ioctl_calls == before_enotty + 1);
    assert(tarc.cb->copyEvent(tarc.target, tarc.refcon, tarc.service, HID_EVENT_TYPE_TEMPERATURE, NULL, 0) == NULL);

    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="input26-thermal-") as tmp:
    src = Path(tmp) / "thermal_test.c"
    exe = Path(tmp) / "thermal_test"
    src.write_text(CHECK)
    subprocess.run([
        "cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        "-fblocks", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-I", str(SOURCE), "-Wl,-dead_strip", "-Wl,-undefined,dynamic_lookup",
        "-framework", "CoreFoundation", "-framework", "IOKit",
        str(SOURCE / "input26_motion_fusion.c"), str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: input26 Tarc thermal HID registration, type-15 IOKit round-trip, freshness, monotonicity and ReportInterval")
