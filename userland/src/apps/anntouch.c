/*
 * anntouch: replay touches through /dev/annibale-touch (see annibale_input.h).
 *
 * usage: anntouch STEP...
 *   wait SECONDS                 pause
 *   tap X Y                      a short touch
 *   swipe X0 Y0 X1 Y1 [MS]       drag from one point to the other in MS milliseconds (default 300)
 *   drag X0 Y0 X1 Y1 MS HOLD [GRAB]
 *                                the same, then stay at the end HOLD milliseconds before letting go
 *                                (what is dragged is held where it was taken, neither flung nor sprung back);
 *                                GRAB milliseconds of staying still first, for what has to be picked up
 *                                before it will move -- an icon of the home screen wants about 700
 *   hold X Y MS                  touch and stay
 *   zigzag X Y0 Y1 MS N [STEP]   touch at Y0, go to Y1 in MS milliseconds and back again, N times, then let go;
 *                                a sample every STEP milliseconds (default 8, what the touch screen gives, as
 *                                swipe and drag give them):
 *                                for measuring how far behind the finger the screen is (tools/latency.py)
 *   button NAME [MS]             press a button: home, lock, volup, voldown
 *   chord NAME1 NAME2 [MS]       press two distinct buttons together (default 120 ms; e.g. lock volup)
 *   read                         print the samples that arrive, forever (to watch the queue)
 *   notify NAME                  post a Darwin notification (com.annibale.unlock: see inject_sb26.c)
 *   clock                        how long short sleeps really take (a check of the kernel's timers)
 * Positions are fractions of the screen: 0 0 is the top left corner, 1 1 the bottom right.
 * Example, "swipe up from the bottom edge two minutes after boot":
 *   anntouch wait 120 swipe 0.5 0.99 0.5 0.4 250
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "annibale_input.h"

static int device;

/* Every line goes out at once: a replayed gesture runs for seconds and the run may end before a
 * buffered line would have been written. */
static void
say(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
	fflush(stdout);
}

/* What the kernel accepted. Kept here because it is the only number that tells "the replay sent
 * nothing" from "the replay sent samples and the display did not draw". */
static unsigned long long posted;

/* Actions use one finger or up to two chorded buttons. close() does not release them. */
static struct annibale_touch pending_releases[2];
static unsigned pending_release_count;

static void
pending_add(const struct annibale_touch *release)
{
	if (pending_release_count < 2) {
		pending_releases[pending_release_count++] = *release;
	}
}

static void
pending_remove(uint32_t release_type, uint32_t finger)
{
	for (unsigned i = 0; i < pending_release_count; i++) {
		if (pending_releases[i].type == release_type && pending_releases[i].finger == finger) {
			for (unsigned j = i + 1; j < pending_release_count; j++) {
				pending_releases[j - 1] = pending_releases[j];
			}
			pending_release_count--;
			return;
		}
	}
}

static ssize_t
write_record(const struct annibale_touch *record)
{
	ssize_t count;

	do {
		count = write(device, record, sizeof(*record));
	} while (count < 0 && errno == EINTR);
	/* touch_write queues complete records only; a short write has no tail to resume. */
	return count;
}

static void
send_record(const struct annibale_touch *record)
{
	ssize_t count = write_record(record);

	if (count == (ssize_t)sizeof(*record)) {
		posted++;
		if (record->type == ANNIBALE_TOUCH_DOWN || record->type == ANNIBALE_BUTTON_DOWN) {
			struct annibale_touch rel = *record;
			rel.type = record->type == ANNIBALE_TOUCH_DOWN ? ANNIBALE_TOUCH_UP : ANNIBALE_BUTTON_UP;
			pending_add(&rel);
		} else if (record->type == ANNIBALE_TOUCH_MOVE && pending_release_count > 0 &&
		    pending_releases[0].type == ANNIBALE_TOUCH_UP) {
			pending_releases[0].x = record->x;
			pending_releases[0].y = record->y;
		} else if (record->type == ANNIBALE_TOUCH_UP || record->type == ANNIBALE_BUTTON_UP) {
			pending_remove(record->type, record->finger);
		}
		return;
	}
	int error = count < 0 ? errno : EIO;

	say("anntouch: post failed at event %llu type %u wrote %zd/%zu errno %d (%s)\n",
	    posted, record->type, count, sizeof(*record), error, strerror(error));
	while (pending_release_count > 0) {
		struct annibale_touch rel = pending_releases[--pending_release_count];
		/* Release only our accepted presses in LIFO order, at their last accepted positions. */
		count = write_record(&rel);
		if (count == (ssize_t)sizeof(rel)) {
			posted++;
			say("anntouch: release queued type %u finger %u\n", rel.type, rel.finger);
		} else {
			error = count < 0 ? errno : EIO;
			say("anntouch: release failed type %u finger %u wrote %zd/%zu errno %d (%s); input may remain pressed\n",
			    rel.type, rel.finger, count, sizeof(rel), error, strerror(error));
		}
	}
	exit(1);
}

static uint32_t
parse_button_name(const char *name)
{
	if (strcmp(name, "home") == 0) return ANNIBALE_BUTTON_HOME;
	if (strcmp(name, "lock") == 0) return ANNIBALE_BUTTON_LOCK;
	if (strcmp(name, "volup") == 0) return ANNIBALE_BUTTON_VOLUME_UP;
	if (strcmp(name, "voldown") == 0) return ANNIBALE_BUTTON_VOLUME_DOWN;
	return 0;
}

static void
post(uint32_t type, double x, double y)
{
	struct annibale_touch t = { .type = type, .finger = 0, .x = (uint32_t)(x * 65535.0 + 0.5), .y = (uint32_t)(y * 65535.0 + 0.5) };

	send_record(&t);
}

static void
button(uint32_t which, int ms)
{
	struct annibale_touch t = { .type = ANNIBALE_BUTTON_DOWN, .finger = which };

	send_record(&t);
	usleep((useconds_t)ms * 1000);
	t.type = ANNIBALE_BUTTON_UP;
	send_record(&t);
}

static void
button_chord(uint32_t first, uint32_t second, int ms)
{
	struct annibale_touch a = { .type = ANNIBALE_BUTTON_DOWN, .finger = first };
	struct annibale_touch b = { .type = ANNIBALE_BUTTON_DOWN, .finger = second };

	send_record(&a);
	send_record(&b);
	usleep((useconds_t)ms * 1000);
	b.type = ANNIBALE_BUTTON_UP;
	a.type = ANNIBALE_BUTTON_UP;
	send_record(&b);
	send_record(&a);
}

#define SAMPLE_MS       8               /* a sample every so many milliseconds: what the touch screen gives */

static mach_timebase_info_data_t timebase;

/* Until `at` microseconds after `start` (mach_absolute_time()): on a clock of its own, not one sleep after another */
static void
sleep_until(uint64_t start, uint64_t at)
{
	uint64_t now_us;

	do {
		now_us = (mach_absolute_time() - start) * timebase.numer / timebase.denom / 1000;
		if (now_us < at) {
			usleep((useconds_t)(at - now_us));
		}
	} while (now_us < at);
}

/*
 * A sample every SAMPLE_MS on the way, each where the finger would be by then. (Once one sleep of a
 * frame after another: those came out at 21 ms apart, 48 samples a second, fewer than the display's
 * 60 frames, and an application that is moved by the samples drew no more frames than that.)
 */
static void
drag(double x0, double y0, double x1, double y1, int ms, int hold, int grab, int step_ms, int pause_ms)
{
	uint64_t start, total_us = (uint64_t)(ms > 0 ? ms : 1) * 1000;
	/* step_ms overrides the touch screen's 8 ms sample rate, to tell whether the frame stream
	 * stops because of how often the events arrive rather than what they carry. */
	int step = step_ms > 0 ? step_ms : SAMPLE_MS;

	post(ANNIBALE_TOUCH_DOWN, x0, y0);
	/*
	 * grab: stay where the finger landed before moving at all. An icon of the home screen is
	 * picked up by a long press and only then dragged, and it has to be one touch throughout --
	 * a press that ends puts up the icon's menu instead.
	 */
	for (int waited = 0; waited < grab; waited += 100) {
		usleep(100000);
		post(ANNIBALE_TOUCH_MOVE, x0, y0);
	}
	start = mach_absolute_time();
	for (uint64_t at = (uint64_t)step * 1000;; at += (uint64_t)step * 1000) {
		double part;

		if (at > total_us) {
			at = total_us;
		}
		part = (double)at / (double)total_us;
		sleep_until(start, at);
		post(ANNIBALE_TOUCH_MOVE, x0 + (x1 - x0) * part, y0 + (y1 - y0) * part);
		if (at == total_us) {
			break;
		}
	}
	if (pause_ms > 0) {
		usleep((useconds_t)pause_ms * 1000);
	}
	if (hold > 0) {
		/* (a sample now and then, as a finger that stays still still gives) */
		for (int waited = 0; waited < hold; waited += 100) {
			usleep(100000);
			post(ANNIBALE_TOUCH_MOVE, x1, y1);
		}
	}
	post(ANNIBALE_TOUCH_UP, x1, y1);
}

static void
zigzag(double x, double y0, double y1, int ms, int times, int step_ms)
{
	uint64_t start, legs = (uint64_t)times * 2, total_us = legs * (uint64_t)ms * 1000;

	post(ANNIBALE_TOUCH_DOWN, x, y0);
	start = mach_absolute_time();
	for (uint64_t at = (uint64_t)step_ms * 1000; at <= total_us; at += (uint64_t)step_ms * 1000) {
		uint64_t leg = at / ((uint64_t)ms * 1000), within = at % ((uint64_t)ms * 1000);
		double part = (double)within / (ms * 1000.0), y;

		if (leg >= legs) {
			leg = legs - 1;
			part = 1;
		}
		y = leg % 2 == 0 ? y0 + (y1 - y0) * part : y1 + (y0 - y1) * part;
		sleep_until(start, at);
		post(ANNIBALE_TOUCH_MOVE, x, y);
	}
	usleep(16000);
	post(ANNIBALE_TOUCH_UP, x, y0);
}

int
main(int argc, char **argv)
{
	/* a gesture is a matter of timing: do not let the rest of a busy system stretch it */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	mach_timebase_info(&timebase);
	device = open(ANNIBALE_TOUCH_DEVICE, O_RDWR);
	if (device < 0) {
		perror("anntouch: " ANNIBALE_TOUCH_DEVICE);
		return 1;
	}
	say("anntouch: opened %s fd %d after %.3f s of boot\n", ANNIBALE_TOUCH_DEVICE, device,
	    (double)(mach_absolute_time() * timebase.numer / timebase.denom / 1000000) / 1e6);
	unsigned actions = 0;

	for (int i = 1; i < argc; i++) {
		const char *step = argv[i];
		int left = argc - i - 1;
		unsigned long long before = posted;
		unsigned action = ++actions;

		/* An action names itself before it starts and counts what it sent after it ends: a
		 * replay that stops in the middle leaves a start without an end, and one that sent
		 * nothing says zero. Both read without cross-checking any other line. */
		say("anntouch: action %u %s start\n", action, step);

		if (strcmp(step, "wait") == 0 && left >= 1) {
			usleep((useconds_t)(atof(argv[i + 1]) * 1e6));
			i += 1;
		} else if (strcmp(step, "tap") == 0 && left >= 2) {
			double x = atof(argv[i + 1]), y = atof(argv[i + 2]);

			post(ANNIBALE_TOUCH_DOWN, x, y);
			usleep(60000);
			post(ANNIBALE_TOUCH_UP, x, y);
			i += 2;
		} else if (strcmp(step, "zigzag") == 0 && left >= 5) {
			int step_ms = left >= 6 && atoi(argv[i + 6]) > 0 ? atoi(argv[i + 6]) : 8;

			zigzag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atoi(argv[i + 4]), atoi(argv[i + 5]), step_ms);
			i += left >= 6 && atoi(argv[i + 6]) > 0 ? 6 : 5;
		} else if (strcmp(step, "hold") == 0 && left >= 3) {
			double x = atof(argv[i + 1]), y = atof(argv[i + 2]);

			post(ANNIBALE_TOUCH_DOWN, x, y);
			usleep((useconds_t)atoi(argv[i + 3]) * 1000);
			post(ANNIBALE_TOUCH_UP, x, y);
			i += 3;
		} else if (strcmp(step, "button") == 0 && left >= 1) {
			uint32_t which = parse_button_name(argv[i + 1]);
			int ms = left >= 2 && argv[i + 2][0] >= '0' && argv[i + 2][0] <= '9' ? atoi(argv[i + 2]) : 0;

			if (which == 0) {
				fprintf(stderr, "anntouch: buttons are home, lock, volup and voldown\n");
				return 2;
			}
			button(which, ms ? ms : 80);
			i += ms ? 2 : 1;
		} else if (strcmp(step, "chord") == 0 && left >= 2) {
			uint32_t first = parse_button_name(argv[i + 1]);
			uint32_t second = parse_button_name(argv[i + 2]);
			int ms = left >= 3 && argv[i + 3][0] >= '0' && argv[i + 3][0] <= '9' ? atoi(argv[i + 3]) : 0;

			if (first == 0 || second == 0 || first == second) {
				fprintf(stderr, "anntouch: chord needs two distinct buttons (home, lock, volup, voldown)\n");
				return 2;
			}
			button_chord(first, second, ms ? ms : 120);
			i += ms ? 3 : 2;
		} else if (strcmp(step, "swipe") == 0 && left >= 4) {
			int ms = left >= 5 && argv[i + 5][0] >= '0' && argv[i + 5][0] <= '9' ? atoi(argv[i + 5]) : 0;

			drag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), ms ? ms : 300, 0, 0, 0, 16);
			i += ms ? 5 : 4;
		} else if (strcmp(step, "flick") == 0 && left >= 4) {
			int ms = left >= 5 && argv[i + 5][0] >= '0' && argv[i + 5][0] <= '9' ? atoi(argv[i + 5]) : 0;

			/* A flick lifts the finger while it is still moving: the up follows the last
			 * move without the pause swipe and drag keep for recognizers that need it. */
			drag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), ms ? ms : 200, 0, 0, 0, 0);
			i += ms ? 5 : 4;
		} else if (strcmp(step, "drag") == 0 && left >= 6) {
			int grab = left >= 7 && argv[i + 7][0] >= '0' && argv[i + 7][0] <= '9' ? atoi(argv[i + 7]) : 0;

			int step_ms = left >= 8 && argv[i + 8][0] >= '0' && argv[i + 8][0] <= '9' ? atoi(argv[i + 8]) : 0;

			drag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), atoi(argv[i + 5]),
			    atoi(argv[i + 6]), grab, step_ms, 16);
			i += step_ms ? 8 : (grab ? 7 : 6);
		} else if (strcmp(step, "notify") == 0 && left >= 1) {
			uint32_t status = notify_post(argv[i + 1]);

			printf("anntouch: notification %s: %s\n", argv[i + 1], status == NOTIFY_STATUS_OK ? "posted" : "FAILED");
			i += 1;
		} else if (strcmp(step, "clock") == 0) {
			static const useconds_t lengths[] = { 1000, 16000, 100000 };
			mach_timebase_info_data_t timebase;

			mach_timebase_info(&timebase);
			for (unsigned k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
				uint64_t start = mach_absolute_time(), worst = 0, total;

				for (int n = 0; n < 20; n++) {
					uint64_t before = mach_absolute_time(), took;

					usleep(lengths[k]);
					took = mach_absolute_time() - before;
					worst = took > worst ? took : worst;
				}
				total = (mach_absolute_time() - start) * timebase.numer / timebase.denom / 1000;
				printf("anntouch: 20 sleeps of %u us took %llu us (the longest %llu us)\n", lengths[k],
				    (unsigned long long)total, (unsigned long long)(worst * timebase.numer / timebase.denom / 1000));
			}
		} else if (strcmp(step, "read") == 0) {
			struct annibale_touch t;

			while (read(device, &t, sizeof(t)) == (ssize_t)sizeof(t)) {
				if (t.type >= ANNIBALE_BUTTON_DOWN) {
					printf("anntouch: button %u %s\n", t.finger, t.type == ANNIBALE_BUTTON_DOWN ? "down" : "up");
					continue;
				}
				printf("anntouch: %s finger %u at %.3f %.3f\n", t.type == ANNIBALE_TOUCH_DOWN ? "down" :
				    t.type == ANNIBALE_TOUCH_MOVE ? "move" : "up  ", t.finger, t.x / 65535.0, t.y / 65535.0);
			}
			return 0;
		} else {
			fprintf(stderr, "anntouch: bad step \"%s\"\n", step);
			return 2;
		}
		say("anntouch: action %u %s end %llu events\n", action, step, posted - before);
		usleep(50000);
	}
	say("anntouch: all %u actions done, %llu events sent\n", actions, posted);
	return 0;
}
