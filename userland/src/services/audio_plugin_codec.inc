/*
 * The codec: the device "Codec", of which VirtualAudio.plugin makes the built-in microphone port, and
 * /dev/annibale-mic I/O.
 *
 * VirtualAudio builds Device_Codec_Aspen from the UID "Codec" (sub_2A16E0). The machine's acoustic-id
 * (8023, from the device tree) selects a transducer database in which every built-in microphone
 * sub-port stands for four data sources, 'imic', 'smic', 'fmic', 'lmic' (the list at 0x50ac30). A
 * play-and-record route opens all four of them, and its handler refuses the route with "could not get
 * input device" (RoutingHandler_PlaybackAndRecord_GenericConfig1, 0xeb850) when the codec's maximum
 * input channel count is below their number. That count is 2 (written at 0x2ac40c) unless the device
 * has 'MCCs': a dictionary whose MaxInputChannelCount VirtualAudio reads at 0x2a3ad0-0x2a3b74. Before
 * recording, VirtualAudio sets 'ssrc' on the input to the list of data sources it opens and reads it
 * back ("Setting input data sources on device %u to %s").
 *
 * So the codec has one input of four channels, a data source for each, in that order, and 'MCCs' says
 * so ('cust' declares it a property list, which the HAL hands on as a CF object). The phone has more
 * than one microphone, but the kernel takes only the main one so far (/dev/annibale-mic: DMIC0, at the
 * bottom, boot-arg mic=4); its samples go to all four channels. 'emic' stays selectable as before.
 *
 * When Siri speech detection ('vspd', Borealis) runs without sharing hardware with the default VAD,
 * VirtualAudio switches Device_Codec_Aspen to 16 kHz via 'nsrt' (sub_152B7C -> sub_DB5B8 -> sub_1FA1B8)
 * and switches it back to 48 kHz whenever play-and-record or recording shares the codec. The kernel capture
 * ring stays at 48 kHz, so the codec advertises 16, 24 and 48 kHz (exact /3, /2, /1 divisors) on both
 * 'nsr#' and 'sfma'/'pfta', updates its clock pacing on rate changes, and box-averages 48 kHz mono samples
 * before spreading them across the four input channels.
 */

#define CODEC_MAX_DECIM         3
_Static_assert(CODEC_CHANNELS >= CODEC_MAX_DECIM, "in-place decimation buffer requires CODEC_CHANNELS >= CODEC_MAX_DECIM");

static const uint32_t codec_rates_hz[CODEC_RATES] = { 16000u, 24000u, ANNIBALE_AUDIO_RATE };
static _Atomic uint32_t codec_rate_hz = ANNIBALE_AUDIO_RATE;

enum {
	kAudioObjectPropertyCustomPropertyInfoList             = 'cust',
	kAudioServerPlugInCustomPropertyDataTypeCFPropertyList = 'plst',
	PROP_CODEC_MAX_CHANNELS                                = 'MCCs',
};

typedef struct {
	UInt32 mSelector;
	UInt32 mPropertyDataType;
	UInt32 mQualifierDataType;
} AudioServerPlugInCustomPropertyInfo;

static const UInt32 codec_channel_sources[CODEC_CHANNELS] = { 'imic', 'smic', 'fmic', 'lmic' };
#define CODEC_SOURCE_EXT        'emic'

static UInt32 codec_sources[CODEC_CHANNELS] = { 'imic' };      /* what 'ssrc' was last set to */
static UInt32 codec_source_count = 1;
static CFDictionaryRef codec_max_channels;

static int mic = -1;
static UInt64 mic_frames, mic_heard, mic_short;
static int mic_peak;
static int16_t mic_rem[CODEC_MAX_DECIM - 1];
static unsigned mic_rem_count;

#define SET_REJECT_TOLD         64
static UInt32 set_reject_told[SET_REJECT_TOLD][5];
static unsigned set_reject_count;
static unsigned codec_rate_reject_logged;
static unsigned codec_source_logged;

static int
fourcc_char(UInt32 v, unsigned shift)
{
	unsigned c = (v >> shift) & 0xffu;

	return (c >= 0x20u && c < 0x7fu) ? (int)c : '?';
}

/* Bounded first-occurrence log for SetPropertyData rejections across all HAL objects. */
static void
audio_log_set_rejected(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 size, OSStatus status)
{
	UInt32 s = address->mSelector, c = address->mScope, e = address->mElement, st = (UInt32)status;
	bool emit = false;

	pthread_mutex_lock(&lock);
	bool seen = false;
	for (unsigned i = 0; i < set_reject_count; i++) {
		if (set_reject_told[i][0] == object && set_reject_told[i][1] == s &&
		    set_reject_told[i][2] == c && set_reject_told[i][3] == e &&
		    set_reject_told[i][4] == st) {
			seen = true;
			break;
		}
	}
	if (!seen && set_reject_count < SET_REJECT_TOLD) {
		set_reject_told[set_reject_count][0] = object;
		set_reject_told[set_reject_count][1] = s;
		set_reject_told[set_reject_count][2] = c;
		set_reject_told[set_reject_count][3] = e;
		set_reject_told[set_reject_count][4] = st;
		set_reject_count++;
		emit = true;
	}
	pthread_mutex_unlock(&lock);
	if (emit) {
		const struct device *d = device_of(object);
		say("annibale: audio: set rejected on object %u (%s): '%c%c%c%c' (%#x), scope '%c%c%c%c', elem %u, size %u -> %d\n",
		    (unsigned)object, d ? CFStringGetCStringPtr(d->uid, kCFStringEncodingUTF8) : "-",
		    fourcc_char(s, 24), fourcc_char(s, 16), fourcc_char(s, 8), fourcc_char(s, 0), (unsigned)s,
		    fourcc_char(c, 24), fourcc_char(c, 16), fourcc_char(c, 8), fourcc_char(c, 0),
		    (unsigned)e, (unsigned)size, (int)status);
	}
}

static uint32_t
device_rate_hz(const struct device *d)
{
	return d != NULL && d->object == OBJECT_CODEC ?
	    atomic_load_explicit(&codec_rate_hz, memory_order_relaxed) : (uint32_t)ANNIBALE_AUDIO_RATE;
}

static uint32_t
codec_match_rate(Float64 wanted)
{
	for (unsigned i = 0; i < CODEC_RATES; i++) {
		if (wanted == (Float64)codec_rates_hz[i]) {
			return codec_rates_hz[i];
		}
	}
	return 0;
}

static void
codec_list_rates(struct value *v)
{
	for (unsigned i = 0; i < CODEC_RATES; i++) {
		v->u.ranges[i].mMinimum = v->u.ranges[i].mMaximum = (Float64)codec_rates_hz[i];
	}
	v->size = CODEC_RATES * sizeof(AudioValueRange);
}

static void
codec_list_formats(AudioObjectID stream, struct value *v)
{
	for (unsigned i = 0; i < CODEC_RATES; i++) {
		Float64 rate = (Float64)codec_rates_hz[i];

		v->u.ranged[i].mFormat = format_of_rate(stream, rate);
		v->u.ranged[i].mSampleRateRange.mMinimum = v->u.ranged[i].mSampleRateRange.mMaximum = rate;
	}
	v->size = CODEC_RATES * sizeof(AudioStreamRangedDescription);
}

static OSStatus
codec_set_rate(Float64 wanted)
{
	uint32_t next_hz = codec_match_rate(wanted);
	bool changed = false;

	if (next_hz == 0) {
		pthread_mutex_lock(&lock);
		bool log_rej = codec_rate_reject_logged < 16;
		if (log_rej) {
			codec_rate_reject_logged++;
		}
		pthread_mutex_unlock(&lock);
		if (log_rej) {
			say("annibale: audio: codec sample rate %.1f Hz rejected\n", wanted);
		}
		return kAudioDeviceUnsupportedFormatError;
	}
	pthread_mutex_lock(&lock);
	if (atomic_load_explicit(&codec_rate_hz, memory_order_relaxed) != next_hz) {
		struct device *cd = device_of(OBJECT_CODEC);

		atomic_store_explicit(&codec_rate_hz, next_hz, memory_order_release);
		mic_rem_count = 0;
		if (cd != NULL && (cd->running != 0 || cd->anchor != 0)) {
			cd->anchor = mach_absolute_time();
			cd->periods = 0;
			cd->seed++;
		}
		changed = true;
		say("annibale: audio: codec sample rate is %u Hz\n", (unsigned)next_hz);
	}
	pthread_mutex_unlock(&lock);
	if (changed && host != NULL) {
		AudioObjectPropertyAddress dev_changed = {
			kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, 0
		};
		AudioObjectPropertyAddress stm_changed[2] = {
			{ kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, 0 },
			{ kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, 0 },
		};

		host->PropertiesChanged(host, OBJECT_CODEC, 1, &dev_changed);
		host->PropertiesChanged(host, OBJECT_CODEC_INPUT, 2, stm_changed);
	}
	return 0;
}

/* called from initialize(): property() also runs outside the lock (has_property), so nothing is created lazily */
static void
codec_initialize(void)
{
	int channels = CODEC_CHANNELS;
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &channels);
	const void *key = CFSTR("MaxInputChannelCount"), *value = number;

	pthread_mutex_lock(&lock);
	if (codec_max_channels == NULL) {
		codec_max_channels = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
	}
	pthread_mutex_unlock(&lock);
	CFRelease(number);
}

static bool
codec_knows_source(UInt32 source)
{
	for (unsigned i = 0; i < CODEC_CHANNELS; i++) {
		if (source == codec_channel_sources[i]) {
			return true;
		}
	}
	return source == CODEC_SOURCE_EXT;
}

static void
codec_list_sources(struct value *v)
{
	for (unsigned i = 0; i < CODEC_CHANNELS; i++) {
		v->u.words[i] = codec_channel_sources[i];
	}
	v->u.words[CODEC_CHANNELS] = CODEC_SOURCE_EXT;
	v->size = (CODEC_CHANNELS + 1) * sizeof(UInt32);
}

/* the codec device's own properties; false if it is not one of them */
static bool
codec_device_property(const AudioObjectPropertyAddress *address, struct value *v)
{
	switch (address->mSelector) {
	case kAudioDevicePropertyDataSource:
		memcpy(v->u.words, codec_sources, codec_source_count * sizeof(UInt32));
		v->size = codec_source_count * sizeof(UInt32);
		return true;
	case kAudioDevicePropertyDataSources:
		codec_list_sources(v);
		return true;
	case PROP_CODEC_MAX_CHANNELS:
		if (codec_max_channels == NULL) {
			return false;
		}
		v->u.cf = codec_max_channels;
		v->cf = true;
		v->size = sizeof(CFDictionaryRef);
		return true;
	case kAudioObjectPropertyCustomPropertyInfoList: {
		AudioServerPlugInCustomPropertyInfo info = {
			.mSelector = PROP_CODEC_MAX_CHANNELS,
			.mPropertyDataType = kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
		};

		memcpy(v->u.words, &info, sizeof(info));
		v->size = sizeof(info);
		return true;
	}
	}
	return false;
}

/* the data source control on the codec's input */
static void
codec_control_property(UInt32 selector, UInt32 qualifier_size, const void *qualifier, struct value *v)
{
	switch (selector) {
	case kAudioObjectPropertyBaseClass:
		v->u.words[0] = kAudioSelectorControlClassID;
		v->size = sizeof(UInt32);
		break;
	case kAudioObjectPropertyClass:
		v->u.words[0] = kAudioDataSourceControlClassID;
		v->size = sizeof(UInt32);
		break;
	case kAudioObjectPropertyOwner:
		v->u.words[0] = OBJECT_CODEC;
		v->size = sizeof(UInt32);
		break;
	case kAudioObjectPropertyOwnedObjects:
		v->empty = true;
		break;
	case kAudioControlPropertyScope:
		v->u.words[0] = kAudioObjectPropertyScopeInput;
		v->size = sizeof(UInt32);
		break;
	case kAudioControlPropertyElement:
		v->u.words[0] = 0;
		v->size = sizeof(UInt32);
		break;
	case kAudioSelectorControlPropertyCurrentItem:
		memcpy(v->u.words, codec_sources, codec_source_count * sizeof(UInt32));
		v->size = codec_source_count * sizeof(UInt32);
		break;
	case kAudioSelectorControlPropertyAvailableItems:
		codec_list_sources(v);
		break;
	case kAudioSelectorControlPropertyItemName:
		/* all of them are the bottom microphone; 'emic' keeps the name it had */
		v->u.cf = qualifier_size == sizeof(UInt32) && qualifier != NULL && *(const UInt32 *)qualifier == CODEC_SOURCE_EXT ?
		    CFSTR("MicrophoneBuiltIn") : qualifier_size == sizeof(UInt32) && qualifier != NULL &&
		    codec_knows_source(*(const UInt32 *)qualifier) ? CFSTR("Bottom") : CFSTR("");
		v->cf = true;
		v->size = sizeof(CFStringRef);
		break;
	}
}

/* 'ssrc' on the device or the current item of its control: one to four data sources, each one the codec has */
static OSStatus
codec_set_sources(UInt32 size, const void *data)
{
	const UInt32 *wanted = data;
	UInt32 count = size / sizeof(UInt32);
	AudioObjectPropertyAddress device_changed = { kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput, 0 };
	AudioObjectPropertyAddress control_changed = {
		kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal, 0
	};

	if (size == 0 || size % sizeof(UInt32) != 0 || count > CODEC_CHANNELS) {
		return kAudioHardwareBadPropertySizeError;
	}
	for (UInt32 i = 0; i < count; i++) {
		if (!codec_knows_source(wanted[i])) {
			return kAudioHardwareIllegalOperationError;
		}
	}
	pthread_mutex_lock(&lock);
	bool changed = codec_source_count != count || memcmp(codec_sources, wanted, size) != 0;
	memcpy(codec_sources, wanted, size);
	codec_source_count = count;
	bool log_src = changed && codec_source_logged < 24;
	if (log_src) {
		codec_source_logged++;
	}
	pthread_mutex_unlock(&lock);
	if (log_src) {
		char list[48];
		size_t pos = 0;

		list[0] = '\0';
		for (UInt32 i = 0; i < count && pos + 8 < sizeof(list); i++) {
			int n = snprintf(list + pos, sizeof(list) - pos, "%s'%c%c%c%c'", i ? " " : "",
			    fourcc_char(wanted[i], 24), fourcc_char(wanted[i], 16),
			    fourcc_char(wanted[i], 8), fourcc_char(wanted[i], 0));
			if (n > 0) {
				pos += (size_t)n;
			}
		}
		say("annibale: audio: codec sources set (%u): %s\n", (unsigned)count, list);
	}
	if (host != NULL) {
		host->PropertiesChanged(host, OBJECT_CODEC, 1, &device_changed);
		host->PropertiesChanged(host, OBJECT_CODEC_SOURCE, 1, &control_changed);
	}
	return 0;
}

/*
 * The microphone: /dev/annibale-mic is open while the input runs, and the kernel listens only while it
 * is open. A read gives what has come and never waits; what it does not give is silence. Said when it
 * starts and stops, with how much came.
 */
static void
codec_open(void)
{
	const char *dev_path = "/dev/annibale-mic";
	mic = open(dev_path, O_RDONLY | O_NONBLOCK);
	if (mic < 0) {
		dev_path = ANNIBALE_AUDIO_DEVICE;
		mic = open(dev_path, O_RDONLY | O_NONBLOCK);
	}
	mic_frames = mic_heard = mic_short = 0;
	mic_peak = 0;
	mic_rem_count = 0;
	say("annibale: audio: the microphone is listened to (%s: %s)\n", dev_path, mic < 0 ? strerror(errno) : "open");
}

static void
codec_close(void)
{
	int old_mic = mic;

	mic = -1;
	mic_rem_count = 0;
	say("annibale: audio: the microphone stops: %llu.%02llu s asked for, %llu.%02llu s of it from the kernel (peak %d of 32768), "
	    "%llu reads short\n", mic_frames / ANNIBALE_AUDIO_RATE, mic_frames % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE,
	    mic_heard / ANNIBALE_AUDIO_RATE, mic_heard % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE, mic_peak, mic_short);
	if (old_mic >= 0) {
		close(old_mic);
	}
}

/* `frames` frames of CODEC_CHANNELS channels: 48 kHz mono from the kernel, decimated and spread across channels */
static void
codec_read(int16_t *samples, UInt32 frames)
{
	int fd;
	ssize_t got;
	uint32_t rate_hz;
	unsigned decim, rem, next_rem;
	UInt32 got_raw, total_raw, have;

	if (frames == 0) {
		return;
	}
	pthread_mutex_lock(&lock);
	rate_hz = atomic_load_explicit(&codec_rate_hz, memory_order_relaxed);
	decim = (unsigned)(ANNIBALE_AUDIO_RATE / rate_hz);
	rem = mic_rem_count < decim ? mic_rem_count : 0;
	if (rem > 0) {
		memcpy(samples, mic_rem, rem * sizeof(int16_t));
	}
	fd = mic;
	got = fd >= 0 ? read(fd, samples + rem, ((size_t)frames * decim - rem) * sizeof(int16_t)) : -1;
	got_raw = got > 0 ? (UInt32)got / sizeof(int16_t) : 0;
	total_raw = rem + got_raw;
	have = total_raw / decim;
	next_rem = (unsigned)(total_raw % decim);
	if (next_rem > 0) {
		memcpy(mic_rem, samples + (size_t)have * decim, next_rem * sizeof(int16_t));
	}
	mic_rem_count = next_rem;
	pthread_mutex_unlock(&lock);

	if (got_raw > 0 && mic_heard == 0) {
		say("annibale: audio: the microphone's first samples, %llu.%02llu s after the input started\n",
		    mic_frames / ANNIBALE_AUDIO_RATE, mic_frames % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE);
	}
	for (UInt32 i = rem; i < total_raw; i++) {
		int v = samples[i] < 0 ? -(int)samples[i] : (int)samples[i];

		mic_peak = v > mic_peak ? v : mic_peak;
	}
	if (decim > 1) {
		int32_t half = (int32_t)(decim / 2);

		for (UInt32 i = 0; i < have; i++) {
			int32_t sum = 0;

			for (unsigned k = 0; k < decim; k++) {
				sum += samples[(size_t)i * decim + k];
			}
			samples[i] = (int16_t)((sum + (sum >= 0 ? half : -half)) / (int32_t)decim);
		}
	}
	if (have < frames) {
		memset(samples + have, 0, (size_t)(frames - have) * sizeof(int16_t));
		mic_short += (mic_heard + got_raw) > 0;
	}
	for (UInt32 i = frames; i-- > 0;) {
		int16_t sample = samples[i];

		for (unsigned c = 0; c < CODEC_CHANNELS; c++) {
			samples[(size_t)i * CODEC_CHANNELS + c] = sample;
		}
	}
	mic_frames += (UInt64)frames * decim;
	mic_heard += got_raw;
}
