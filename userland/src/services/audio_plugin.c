/*
 * AnnibaleAudio.driver: the output device of iOS on this machine.
 *
 * Audio devices reach the audio server's hardware layer (the "HAL" of CoreAudio, inside
 * mediaserverd) in two ways: kernel drivers through IOAudio2 -- that is how an iPhone's own
 * speaker, codec and microphones arrive, and none of it exists here -- and plug-ins in
 * /System/Library/Audio/Plug-Ins/HAL, which is how Bluetooth, AirPlay, CarPlay and USB audio
 * arrive. This is such a plug-in. Its interface is the one macOS documents for user-space
 * audio drivers (AudioServerPlugIn: a CFPlugIn with one COM-style table of functions; the HAL
 * asks for objects and their properties, then runs the I/O); the iOS SDK has no header for it,
 * so what is needed of it is declared below.
 *
 * Above the HAL sits the virtual audio device (/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin),
 * through which everything in iOS is routed. It knows an iPhone's own devices by their names
 * (their UIDs) and makes a port of each: "Speaker" becomes the speaker port, the route an iPhone
 * with nothing plugged in plays through, with a volume, the volume display and the place in
 * Control Center that go with it. So this presents four devices under those names:
 *
 *   "Speaker"   a stereo output whose samples are written to /dev/annibale-audio, where the
 *               kernel takes them to whatever can play them (see sys/annibale_audio.h), and a
 *               stereo input that is always silent (on an iPhone: what the amplifiers measure)
 *   "Hawking"   one silent input and nothing else. The virtual audio device will not build the
 *               speaker route without a second virtual device of its own (its type 'vhaw', a
 *               mandatory companion of the default one in the iPhone X's routing tables) whose
 *               only port is this input; without it everything stays on the null port.
 *   "Actuator"  one output of two channels: the iPhone's Taptic Engine, on which iOS plays its
 *               haptics as waveforms (through the chain 'd22_actuator_general'); its samples go to
 *               the kernel's motor driver, /dev/annibale-haptic (see actuator_write())
 *   "Codec"     one input of four channels: on an iPhone, the audio codec that the built-in
 *               microphones are on, of which the virtual audio device makes the built-in microphone
 *               port; the samples of all four come from the kernel, /dev/annibale-mic (the phone's
 *               main microphone, boot-arg mic=4), which listens only while this input runs (see
 *               audio_plugin_codec.inc)
 *
 * CoreAudio's own null device ("Null_Device", described in the framework's Info.plist, playing
 * into nowhere) stays as it is: it is the only device the virtual audio device takes while it
 * starts, and ours are taken a moment later, when it says it allows all devices.
 *
 * What is played through the speaker port passes the iPhone X's chain of effects for its own
 * speakers first ('d22_speaker_general', from /Library/Audio/Tunings/D22: equalisers,
 * compressors, speaker protection), at the volume iOS has set.
 *
 * The device has no clock but the system's: it claims to play exactly ANNIBALE_AUDIO_RATE frames
 * a second of mach_absolute_time(), and the HAL's I/O thread paces itself by that.
 *
 * The speaker's output has a volume control, as the iPhone's own speaker has: what is set on it
 * goes to the kernel (ioctl ANNIBALE_AUDIO_SET_VOLUME), which sets the amplifiers' level by it -- on
 * the phone, so far under the loudest it allows. Its scale is 48 dB in a straight line of
 * decibels, 3 dB for each of iOS's sixteen steps; 0 is silence (on which the kernel keeps the
 * amplifiers off). What iOS does with it depends on the route it builds: it sets this control to
 * its top (0 dB) when a route takes the device (seen at every activation in the 2026-12-12 rounds).
 * In the b5r63 round (2026-11-28, a fresh round volume) it then followed the volume buttons through
 * this control in decibels (0.50 is -23.0 dB, 0.4375 is -26.0 dB); in the 2026-12-12 rounds on the
 * long-lived v0.2.8-i10c data volume it scaled the samples instead and never moved this control
 * after activation, buttons included, so the kernel attenuation stayed at its 3 dB offset from the
 * control value. Which route a session gets is not yet determined.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/ioctl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "annibale_audio.h"

/* ---- the AudioServerPlugIn interface (macOS: CoreAudio/AudioServerPlugIn.h, AudioHardwareBase.h) ---- */

typedef UInt32 AudioObjectID;
typedef struct {
	UInt32 mSelector, mScope, mElement;
} AudioObjectPropertyAddress;
typedef struct {
	AudioStreamBasicDescription mFormat;
	AudioValueRange mSampleRateRange;
} AudioStreamRangedDescription;
typedef struct {
	UInt32 mClientID;
	pid_t mProcessID;
	Boolean mIsNativeEndian;
	CFStringRef mBundleID;
} AudioServerPlugInClientInfo;
typedef struct {
	UInt64 mIOCycleCounter;
	UInt32 mNominalIOBufferFrameSize;
	AudioTimeStamp mCurrentTime, mInputTime, mOutputTime;
	Float64 mMasterHostTicksPerFrame, mDeviceHostTicksPerFrame;
} AudioServerPlugInIOCycleInfo;

typedef struct AudioServerPlugInHostInterface AudioServerPlugInHostInterface;
typedef const AudioServerPlugInHostInterface *AudioServerPlugInHostRef;
struct AudioServerPlugInHostInterface {
	OSStatus (*PropertiesChanged)(AudioServerPlugInHostRef, AudioObjectID, UInt32, const AudioObjectPropertyAddress *);
	OSStatus (*CopyFromStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef *);
	OSStatus (*WriteToStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef);
	OSStatus (*DeleteFromStorage)(AudioServerPlugInHostRef, CFStringRef);
	OSStatus (*RequestDeviceConfigurationChange)(AudioServerPlugInHostRef, AudioObjectID, UInt64, void *);
};

typedef struct AudioServerPlugInDriverInterface AudioServerPlugInDriverInterface;
typedef AudioServerPlugInDriverInterface **AudioServerPlugInDriverRef;
struct AudioServerPlugInDriverInterface {
	void *_reserved;
	HRESULT (*QueryInterface)(void *, REFIID, LPVOID *);
	ULONG (*AddRef)(void *);
	ULONG (*Release)(void *);
	OSStatus (*Initialize)(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
	OSStatus (*CreateDevice)(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
	OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef, AudioObjectID);
	OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	Boolean (*HasProperty)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
	OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
	OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32 *);
	OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, UInt32 *, void *);
	OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, const void *);
	OSStatus (*StartIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*StopIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
	OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
	OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *);
	OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *, void *, void *);
	OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *);
};

#define kAudioServerPlugInTypeUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0x44, 0x3A, 0xBA, 0xB8, 0xE7, 0xB3, 0x49, 0x1A, \
	    0xB9, 0x85, 0xBE, 0xB9, 0x18, 0x70, 0x30, 0xDB)
#define kAudioServerPlugInDriverInterfaceUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0xEE, 0xA5, 0x77, 0x3D, 0xCC, 0x43, \
	    0x49, 0xF1, 0x8E, 0x00, 0x8F, 0x96, 0xE7, 0xD2, 0x3B, 0x17)

enum {
	kAudioHardwareUnknownPropertyError = 'who?', kAudioHardwareBadPropertySizeError = '!siz',
	kAudioHardwareIllegalOperationError = 'nope', kAudioHardwareBadObjectError = '!obj',
	kAudioHardwareUnspecifiedError = 'what',
	kAudioHardwareUnsupportedOperationError = 'unop', kAudioDeviceUnsupportedFormatError = '!dat',

	kAudioObjectPropertyScopeGlobal = 'glob', kAudioObjectPropertyScopeInput = 'inpt', kAudioObjectPropertyScopeOutput = 'outp',
	kAudioObjectPropertyElementMain = 0,

	kAudioObjectClassID = 'aobj', kAudioPlugInClassID = 'aplg', kAudioDeviceClassID = 'adev', kAudioStreamClassID = 'astr',

	kAudioObjectPropertyBaseClass = 'bcls', kAudioObjectPropertyClass = 'clas', kAudioObjectPropertyOwner = 'stdv',
	kAudioObjectPropertyName = 'lnam', kAudioObjectPropertyManufacturer = 'lmak', kAudioObjectPropertyOwnedObjects = 'ownd',

	kAudioPlugInPropertyBoxList = 'box#', kAudioPlugInPropertyTranslateUIDToBox = 'uidb',
	kAudioPlugInPropertyDeviceList = 'dev#', kAudioPlugInPropertyTranslateUIDToDevice = 'uidd',
	kAudioPlugInPropertyResourceBundle = 'rsrc',

	kAudioDevicePropertyDeviceUID = 'uid ', kAudioDevicePropertyModelUID = 'muid', kAudioDevicePropertyTransportType = 'tran',
	kAudioDevicePropertyRelatedDevices = 'akin', kAudioDevicePropertyClockDomain = 'clkd',
	kAudioDevicePropertyDeviceIsAlive = 'livn', kAudioDevicePropertyDeviceIsRunning = 'goin',
	kAudioDevicePropertyDeviceCanBeDefaultDevice = 'dflt', kAudioDevicePropertyDeviceCanBeDefaultSystemDevice = 'sflt',
	kAudioDevicePropertyLatency = 'ltnc', kAudioDevicePropertyStreams = 'stm#', kAudioObjectPropertyControlList = 'ctrl',
	kAudioDevicePropertySafetyOffset = 'saft', kAudioDevicePropertyNominalSampleRate = 'nsrt',
	kAudioDevicePropertyAvailableNominalSampleRates = 'nsr#', kAudioDevicePropertyIsHidden = 'hidn',
	kAudioDevicePropertyPreferredChannelsForStereo = 'dch2', kAudioDevicePropertyZeroTimeStampPeriod = 'ring',
	kAudioDevicePropertyVolumeScalar = 'volm', kAudioDevicePropertyVolumeDecibels = 'vold',
	kAudioDevicePropertyVolumeRangeDecibels = 'vdb#', kAudioDevicePropertyMute = 'mute',
	kAudioDevicePropertyDataSource = 'ssrc', kAudioDevicePropertyDataSources = 'ssc#',
	kAudioSelectorControlClassID = 'slct', kAudioDataSourceControlClassID = 'dsrc',
	kAudioSelectorControlPropertyCurrentItem = 'scci', kAudioSelectorControlPropertyAvailableItems = 'scai',
	kAudioSelectorControlPropertyItemName = 'scin', kAudioSelectorControlPropertyItemKind = 'clkk',

	kAudioStreamPropertyIsActive = 'sact', kAudioStreamPropertyDirection = 'sdir', kAudioStreamPropertyTerminalType = 'term',
	kAudioStreamPropertyStartingChannel = 'schn', kAudioStreamPropertyLatency = 'ltnc',
	kAudioStreamPropertyVirtualFormat = 'sfmt', kAudioStreamPropertyAvailableVirtualFormats = 'sfma',
	kAudioStreamPropertyPhysicalFormat = 'pft ', kAudioStreamPropertyAvailablePhysicalFormats = 'pfta',

	kAudioStreamTerminalTypeSpeaker = 'spkr', kAudioStreamTerminalTypeReceiver = 'rcvr', kAudioStreamTerminalTypeMicrophone = 'micr',

	kAudioServerPlugInIOOperationReadInput = 'read', kAudioServerPlugInIOOperationWriteMix = 'rite',

	kAudioLevelControlClassID = 'levl', kAudioVolumeControlClassID = 'vlme',
	kAudioControlPropertyScope = 'cscp', kAudioControlPropertyElement = 'celm',
	kAudioLevelControlPropertyScalarValue = 'lcsv', kAudioLevelControlPropertyDecibelValue = 'lcdv',
	kAudioLevelControlPropertyDecibelRange = 'lcdr', kAudioLevelControlPropertyConvertScalarToDecibels = 'lcsd',
	kAudioLevelControlPropertyConvertDecibelsToScalar = 'lcds',
};

/* ---- the devices ---------------------------------------------------------------------------------- */

/*
 * Object numbers are ours to choose. A device's streams follow it: its output (if it has one),
 * then its input.
 */
enum {
	OBJECT_PLUGIN = 1,
	OBJECT_SPEAKER, OBJECT_SPEAKER_OUTPUT, OBJECT_SPEAKER_INPUT,
	OBJECT_HAWKING, OBJECT_HAWKING_INPUT,
	OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT,
	OBJECT_CODEC, OBJECT_CODEC_INPUT,
	OBJECT_SPEAKER_VOLUME,          /* the speaker output's volume control */
	OBJECT_CODEC_SOURCE,            /* the codec input's data source control: its microphones */
	OBJECT_RECEIVER, OBJECT_RECEIVER_OUTPUT, OBJECT_RECEIVER_VOLUME,
	OBJECT_LAST = OBJECT_RECEIVER_VOLUME
};

#define VOLUME_RANGE_DB         48.0    /* from the loudest the kernel allows down to the quietest step above 0 */

/* the codec's input channels, one for each data source VirtualAudio opens on it (audio_plugin_codec.inc) */
#define CODEC_CHANNELS          4
#define CODEC_RATES             3

struct device {
	AudioObjectID object;
	CFStringRef uid;                /* the name the virtual audio device knows it by */
	AudioObjectID output, input;    /* its streams; 0 = none */
	UInt32 output_channels, input_channels;
	/* its clock, running while anybody does I/O */
	unsigned running;               /* how many clients have started I/O */
	UInt64 anchor;                  /* mach_absolute_time() when the first of them did */
	UInt64 periods;                 /* whole timestamp periods since */
	UInt64 seed;                    /* changes whenever StartIO establishes a new time line */
};

static struct device devices[] = {
	{ .object = OBJECT_SPEAKER, .uid = CFSTR("Speaker"), .output = OBJECT_SPEAKER_OUTPUT, .input = OBJECT_SPEAKER_INPUT,
	  .output_channels = ANNIBALE_AUDIO_CHANNELS, .input_channels = 2 },
	{ .object = OBJECT_RECEIVER, .uid = CFSTR("Receiver"), .output = OBJECT_RECEIVER_OUTPUT,
	  .output_channels = ANNIBALE_AUDIO_CHANNELS },
	{ .object = OBJECT_HAWKING, .uid = CFSTR("Hawking"), .input = OBJECT_HAWKING_INPUT, .input_channels = 1 },
	{ .object = OBJECT_ACTUATOR, .uid = CFSTR("Actuator"), .output = OBJECT_ACTUATOR_OUTPUT, .output_channels = 2 },
	{ .object = OBJECT_CODEC, .uid = CFSTR("Codec"), .input = OBJECT_CODEC_INPUT, .input_channels = CODEC_CHANNELS },
};
#define DEVICES                 (sizeof(devices) / sizeof(devices[0]))

#define TRANSPORT_BUILT_IN      'bltn'
#define PROP_VIRTUAL_MASTER_VOL 'vmvc'
/*
 * VirtualAudio's Device_Receiver_Aspen maps legacy codec output elements 1..5 to wired headphones,
 * line-out, built-in receiver ('prec' = 3), built-in speaker ('pspk' = 4, created without speaker
 * controls at Device_Receiver_Aspen.cpp:1125) and HAC ('phac' = 5). Only main (0) and receiver (3)
 * belong to OBJECT_RECEIVER.
 */
#define RECEIVER_ELEMENT        3
#define MANUFACTURER            CFSTR("annibale")
/* how often a device says where its clock is, in frames: also the largest I/O buffer the HAL will use */
#define TIMESTAMP_PERIOD        16384

static AudioServerPlugInHostRef host;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int sink = -1;                   /* /dev/annibale-audio */
static Float64 ticks_per_frame;
static UInt64 written, refused;         /* frames since the speaker's I/O started */
static Boolean inactive[OBJECT_LAST + 1];       /* streams the HAL has switched off */
static Float32 volume = 1.0f;           /* the speaker's volume control, 0 to 1 (iOS sets it once it routes there) */
static UInt32 speaker_muted = 0;        /* explicit mute state on OBJECT_SPEAKER */
static Float32 receiver_volume = 1.0f;  /* the receiver output's volume control, 0 to 1 */
static UInt32 receiver_muted = 0;       /* explicit mute state on OBJECT_RECEIVER */
static _Atomic uint32_t output_route = 0xffffffffu; /* the route last given to the kernel, in ANNIBALE_AUDIO_ROUTE_* */

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* The volume control's scale: a straight line of decibels over VOLUME_RANGE_DB. */
static Float32
scalar_to_db(Float32 scalar)
{
	scalar = scalar < 0 ? 0 : scalar > 1 ? 1 : scalar;
	return (Float32)(-VOLUME_RANGE_DB * (1.0 - scalar));
}

static Float32
db_to_scalar(Float32 db)
{
	Float32 scalar = (Float32)(1.0 + db / VOLUME_RANGE_DB);

	return scalar < 0 ? 0 : scalar > 1 ? 1 : scalar;
}

/* One output's volume, to the kernel. With the lock held. */
static void
output_volume_to_kernel(Float32 wanted, UInt32 muted)
{
	struct annibale_audio_volume v = {
		(uint32_t)lround(-scalar_to_db(wanted) * 8),
		(muted != 0 || wanted <= 0) ? 1u : 0u
	};

	if (sink < 0 || ioctl(sink, ANNIBALE_AUDIO_SET_VOLUME, &v) < 0) {
		say("annibale: audio: the volume %.3f could not be given to the kernel (%s)\n", wanted, strerror(errno));
		return;
	}
	say("annibale: audio: the volume is %.3f: %s%.1f dB under the loudest\n", wanted, v.muted ? "silence, " : "",
	    v.below / 8.0);
}

/* The volume of the route the kernel is on. With the lock held. */
static void
volume_to_kernel(void)
{
	bool receiver = atomic_load_explicit(&output_route, memory_order_relaxed) == ANNIBALE_AUDIO_ROUTE_RECEIVER;

	output_volume_to_kernel(receiver ? receiver_volume : volume, receiver ? receiver_muted : speaker_muted);
}

/* Tell the kernel which transducer the stream being written plays through, then its volume. With the lock held. */
static void
output_route_to_kernel(uint32_t route)
{
	struct annibale_audio_route r = { route };

	if (route == atomic_load_explicit(&output_route, memory_order_relaxed)) {
		return;
	}
	if (sink < 0 || ioctl(sink, ANNIBALE_AUDIO_SET_ROUTE, &r) < 0) {
		say("annibale: audio: the route %u could not be given to the kernel (%s)\n", route, strerror(errno));
		return;
	}
	atomic_store_explicit(&output_route, route, memory_order_release);
	volume_to_kernel();
	say("annibale: audio: the output route is %s\n", route == ANNIBALE_AUDIO_ROUTE_RECEIVER ? "the receiver" : "the speaker");
}

/* The device with this object number, or the one this stream belongs to; NULL = neither. */
static struct device *
device_of(AudioObjectID object)
{
	for (unsigned i = 0; i < DEVICES; i++) {
		if (object == devices[i].object || (object != 0 && (object == devices[i].output || object == devices[i].input))) {
			return &devices[i];
		}
	}
	return NULL;
}

/* The format of a stream at a given sample rate: 16-bit samples, so many channels. */
static uint32_t device_rate_hz(const struct device *d);

static AudioStreamBasicDescription
format_of_rate(AudioObjectID stream, Float64 rate)
{
	const struct device *d = device_of(stream);
	UInt32 channels = stream == d->output ? d->output_channels : d->input_channels;

	return (AudioStreamBasicDescription) {
		       .mSampleRate = rate, .mFormatID = kAudioFormatLinearPCM,
		       .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		       .mBytesPerPacket = 2 * channels, .mFramesPerPacket = 1, .mBytesPerFrame = 2 * channels,
		       .mChannelsPerFrame = channels, .mBitsPerChannel = 16,
	};
}

static AudioStreamBasicDescription
format_of(AudioObjectID stream)
{
	return format_of_rate(stream, (Float64)device_rate_hz(device_of(stream)));
}

static HRESULT
query_interface(void *driver, REFIID uuid, LPVOID *interface)
{
	CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
	Boolean ours = CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);

	CFRelease(requested);
	if (interface == NULL || !ours) {
		return E_NOINTERFACE;
	}
	*interface = driver;            /* one driver, never freed: no counting */
	return S_OK;
}

static ULONG
add_ref(__unused void *driver)
{
	return 1;
}

static ULONG
release(__unused void *driver)
{
	return 1;
}

static void actuator_initialize(void);
static void codec_initialize(void);

static OSStatus
initialize(__unused AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef the_host)
{
	mach_timebase_info_data_t timebase;

	host = the_host;
	mach_timebase_info(&timebase);
	ticks_per_frame = 1e9 * timebase.denom / timebase.numer / ANNIBALE_AUDIO_RATE;
	sink = open(ANNIBALE_AUDIO_DEVICE, O_RDWR);
	if (sink < 0) {
		sink = open(ANNIBALE_AUDIO_DEVICE, O_WRONLY);
	}
	say("annibale: audio: the speaker is with the HAL (%s: %s)\n", ANNIBALE_AUDIO_DEVICE, sink < 0 ? strerror(errno) : "open");
	if (sink >= 0) {
		pthread_mutex_lock(&lock);
		output_route_to_kernel(ANNIBALE_AUDIO_ROUTE_SPEAKER);
		pthread_mutex_unlock(&lock);
	}
	actuator_initialize();
	codec_initialize();
	return 0;
}

static OSStatus
create_device(__unused AudioServerPlugInDriverRef driver, __unused CFDictionaryRef description,
    __unused const AudioServerPlugInClientInfo *client, __unused AudioObjectID *object)
{
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
destroy_device(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object)
{
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
device_client(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object,
    __unused const AudioServerPlugInClientInfo *client)
{
	return 0;
}

static OSStatus
configuration_change(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt64 action,
    __unused void *info)
{
	return 0;
}

/* A property's value: `size` bytes of it, or a list with nothing in it, or (neither) no such property. */
struct value {
	UInt32 size;
	bool empty;
	bool cf;                        /* a CF object: whoever is given it gets a reference of their own */
	union {
		UInt32 words[8];
		Float64 number;
		Float32 decimal;
		CFTypeRef cf;
		AudioValueRange range;
		AudioValueRange ranges[CODEC_RATES];
		AudioStreamBasicDescription format;
		AudioStreamRangedDescription ranged[CODEC_RATES];
	} u;
};

static inline bool
speaker_output_scope(UInt32 scope)
{
	return scope == kAudioObjectPropertyScopeOutput || scope == kAudioObjectPropertyScopeGlobal;
}

static inline bool
receiver_output_property(AudioObjectID object, const AudioObjectPropertyAddress *address)
{
	return object == OBJECT_RECEIVER && speaker_output_scope(address->mScope) &&
	    (address->mElement == kAudioObjectPropertyElementMain || address->mElement == RECEIVER_ELEMENT) &&
	    (address->mSelector == kAudioDevicePropertyVolumeScalar ||
	    address->mSelector == PROP_VIRTUAL_MASTER_VOL ||
	    address->mSelector == kAudioDevicePropertyVolumeDecibels ||
	    address->mSelector == kAudioDevicePropertyVolumeRangeDecibels ||
	    address->mSelector == kAudioDevicePropertyMute);
}

#include "audio_plugin_actuator.inc"
#include "audio_plugin_codec.inc"

static struct value
property(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier)
{
	UInt32 selector = address->mSelector, scope = address->mScope;
	const struct device *d = device_of(object);
	struct value v;

	memset(&v, 0, sizeof(v));
	if (address->mElement != kAudioObjectPropertyElementMain && !receiver_output_property(object, address)) {
		return v;
	}
#define WORD(x)         (v.u.words[0] = (x), v.size = sizeof(UInt32))
#define LIST(x)         (v.u.words[v.size / sizeof(UInt32)] = (x), v.size += sizeof(UInt32))
#define STRING(x)       (v.u.cf = (x), v.cf = true, v.size = sizeof(CFStringRef))
#define FLOAT(x)        (v.u.decimal = (x), v.size = sizeof(Float32))
	if (object == OBJECT_SPEAKER_VOLUME || object == OBJECT_RECEIVER_VOLUME) {
		bool receiver = object == OBJECT_RECEIVER_VOLUME;
		Float32 level = receiver ? receiver_volume : volume;

		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioLevelControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioVolumeControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(receiver ? OBJECT_RECEIVER : OBJECT_SPEAKER);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioLevelControlPropertyScalarValue:
			FLOAT(level);
			break;
		case kAudioLevelControlPropertyDecibelValue:
			FLOAT(scalar_to_db(level));
			break;
		case kAudioLevelControlPropertyDecibelRange:
			v.u.range.mMinimum = -VOLUME_RANGE_DB;
			v.u.range.mMaximum = 0;
			v.size = sizeof(AudioValueRange);
			break;
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			FLOAT(0);       /* (converts what it is given: get_property_data()) */
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_SOURCE) {
		codec_control_property(selector, qualifier_size, qualifier, &v);
		return v;
	}
	if (object != OBJECT_PLUGIN && d == NULL) {
		return v;
	}
	switch (selector) {
	case kAudioObjectPropertyBaseClass:
		WORD(kAudioObjectClassID);
		return v;
	case kAudioObjectPropertyClass:
		WORD(object == OBJECT_PLUGIN ? kAudioPlugInClassID : object == d->object ? kAudioDeviceClassID : kAudioStreamClassID);
		return v;
	case kAudioObjectPropertyOwner:
		WORD(object == OBJECT_PLUGIN ? 0 : object == d->object ? OBJECT_PLUGIN : d->object);
		return v;
	}
	if (object == OBJECT_PLUGIN) {
		switch (selector) {
		case kAudioObjectPropertyManufacturer:
			STRING(MANUFACTURER);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
			for (unsigned i = 0; i < DEVICES; i++) {
				LIST(devices[i].object);
			}
			break;
		case kAudioPlugInPropertyBoxList:
			v.empty = true;
			break;
		case kAudioPlugInPropertyTranslateUIDToBox:
			WORD(0);
			break;
		case kAudioPlugInPropertyTranslateUIDToDevice:
			WORD(0);
			for (unsigned i = 0; i < DEVICES; i++) {
				if (qualifier_size == sizeof(CFStringRef) && qualifier != NULL && *(const CFStringRef *)qualifier != NULL &&
				    CFEqual(*(const CFStringRef *)qualifier, devices[i].uid)) {
					WORD(devices[i].object);
				}
			}
			break;
		case kAudioPlugInPropertyResourceBundle:
			STRING(CFSTR(""));
			break;
		}
	} else if (object == d->object) {
		switch (selector) {
		case kAudioObjectPropertyManufacturer:
			STRING(MANUFACTURER);
			break;
		case kAudioObjectPropertyName:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			STRING(d->uid);
			break;
		case kAudioDevicePropertyTransportType:
			WORD(TRANSPORT_BUILT_IN);
			break;
		case kAudioDevicePropertyRelatedDevices:
			WORD(d->object);
			break;
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden:
			WORD(0);
			break;
		case kAudioDevicePropertyDeviceIsAlive:
			WORD(1);
			break;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			WORD(scope == kAudioObjectPropertyScopeInput ? d->input != 0 : d->output != 0);
			break;
		case kAudioDevicePropertyVolumeScalar:
		case PROP_VIRTUAL_MASTER_VOL:
			if (d->object == OBJECT_SPEAKER && speaker_output_scope(scope)) {
				FLOAT(volume);
			} else if (d->object == OBJECT_RECEIVER && speaker_output_scope(scope)) {
				FLOAT(receiver_volume);
			}
			break;
		case kAudioDevicePropertyVolumeDecibels:
			if (d->object == OBJECT_SPEAKER && speaker_output_scope(scope)) {
				FLOAT(scalar_to_db(volume));
			} else if (d->object == OBJECT_RECEIVER && speaker_output_scope(scope)) {
				FLOAT(scalar_to_db(receiver_volume));
			}
			break;
		case kAudioDevicePropertyVolumeRangeDecibels:
			if ((d->object == OBJECT_SPEAKER || d->object == OBJECT_RECEIVER) && speaker_output_scope(scope)) {
				v.u.range.mMinimum = -VOLUME_RANGE_DB;
				v.u.range.mMaximum = 0;
				v.size = sizeof(AudioValueRange);
			}
			break;
		case kAudioDevicePropertyMute:
			if (d->object == OBJECT_SPEAKER && speaker_output_scope(scope)) {
				WORD(speaker_muted);
			} else if (d->object == OBJECT_RECEIVER && speaker_output_scope(scope)) {
				WORD(receiver_muted);
			}
			break;
		case kAudioDevicePropertyDeviceIsRunning:
			WORD(d->running != 0);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyStreams:
			/* the streams of one direction, or of both (and the speaker's volume control, which it owns) */
			if (scope != kAudioObjectPropertyScopeInput && d->output != 0) {
				LIST(d->output);
			}
			if (scope != kAudioObjectPropertyScopeOutput && d->input != 0) {
				LIST(d->input);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_SPEAKER) {
				LIST(OBJECT_SPEAKER_VOLUME);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_RECEIVER) {
				LIST(OBJECT_RECEIVER_VOLUME);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_CODEC && scope != kAudioObjectPropertyScopeOutput) {
				LIST(OBJECT_CODEC_SOURCE);
			}
			v.empty = v.size == 0;
			break;
		case kAudioObjectPropertyControlList:
			if (d->object == OBJECT_SPEAKER) {
				LIST(OBJECT_SPEAKER_VOLUME);
			}
			if (d->object == OBJECT_RECEIVER) {
				LIST(OBJECT_RECEIVER_VOLUME);
			}
			if (d->object == OBJECT_CODEC) {
				LIST(OBJECT_CODEC_SOURCE);
			}
			v.empty = v.size == 0;
			break;
		case kAudioDevicePropertyNominalSampleRate:
			v.u.number = (Float64)device_rate_hz(d);
			v.size = sizeof(Float64);
			break;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			if (d->object == OBJECT_CODEC) {
				codec_list_rates(&v);
			} else {
				v.u.ranges[0].mMinimum = v.u.ranges[0].mMaximum = ANNIBALE_AUDIO_RATE;
				v.size = sizeof(AudioValueRange);
			}
			break;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			v.u.words[0] = 1;
			v.u.words[1] = 2;
			v.size = 2 * sizeof(UInt32);
			break;
		case kAudioDevicePropertyZeroTimeStampPeriod:
			WORD(TIMESTAMP_PERIOD);
			break;
		}
		if (v.size == 0 && !v.empty && d->object == OBJECT_ACTUATOR) {
			(void)actuator_device_property(address, &v);
		}
		if (v.size == 0 && !v.empty && d->object == OBJECT_CODEC) {
			(void)codec_device_property(address, &v);
		}
	} else {
		switch (selector) {
		case kAudioStreamPropertyIsActive:
			WORD(!inactive[object]);
			break;
		case kAudioStreamPropertyDirection:
			WORD(object == d->input);
			break;
		case kAudioStreamPropertyTerminalType:
			WORD(object == d->input ? kAudioStreamTerminalTypeMicrophone :
			    object == OBJECT_RECEIVER_OUTPUT ? kAudioStreamTerminalTypeReceiver : kAudioStreamTerminalTypeSpeaker);
			break;
		case kAudioStreamPropertyStartingChannel:
			WORD(1);
			break;
		case kAudioStreamPropertyLatency:
			WORD(0);
			break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			v.u.format = format_of(object);
			v.size = sizeof(AudioStreamBasicDescription);
			break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			if (object == OBJECT_CODEC_INPUT) {
				codec_list_formats(object, &v);
			} else {
				v.u.ranged[0].mFormat = format_of(object);
				v.u.ranged[0].mSampleRateRange.mMinimum = v.u.ranged[0].mSampleRateRange.mMaximum = ANNIBALE_AUDIO_RATE;
				v.size = sizeof(AudioStreamRangedDescription);
			}
			break;
		}
	}
#undef WORD
#undef LIST
#undef STRING
#undef FLOAT
	return v;
}

/*
 * What the HAL (or the virtual audio device through it) asks of an object that it does not have,
 * the first times for each object, selector, scope and element: what a device it will not take may lack.
 */
#define UNKNOWN_TOLD            256
static UInt32 unknown_told[UNKNOWN_TOLD][4];
static unsigned unknown_count;

static void
unknown(AudioObjectID object, const AudioObjectPropertyAddress *address)
{
	UInt32 s = address->mSelector, c = address->mScope, e = address->mElement;

	for (unsigned i = 0; i < unknown_count; i++) {
		if (unknown_told[i][0] == object && unknown_told[i][1] == s &&
		    unknown_told[i][2] == c && unknown_told[i][3] == e) {
			return;
		}
	}
	if (unknown_count >= UNKNOWN_TOLD) {
		return;
	}
	unknown_told[unknown_count][0] = object;
	unknown_told[unknown_count][1] = s;
	unknown_told[unknown_count][2] = c;
	unknown_told[unknown_count][3] = e;
	unknown_count++;
	say("annibale: audio: asked of object %u (%s) what it does not have: '%c%c%c%c' (%#x), scope '%c%c%c%c', element %u\n",
	    (unsigned)object, device_of(object) ? CFStringGetCStringPtr(device_of(object)->uid, kCFStringEncodingUTF8) : "-",
	    (int)(s >> 24 & 0xff), (int)(s >> 16 & 0xff), (int)(s >> 8 & 0xff), (int)(s & 0xff), (unsigned)s,
	    (int)(c >> 24 & 0xff), (int)(c >> 16 & 0xff), (int)(c >> 8 & 0xff), (int)(c & 0xff), (unsigned)e);
}

static Boolean
has_property(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused pid_t client,
    const AudioObjectPropertyAddress *address)
{
	struct value v;

	if (address == NULL) {
		return false;
	}
	v = property(object, address, 0, NULL);
	if (v.size == 0 && !v.empty) {
		unknown(object, address);
	}
	return v.size != 0 || v.empty;
}

static OSStatus
is_property_settable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, Boolean *settable)
{
	const struct device *d = device_of(object);

	if (address == NULL || settable == NULL || !has_property(driver, object, client, address)) {
		return kAudioHardwareUnknownPropertyError;
	}
	/* the rate and the formats can be "set", to the ones there are; the volume can be set */
	if (object == OBJECT_SPEAKER_VOLUME || object == OBJECT_RECEIVER_VOLUME) {
		*settable = address->mSelector == kAudioLevelControlPropertyScalarValue ||
		    address->mSelector == kAudioLevelControlPropertyDecibelValue;
	} else if (object == OBJECT_CODEC_SOURCE) {
		*settable = address->mSelector == kAudioSelectorControlPropertyCurrentItem;
	} else if (object == OBJECT_PLUGIN || d == NULL) {
		*settable = false;
	} else if (object == d->object) {
		if (!actuator_is_property_settable(object, address, settable)) {
			*settable = address->mSelector == kAudioDevicePropertyNominalSampleRate ||
			    (((d->object == OBJECT_SPEAKER || d->object == OBJECT_RECEIVER) &&
			    speaker_output_scope(address->mScope) &&
			    (address->mSelector == kAudioDevicePropertyVolumeScalar ||
			    address->mSelector == PROP_VIRTUAL_MASTER_VOL ||
			    address->mSelector == kAudioDevicePropertyVolumeDecibels ||
			    address->mSelector == kAudioDevicePropertyMute))) ||
			    (d->object == OBJECT_CODEC && address->mSelector == kAudioDevicePropertyDataSource);
		}
	} else {
		*settable = address->mSelector == kAudioStreamPropertyIsActive ||
		    address->mSelector == kAudioStreamPropertyVirtualFormat || address->mSelector == kAudioStreamPropertyPhysicalFormat;
	}
	return 0;
}

static OSStatus
get_property_data_size(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 *size)
{
	if (address == NULL || size == NULL || !has_property(driver, object, client, address)) {
		return object < OBJECT_PLUGIN || object > OBJECT_LAST ? kAudioHardwareBadObjectError : kAudioHardwareUnknownPropertyError;
	}
	*size = property(object, address, qualifier_size, qualifier).size;
	return 0;
}

static OSStatus
get_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 room, UInt32 *size,
    void *data)
{
	struct value v;

	if (address == NULL || size == NULL || data == NULL || !has_property(driver, object, client, address)) {
		return object < OBJECT_PLUGIN || object > OBJECT_LAST ? kAudioHardwareBadObjectError : kAudioHardwareUnknownPropertyError;
	}
	if ((object == OBJECT_SPEAKER_VOLUME || object == OBJECT_RECEIVER_VOLUME) &&
	    (address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ||
	    address->mSelector == kAudioLevelControlPropertyConvertDecibelsToScalar)) {
		/* what is in the buffer, converted where it is */
		if (room < sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		*(Float32 *)data = address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ?
		    scalar_to_db(*(Float32 *)data) : db_to_scalar(*(Float32 *)data);
		*size = sizeof(Float32);
		return 0;
	}
	pthread_mutex_lock(&lock);
	v = property(object, address, qualifier_size, qualifier);
	if (v.size > room) {
		/* a list may be asked for in part; anything else must fit */
		if (address->mSelector == kAudioObjectPropertyOwnedObjects || address->mSelector == kAudioDevicePropertyStreams ||
		    address->mSelector == kAudioPlugInPropertyDeviceList) {
			v.size = room - room % sizeof(UInt32);
		} else if (address->mSelector == kAudioDevicePropertyAvailableNominalSampleRates &&
		    room >= sizeof(AudioValueRange)) {
			v.size = room - room % sizeof(AudioValueRange);
		} else if ((address->mSelector == kAudioStreamPropertyAvailableVirtualFormats ||
		    address->mSelector == kAudioStreamPropertyAvailablePhysicalFormats) &&
		    room >= sizeof(AudioStreamRangedDescription)) {
			v.size = room - room % sizeof(AudioStreamRangedDescription);
		} else {
			pthread_mutex_unlock(&lock);
			return kAudioHardwareBadPropertySizeError;
		}
	}
	memcpy(data, &v.u, v.size);
	if (v.cf) {
		CFRetain(v.u.cf);
	}
	pthread_mutex_unlock(&lock);
	*size = v.size;
	return 0;
}

static OSStatus
set_property_data_inner(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, __unused UInt32 qualifier_size, __unused const void *qualifier, UInt32 size,
    const void *data)
{
	Boolean settable = false;
	bool actuator_handled = false;

	if (address == NULL || data == NULL || is_property_settable(driver, object, client, address, &settable) != 0) {
		return kAudioHardwareUnknownPropertyError;
	}
	if (!settable) {
		return kAudioHardwareIllegalOperationError;
	}
	{
		OSStatus actuator_status = actuator_set_property_data(object, address, size, data, &actuator_handled);
		if (actuator_handled) {
			return actuator_status;
		}
	}
	const struct device *d = device_of(object);
	bool volume_selector = address->mSelector == kAudioDevicePropertyVolumeScalar ||
	    address->mSelector == PROP_VIRTUAL_MASTER_VOL ||
	    address->mSelector == kAudioDevicePropertyVolumeDecibels;
	bool receiver_volume_set = object == OBJECT_RECEIVER_VOLUME ||
	    (d != NULL && d->object == OBJECT_RECEIVER && speaker_output_scope(address->mScope) && volume_selector);
	bool speaker_volume_set = object == OBJECT_SPEAKER_VOLUME ||
	    (d != NULL && d->object == OBJECT_SPEAKER && speaker_output_scope(address->mScope) && volume_selector);
	if (receiver_volume_set || speaker_volume_set) {
		AudioObjectPropertyAddress changed[2] = {
			{ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, 0 },
			{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, 0 },
		};
		Float32 wanted;

		if (size != sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		wanted = *(const Float32 *)data;
		wanted = (address->mSelector == kAudioLevelControlPropertyDecibelValue ||
		    address->mSelector == kAudioDevicePropertyVolumeDecibels) ? db_to_scalar(wanted) :
		    wanted < 0 ? 0 : wanted > 1 ? 1 : wanted;
		pthread_mutex_lock(&lock);
		if (receiver_volume_set) {
			receiver_volume = wanted;
		} else {
			volume = wanted;
		}
		volume_to_kernel();
		pthread_mutex_unlock(&lock);
		if (host != NULL) {
			AudioObjectPropertyAddress dev_changed[6] = {
				{ kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 0 },
				{ PROP_VIRTUAL_MASTER_VOL, kAudioObjectPropertyScopeOutput, 0 },
				{ kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 0 },
				{ kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, RECEIVER_ELEMENT },
				{ PROP_VIRTUAL_MASTER_VOL, kAudioObjectPropertyScopeOutput, RECEIVER_ELEMENT },
				{ kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, RECEIVER_ELEMENT },
			};
			host->PropertiesChanged(host, receiver_volume_set ? OBJECT_RECEIVER_VOLUME : OBJECT_SPEAKER_VOLUME, 2, changed);
			host->PropertiesChanged(host, receiver_volume_set ? OBJECT_RECEIVER : OBJECT_SPEAKER,
			    receiver_volume_set ? 6 : 3, dev_changed);
		}
		return 0;
	}
	if ((object == OBJECT_SPEAKER || object == OBJECT_RECEIVER) && address->mSelector == kAudioDevicePropertyMute) {
		AudioObjectPropertyAddress mute_changed[2] = {
			{ kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, 0 },
			{ kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, RECEIVER_ELEMENT },
		};

		if (size != sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		pthread_mutex_lock(&lock);
		if (object == OBJECT_RECEIVER) {
			receiver_muted = *(const UInt32 *)data != 0 ? 1u : 0u;
		} else {
			speaker_muted = *(const UInt32 *)data != 0 ? 1u : 0u;
		}
		volume_to_kernel();
		pthread_mutex_unlock(&lock);
		if (host != NULL) {
			host->PropertiesChanged(host, object, object == OBJECT_RECEIVER ? 2 : 1, mute_changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_SOURCE ||
	    (object == OBJECT_CODEC && address->mSelector == kAudioDevicePropertyDataSource)) {
		return codec_set_sources(size, data);
	}
	if (address->mSelector == kAudioStreamPropertyIsActive) {
		if (size != sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		pthread_mutex_lock(&lock);
		inactive[object] = *(const UInt32 *)data == 0;
		pthread_mutex_unlock(&lock);
		return 0;
	}
	if (address->mSelector == kAudioDevicePropertyNominalSampleRate) {
		if (size != sizeof(Float64)) {
			return kAudioHardwareBadPropertySizeError;
		}
		if (object == OBJECT_CODEC) {
			return codec_set_rate(*(const Float64 *)data);
		}
		return *(const Float64 *)data == ANNIBALE_AUDIO_RATE ? 0 : kAudioDeviceUnsupportedFormatError;
	}
	/* a format: a supported rate on the codec input, or the fixed rate everywhere else */
	if (size != sizeof(AudioStreamBasicDescription)) {
		return kAudioHardwareBadPropertySizeError;
	} else {
		const AudioStreamBasicDescription *wanted = data, format = format_of(object);

		if (wanted->mFormatID != format.mFormatID || wanted->mChannelsPerFrame != format.mChannelsPerFrame ||
		    wanted->mBitsPerChannel != format.mBitsPerChannel || !(wanted->mFormatFlags & kAudioFormatFlagIsSignedInteger)) {
			return kAudioDeviceUnsupportedFormatError;
		}
		if (object == OBJECT_CODEC_INPUT) {
			return codec_set_rate(wanted->mSampleRate);
		}
		return wanted->mSampleRate == format.mSampleRate ? 0 : kAudioDeviceUnsupportedFormatError;
	}
}

static OSStatus
set_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 size,
    const void *data)
{
	OSStatus status = set_property_data_inner(driver, object, client, address, qualifier_size, qualifier, size, data);

	if (status != 0 && address != NULL) {
		audio_log_set_rejected(object, address, size, status);
	}
	return status;
}

static OSStatus
start_io(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client)
{
	struct device *d = device_of(object);

	if (d == NULL || object != d->object) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&lock);
	if (d->running++ == 0) {
		d->anchor = mach_absolute_time();
		d->periods = 0;
		d->seed++;
		if (d->object == OBJECT_SPEAKER) {
			written = refused = 0;
			say("annibale: audio: playing\n");
		}
		if (d->object == OBJECT_CODEC) {
			codec_open();
		}
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus
stop_io(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client)
{
	struct device *d = device_of(object);

	if (d == NULL || object != d->object) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&lock);
	if (d->running != 0 && --d->running == 0) {
		if (d->object == OBJECT_CODEC) {
			codec_close();
		} else if (d->object == OBJECT_SPEAKER) {
			say("annibale: audio: stopped after %llu.%02llu s (%llu frames not taken by %s)\n", written / ANNIBALE_AUDIO_RATE,
			    written % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE, refused, ANNIBALE_AUDIO_DEVICE);
		}
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* Where the device's clock was last at a multiple of TIMESTAMP_PERIOD frames, and when. */
static OSStatus
get_zero_time_stamp(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client,
    Float64 *sample_time, UInt64 *host_time, UInt64 *seed)
{
	UInt64 now = mach_absolute_time();
	struct device *d = device_of(object);
	Float64 ticks_per_period;

	if (d == NULL) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&lock);
	ticks_per_period = ticks_per_frame * ((Float64)ANNIBALE_AUDIO_RATE / (Float64)device_rate_hz(d)) * TIMESTAMP_PERIOD;
	if (d->anchor == 0) {
		d->anchor = now;
		d->periods = 0;
	} else if (now > d->anchor && ticks_per_period > 0.0) {
		UInt64 elapsed_periods = (UInt64)((Float64)(now - d->anchor) / ticks_per_period);
		if (elapsed_periods > d->periods) {
			d->periods = elapsed_periods;
		}
	}
	*sample_time = (Float64)d->periods * TIMESTAMP_PERIOD;
	*host_time = d->anchor + (UInt64)((Float64)d->periods * ticks_per_period);
	*seed = d->seed;
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus
will_do_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt32 client,
    UInt32 operation, Boolean *will_do, Boolean *in_place)
{
	*will_do = operation == kAudioServerPlugInIOOperationReadInput || operation == kAudioServerPlugInIOOperationWriteMix;
	*in_place = true;
	return 0;
}

static OSStatus
begin_end_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt32 client,
    __unused UInt32 operation, __unused UInt32 frames, __unused const AudioServerPlugInIOCycleInfo *cycle)
{
	return 0;
}

static OSStatus
do_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, AudioObjectID stream,
    __unused UInt32 client, UInt32 operation, UInt32 frames, __unused const AudioServerPlugInIOCycleInfo *cycle, void *buffer,
    __unused void *secondary)
{
	const struct device *d = device_of(stream);

	if (d == NULL) {
		return kAudioHardwareBadObjectError;
	}
	if (operation == kAudioServerPlugInIOOperationReadInput && stream == OBJECT_CODEC_INPUT) {
		codec_read(buffer, frames);
	} else if (operation == kAudioServerPlugInIOOperationReadInput) {
		/* the speaker's and Hawking's inputs: silence */
		memset(buffer, 0, (size_t)frames * 2 * d->input_channels);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == OBJECT_ACTUATOR_OUTPUT) {
		actuator_write(buffer, frames);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == d->output) {
		/* Report incomplete writes to the HAL without retrying on its real-time thread. */
		size_t wanted = (size_t)frames * ANNIBALE_AUDIO_FRAME;

		/* The stream being written says which transducer plays: Speaker or Receiver. */
		if (d->object == OBJECT_SPEAKER || d->object == OBJECT_RECEIVER) {
			uint32_t route = d->object == OBJECT_RECEIVER ? ANNIBALE_AUDIO_ROUTE_RECEIVER : ANNIBALE_AUDIO_ROUTE_SPEAKER;

			if (atomic_load_explicit(&output_route, memory_order_acquire) != route) {
				pthread_mutex_lock(&lock);
				/* Another thread may have switched it while this one waited for the lock. */
				if (atomic_load_explicit(&output_route, memory_order_relaxed) != route) {
					output_route_to_kernel(route);
				}
				pthread_mutex_unlock(&lock);
			}
		}
		ssize_t bytes = sink < 0 ? -1 : write(sink, buffer, wanted);

		written += frames;
		if (bytes < 0 || (size_t)bytes != wanted) {
			refused += frames - (bytes > 0 ? (UInt64)bytes / ANNIBALE_AUDIO_FRAME : 0);
			return kAudioHardwareUnspecifiedError;
		}
	}
	return 0;
}

static AudioServerPlugInDriverInterface interface = {
	NULL, query_interface, add_ref, release, initialize, create_device, destroy_device, device_client, device_client,
	configuration_change, configuration_change, has_property, is_property_settable, get_property_data_size,
	get_property_data, set_property_data, start_io, stop_io, get_zero_time_stamp, will_do_io_operation,
	begin_end_io_operation, do_io_operation, begin_end_io_operation,
};
static AudioServerPlugInDriverInterface *driver = &interface;

/* The factory named in the bundle's Info.plist. */
void *
AnnibaleAudio_Create(__unused CFAllocatorRef allocator, CFUUIDRef type)
{
	return CFEqual(type, kAudioServerPlugInTypeUUID) ? &driver : NULL;
}
