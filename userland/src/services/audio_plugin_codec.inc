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
 */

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
	memcpy(codec_sources, wanted, size);
	codec_source_count = count;
	pthread_mutex_unlock(&lock);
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
	say("annibale: audio: the microphone is listened to (%s: %s)\n", dev_path, mic < 0 ? strerror(errno) : "open");
}

static void
codec_close(void)
{
	int old_mic = mic;

	mic = -1;
	say("annibale: audio: the microphone stops: %llu.%02llu s asked for, %llu.%02llu s of it from the kernel (peak %d of 32768), "
	    "%llu reads short\n", mic_frames / ANNIBALE_AUDIO_RATE, mic_frames % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE,
	    mic_heard / ANNIBALE_AUDIO_RATE, mic_heard % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE, mic_peak, mic_short);
	if (old_mic >= 0) {
		close(old_mic);
	}
}

/* `frames` frames of CODEC_CHANNELS channels: the kernel's one channel, read into the front, spread backwards */
static void
codec_read(int16_t *samples, UInt32 frames)
{
	int fd;
	ssize_t got;
	UInt32 have;

	pthread_mutex_lock(&lock);
	fd = mic;
	got = fd >= 0 ? read(fd, samples, (size_t)frames * 2) : -1;
	pthread_mutex_unlock(&lock);
	have = got > 0 ? (UInt32)got / 2 : 0;

	if (have > 0 && mic_heard == 0) {
		say("annibale: audio: the microphone's first samples, %llu.%02llu s after the input started\n",
		    mic_frames / ANNIBALE_AUDIO_RATE, mic_frames % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE);
	}
	for (UInt32 i = 0; i < have; i++) {
		int v = samples[i] < 0 ? -samples[i] : samples[i];

		mic_peak = v > mic_peak ? v : mic_peak;
	}
	if (have < frames) {
		memset(samples + have, 0, (size_t)(frames - have) * 2);
		mic_short += mic_heard > 0;
	}
	for (UInt32 i = frames; i-- > 0;) {
		int16_t sample = samples[i];

		for (unsigned c = 0; c < CODEC_CHANNELS; c++) {
			samples[(size_t)i * CODEC_CHANNELS + c] = sample;
		}
	}
	mic_frames += frames;
	mic_heard += have;
}
