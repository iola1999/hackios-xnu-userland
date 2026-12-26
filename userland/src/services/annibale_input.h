/*
 * /dev/annibale-touch: touch samples on their way from whoever produces them to the
 * program that turns them into HID events for the window server.
 *
 * iOS expects touches from Apple's multitouch driver through IOHIDFamily; neither exists
 * here. Instead a producer -- a kernel driver for a real touch controller or for an emulated
 * pointer, or a user program replaying a script -- posts samples, and code of ours running
 * inside backboardd reads them and synthesizes the events. Both sides use the same record.
 *
 *   write(): one or more records (time is ignored; the kernel stamps them)
 *   read():  blocks until there is at least one record, returns as many whole ones as fit
 */
#ifndef _SYS_ANNIBALE_INPUT_H_
#define _SYS_ANNIBALE_INPUT_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define ANNIBALE_TOUCH_DEVICE    "/dev/annibale-touch"

#define ANNIBALE_TOUCH_DOWN      1       /* a finger has landed */
#define ANNIBALE_TOUCH_MOVE      2
#define ANNIBALE_TOUCH_UP        3       /* it has lifted (x, y: where it was last) */
#define ANNIBALE_BUTTON_DOWN     4       /* a hardware button; `finger` says which (ANNIBALE_BUTTON_*), x and y are 0 */
#define ANNIBALE_BUTTON_UP       5
#define ANNIBALE_TOUCH_FOD_WAKE  6       /* wake request only, never a coordinate sample */

#define ANNIBALE_BUTTON_LOCK     1       /* the side button */
#define ANNIBALE_BUTTON_VOLUME_UP 2
#define ANNIBALE_BUTTON_VOLUME_DOWN 3
#define ANNIBALE_BUTTON_HOME     4

/*
 * What iOS asks of the touch controller: the low byte of its "TouchDetectionMode". Any other value than the last two
 * is a display that is on. When the last one to have the device open closes it, that is assumed again.
 */
#define ANNIBALE_TOUCH_SET_MODE  _IOW('T', 1, uint32_t)
#define ANNIBALE_TOUCH_MODE_ON   0x01
#define ANNIBALE_TOUCH_MODE_TAP  0xfe    /* the display is off, and a tap shall wake it */
#define ANNIBALE_TOUCH_MODE_NONE 0xff

struct annibale_touch {
	uint64_t time;                  /* mach_absolute_time() when the sample was posted */
	uint32_t type;                  /* ANNIBALE_TOUCH_* or ANNIBALE_BUTTON_DOWN/UP */
	uint32_t finger;                /* which finger, from 0 (or which button) */
	uint32_t x, y;                  /* position on the display, 0 = left/top edge, 65535 = right/bottom edge */
};

#ifdef KERNEL
/* For drivers; not from interrupt context. */
void annibale_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
void annibale_input_init(void);
void annibale_virtio_input_init(void);   /* boot-arg virtio_input=1: QEMU's virtio pointer and keyboard */
void annibale_goodix_init(void);         /* boot-arg touchscreen=1: the phone's touch screen */
#endif

#endif /* _SYS_ANNIBALE_INPUT_H_ */
