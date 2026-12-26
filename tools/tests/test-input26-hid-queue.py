#!/usr/bin/env python3
"""Verify input26 keeps HID property callbacks responsive during sensor polling and ALS registration."""
from pathlib import Path
import subprocess
import sys
import tempfile

if sys.platform != "darwin":
    print("SKIP: requires Darwin CoreFoundation and libdispatch")
    sys.exit(77)

SOURCE = Path(__file__).resolve().parents[2] / "userland/src/services"
CHECK = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <mach/mach_time.h>

static int fixture_open(const char *, int, ...);
static int fixture_ioctl(int, unsigned long, ...);
static unsigned fixture_sleep(unsigned);
#define open fixture_open
#define ioctl fixture_ioctl
#define sleep fixture_sleep
#define main input26_main
#include "input26_service.c"
#undef main
#undef open
#undef ioctl
#undef sleep
CFTypeRef IOHIDServiceClientGetRegistryID(IOHIDServiceClientRef service) {
    (void)service;
    return NULL;
}

void
input26_mag_start(IOHIDEventSystemClientRef client)
{
    (void)client;
}

void
input26_mag_poll(void)
{
}

void
input26_mag_set_report_interval(int64_t interval)
{
    (void)interval;
}

IOHIDEventRef
input26_mag_copy_event(uint32_t type)
{
    (void)type;
    return NULL;
}

struct wire_state {
    struct annibale_sensor_sample sample;
    uint64_t als_time, prox_time;
};

struct service_stub {
    const struct virtual_service_callbacks *cb;
    void *target, *ctx;
    bool is_prox, is_als;
};

static dispatch_queue_t scheduled_hid_queue;
static struct service_stub stubs[24];
static unsigned stub_count;
static struct service_stub *prox_stub;
static dispatch_semaphore_t done_sem;
static _Atomic int hid_qos_seen;
static _Atomic int als_opened_before_return;
static _Atomic uint64_t prox_copy_wait_us;
static _Atomic int prox_placement_value;
static _Atomic int als_seen;
static mach_timebase_info_data_t test_tb;

static uint64_t
now_us(void)
{
    return mach_absolute_time() * test_tb.numer / test_tb.denom / 1000ULL;
}

static unsigned
fixture_sleep(unsigned s)
{
    (void)s;
    return 0;
}

static int
fixture_open(const char *path, int flags, ...)
{
    (void)flags;
    if (strcmp(path, ANNIBALE_SENSORS_DEVICE) == 0) {
        return 8;
    }
    if (strcmp(path, ANNIBALE_TOUCH_DEVICE) == 0) {
        /* Wait until the sensor poller registers ALS and completes the concurrent copyProperty check. */
        long waited = dispatch_semaphore_wait(done_sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
        assert(waited == 0);
        errno = ENOENT;
        return -1;
    }
    errno = ENOENT;
    return -1;
}

static int
fixture_ioctl(int fd, unsigned long op, ...)
{
    assert(fd == 8);
    if (op == ANNIBALE_SENSORS_GET_ACCEL_V2 || op == ANNIBALE_SENSORS_GET_GYRO_V2) {
        errno = EAGAIN;
        return -1;
    }
    if (op == ANNIBALE_SENSORS_GET_THERMAL_V1 || op == ANNIBALE_SENSORS_GET_ENVIRONMENT_V3) {
        errno = ENOTTY;
        return -1;
    }
    if (op == ANNIBALE_SENSORS_WAIT) {
        va_list args;
        va_start(args, op);
        ++*va_arg(args, uint32_t *);            /* a sensor has reported at once */
        va_end(args);
        return 0;
    }
    if (op == ANNIBALE_SENSORS_SET_SPU_ID || op == ANNIBALE_SENSORS_SPU_EVENT) {
        return 0;
    }
    struct wire_state w = { 0 };
    w.sample.timestamp = 500;
    w.sample.als_lux = 42;
    w.sample.source_flags = SENSOR_SRC_ADSP_SSC;
    w.als_time = 500;
    w.prox_time = 500;
    va_list args;
    va_start(args, op);
    if (op == ANNIBALE_SENSORS_GET_ENVIRONMENT_V2) {
        struct annibale_environment_snapshot_v2 v2 = { 0 };
        memcpy(&v2.front, &w, sizeof(w));
        memcpy(va_arg(args, void *), &v2, sizeof(v2));
    } else {
        assert(op == ANNIBALE_SENSORS_GET_ENVIRONMENT_V1);
        memcpy(va_arg(args, void *), &w, sizeof(w));
    }
    va_end(args);
    return 0;
}

IOHIDEventSystemClientRef
IOHIDEventSystemClientCreateWithType(CFAllocatorRef alloc, int type, CFDictionaryRef attrs)
{
    (void)alloc;
    (void)type;
    (void)attrs;
    return (IOHIDEventSystemClientRef)CFSTR("client");
}

void
IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef c, dispatch_queue_t q)
{
    (void)c;
    scheduled_hid_queue = q;
}

void
IOHIDEventSystemClientUnscheduleFromDispatchQueue(IOHIDEventSystemClientRef c, dispatch_queue_t q)
{
    (void)c;
    (void)q;
}

Boolean
IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef s)
{
    (void)s;
    return true;
}

Boolean
IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef s, IOHIDEventRef ev)
{
    struct service_stub *st = (struct service_stub *)s;
    (void)ev;
    if (st && st->is_als) {
        assert(atomic_load(&als_opened_before_return) == 1);
    }
    return true;
}

IOHIDServiceClientRef
IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef c, CFDictionaryRef attrs,
    const struct virtual_service_callbacks *cb, void *target, void *ctx)
{
    (void)c;
    assert(scheduled_hid_queue != NULL);
    assert(stub_count < 24);
    struct service_stub *st = &stubs[stub_count++];
    st->cb = cb;
    st->target = target;
    st->ctx = ctx;
    CFStringRef product = CFDictionaryGetValue(attrs, CFSTR("Product"));
    st->is_prox = CFEqual(product, CFSTR("Annibale proximity sensor"));
    st->is_als = CFEqual(product, CFSTR("Annibale ambient light sensor"));
    if (st->is_prox) {
        prox_stub = st;
    }

    IOHIDServiceClientRef handle = (IOHIDServiceClientRef)st;
    /* Deliver DeviceOpenedByEventSystem asynchronously on the scheduled HID callback queue, as backboardd does. */
    dispatch_async(scheduled_hid_queue, ^{
        qos_class_t q = QOS_CLASS_UNSPECIFIED;
        int rel = 0;
        if (pthread_get_qos_class_np(pthread_self(), &q, &rel) == 0) {
            atomic_store(&hid_qos_seen, (int)q);
        }
        if (st->cb->setProperty) {
            st->cb->setProperty(st->target, st->ctx, handle, CFSTR("DeviceOpenedByEventSystem"), kCFBooleanTrue);
        }
        if (st->is_als) {
            atomic_store(&als_opened_before_return, 1);
        }
    });

    if (st->is_als) {
        /* While ALS registration runs inside poll_environment(), backboardd queries Placement on the HID queue. */
        assert(prox_stub != NULL);
        uint64_t t0 = now_us();
        dispatch_async(scheduled_hid_queue, ^{
            CFTypeRef val = prox_stub->cb->copyProperty(prox_stub->target, prox_stub->ctx,
                (IOHIDServiceClientRef)prox_stub, CFSTR("Placement"));
            uint64_t dt = now_us() - t0;
            int placement = -1;
            if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
                CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &placement);
            }
            if (val) {
                CFRelease(val);
            }
            atomic_store(&prox_placement_value, placement);
            atomic_store(&prox_copy_wait_us, dt);
            atomic_store(&als_seen, 1);
            dispatch_semaphore_signal(done_sem);
        });
    }
    return handle;
}

int
main(void)
{
    mach_timebase_info(&test_tb);
    done_sem = dispatch_semaphore_create(0);
    input_run();
    assert(atomic_load(&als_seen) == 1);
    assert(atomic_load(&prox_placement_value) == 1);
    int qos = atomic_load(&hid_qos_seen);
    uint64_t wait_us = atomic_load(&prox_copy_wait_us);
    int opened = atomic_load(&als_opened_before_return);
    fprintf(stderr, "hid_qos=%d prox_copy_wait_us=%llu als_opened=%d\n",
        qos, (unsigned long long)wait_us, opened);
    assert(qos == (int)QOS_CLASS_USER_INTERACTIVE);
    assert(wait_us < 50000ULL);
    assert(opened == 1);
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="input26-hid-queue-") as tmp:
    src = Path(tmp) / "check.c"
    exe = src.with_suffix("")
    src.write_text(CHECK)
    subprocess.run(["cc", "-Os", "-fblocks", "-I", str(SOURCE), "-Wl,-dead_strip",
                    "-Wl,-undefined,dynamic_lookup", "-framework", "CoreFoundation", "-framework",
                    "IOKit", str(SOURCE / "input26_motion_fusion.c"), str(src),
                    "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=10)
print("PASS: input26 HID callbacks stay responsive during sensor polling and ALS registration")
