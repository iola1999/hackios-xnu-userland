#!/usr/bin/env python3
"""A tap on the dark screen: input26 must send a tap-to-wake touch, never the side button."""
from pathlib import Path
import subprocess
import sys
import tempfile

if sys.platform != 'darwin':
    print('SKIP: requires Darwin CoreFoundation and IOKit')
    sys.exit(77)

SOURCE = Path(__file__).resolve().parents[2] / 'userland/src/services'
CHECK = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static ssize_t fixture_read(int, void *, size_t);
#define read fixture_read
#define main input26_main
#include "input26_service.c"
#undef main
#undef read

extern CFIndex IOHIDEventGetIntegerValue(IOHIDEventRef event, uint32_t field);
extern double IOHIDEventGetFloatValue(IOHIDEventRef event, uint32_t field);
extern uint32_t IOHIDEventGetType(IOHIDEventRef event);
extern CFArrayRef IOHIDEventGetChildren(IOHIDEventRef event);

CFTypeRef IOHIDServiceClientGetRegistryID(IOHIDServiceClientRef service) { (void)service; return NULL; }
IOHIDEventSystemClientRef
IOHIDEventSystemClientCreateWithType(CFAllocatorRef a, int type, CFDictionaryRef attrs)
{
	(void)a; (void)type; (void)attrs;
	return (IOHIDEventSystemClientRef)CFSTR("test client");
}
void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef c, dispatch_queue_t q) { (void)c; (void)q; }
void IOHIDEventSystemClientUnscheduleFromDispatchQueue(IOHIDEventSystemClientRef c, dispatch_queue_t q) { (void)c; (void)q; }
Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service) { (void)service; return true; }

#define SCREEN  ((IOHIDServiceClientRef)CFSTR("screen"))
#define BUTTONS ((IOHIDServiceClientRef)CFSTR("buttons"))

enum { FIELD_MASK = 0xb0007, FIELD_RANGE = 0xb0008, FIELD_TOUCH = 0xb0009, TYPE_KEYBOARD = 3, TYPE_DIGITIZER = 11 };

/* what the window server was sent: hand mask, finger mask, finger touching; or a key */
static struct { uint32_t type, hand, finger; bool touch, hand_touch; } sent[32];
static unsigned nsent;

Boolean
IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event)
{
	(void)service;
	assert(nsent < 32);
	sent[nsent].type = IOHIDEventGetType(event);
	if (sent[nsent].type == TYPE_DIGITIZER) {
		CFArrayRef children = IOHIDEventGetChildren(event);

		assert(children != NULL && CFArrayGetCount(children) == 1);
		IOHIDEventRef finger = (IOHIDEventRef)CFArrayGetValueAtIndex(children, 0);
		sent[nsent].hand = (uint32_t)IOHIDEventGetIntegerValue(event, FIELD_MASK);
		sent[nsent].hand_touch = IOHIDEventGetIntegerValue(event, FIELD_TOUCH) != 0;
		sent[nsent].finger = (uint32_t)IOHIDEventGetIntegerValue(finger, FIELD_MASK);
		sent[nsent].touch = IOHIDEventGetIntegerValue(finger, FIELD_TOUCH) != 0;
	}
	nsent++;
	return true;
}

/* SBFTapToWakeGestureRecognizer (23G90 0x1c172f430) and backboardd's "send tapToWake" (0x10001e2a4) */
static bool
is_wake(unsigned i)
{
	return sent[i].type == TYPE_DIGITIZER && (~sent[i].hand & 0x20002) == 0 && (~sent[i].finger & 0x20002) == 0 &&
	       sent[i].hand_touch && sent[i].touch;
}

/* the samples, and the mode the window server has asked for when each is read */
static const struct { uint32_t type, finger, mode; } samples[] = {
	{ ANNIBALE_TOUCH_DOWN, 0, 0x1fe }, { ANNIBALE_TOUCH_UP, 0, 0x1fe },     /* a tap while dark */
	{ ANNIBALE_TOUCH_DOWN, 0, 0x1fe }, { ANNIBALE_TOUCH_UP, 0, 0x1fe },     /* and one before the display is lit */
	{ ANNIBALE_TOUCH_DOWN, 0, 0x1fe }, { ANNIBALE_TOUCH_MOVE, 0, 0x101 },   /* the finger stays while it lights up */
	{ ANNIBALE_TOUCH_UP, 0, 0x1 },
	{ ANNIBALE_TOUCH_DOWN, 0, 0x1 }, { ANNIBALE_TOUCH_UP, 0, 0x1 },         /* lit: a plain tap */
	{ ANNIBALE_TOUCH_DOWN, 0, 0xff }, { ANNIBALE_TOUCH_UP, 0, 0xff },       /* no touch wanted at all */
	{ ANNIBALE_BUTTON_DOWN, ANNIBALE_BUTTON_LOCK, 0x1fe }, { ANNIBALE_BUTTON_UP, ANNIBALE_BUTTON_LOCK, 0x1fe },
	{ ANNIBALE_TOUCH_FOD_WAKE, 0, 0x1fe }, { ANNIBALE_TOUCH_FOD_WAKE, 0, 0x101 },
	{ ANNIBALE_TOUCH_FOD_WAKE, 0, 0xff },
};
static unsigned at;
static const unsigned sent_after[] = { 2, 2, 4, 4, 6, 6, 6, 7, 8, 8, 8, 9, 10, 12, 12, 12 };

static ssize_t
fixture_read(int fd, void *buffer, size_t length)
{
	struct annibale_touch t = { .time = 1000 + at, .x = 32768, .y = 32768 };

	(void)fd;
	assert(length == sizeof(t));
	if (at > 0) {
		assert(nsent == sent_after[at - 1]);
	}
	if (at == sizeof(samples) / sizeof(samples[0])) {
		for (unsigned i = 0; i < 6; i += 2) {
			assert(is_wake(i));
			assert(sent[i + 1].type == TYPE_DIGITIZER && !sent[i + 1].touch && !sent[i + 1].hand_touch);
			/* without the flag backboardd drops the lift while the backlight is off (23G90 0x10000deb8) */
			assert((sent[i + 1].hand & 0x20000) != 0 && !is_wake(i + 1));
		}
		assert(sent[6].touch && !is_wake(6) && (sent[6].finger & 0x20000) == 0 && !sent[7].touch);
		assert(sent[8].type == TYPE_KEYBOARD && sent[9].type == TYPE_KEYBOARD);
		assert(is_wake(10) && !sent[11].touch && (sent[11].hand & 0x20000));
		_exit(0);
	}
	touch_mode = (int)samples[at].mode;
	t.type = samples[at].type;
	t.finger = samples[at].finger;
	at++;
	memcpy(buffer, &t, sizeof(t));
	return (ssize_t)length;
}

int
main(void)
{
	input_loop(SCREEN, BUTTONS, 0);
	return 1;       /* (the last read ends the test) */
}
'''

with tempfile.TemporaryDirectory(prefix='input26-wake-tap-') as tmp:
    test, binary = Path(tmp) / 'check.c', Path(tmp) / 'check'
    test.write_text(CHECK)
    subprocess.run(['cc', '-Os', '-I', SOURCE, '-Wl,-dead_strip', '-Wl,-undefined,dynamic_lookup',
                    '-framework', 'CoreFoundation', '-framework', 'IOKit',
                    str(SOURCE / 'input26_motion_fusion.c'), test, '-o', binary], check=True)
    subprocess.run([binary], check=True, timeout=10, cwd=tmp)
print('PASS: a tap on the dark screen is a tap-to-wake touch, however often it comes')
