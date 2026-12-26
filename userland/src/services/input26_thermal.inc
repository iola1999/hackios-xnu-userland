/*
 * Native Tarc temperature HID service (23G90 V57AP thermalmonitord contract, P10 T2)
 * backed by ANNIBALE_SENSORS_GET_THERMAL_V1 on /dev/annibale-sensors.
 * Part of input26_service.c (which includes this).
 *
 * Design invariants:
 *   - Tarc = max(CPU0, CPU1, GPU) only when all 3 groups are valid and <= 200 ms old.
 *   - Event timestamp is the winning sensor's original peak_at (never refreshed on copyEvent).
 *   - copyEvent refreshes via non-MMIO ioctl and returns NULL on any stale/incomplete snapshot.
 *   - Active dispatch stays off until a client explicitly sets a positive ReportInterval (us),
 *     clamped to max(100 ms, ceil(us/1000) ms) so screen-off idle incurs zero timer wakeups.
 */

#define ANNIBALE_THERMAL_SNAPSHOT_VERSION 1u
#define ANNIBALE_THERMAL_STALE_NS         (200ULL * NSEC_PER_MSEC)
#define ANNIBALE_THERMAL_MIN_INTERVAL_MS  100ULL
#define ANNIBALE_THERMAL_MAX_INTERVAL_US  3600000000LL
#define ANNIBALE_THERMAL_MAX_REG_ATTEMPTS 3u

struct annibale_thermal_snapshot_v1 {
	uint32_t version;
	uint32_t size;
	uint64_t sequence;
	uint64_t captured_at;
	uint64_t peak_at[3];
	int32_t  peak_deci_c[3];
	uint32_t valid_groups;
	uint32_t raw_mask[3];
	uint32_t cached_mask[3];
};
#define ANNIBALE_SENSORS_GET_THERMAL_V1 _IOR('S', 14, struct annibale_thermal_snapshot_v1)

_Static_assert(sizeof(struct annibale_thermal_snapshot_v1) == 88, "thermal snapshot v1 size");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, version) == 0, "thermal version offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, size) == 4, "thermal size offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, sequence) == 8, "thermal sequence offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, captured_at) == 16, "thermal captured_at offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, peak_at) == 24, "thermal peak_at offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, peak_deci_c) == 48, "thermal peak_deci_c offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, valid_groups) == 60, "thermal valid_groups offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, raw_mask) == 64, "thermal raw_mask offset");
_Static_assert(offsetof(struct annibale_thermal_snapshot_v1, cached_mask) == 76, "thermal cached_mask offset");

struct thermal_cache {
	uint64_t sequence;
	uint64_t peak_at[3];
	uint64_t tarc_at;
	int32_t  deci_c;
	bool     valid;
};

static pthread_mutex_t thermal_lock = PTHREAD_MUTEX_INITIALIZER;
static struct thermal_cache cached_thermal;
static uint64_t thermal_last_tarc_at;
static uint64_t thermal_last_dispatched_at;
static uint64_t thermal_last_dispatch_us;
static _Atomic uint64_t thermal_report_interval_ms;
static IOHIDEventSystemClientRef thermal_client;
static IOHIDServiceClientRef thermal_service;
static dispatch_queue_t thermal_queue;
static dispatch_source_t thermal_timer;
static int thermal_fd = -1;
static bool thermal_disabled;
static bool thermal_was_stale;
static bool thermal_first_copy_logged;
static uint32_t thermal_reg_attempts;

static bool
thermal_groups_fresh(const uint64_t peak_at[3], uint64_t now_ticks)
{
	for (unsigned g = 0; g < 3u; g++) {
		if (peak_at[g] == 0 || peak_at[g] > now_ticks) {
			return false;
		}
		if (motion_ticks_to_ns(now_ticks - peak_at[g]) > ANNIBALE_THERMAL_STALE_NS) {
			return false;
		}
	}
	return true;
}

static bool
thermal_select_tarc(const struct annibale_thermal_snapshot_v1 *snap, uint64_t now_ticks,
    int32_t *deci_c_out, uint64_t *tarc_at_out)
{
	unsigned best = 0;
	bool have = false;

	if (snap->version != ANNIBALE_THERMAL_SNAPSHOT_VERSION ||
	    snap->size != sizeof(*snap) ||
	    snap->sequence == 0 ||
	    (snap->valid_groups & 0x7u) != 0x7u ||
	    !thermal_groups_fresh(snap->peak_at, now_ticks)) {
		return false;
	}
	for (unsigned g = 0; g < 3u; g++) {
		bool raw_g = snap->raw_mask[g] != 0;
		bool raw_best = have && snap->raw_mask[best] != 0;

		if (!have ||
		    snap->peak_deci_c[g] > snap->peak_deci_c[best] ||
		    (snap->peak_deci_c[g] == snap->peak_deci_c[best] && raw_g && !raw_best) ||
		    (snap->peak_deci_c[g] == snap->peak_deci_c[best] && raw_g == raw_best &&
		     snap->peak_at[g] > snap->peak_at[best])) {
			best = g;
			have = true;
		}
	}
	*deci_c_out = snap->peak_deci_c[best];
	*tarc_at_out = snap->peak_at[best];
	return true;
}

static IOHIDEventRef
create_thermal_event(uint64_t ts, int32_t deci_c)
{
	IOHIDEventRef event = IOHIDEventCreate(NULL, HID_EVENT_TYPE_TEMPERATURE, ts, 0);
	if (!event) {
		return NULL;
	}
	IOHIDEventSetFloatValue(event, FIELD_TEMPERATURE_LEVEL, (double)deci_c / 10.0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	return event;
}

static void
thermal_invalidate_locked(const char *reason)
{
	bool was_valid = cached_thermal.valid;

	cached_thermal.valid = false;
	if (was_valid && !thermal_was_stale) {
		thermal_was_stale = true;
		say("input26: Tarc invalidated (%s)\n", reason);
	}
}

/* Refresh cached_thermal from /dev/annibale-sensors; registers Tarc on first complete fresh sample. */
static void
poll_thermal(IOHIDEventSystemClientRef client)
{
	struct annibale_thermal_snapshot_v1 snap;
	int fd;
	bool need_register = false;
	IOHIDServiceClientRef svc_to_dispatch = NULL;
	uint64_t dispatch_ts = 0;
	int32_t dispatch_deci_c = 0;

	pthread_mutex_lock(&thermal_lock);
	if (thermal_disabled) {
		pthread_mutex_unlock(&thermal_lock);
		return;
	}
	if (thermal_fd < 0) {
		thermal_fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	}
	fd = thermal_fd;
	pthread_mutex_unlock(&thermal_lock);

	if (fd < 0) {
		return;
	}
	memset(&snap, 0, sizeof(snap));
	if (ioctl(fd, ANNIBALE_SENSORS_GET_THERMAL_V1, &snap) != 0) {
		int err = errno;
		pthread_mutex_lock(&thermal_lock);
		if (err == ENOTTY) {
			thermal_disabled = true;
			thermal_invalidate_locked("ENOTTY");
			if (thermal_fd >= 0) {
				close(thermal_fd);
				thermal_fd = -1;
			}
			say("input26: Tarc thermal snapshot disabled by kernel (ENOTTY)\n");
		} else if (err == ENXIO || err == EBADF) {
			if (thermal_fd >= 0) {
				close(thermal_fd);
				thermal_fd = -1;
			}
			thermal_invalidate_locked("device closed");
		} else if (err == EAGAIN) {
			thermal_invalidate_locked("EAGAIN");
		}
		pthread_mutex_unlock(&thermal_lock);
		return;
	}

	uint64_t now_ticks = mach_absolute_time();
	int32_t deci_c = 0;
	uint64_t tarc_at = 0;
	bool fresh = thermal_select_tarc(&snap, now_ticks, &deci_c, &tarc_at);

	pthread_mutex_lock(&thermal_lock);
	if (!fresh) {
		thermal_invalidate_locked("stale or incomplete");
		pthread_mutex_unlock(&thermal_lock);
		return;
	}
	if (tarc_at < thermal_last_tarc_at) {
		/* Hold on timestamp regression across a hotspot switch; wait for a newer sample. */
		pthread_mutex_unlock(&thermal_lock);
		return;
	}
	if (thermal_was_stale) {
		thermal_was_stale = false;
		say("input26: Tarc recovered (%d.%d C)\n", deci_c / 10, (deci_c < 0 ? -deci_c : deci_c) % 10);
	}
	cached_thermal.sequence = snap.sequence;
	for (unsigned g = 0; g < 3u; g++) {
		cached_thermal.peak_at[g] = snap.peak_at[g];
	}
	cached_thermal.tarc_at = tarc_at;
	cached_thermal.deci_c = deci_c;
	cached_thermal.valid = true;
	thermal_last_tarc_at = tarc_at;

	if (thermal_service == NULL && client != NULL && thermal_reg_attempts < ANNIBALE_THERMAL_MAX_REG_ATTEMPTS) {
		thermal_reg_attempts++;
		need_register = true;
	}
	uint64_t interval_ms = atomic_load(&thermal_report_interval_ms);
	if (thermal_service != NULL && interval_ms > 0 && tarc_at > thermal_last_dispatched_at) {
		uint64_t now_us = motion_now_us();
		if (thermal_last_dispatch_us == 0 || now_us - thermal_last_dispatch_us >= interval_ms * 1000ULL) {
			svc_to_dispatch = thermal_service;
			dispatch_ts = tarc_at;
			dispatch_deci_c = deci_c;
		}
	}
	pthread_mutex_unlock(&thermal_lock);

	if (need_register) {
		IOHIDServiceClientRef svc = make_service_ext(client, "Tarc",
		    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_THERMAL, false, false);
		pthread_mutex_lock(&thermal_lock);
		if (svc != NULL) {
			thermal_service = svc;
			say("input26: Tarc service registered (%d.%d C)\n",
			    deci_c / 10, (deci_c < 0 ? -deci_c : deci_c) % 10);
			if (thermal_timer != NULL && atomic_load(&thermal_report_interval_ms) == 0) {
				dispatch_source_cancel(thermal_timer);
				dispatch_release(thermal_timer);
				thermal_timer = NULL;
			}
		} else {
			say("input26: Tarc registration attempt %u failed\n", thermal_reg_attempts);
		}
		pthread_mutex_unlock(&thermal_lock);
	}
	if (svc_to_dispatch != NULL) {
		IOHIDEventRef ev = create_thermal_event(dispatch_ts, dispatch_deci_c);
		if (ev != NULL) {
			Boolean sent = IOHIDVirtualServiceClientDispatchEvent(svc_to_dispatch, ev);
			CFRelease(ev);
			if (sent) {
				pthread_mutex_lock(&thermal_lock);
				thermal_last_dispatched_at = dispatch_ts;
				thermal_last_dispatch_us = motion_now_us();
				pthread_mutex_unlock(&thermal_lock);
			} else {
				say("input26: Tarc dispatch failed\n");
			}
		}
	}
}

static IOHIDEventRef
thermal_copy_event(uint32_t type)
{
	struct thermal_cache snap;
	bool first_log = false;

	if (type != HID_EVENT_TYPE_TEMPERATURE) {
		return NULL;
	}
	poll_thermal(NULL);
	pthread_mutex_lock(&thermal_lock);
	snap = cached_thermal;
	if (snap.valid && !thermal_first_copy_logged) {
		thermal_first_copy_logged = true;
		first_log = true;
	}
	pthread_mutex_unlock(&thermal_lock);
	if (!snap.valid || !thermal_groups_fresh(snap.peak_at, mach_absolute_time())) {
		return NULL;
	}
	if (first_log) {
		say("input26: Tarc first copyEvent %d.%d C ts=%llu\n",
		    snap.deci_c / 10, (snap.deci_c < 0 ? -snap.deci_c : snap.deci_c) % 10,
		    (unsigned long long)snap.tarc_at);
	}
	return create_thermal_event(snap.tarc_at, snap.deci_c);
}

static void
thermal_arm_timer_locked(uint64_t period_ms)
{
	if (thermal_timer != NULL) {
		dispatch_source_cancel(thermal_timer);
		dispatch_release(thermal_timer);
		thermal_timer = NULL;
	}
	if (period_ms == 0 || thermal_queue == NULL || thermal_disabled) {
		return;
	}
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, thermal_queue);
	if (timer == NULL) {
		return;
	}
	uint64_t ns = period_ms * NSEC_PER_MSEC;
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), ns, 10ULL * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		IOHIDEventSystemClientRef client = NULL;
		pthread_mutex_lock(&thermal_lock);
		client = thermal_client;
		if (thermal_disabled || (thermal_service != NULL && atomic_load(&thermal_report_interval_ms) == 0)) {
			if (thermal_timer != NULL) {
				dispatch_source_cancel(thermal_timer);
				dispatch_release(thermal_timer);
				thermal_timer = NULL;
			}
			pthread_mutex_unlock(&thermal_lock);
			return;
		}
		pthread_mutex_unlock(&thermal_lock);
		poll_thermal(client);
	});
	thermal_timer = timer;
	dispatch_resume(timer);
}

/* Validate and apply ReportInterval (microseconds) for Tarc; rejects non-numbers and negative values. */
static bool
thermal_set_report_interval(CFTypeRef value)
{
	int64_t asked_us = -1;
	double asked_dbl = -1.0;

	if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID()) {
		return false;
	}
	if (CFNumberIsFloatType((CFNumberRef)value)) {
		if (!CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &asked_dbl) ||
		    !(asked_dbl >= 0.0) || asked_dbl > (double)ANNIBALE_THERMAL_MAX_INTERVAL_US) {
			return false;
		}
		asked_us = (int64_t)asked_dbl;
	} else {
		if (!CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &asked_us) ||
		    asked_us < 0 || asked_us > ANNIBALE_THERMAL_MAX_INTERVAL_US) {
			return false;
		}
	}
	uint64_t effective_ms = 0;
	if (asked_us > 0) {
		effective_ms = ((uint64_t)asked_us + 999ULL) / 1000ULL;
		if (effective_ms < ANNIBALE_THERMAL_MIN_INTERVAL_MS) {
			effective_ms = ANNIBALE_THERMAL_MIN_INTERVAL_MS;
		}
	}
	atomic_store(&thermal_report_interval_ms, effective_ms);
	pthread_mutex_lock(&thermal_lock);
	thermal_arm_timer_locked(effective_ms);
	pthread_mutex_unlock(&thermal_lock);
	say("input26: Tarc ReportInterval asked=%lld us -> effective=%llu ms\n",
	    (long long)asked_us, (unsigned long long)effective_ms);
	return true;
}

static void
start_thermal_service(IOHIDEventSystemClientRef client)
{
	pthread_mutex_lock(&thermal_lock);
	thermal_client = client;
	if (thermal_queue == NULL) {
		thermal_queue = dispatch_queue_create("annibale.input.thermal", DISPATCH_QUEUE_SERIAL);
	}
	pthread_mutex_unlock(&thermal_lock);
	poll_thermal(client);
	pthread_mutex_lock(&thermal_lock);
	if (thermal_service == NULL && !thermal_disabled && thermal_reg_attempts < ANNIBALE_THERMAL_MAX_REG_ATTEMPTS) {
		thermal_arm_timer_locked(250ULL);
	}
	pthread_mutex_unlock(&thermal_lock);
}
