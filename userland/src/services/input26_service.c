/* iOS 26 input service. launchd owns restart after HID reset or transport failure.
 * Run one instance per system: /dev/annibale-touch has one shared input queue. */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include "../annibale_boot_args.h"
#include <unistd.h>
#include <IOKit/IOKitLib.h>
#include "annibale_input.h"
#include "input26_motion_fusion.h"

static void say(const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n > 0) write(STDERR_FILENO, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}

_Static_assert(sizeof(struct annibale_touch) == 24, "annibale touch record size");
/* HID APIs and callback layout checked against the local 23G90 IOKit cache. */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern void IOHIDEventSystemClientUnscheduleFromDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern CFTypeRef IOHIDServiceClientGetRegistryID(IOHIDServiceClientRef service);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
/* 23G90 takes five doubles and 32-bit range/touch values. In the hand call,
 * touch and options occupy adjacent 32-bit stack slots; CF Boolean is one byte. */
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double twist, boolean_t range, boolean_t touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, boolean_t range, boolean_t touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateAmbientLightSensorEvent(CFAllocatorRef allocator, uint64_t time, uint32_t level,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateProximtyEvent(CFAllocatorRef allocator, uint64_t time, uint32_t detection_mask,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateAccelerometerEvent(CFAllocatorRef allocator, uint64_t time,
    double x, double y, double z, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateGyroEvent(CFAllocatorRef allocator, uint64_t time,
    double x, double y, double z, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDeviceOrientationEventWithUsage(CFAllocatorRef allocator,
    uint64_t time, uint32_t usage, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateVendorDefinedEvent(CFAllocatorRef allocator, uint64_t time,
    uint32_t usage_page, uint32_t usage, uint32_t version, const uint8_t *data, uint32_t size,
    uint32_t options);
extern CFDataRef IOHIDEventCreateData(CFAllocatorRef allocator, IOHIDEventRef event);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);
extern void IOHIDEventSetFloatValue(IOHIDEventRef event, uint32_t field, double value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_PAGE_APPLE_VENDOR           0xff00  /* kHIDPage_AppleVendor */
#define HID_USAGE_APPLE_ALS             0x0004  /* kHIDUsage_AppleVendor_AmbientLightSensor */
#define HID_USAGE_APPLE_PROXIMITY       0x0008  /* 23G90 backboardd proximity service usage */
#define HID_USAGE_APPLE_ACCEL           0x0003
#define HID_USAGE_APPLE_GYRO            0x0009
#define HID_USAGE_APPLE_MAG             0x000a
#define HID_EVENT_TYPE_ALS              12      /* kIOHIDEventTypeAmbientLightSensor */
#define HID_EVENT_TYPE_PROXIMITY        14      /* kIOHIDEventTypeProximity */
#define HID_EVENT_TYPE_ACCEL            13
#define HID_EVENT_TYPE_GYRO             20
#define HID_EVENT_TYPE_MAG              21
#define HID_PAGE_SENSOR                 0x20
#define HID_USAGE_DEVICE_ORIENTATION    0x8a
#define HID_EVENT_TYPE_ORIENTATION      10
#define HID_PAGE_SPU_MOTION             0xff0c
#define HID_USAGE_POWER                 0x30    /* the lock button */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_IDENTITY              0x20    /* a contact path started or ended */
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define DIGITIZER_TAP_TO_WAKE           0x20000 /* not a change: the tap that is to wake the display */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019
#define FIELD_ALS_RAW_CH0               0xc0001
#define FIELD_ALS_RAW_CH1               0xc0002
#define FIELD_ALS_BRIGHTNESS_CHANGED    0xc0005
#define FIELD_ALS_ILLUMINANCE           0xc000b
#define PROXIMITY_MASK_NEAR             0x440

#define ANNIBALE_SENSORS_DEVICE          "/dev/annibale-sensors"
#define ANNIBALE_SENSORS_SET_SPU_ID      _IOW('S', 10, uint64_t)
#define ANNIBALE_SENSORS_WAIT            _IOWR('S', 12, uint32_t)
#define ANNIBALE_SENSORS_PROX_MODE       _IOW('S', 13, uint32_t)

/* Sample source flags of the kernel driver (bsd/sys/annibale_sensors.h). The ALS service may be
 * registered only while one of these bits is set: the compile-time placeholder carries none of
 * them, so without real hardware data the system never hears of an ambient light sensor and the
 * auto-brightness control loop gets no input. INJECTED covers ALS-carrying writes only; a
 * proximity-only injection does not open the gate. */
#define SENSOR_SRC_HW_I2C         0x02
#define SENSOR_SRC_ADSP_SSC       0x04
#define SENSOR_SRC_INJECTED       0x08
#define SENSOR_SRC_ALS_PUBLISH    (SENSOR_SRC_HW_I2C | SENSOR_SRC_ADSP_SSC | SENSOR_SRC_INJECTED)

struct annibale_sensor_sample {
	uint64_t timestamp;
	uint32_t als_lux;
	uint32_t clear_raw;
	uint32_t ir_raw;
	uint32_t prox_raw;
	uint16_t prox_distance_mm;
	uint8_t  prox_near;
	uint8_t  source_flags;
};

struct annibale_environment_snapshot_v1 {
	struct annibale_sensor_sample sample;
	uint64_t als_received_at;
	uint64_t prox_received_at;
};
#define ANNIBALE_SENSORS_GET_ENVIRONMENT_V1 _IOR('S', 6, struct annibale_environment_snapshot_v1)
_Static_assert(sizeof(struct annibale_environment_snapshot_v1) == 48, "environment snapshot ABI");

struct annibale_environment_edge_v1 {
	uint64_t received_at;
	uint32_t sequence;
	uint32_t near;
};

struct annibale_environment_snapshot_v2 {
	struct annibale_environment_snapshot_v1 front;
	uint64_t generation;
	uint64_t back_received_at;
	uint32_t back_als_lux;
	uint32_t back_raw;
	uint32_t valid;
	uint32_t edge_count;
	struct annibale_environment_edge_v1 edges[4];
};
#define ANNIBALE_SENSORS_GET_ENVIRONMENT_V2 _IOR('S', 9, struct annibale_environment_snapshot_v2)
_Static_assert(sizeof(struct annibale_environment_snapshot_v2) == 144, "environment v2 ABI");

struct annibale_motion_snapshot_v1 {
	uint64_t received_at;
	uint64_t ssc_status;
	uint32_t sequence;
	int32_t xyz_milli[3];
};

struct annibale_motion_snapshot_v2 {
	struct annibale_motion_snapshot_v1 sample;
	uint64_t ssc_ticks;
	uint64_t flags;
};
#define ANNIBALE_SENSORS_GET_ACCEL_V2 _IOR('S', 4, struct annibale_motion_snapshot_v2)
#define ANNIBALE_SENSORS_GET_GYRO_V2  _IOR('S', 5, struct annibale_motion_snapshot_v2)

struct annibale_spu_event {
	uint64_t registry_id;
	uint32_t length;
	uint8_t data[256];
};
#define ANNIBALE_SENSORS_SPU_EVENT _IOW('S', 11, struct annibale_spu_event)

_Static_assert(sizeof(struct annibale_sensor_sample) == 32, "annibale sensor sample size");

#define MAX_FINGERS     10

/* Screen-edge gestures require the edge flag. Infer it from the initial
 * contact position because the input record has no contact-shape data. */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

enum ann_finger_state {
	ANN_FINGER_IDLE = 0,
	ANN_FINGER_WAKE_SWALLOWED = 1,
	ANN_FINGER_ACTIVE_INNER = 2,
	ANN_FINGER_ACTIVE_EDGE = 3,
};

static struct {
	enum ann_finger_state state;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* Callback state remains allocated until process exit. */
struct service {
	CFDictionaryRef properties;
	CFMutableDictionaryRef dynamic_properties;
	dispatch_semaphore_t opened_sem;
	uint32_t sensor_event_type;
	uint16_t spu_usage;
	_Atomic bool opened;
};
static dispatch_queue_t hid_callback_queue;
static pthread_mutex_t service_properties_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int64_t motion_report_interval_us[2] = { -1, -1 };
static uint64_t motion_last_dispatch_us[2];
static _Atomic int64_t spu6_report_interval_us = -1;
static uint64_t spu6_last_dispatch_us;
static uint32_t spu6_dispatch_count;
static uint64_t spu6_registry_id;
static int spu6_post_fd = -1;
static struct input26_motion_fusion spu6_fusion;
static struct input26_spu_motion_report spu6_fusion_report;
static uint64_t spu6_fusion_report_timestamp;
static uint64_t spu6_fusion_dispatched_sequence;
static pthread_mutex_t motion_lock = PTHREAD_MUTEX_INITIALIZER;
static struct annibale_motion_snapshot_v2 cached_accel;
static struct annibale_motion_snapshot_v2 cached_gyro;
static bool cached_accel_valid;
static bool cached_gyro_valid;
static pthread_mutex_t orientation_lock = PTHREAD_MUTEX_INITIALIZER;
static IOHIDServiceClientRef orientation_service;
static int cached_orientation;
static uint64_t cached_orientation_time;
static bool cached_orientation_valid;
static uint64_t last_orientation_dispatch_us;
static IOHIDEventRef create_motion_event_from_sample(uint32_t type, const struct annibale_motion_snapshot_v2 *sample);
static IOHIDEventRef create_orientation_event(int orientation, uint64_t ts);
extern IOHIDEventRef input26_mag_copy_event(uint32_t type);
extern void input26_mag_start(IOHIDEventSystemClientRef client);
extern void input26_mag_poll(void);
extern void input26_mag_set_report_interval(int64_t interval);
static int motion_index(uint32_t event_type) { return event_type == HID_EVENT_TYPE_ACCEL ? 0 : event_type == HID_EVENT_TYPE_GYRO ? 1 : -1; }
static uint64_t motion_now_us(void) {
	static mach_timebase_info_data_t base;
	if (base.denom == 0) mach_timebase_info(&base);
	return mach_absolute_time() * base.numer / base.denom / 1000;
}
static uint64_t motion_ticks_to_ns(uint64_t ticks) {
	static mach_timebase_info_data_t base;
	if (base.denom == 0) mach_timebase_info(&base);
	return ticks * base.numer / base.denom;
}
static bool
motion_dispatch_due(uint32_t event_type)
{
	int index = motion_index(event_type);
	if (index < 0) {
		return false;
	}
	int64_t interval = atomic_load(&motion_report_interval_us[index]);
	if (interval == 0) {
		return false;
	}
	if (interval < 0) {
		return true;
	}
	uint64_t now = motion_now_us();
	if (now - motion_last_dispatch_us[index] < (uint64_t)interval) {
		return false;
	}
	motion_last_dispatch_us[index] = now;
	return true;
}
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
    struct service *srv = refcon;
    CFTypeRef value = NULL;
    if (!srv || !key) {
        return NULL;
    }
    pthread_mutex_lock(&service_properties_lock);
    if (srv->dynamic_properties) {
        value = CFDictionaryGetValue(srv->dynamic_properties, key);
    }
    if (!value && srv->properties) {
        value = CFDictionaryGetValue(srv->properties, key);
    }
    if (value) {
        CFRetain(value);
    }
    pthread_mutex_unlock(&service_properties_lock);
    return value;
}

static void
service_store_property(struct service *srv, CFStringRef key, CFTypeRef value)
{
    pthread_mutex_lock(&service_properties_lock);
    if (!srv->dynamic_properties) {
        srv->dynamic_properties = CFDictionaryCreateMutable(NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    if (srv->dynamic_properties) {
        CFDictionarySetValue(srv->dynamic_properties, key, value);
    }
    pthread_mutex_unlock(&service_properties_lock);
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; ANNIBALE_TOUCH_MODE_TAP while the display is off and a tap is to
 * wake it -- which Apple's multitouch controller then does on its own; 0xff = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
static _Atomic int touch_mode;
static _Atomic int prox_detection_mode = -1;
static _Atomic uint32_t prox_mode_generation;

/* The kernel lets the touch controller and the proximity sensor rest while iOS does not want them. */
static void
tell_mode(int *fd, const char *device, unsigned long request, uint32_t mode)
{
    if (*fd < 0) *fd = open(device, O_RDONLY | O_NONBLOCK);
    if (*fd < 0 || ioctl(*fd, request, &mode) != 0) {
        say("input26: %s does not take the mode %#x: errno %d\n", device, mode, errno);
    }
}
static pthread_mutex_t environment_lock = PTHREAD_MUTEX_INITIALIZER;
static struct annibale_environment_snapshot_v1 cached_environment;

static IOHIDEventRef
create_als_event(uint64_t ts, uint32_t lux, uint32_t clear_raw, uint32_t ir_raw)
{
	IOHIDEventRef event = IOHIDEventCreateAmbientLightSensorEvent(NULL, ts ? ts : mach_absolute_time(), lux, 0);
	if (!event) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDEventSetIntegerValue(event, FIELD_ALS_RAW_CH0, (CFIndex)clear_raw);
	IOHIDEventSetIntegerValue(event, FIELD_ALS_RAW_CH1, (CFIndex)ir_raw);
	IOHIDEventSetIntegerValue(event, FIELD_ALS_BRIGHTNESS_CHANGED, 0);
	IOHIDEventSetFloatValue(event, FIELD_ALS_ILLUMINANCE, lux);
	return event;
}

static IOHIDEventRef
create_prox_event(uint64_t ts, bool near)
{
	IOHIDEventRef event = IOHIDEventCreateProximtyEvent(NULL, ts ? ts : mach_absolute_time(),
	    near ? PROXIMITY_MASK_NEAR : 0, 0);
	if (!event) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	return event;
}
static bool
dispatch_prox_event(IOHIDServiceClientRef service, uint64_t ts, bool near)
{
	IOHIDEventRef event = create_prox_event(ts, near);
	bool sent = false;
	if (event) {
		sent = IOHIDVirtualServiceClientDispatchEvent(service, event);
		CFRelease(event);
	}
	return sent;
}
static IOHIDEventRef
service_copy_event(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service,
    uint32_t type, __unused IOHIDEventRef matching, __unused uint32_t options)
{
	const struct service *srv = refcon;
	if (!srv || !srv->sensor_event_type || srv->sensor_event_type != type) {
		return NULL;
	}
	if (type == HID_EVENT_TYPE_ORIENTATION) {
		pthread_mutex_lock(&orientation_lock);
		int orientation = cached_orientation;
		uint64_t stamp = cached_orientation_time;
		bool valid = cached_orientation_valid;
		pthread_mutex_unlock(&orientation_lock);
		return valid ? create_orientation_event(orientation, stamp) : NULL;
	}
	if (type == HID_EVENT_TYPE_ACCEL || type == HID_EVENT_TYPE_GYRO) {
		struct annibale_motion_snapshot_v2 sample;
		bool valid;
		pthread_mutex_lock(&motion_lock);
		sample = type == HID_EVENT_TYPE_ACCEL ? cached_accel : cached_gyro;
		valid = type == HID_EVENT_TYPE_ACCEL ? cached_accel_valid : cached_gyro_valid;
		pthread_mutex_unlock(&motion_lock);
		return valid ? create_motion_event_from_sample(type, &sample) : NULL;
	}
	if (type == HID_EVENT_TYPE_MAG) {
		return input26_mag_copy_event(type);
	}
	pthread_mutex_lock(&environment_lock);
	struct annibale_environment_snapshot_v1 env = cached_environment;
	pthread_mutex_unlock(&environment_lock);
	if (type == HID_EVENT_TYPE_ALS && env.als_received_at) {
		return create_als_event(env.als_received_at, env.sample.als_lux,
		    env.sample.clear_raw, env.sample.ir_raw);
	}
	if (type == HID_EVENT_TYPE_PROXIMITY && env.prox_received_at) {
		if (atomic_load(&prox_detection_mode) == 0) {
			return NULL;
		}
		return create_prox_event(env.prox_received_at, env.sample.prox_near != 0);
	}
	return NULL;
}

static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
    struct service *srv = (struct service *)refcon;
    if (key && value && srv) {
        service_store_property(srv, key, value);
    }
    if (key && value && srv) {
        int index = motion_index(srv->sensor_event_type);
        if (index >= 0 && CFEqual(key, CFSTR("ReportInterval")) &&
            CFGetTypeID(value) == CFNumberGetTypeID()) {
            double asked = -1;
            if (CFNumberGetValue(value, kCFNumberDoubleType, &asked) && asked >= 0 &&
                asked < 4294967295.0) {
                atomic_store(&motion_report_interval_us[index], (int64_t)asked);
                say("input26: motion report interval service=%p us=%.0f\n",
                    (void *)service, asked);
            }
        }
        if (index >= 0 && CFEqual(key, CFSTR("Shake"))) {
            say("input26: motion shake property service=%p type=%lu\n",
                (void *)service, (unsigned long)CFGetTypeID(value));
        }
        if (srv->sensor_event_type == HID_EVENT_TYPE_MAG && CFEqual(key, CFSTR("ReportInterval")) &&
            CFGetTypeID(value) == CFNumberGetTypeID()) {
            double asked = -1;
            if (CFNumberGetValue(value, kCFNumberDoubleType, &asked) && asked >= 0 &&
                asked < 4294967295.0) {
                input26_mag_set_report_interval((int64_t)asked);
                say("input26: magnetometer report interval us=%.0f\n", asked);
            }
        }
        if (srv->spu_usage != 0 && CFEqual(key, CFSTR("ReportInterval")) &&
            CFGetTypeID(value) == CFNumberGetTypeID()) {
            double asked = -1;
            if (CFNumberGetValue(value, kCFNumberDoubleType, &asked) && asked >= 0 &&
                asked < 4294967295.0) {
                if (srv->spu_usage == 5) {
                    atomic_store(&spu6_report_interval_us, (int64_t)asked);
                    say("input26: SPU motion 5 report interval us=%.0f\n", asked);
                }
            }
        }
    }
    if (key && value && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
        CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
        if (!atomic_exchange(&srv->opened, true) && srv->opened_sem) {
            dispatch_semaphore_signal(srv->opened_sem);
        }
        say("input26: DeviceOpenedByEventSystem service=%p\n", (void *)service);
    }
    if (key && value && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
        int mode = 0;
        CFNumberGetValue(value, kCFNumberIntType, &mode);
        if (atomic_exchange(&touch_mode, mode) != mode) {
            static int fd = -1;

            say("input26: touch detection mode %#x\n", mode);
            tell_mode(&fd, ANNIBALE_TOUCH_DEVICE, ANNIBALE_TOUCH_SET_MODE, (uint32_t)mode);
        }
    }
    if (srv && srv->sensor_event_type == HID_EVENT_TYPE_PROXIMITY && key && value &&
        CFEqual(key, CFSTR("DetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
        int mode = 0;
        if (CFNumberGetValue(value, kCFNumberIntType, &mode)) {
            int previous = atomic_load(&prox_detection_mode);
            if (mode != previous) {
                static int fd = -1;

                say("input26: proximity detection mode %#x\n", mode);
                tell_mode(&fd, ANNIBALE_SENSORS_DEVICE, ANNIBALE_SENSORS_PROX_MODE, (uint32_t)mode);
            }
            atomic_store(&prox_detection_mode, mode);
            atomic_fetch_add(&prox_mode_generation, 1);
        }
    }
    return true;
}
static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    uint32_t type, __unused CFDictionaryRef property)
{
    if (type == 5) {
        /* 23G90 sends reset while holding its client mutex. Exit directly;
         * Create/Remove/Dispatch here would reenter that mutex. */
        static const char message[] = "input26: HID service reset; exiting for restart\n";
        write(STDERR_FILENO, message, sizeof(message) - 1);
        _exit(1);
    }
}
static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property, .copyEvent = service_copy_event,
};

static dispatch_semaphore_t probe_reset_semaphore;

static void
probe_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    uint32_t type, __unused CFDictionaryRef property)
{
	if (type == 5 && probe_reset_semaphore != NULL) {
		dispatch_semaphore_signal(probe_reset_semaphore);
	}
}

static const struct virtual_service_callbacks probe_callbacks = {
	.version = 2, .notification = probe_notification,
};

/* 23G90 resets HID services once while backboardd's HID system is starting.
 * A virtual service registered before that reset is torn down; exiting for
 * launchd to restart it delays input26 past locationd's CLMotionCoprocessor
 * setup, which opens the SPU historical interface with memory mapping only
 * when the service already exists. Register a throwaway service, wait for
 * the reset, then let the caller build the real services on a fresh client. */
static void
wait_for_hid_service_reset(void)
{
	dispatch_queue_t queue = dispatch_queue_create("annibale.input.probe", DISPATCH_QUEUE_SERIAL);
	dispatch_semaphore_t reset = dispatch_semaphore_create(0);
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef service = NULL;
	if (queue == NULL || reset == NULL) {
		if (reset != NULL) dispatch_release(reset);
		if (queue != NULL) dispatch_release(queue);
		return;
	}
	for (int attempt = 0; attempt < 400 && client == NULL; attempt++) {
		client = IOHIDEventSystemClientCreateWithType(NULL, HID_CLIENT_SIMPLE, NULL);
		if (client == NULL) {
			usleep(20000);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, queue);
		CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFArrayRef pairs = NULL;
		CFStringRef name = CFStringCreateWithCString(NULL, "Annibale HID probe", kCFStringEncodingUTF8);
		CFNumberRef page = number(0xff00), usage = number(0xfd), zero = number(0);
		if (properties != NULL && pair != NULL && name != NULL && page != NULL && usage != NULL && zero != NULL) {
			CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page);
			CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage);
			pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
		}
		if (pairs != NULL) {
			CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page);
			CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage);
			CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
			CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
			CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("annibale"));
			CFDictionarySetValue(properties, CFSTR("Product"), name);
			CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
			probe_reset_semaphore = reset;
			service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &probe_callbacks, NULL, NULL);
		}
		if (pairs != NULL) CFRelease(pairs);
		if (name != NULL) CFRelease(name);
		if (page != NULL) CFRelease(page);
		if (usage != NULL) CFRelease(usage);
		if (zero != NULL) CFRelease(zero);
		if (pair != NULL) CFRelease(pair);
		if (properties != NULL) CFRelease(properties);
		if (service == NULL) {
			probe_reset_semaphore = NULL;
			IOHIDEventSystemClientUnscheduleFromDispatchQueue(client, queue);
			CFRelease(client);
			client = NULL;
			usleep(20000);
		}
	}
	if (client != NULL) {
		bool reset_seen = dispatch_semaphore_wait(reset,
		    dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC)) == 0;
		probe_reset_semaphore = NULL;
		if (service != NULL && !reset_seen) {
			IOHIDVirtualServiceClientRemove(service);
		}
		IOHIDEventSystemClientUnscheduleFromDispatchQueue(client, queue);
		CFRelease(client);
		if (reset_seen) {
			usleep(20000);
		}
	}
	dispatch_release(reset);
	dispatch_release(queue);
}

/* Each service gets one registration attempt and its own callback state.
 * On failure the process exits, so pending callbacks retain valid refcon data. */
IOHIDServiceClientRef
make_service_ext(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display, bool require_open)
{
	struct service *made = calloc(1, sizeof(*made));
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef plugin_types = NULL;
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

    if (made) {
        made->opened_sem = dispatch_semaphore_create(0);
    }
    if (!made || !made->opened_sem || !properties || !pair || !name || !page_number || !usage_number || !zero) {
        say("input26: cannot allocate service properties for %s\n", product);
        if (properties) CFRelease(properties);
        if (pair) CFRelease(pair);
        if (name) CFRelease(name);
        if (page_number) CFRelease(page_number);
        if (usage_number) CFRelease(usage_number);
        if (zero) CFRelease(zero);
        if (made) {
            if (made->opened_sem) dispatch_release(made->opened_sem);
            free(made);
        }
        return NULL;
    }
	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
    if (!pairs) {
        say("input26: cannot allocate device usage pairs for %s\n", product);
        CFRelease(properties);
        CFRelease(pair);
        CFRelease(name);
        CFRelease(page_number);
        CFRelease(usage_number);
        CFRelease(zero);
        dispatch_release(made->opened_sem);
        free(made);
        return NULL;
    }
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("annibale"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (page == HID_PAGE_SPU_MOTION ||
	    (page == HID_PAGE_APPLE_VENDOR &&
	    (usage == HID_USAGE_APPLE_ACCEL || usage == HID_USAGE_APPLE_GYRO)) ||
	    (page == HID_PAGE_SENSOR && usage == HID_USAGE_DEVICE_ORIENTATION)) {
		plugin_types = CFDictionaryCreateMutable(NULL, 3, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		if (plugin_types) {
			CFDictionarySetValue(plugin_types, CFSTR("7ACF5332-1A35-4893-87CB-BA64E1887FAE"),
			    CFSTR("/annibale/lib/AppleSPULib.plugin"));
			CFDictionarySetValue(plugin_types, CFSTR("3BC5CC87-845E-48AB-A9C2-9436001BA68A"),
			    CFSTR("/annibale/lib/AppleSPULib.plugin"));
			CFDictionarySetValue(plugin_types, CFSTR("0B842ADD-C395-4352-95F6-6585EB515623"),
			    CFSTR("/annibale/lib/IOHIDLib.plugin"));
			CFDictionarySetValue(properties, CFSTR("IOCFPlugInTypes"), plugin_types);
			CFRelease(plugin_types);
		}
		CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPU"));
	} else {
		CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	}
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
	}
    made->properties = properties;
    if (page == HID_PAGE_APPLE_VENDOR && usage == HID_USAGE_APPLE_ALS) {
        made->sensor_event_type = HID_EVENT_TYPE_ALS;
    } else if (page == HID_PAGE_APPLE_VENDOR && usage == HID_USAGE_APPLE_PROXIMITY) {
        made->sensor_event_type = HID_EVENT_TYPE_PROXIMITY;
    } else if (page == HID_PAGE_APPLE_VENDOR && usage == HID_USAGE_APPLE_ACCEL) {
        made->sensor_event_type = HID_EVENT_TYPE_ACCEL;
    } else if (page == HID_PAGE_APPLE_VENDOR && usage == HID_USAGE_APPLE_GYRO) {
        made->sensor_event_type = HID_EVENT_TYPE_GYRO;
    } else if (page == HID_PAGE_APPLE_VENDOR && usage == HID_USAGE_APPLE_MAG) {
        made->sensor_event_type = HID_EVENT_TYPE_MAG;
    } else if (page == HID_PAGE_SENSOR && usage == HID_USAGE_DEVICE_ORIENTATION) {
        made->sensor_event_type = HID_EVENT_TYPE_ORIENTATION;
    }
    if (page == HID_PAGE_SPU_MOTION) {
        made->spu_usage = (uint16_t)usage;
    }
    CFRelease(pair);
    CFRelease(pairs);
    CFRelease(name);
    CFRelease(page_number);
    CFRelease(usage_number);
    CFRelease(zero);
    if (page == HID_PAGE_APPLE_VENDOR && usage == HID_USAGE_APPLE_PROXIMITY) {
        /* The 23G90 discrete proximity wrapper requires the top sensor (Placement = 1). */
        CFNumberRef top = number(1);
        if (!top) {
            CFRelease(properties);
            dispatch_release(made->opened_sem);
            free(made);
            return NULL;
        }
        CFDictionarySetValue(properties, CFSTR("Placement"), top);
        CFRelease(top);
    }
    service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
    if (service == NULL) {
        say("input26: registration failed for %s\n", product);
        CFRelease(properties);
        dispatch_release(made->opened_sem);
        free(made);
        return NULL;
    }
    CFNumberRef registry_id = service ? (CFNumberRef)IOHIDServiceClientGetRegistryID(service) : NULL;
    long long registry_value = 0;
    if (registry_id && CFGetTypeID(registry_id) == CFNumberGetTypeID()) {
        CFNumberGetValue(registry_id, kCFNumberLongLongType, &registry_value);
    }
    say("input26: service %s registryID=%lld\n", product, registry_value);
    if (registry_value) {
        CFMutableDictionaryRef match = IORegistryEntryIDMatching((uint64_t)registry_value);
        io_service_t service_object = match ? IOServiceGetMatchingService(kIOMainPortDefault, match) : 0;
        say("input26: service %s kernel IOService=%u\n", product, service_object);
        if (service_object) IOObjectRelease(service_object);
    }
    int64_t wait_ms = require_open ? 2000 : 500;
    if (!atomic_load(&made->opened)) {
        dispatch_semaphore_wait(made->opened_sem,
            dispatch_time(DISPATCH_TIME_NOW, wait_ms * NSEC_PER_MSEC));
    }
    if (!atomic_load(&made->opened) && require_open) {
        say("input26: event server did not open %s after %lld ms\n", product, (long long)wait_ms);
        IOHIDVirtualServiceClientRemove(service);
        if (hid_callback_queue) {
            dispatch_sync(hid_callback_queue, ^{});
        }
        CFRelease(service);
        CFRelease(properties);
        dispatch_release(made->opened_sem);
        free(made);
        return NULL;
    }
    return service;
}

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display)
{
    return make_service_ext(client, product, page, usage, display, true);
}

/* touch_lat=1 samples at most 8192 dispatched touch records. CPU values are
 * cumulative times of this input thread, not HID callbacks or backboardd.
 * Query wall times are measured separately; CPU deltas still include portions
 * of the adjacent queries. The next sample reports the previous logging cost. */
static bool touch_latency;
static unsigned latency_samples;
static thread_t latency_thread;
static mach_timebase_info_data_t timebase;
static uint64_t latency_log_previous;

static uint64_t
micros(uint64_t absolute)
{
    return absolute * timebase.numer / timebase.denom / 1000;
}

struct touch_cpu_sample {
    int64_t user_us, system_us;
    uint64_t begin, end;
    kern_return_t result;
};

struct touch_timing {
    struct touch_cpu_sample cpu[3];
    uint64_t dispatch_begin, dispatch_end;
};

static void
touch_cpu_snapshot(struct touch_cpu_sample *sample)
{
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    sample->begin = mach_absolute_time();
    sample->result = thread_info(latency_thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count);
    sample->end = mach_absolute_time();
    if (sample->result == KERN_SUCCESS && count < THREAD_BASIC_INFO_COUNT)
        sample->result = KERN_FAILURE;
    sample->user_us = sample->system_us = -1;
    if (sample->result == KERN_SUCCESS) {
        sample->user_us = (int64_t)info.user_time.seconds * 1000000 + info.user_time.microseconds;
        sample->system_us = (int64_t)info.system_time.seconds * 1000000 + info.system_time.microseconds;
    }
}

static Boolean
dispatch_input_event(IOHIDServiceClientRef service, IOHIDEventRef event, struct touch_timing *timing)
{
    static unsigned sent;
    if (timing) {
        touch_cpu_snapshot(&timing->cpu[1]);
        timing->dispatch_begin = mach_absolute_time();
    }
    Boolean result = IOHIDVirtualServiceClientDispatchEvent(service, event);
    if (timing) {
        timing->dispatch_end = mach_absolute_time();
        touch_cpu_snapshot(&timing->cpu[2]);
    }
    if (sent++ < 4 || !result) {
        say("input26: dispatch #%u MIG_success=%u\n", sent, result);
    }
    if (!result && !timing) _exit(1);
    return result;
}

#include "input26_touch.inc"

static bool
read_environment(struct annibale_environment_snapshot_v1 *env,
    struct annibale_environment_snapshot_v2 *env2, bool als_registered)
{
	static int fd = -1;
	static bool legacy;
	static bool said_v2, said_v1;
	memset(env2, 0, sizeof(*env2));
	if (fd < 0) {
		fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	}
	if (fd >= 0 && !legacy) {
		if (ioctl(fd, ANNIBALE_SENSORS_GET_ENVIRONMENT_V2, env2) == 0) {
			if (!said_v2) {
				say("input26: environment v2 generation=%llu edges=%u\n",
				    (unsigned long long)env2->generation, env2->edge_count);
				said_v2 = true;
			}
			*env = env2->front;
			return true;
		}
		if (errno == ENXIO || errno == EBADF) {
			close(fd);
			fd = -1;
			memset(env, 0, sizeof(*env));
			return true;
		}
		if (errno != ENOTTY) {
			return false;
		}
		if (ioctl(fd, ANNIBALE_SENSORS_GET_ENVIRONMENT_V1, env) == 0) {
			if (!said_v1) {
				say("input26: environment v1 fallback\n");
				said_v1 = true;
			}
			env2->front = *env;
			return true;
		}
		if (errno == ENXIO || errno == EBADF) {
			close(fd);
			fd = -1;
			memset(env, 0, sizeof(*env));
			return true;
		}
		if (errno != ENOTTY) {
			return false;
		}
		legacy = true;
	}
	/* Older kernels expose one timestamp for both channels. Only their
	 * character-device sample identifies the source of an ALS reading. */
	if (fd >= 0 && pread(fd, &env->sample, sizeof(env->sample), 0) == sizeof(env->sample)) {
		uint64_t ts = env->sample.timestamp ? env->sample.timestamp : mach_absolute_time();
		env->als_received_at = (env->sample.source_flags & SENSOR_SRC_ALS_PUBLISH) ? ts : 0;
		env->prox_received_at = ts;
		env2->front = *env;
		return true;
	}

	/* A missing sysctl supplies no update for that channel. */
	pthread_mutex_lock(&environment_lock);
	*env = cached_environment;
	pthread_mutex_unlock(&environment_lock);
	env2->front = *env;
	bool updated = false;
	int value;
	size_t size = sizeof(value);
	if (als_registered && sysctlbyname("kern.annibale.als_lux", &value, &size, NULL, 0) == 0 &&
	    size == sizeof(value) && value >= 0) {
		env->sample.als_lux = (uint32_t)value;
		env->sample.clear_raw = env->sample.als_lux * 4;
		env->sample.ir_raw = env->sample.als_lux;
		env->als_received_at = mach_absolute_time();
		updated = true;
	}
	size = sizeof(value);
	if (sysctlbyname("kern.annibale.prox_near", &value, &size, NULL, 0) == 0 &&
	    size == sizeof(value) && (value != 0 || legacy || env->prox_received_at)) {
		env->sample.prox_near = value != 0;
		env->prox_received_at = mach_absolute_time();
		updated = true;
	}
	env2->front = *env;
	return updated;
}

static bool
sequence_after(uint32_t sequence, uint32_t previous)
{
	return (int32_t)(sequence - previous) > 0;
}

static void
poll_environment(IOHIDEventSystemClientRef client, IOHIDServiceClientRef prox_service)
{
	static uint32_t last_als_lux = UINT32_MAX;
	static uint32_t last_prox_near = UINT32_MAX;
	static uint32_t last_prox_generation;
	static uint64_t edge_generation;
	static uint32_t last_edge_sequence;
	static bool edge_have_sequence, edge_generation_seen;
	static IOHIDServiceClientRef als_service;
	struct annibale_environment_snapshot_v1 env = { 0 };
	struct annibale_environment_snapshot_v2 env2 = { 0 };
	if (!read_environment(&env, &env2, als_service != NULL)) {
		return;
	}

	pthread_mutex_lock(&environment_lock);
	cached_environment = env;
	pthread_mutex_unlock(&environment_lock);

	if (!env.als_received_at) {
		last_als_lux = UINT32_MAX;
	} else {
		if (!als_service) {
			als_service = make_service_ext(client, "Annibale ambient light sensor",
			    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_ALS, true, false);
			if (als_service) {
				say("input26: ALS service registered (source_flags=%#x)\n", env.sample.source_flags);
			}
		}
		if (als_service && env.sample.als_lux != last_als_lux) {
			IOHIDEventRef ev = create_als_event(env.als_received_at, env.sample.als_lux,
			    env.sample.clear_raw, env.sample.ir_raw);
			if (ev) {
				if (IOHIDVirtualServiceClientDispatchEvent(als_service, ev)) {
					if (last_als_lux == UINT32_MAX) {
						say("input26: dispatched initial ALS lux=%u\n", env.sample.als_lux);
					}
					last_als_lux = env.sample.als_lux;
				}
				CFRelease(ev);
			}
		}
	}

	int mode = atomic_load(&prox_detection_mode);
	uint32_t mode_generation = atomic_load(&prox_mode_generation);
	if (!edge_generation_seen || edge_generation != env2.generation) {
		edge_generation = env2.generation;
		edge_generation_seen = true;
		edge_have_sequence = false;
		if (env2.edge_count) {
			last_edge_sequence = env2.edges[env2.edge_count - 1].sequence;
			edge_have_sequence = true;
		}
	}
	if (mode == 0) {
		/* DetectionMode 0 ends the proximity reports, and the kernel then stops the sensor. The
		 * last delivered state is forgotten, so that the first reading under a later mode is
		 * published even if it is the same. */
		last_prox_near = UINT32_MAX;
		last_prox_generation = mode_generation;
		if (env2.edge_count) {
			edge_generation = env2.generation;
			edge_generation_seen = true;
			last_edge_sequence = env2.edges[env2.edge_count - 1].sequence;
			edge_have_sequence = true;
		}
		return;
	}

	if (prox_service && env2.edge_count) {
		uint32_t first = 0;
		if (edge_have_sequence) {
			while (first < env2.edge_count &&
			    !sequence_after(env2.edges[first].sequence, last_edge_sequence)) {
				first++;
			}
		}
		for (uint32_t i = first; i < env2.edge_count; i++) {
			const struct annibale_environment_edge_v1 *edge = &env2.edges[i];
			if (!dispatch_prox_event(prox_service, edge->received_at, edge->near != 0)) {
				break;
			}
			say("input26: dispatched proximity edge near=%u seq=%u (mode=%#x)\n",
			    edge->near, edge->sequence, mode);
			last_prox_near = edge->near;
			last_edge_sequence = edge->sequence;
			last_prox_generation = mode_generation;
			edge_have_sequence = true;
		}
	}
	if (!env.prox_received_at) {
		last_prox_near = UINT32_MAX;
	} else if (prox_service && (env.sample.prox_near != last_prox_near ||
	    mode_generation != last_prox_generation)) {
		if (dispatch_prox_event(prox_service, env.prox_received_at, env.sample.prox_near != 0)) {
			say("input26: dispatched proximity near=%u (mode=%#x)\n", env.sample.prox_near, mode);
			last_prox_near = env.sample.prox_near;
			last_prox_generation = mode_generation;
		}
	}
}
static IOHIDServiceClientRef motion_accel_service;
static IOHIDServiceClientRef motion_gyro_service;
static IOHIDServiceClientRef motion_aux_services[8];
static uint32_t last_accel_sequence;
static uint32_t last_gyro_sequence;

static void
spu_registry_id(IOHIDServiceClientRef service, uint64_t *out)
{
	CFTypeRef value = service ? IOHIDServiceClientGetRegistryID(service) : NULL;
	long long registry_id = 0;
	if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue((CFNumberRef)value, kCFNumberLongLongType, &registry_id);
	}
	*out = (uint64_t)registry_id;
}

static void
bind_spu_id(uint64_t registry_id, const char *name)
{
	if (registry_id == 0) {
		return;
	}
	int fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		say("input26: cannot open sensors to bind SPU %s: %s\n", name, strerror(errno));
		return;
	}
	uint64_t id = (uint64_t)registry_id;
	int result = ioctl(fd, ANNIBALE_SENSORS_SET_SPU_ID, &id);
	say("input26: SPU bind %s registryID=%llu result=%d\n", name,
	    (unsigned long long)registry_id, result);
	close(fd);
}

static IOHIDServiceClientRef
make_spu_motion_service(IOHIDEventSystemClientRef client, const char *product, uint16_t usage,
    uint64_t predicted_id)
{
	bind_spu_id(predicted_id, product);
	IOHIDServiceClientRef service = make_service_ext(client, product, HID_PAGE_SPU_MOTION,
	    usage, false, false);
	uint64_t actual_id = 0;
	spu_registry_id(service, &actual_id);
	if (actual_id != 0 && actual_id != predicted_id) {
		bind_spu_id(actual_id, product);
	}
	return service;
}

static IOHIDEventRef
create_motion_event(uint32_t type, uint64_t ts, double x, double y, double z)
{
	IOHIDEventRef event;
	if (type == HID_EVENT_TYPE_ACCEL) {
		event = IOHIDEventCreateAccelerometerEvent(NULL, ts, x, y, z, 0);
	} else {
		event = IOHIDEventCreateGyroEvent(NULL, ts, x, y, z, 0);
	}
	if (!event) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	if (type == HID_EVENT_TYPE_ACCEL) {
		IOHIDEventSetIntegerValue(event, 0xd0003, 0);
	}
	return event;
}

static IOHIDEventRef
create_orientation_event(int orientation, uint64_t ts)
{
	IOHIDEventRef event = IOHIDEventCreateDeviceOrientationEventWithUsage(NULL, ts ? ts : mach_absolute_time(),
	    0x64u + (uint32_t)orientation, 0);
	if (!event) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	uint64_t stamp = ts ? ts : mach_absolute_time();
	IOHIDEventRef child = IOHIDEventCreateVendorDefinedEvent(NULL, stamp, 0xff15, 2, 0,
	    (const uint8_t *)&stamp, sizeof(stamp), 0);
	if (child) {
		IOHIDEventAppendEvent(event, child, 0);
		CFRelease(child);
	}
	return event;
}

static int
orientation_from_accel(const struct annibale_motion_snapshot_v2 *sample)
{
	int x = sample->sample.xyz_milli[0];
	int y = sample->sample.xyz_milli[1];
	int z = sample->sample.xyz_milli[2];
	int ax = x < 0 ? -x : x;
	int ay = y < 0 ? -y : y;
	int az = z < 0 ? -z : z;

	if (az > 6500 && az > ax && az > ay) {
		return z > 0 ? 5 : 6;          /* face up / face down */
	}
	if (ax > ay) {
		return x > 0 ? 3 : 4;          /* landscape left / right */
	}
	return y >= 0 ? 1 : 2;             /* portrait / portrait upside down */
}
static IOHIDEventRef create_motion_event_from_sample(uint32_t type, const struct annibale_motion_snapshot_v2 *sample)
{
	double x, y, z;
	if (type == HID_EVENT_TYPE_ACCEL) {
		x = -(double)sample->sample.xyz_milli[0] / 1000.0 / 9.80665;
		y = -(double)sample->sample.xyz_milli[1] / 1000.0 / 9.80665;
		z = -(double)sample->sample.xyz_milli[2] / 1000.0 / 9.80665;
	} else {
		x = (double)sample->sample.xyz_milli[0] / 1000.0;
		y = (double)sample->sample.xyz_milli[1] / 1000.0;
		z = (double)sample->sample.xyz_milli[2] / 1000.0;
	}
	return create_motion_event(type, sample->sample.received_at, x, y, z);
}

static bool dispatch_motion_event(IOHIDServiceClientRef service, uint32_t type, const struct annibale_motion_snapshot_v2 *sample)
{
	IOHIDEventRef event = create_motion_event_from_sample(type, sample);
	if (!event) {
		return false;
	}
	if (!motion_dispatch_due(type)) {
		CFRelease(event);
		return false;
	}
	bool sent = IOHIDVirtualServiceClientDispatchEvent(service, event);
	CFRelease(event);
	return sent;
}

static bool
dispatch_orientation(int orientation, uint64_t ts)
{
	if (!orientation_service) {
		return false;
	}
	uint64_t now = motion_now_us();
	if (last_orientation_dispatch_us != 0 && now - last_orientation_dispatch_us < 1000000) {
		return false;
	}
	last_orientation_dispatch_us = now;
	IOHIDEventRef event = create_orientation_event(orientation, ts);
	if (!event) {
		return false;
	}
	bool sent = IOHIDVirtualServiceClientDispatchEvent(orientation_service, event);
	CFRelease(event);
	return sent;
}

/* CLSensorFusionServiceSPU::populateDeviceMotion type 3 carries the
 * initialized 6-axis motion state in a 52-byte vendor-defined payload. */
static IOHIDEventRef
create_spu6_event(const uint8_t payload[52], uint64_t ts)
{
	IOHIDEventRef event = IOHIDEventCreateVendorDefinedEvent(NULL, ts,
	    HID_PAGE_SPU_MOTION, 5, 0, payload, 52, 0);
	if (event) {
		IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	}
	return event;
}

static void
dispatch_spu6_motion(void)
{
	IOHIDServiceClientRef service = motion_aux_services[7];
	if (service == NULL) {
		return;
	}
	int64_t interval = atomic_load(&spu6_report_interval_us);
	if (interval == 0) {
		return;
	}
	uint64_t sequence = spu6_fusion.sequence;
	if (sequence == 0 || sequence == spu6_fusion_dispatched_sequence) {
		return;
	}
	if (interval > 0) {
		uint64_t now = motion_now_us();
		if (spu6_last_dispatch_us != 0 && now - spu6_last_dispatch_us < (uint64_t)interval) {
			return;
		}
		spu6_last_dispatch_us = now;
	}
	IOHIDEventRef event = create_spu6_event(spu6_fusion_report.bytes,
	    spu6_fusion_report_timestamp);
	if (event == NULL) {
		return;
	}
	CFDataRef serialized = IOHIDEventCreateData(NULL, event);
	if (serialized != NULL) {
		CFIndex length = CFDataGetLength(serialized);
		if (spu6_post_fd < 0) {
			spu6_post_fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
		}
		if (spu6_post_fd >= 0 && spu6_registry_id != 0 && length > 0 &&
		    length <= (CFIndex)sizeof(((struct annibale_spu_event *)0)->data)) {
			struct annibale_spu_event posted;
			posted.registry_id = spu6_registry_id;
			posted.length = (uint32_t)length;
			memcpy(posted.data, CFDataGetBytePtr(serialized), (size_t)length);
			int result = ioctl(spu6_post_fd, ANNIBALE_SENSORS_SPU_EVENT, &posted);
			if (spu6_dispatch_count == 0) {
				say("input26: spu6 post length=%ld result=%d\n", (long)length, result);
			}
		}
		CFRelease(serialized);
	}
	bool sent = IOHIDVirtualServiceClientDispatchEvent(service, event);
	CFRelease(event);
	spu6_fusion_dispatched_sequence = sequence;
	if (spu6_dispatch_count++ == 0) {
		say("input26: spu6 dispatch seq=%llu ts=%llu sent=%d\n",
		    (unsigned long long)sequence, (unsigned long long)spu6_fusion_report_timestamp,
		    sent);
	}
}

static void
poll_motion(void)
{
	static int fd = -1;
	static bool said_missing;
	if (fd < 0) {
		fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	}
	if (fd < 0) {
		return;
	}
	struct annibale_motion_snapshot_v2 accel = { 0 }, gyro = { 0 };
	static bool said_accel, said_gyro;
	if (ioctl(fd, ANNIBALE_SENSORS_GET_ACCEL_V2, &accel) == 0 &&
	    accel.sample.received_at && accel.sample.sequence != last_accel_sequence) {
		last_accel_sequence = accel.sample.sequence;
		pthread_mutex_lock(&motion_lock);
		cached_accel = accel;
		cached_accel_valid = true;
		pthread_mutex_unlock(&motion_lock);
		(void)input26_motion_fusion_feed_accel(&spu6_fusion,
		    accel.sample.xyz_milli);
		int orientation = orientation_from_accel(&accel);
		pthread_mutex_lock(&orientation_lock);
		bool orientation_changed = !cached_orientation_valid || cached_orientation != orientation;
		cached_orientation = orientation;
		cached_orientation_time = accel.sample.received_at;
		cached_orientation_valid = true;
		pthread_mutex_unlock(&orientation_lock);
		if (orientation_changed || last_orientation_dispatch_us == 0) {
			(void)dispatch_orientation(orientation, accel.sample.received_at);
		}
		if (motion_accel_service) {
			bool sent = dispatch_motion_event(motion_accel_service, HID_EVENT_TYPE_ACCEL, &accel);
			if (!said_accel) {
				say("input26: motion accel seq=%u xyz=%d,%d,%d sent=%d\n", accel.sample.sequence,
				    accel.sample.xyz_milli[0], accel.sample.xyz_milli[1],
				    accel.sample.xyz_milli[2], sent);
				said_accel = true;
			}
		}
	} else if (errno == ENOTTY && !said_missing) {
		say("input26: motion diagnostics disabled\n");
		said_missing = true;
	}
	if (ioctl(fd, ANNIBALE_SENSORS_GET_GYRO_V2, &gyro) == 0 &&
	    gyro.sample.received_at && gyro.sample.sequence != last_gyro_sequence) {
		last_gyro_sequence = gyro.sample.sequence;
		pthread_mutex_lock(&motion_lock);
		cached_gyro = gyro;
		cached_gyro_valid = true;
		pthread_mutex_unlock(&motion_lock);
		struct input26_spu_motion_report fusion_report;
		if (input26_motion_fusion_feed_gyro(&spu6_fusion, gyro.sample.xyz_milli,
		    motion_ticks_to_ns(gyro.sample.received_at), &fusion_report)) {
			spu6_fusion_report = fusion_report;
			spu6_fusion_report_timestamp = gyro.sample.received_at;
		}
		if (motion_gyro_service) {
			bool sent = dispatch_motion_event(motion_gyro_service, HID_EVENT_TYPE_GYRO, &gyro);
			if (!said_gyro) {
				say("input26: motion gyro seq=%u xyz=%d,%d,%d sent=%d\n", gyro.sample.sequence,
				    gyro.sample.xyz_milli[0], gyro.sample.xyz_milli[1],
				    gyro.sample.xyz_milli[2], sent);
				said_gyro = true;
			}
		}
	}
	dispatch_spu6_motion();
}

static void
start_motion_services(IOHIDEventSystemClientRef client, IOHIDServiceClientRef prox_service)
{
	atomic_store(&motion_report_interval_us[0], -1);
	atomic_store(&motion_report_interval_us[1], -1);
	input26_motion_fusion_reset(&spu6_fusion);
	spu6_fusion_dispatched_sequence = 0;
	uint64_t prox_registry_id = 0;
	spu_registry_id(prox_service, &prox_registry_id);
	/* The event system assigns consecutive registry IDs on one connection. The
	 * provider has to answer the accelerometer's ID before the service is added:
	 * backboardd asks for its plugin as soon as the service appears. */
	bind_spu_id(prox_registry_id + 1, "accelerometer predicted");
	motion_accel_service = make_service_ext(client, "Annibale accelerometer",
	    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_ACCEL, false, false);
	motion_gyro_service = make_service_ext(client, "Annibale gyroscope",
	    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_GYRO, false, false);
	uint64_t accel_registry_id = 0;
	spu_registry_id(motion_accel_service, &accel_registry_id);
	if (accel_registry_id != prox_registry_id + 1) {
		bind_spu_id(accel_registry_id, "accelerometer actual");
	}
	uint64_t gyro_registry_id = 0;
	spu_registry_id(motion_gyro_service, &gyro_registry_id);
	bind_spu_id(gyro_registry_id + 1, "orientation predicted");
	orientation_service = make_service_ext(client, "Annibale device orientation",
	    HID_PAGE_SENSOR, HID_USAGE_DEVICE_ORIENTATION, false, false);
	uint64_t orientation_registry_id = 0;
	spu_registry_id(orientation_service, &orientation_registry_id);
	if (orientation_registry_id != gyro_registry_id + 1) {
		bind_spu_id(orientation_registry_id, "orientation actual");
	}
	static const uint16_t spu_usages[] = { 4, 8, 26, 20, 1, 7, 3, 5 };
	uint64_t next_registry_id = orientation_registry_id + 1;
	for (uint32_t i = 0; i < sizeof(spu_usages) / sizeof(spu_usages[0]); i++) {
		char product[48];
		snprintf(product, sizeof(product), "Annibale SPU motion %u", spu_usages[i]);
		motion_aux_services[i] = make_spu_motion_service(client, product,
		    spu_usages[i], next_registry_id);
		uint64_t actual_id = 0;
		spu_registry_id(motion_aux_services[i], &actual_id);
		if (actual_id != 0) {
			next_registry_id = actual_id + 1;
		} else {
			next_registry_id++;
		}
	}
	spu_registry_id(motion_aux_services[7], &spu6_registry_id);
	say("input26: spu6 registry=%llu\n", (unsigned long long)spu6_registry_id);
	say("input26: motion services accel=%p gyro=%p\n",
	    (void *)motion_accel_service, (void *)motion_gyro_service);
}

#include "input26_sensor_reader.inc"

static int
input_run(void)
{
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL, prox_service = NULL;
	int device;
	bool mag_enabled = false;

	pthread_setname_np("annibale input");
    int qos_set = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    qos_class_t thread_qos = QOS_CLASS_UNSPECIFIED;
    int thread_relative = 0;
    int qos_get = pthread_get_qos_class_np(pthread_self(), &thread_qos, &thread_relative);
    say("input26: qos thread requested=%u set=%d get=%d class=%u relative=%d\n",
        (unsigned)QOS_CLASS_USER_INTERACTIVE, qos_set, qos_get,
        (unsigned)thread_qos, thread_relative);
	{
		annibale_boot_args arguments;
		if (annibale_read_boot_args(arguments) == 0) {
			touch_latency = strstr(arguments, "touch_lat=1") != NULL;
			mag_enabled = strstr(arguments, "sensors_mag_diag=0") == NULL;
		}
		mach_timebase_info(&timebase);
	}
    if (touch_latency) {
        uint64_t began = mach_absolute_time();
        latency_thread = mach_thread_self();
        uint64_t ended = mach_absolute_time();
        say("tl: init thread_self_us %llu sample_limit 8192\n", micros(ended - began));
    }
    dispatch_queue_attr_t hid_attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
        QOS_CLASS_USER_INTERACTIVE, 0);
    dispatch_queue_t hid_queue = dispatch_queue_create("annibale.input.hid", hid_attr);
    if (!hid_queue) {
        return 1;
    }
    hid_callback_queue = hid_queue;
    wait_for_hid_service_reset();
    /* The HID event server starts after init launches input26. Poll for it
     * instead of sleeping: the SPU services must exist before locationd's
     * CLMotionCoprocessor constructor opens its historical interface with
     * memory mapping, or the driver stays unmapped for the whole boot. */
    for (int attempt = 0; attempt < 400 && client == NULL; attempt++) {
        client = IOHIDEventSystemClientCreateWithType(NULL, HID_CLIENT_SIMPLE, NULL);
        if (client != NULL) {
            IOHIDEventSystemClientScheduleWithDispatchQueue(client, hid_queue);
            prox_service = make_service_ext(client, "Annibale proximity sensor",
                HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_PROXIMITY, false, false);
            if (prox_service == NULL) {
                IOHIDEventSystemClientUnscheduleFromDispatchQueue(client, hid_queue);
                CFRelease(client);
                client = NULL;
            }
        }
        if (client == NULL) {
            usleep(50000);
        }
    }
    if (!client) {
        say("input26: cannot create HID client\n");
        hid_callback_queue = NULL;
        dispatch_release(hid_queue);
        return 1;
    }
    start_motion_services(client, prox_service);
    if (mag_enabled) input26_mag_start(client);
    start_sensor_reader(client, prox_service, mag_enabled);
    screen = make_service(client, "Annibale touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true);
    if (!screen) {
        IOHIDEventSystemClientUnscheduleFromDispatchQueue(client, hid_queue);
        hid_callback_queue = NULL;
        dispatch_release(hid_queue);
        CFRelease(client);
        return 1;
    }
    buttons = make_service(client, "Annibale buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false);
    if (!buttons) {
        IOHIDEventSystemClientUnscheduleFromDispatchQueue(client, hid_queue);
        hid_callback_queue = NULL;
        dispatch_release(hid_queue);
        CFRelease(client);
        return 1;
    }
    say("input26: services registered (prox=%p, ALS pending a real source); reading %s\n", (void *)prox_service, ANNIBALE_TOUCH_DEVICE);
    device = open(ANNIBALE_TOUCH_DEVICE, O_RDONLY);
    if (device < 0) {
        say("input26: %s: %s\n", ANNIBALE_TOUCH_DEVICE, strerror(errno));
        return 1;
    }
    return input_loop(screen, buttons, device);
}

_Static_assert(sizeof(struct virtual_service_callbacks) == 0x38, "23G90 callbacks v2 size");
_Static_assert(offsetof(struct virtual_service_callbacks, setProperty) == 0x10, "setProperty offset");
_Static_assert(offsetof(struct virtual_service_callbacks, copyProperty) == 0x18, "copyProperty offset");
_Static_assert(offsetof(struct virtual_service_callbacks, copyMatchingEvent) == 0x30, "copyMatchingEvent offset");

int main(void)
{
    say("input26: standalone pid=%d device=%s callbacks=2\n", getpid(), ANNIBALE_TOUCH_DEVICE);
    return input_run();
}
