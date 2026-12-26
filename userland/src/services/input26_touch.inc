/*
 * input26: the touch and button samples of the kernel, as HID events. Part of input26_service.c.
 */

/*
 * One frame of the touch screen: the hand, and under it every finger that is down or has just lifted.
 * `mark` is a flag for the event mask of the hand and of this finger, or 0.
 */
static void
send_touch(IOHIDServiceClientRef screen, const struct annibale_touch *t, uint64_t read_at, uint32_t mark)
{
	uint32_t type = t->type;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS) {
		return;
	}
	bool was_active = fingers[f].state >= ANN_FINGER_ACTIVE_INNER;
	bool was_edge = fingers[f].state == ANN_FINGER_ACTIVE_EDGE;
	if (!was_active) {
		if (type == ANNIBALE_TOUCH_MOVE) {
			type = ANNIBALE_TOUCH_DOWN;
		} else if (type != ANNIBALE_TOUCH_DOWN) {
			return;
		}
	}
	uint32_t change = type == ANNIBALE_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
    struct touch_timing timing, *sample = NULL;

    if (touch_latency && latency_samples < 8192) {
        latency_samples++;
        sample = &timing;
        touch_cpu_snapshot(&sample->cpu[0]);
    }
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (type == ANNIBALE_TOUCH_UP) {
		fingers[f].state = ANN_FINGER_IDLE;
	} else if (type == ANNIBALE_TOUCH_DOWN) {
		bool edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
		fingers[f].state = edge ? ANN_FINGER_ACTIVE_EDGE : ANN_FINGER_ACTIVE_INNER;
		was_edge = edge;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].state >= ANN_FINGER_ACTIVE_INNER;
	}

	change |= mark;
	uint32_t hand_change = change;
	if (type != ANNIBALE_TOUCH_MOVE) {
		hand_change |= DIGITIZER_IDENTITY;
	}
	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, hand_change, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, any, any, 0);
	if (!hand) _exit(1);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		bool touching = fingers[i].state >= ANN_FINGER_ACTIVE_INNER;
		bool edge = i == f ? was_edge : fingers[i].state == ANN_FINGER_ACTIVE_EDGE;
		if (!touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    touching ? 1.0 : 0.0, 0, touching, touching, 0);
		if (!finger) _exit(1);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
    Boolean dispatched = dispatch_input_event(screen, hand, sample);
	CFRelease(hand);
    if (sample) {
        bool build_valid = sample->cpu[0].result == KERN_SUCCESS && sample->cpu[1].result == KERN_SUCCESS;
        bool dispatch_valid = sample->cpu[1].result == KERN_SUCCESS && sample->cpu[2].result == KERN_SUCCESS;
        uint64_t query0 = sample->cpu[0].end - sample->cpu[0].begin;
        uint64_t query1 = sample->cpu[1].end - sample->cpu[1].begin;
        uint64_t log_begin = mach_absolute_time();
        /* Keep the tl:i format; sent is the dispatch return, before the last
         * CPU query, event release and diagnostic output. */
        say("tl: i %u posted %llu read %llu sent %llu\n", t->type, micros(t->time), micros(read_at),
            micros(sample->dispatch_end));
        say("tl: split n %u type %u ok %u build_us %llu dispatch_us %llu total_us %llu pre_us %llu "
            "cpu_build_us %lld/%lld cpu_dispatch_us %lld/%lld query_us %llu/%llu/%llu "
            "kr %d/%d/%d log_prev_us %llu\n",
            latency_samples, t->type, dispatched, micros(sample->dispatch_begin - read_at - query0 - query1),
            micros(sample->dispatch_end - sample->dispatch_begin), micros(sample->dispatch_end - read_at),
            micros(sample->cpu[0].begin - read_at),
            build_valid ? sample->cpu[1].user_us - sample->cpu[0].user_us : -1,
            build_valid ? sample->cpu[1].system_us - sample->cpu[0].system_us : -1,
            dispatch_valid ? sample->cpu[2].user_us - sample->cpu[1].user_us : -1,
            dispatch_valid ? sample->cpu[2].system_us - sample->cpu[1].system_us : -1,
            micros(query0), micros(query1),
            micros(sample->cpu[2].end - sample->cpu[2].begin),
            sample->cpu[0].result, sample->cpu[1].result, sample->cpu[2].result,
            micros(latency_log_previous));
        latency_log_previous = mach_absolute_time() - log_begin;
    }
    if (!dispatched) _exit(1);
}

/*
 * A tap on the dark screen: a touch with the tap-to-wake flag on the hand and on the finger, as SpringBoard's
 * SBFTapToWakeGestureRecognizer asks for. It only ever turns the display on, where the side button would
 * turn it off again when a second tap comes before the display is lit. The lift has the flag as well:
 * backboardd ignores every other touch while the backlight is off, and would keep the finger down.
 */
static void
send_wake_tap(IOHIDServiceClientRef screen, const struct annibale_touch *t, uint64_t read_at)
{
	struct annibale_touch tap = *t;

	send_touch(screen, &tap, read_at, DIGITIZER_TAP_TO_WAKE);
	tap.type = ANNIBALE_TOUCH_UP;
	send_touch(screen, &tap, read_at, DIGITIZER_TAP_TO_WAKE);
}

static void
send_button(IOHIDServiceClientRef buttons, const struct annibale_touch *t)
{
	uint32_t usage = t->finger == ANNIBALE_BUTTON_LOCK ? HID_USAGE_POWER : t->finger == ANNIBALE_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == ANNIBALE_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == ANNIBALE_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == ANNIBALE_BUTTON_DOWN, 0);
	if (!event) _exit(1);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	dispatch_input_event(buttons, event, NULL);
	CFRelease(event);
}

/* Reads the touch and button samples until the device fails. */
static int
input_loop(IOHIDServiceClientRef screen, IOHIDServiceClientRef buttons, int device)
{
    struct annibale_touch t;
    unsigned count = 0;

    for (;;) {
        ssize_t bytes = read(device, &t, sizeof(t));
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes != (ssize_t)sizeof(t)) {
            if (bytes < 0) say("input26: read: %s\n", strerror(errno));
            else say("input26: short read %zd, expected %zu\n", bytes, sizeof(t));
            close(device);
            return 1;
        }
		uint64_t read_at = mach_absolute_time();

		if (count++ < 4) {
			say("annibale: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
		}
		int mode_low = touch_mode & 0xff;
		if (t.type == ANNIBALE_TOUCH_FOD_WAKE) {
			/* A display transition can overtake the queued wake request.
			 * Never deliver it as a touch to an already lit display. */
			if (mode_low == ANNIBALE_TOUCH_MODE_TAP) {
				t.type = ANNIBALE_TOUCH_DOWN;
				send_wake_tap(screen, &t, read_at);
			}
			continue;
		}
		if (t.type > ANNIBALE_TOUCH_UP) {
			send_button(buttons, &t);
			continue;
		}
		if (t.finger >= MAX_FINGERS) {
			continue;
		}
		if (mode_low == ANNIBALE_TOUCH_MODE_TAP || mode_low == ANNIBALE_TOUCH_MODE_NONE) {
			for (unsigned i = 0; i < MAX_FINGERS; i++) {
				if (fingers[i].state >= ANN_FINGER_ACTIVE_INNER) {
					fingers[i].state = ANN_FINGER_IDLE;
				}
			}
			if (mode_low == ANNIBALE_TOUCH_MODE_TAP && t.type == ANNIBALE_TOUCH_DOWN) {
				send_wake_tap(screen, &t, read_at);
				fingers[t.finger].state = ANN_FINGER_WAKE_SWALLOWED;
			} else if (t.type == ANNIBALE_TOUCH_UP) {
				fingers[t.finger].state = ANN_FINGER_IDLE;
			}
		} else if (fingers[t.finger].state == ANN_FINGER_WAKE_SWALLOWED && t.type != ANNIBALE_TOUCH_DOWN) {
			if (t.type == ANNIBALE_TOUCH_UP) {
				fingers[t.finger].state = ANN_FINGER_IDLE;
			}
		} else {
			send_touch(screen, &t, read_at, 0);
		}
	}
}
