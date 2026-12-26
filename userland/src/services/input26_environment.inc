/* Ambient light and proximity snapshot polling for input26_service.c (which includes this). */

static bool
read_environment(struct annibale_environment_snapshot_v3 *env3, bool als_registered)
{
	static int fd = -1;
	static bool legacy;
	static bool said_v3, said_v2, said_v1;
	struct annibale_environment_snapshot_v2 *env2 = &env3->v2;
	struct annibale_environment_snapshot_v1 *env = &env2->front;
	memset(env3, 0, sizeof(*env3));
	if (fd < 0) {
		fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	}
	if (fd >= 0 && !legacy) {
		if (ioctl(fd, ANNIBALE_SENSORS_GET_ENVIRONMENT_V3, env3) == 0) {
			if (!said_v3) {
				say("input26: environment v3 generation=%llu edges=%u cct=%uK\n",
				    (unsigned long long)env2->generation, env2->edge_count,
				    input26_env3_active_cct(env3));
				said_v3 = true;
			}
			return true;
		}
		if (errno == ENXIO || errno == EBADF) {
			close(fd);
			fd = -1;
			memset(env3, 0, sizeof(*env3));
			return true;
		}
		if (errno != ENOTTY) {
			return false;
		}
		if (ioctl(fd, ANNIBALE_SENSORS_GET_ENVIRONMENT_V2, env2) == 0) {
			if (!said_v2) {
				say("input26: environment v2 fallback generation=%llu edges=%u\n",
				    (unsigned long long)env2->generation, env2->edge_count);
				said_v2 = true;
			}
			return true;
		}
		if (errno == ENXIO || errno == EBADF) {
			close(fd);
			fd = -1;
			memset(env3, 0, sizeof(*env3));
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
			return true;
		}
		if (errno == ENXIO || errno == EBADF) {
			close(fd);
			fd = -1;
			memset(env3, 0, sizeof(*env3));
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
		return true;
	}

	/* A missing sysctl supplies no update for that channel. */
	pthread_mutex_lock(&environment_lock);
	*env3 = cached_environment;
	pthread_mutex_unlock(&environment_lock);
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
	static uint32_t last_als_cct = UINT32_MAX;
	static uint32_t last_prox_near = UINT32_MAX;
	static uint32_t last_prox_generation;
	static uint64_t edge_generation;
	static uint32_t last_edge_sequence;
	static bool edge_have_sequence, edge_generation_seen;
	static IOHIDServiceClientRef als_service;
	struct annibale_environment_snapshot_v3 env3 = { 0 };
	if (!read_environment(&env3, als_service != NULL)) {
		return;
	}
	const struct annibale_environment_snapshot_v2 *env2 = &env3.v2;
	const struct annibale_environment_snapshot_v1 *env = &env2->front;

	pthread_mutex_lock(&environment_lock);
	cached_environment = env3;
	pthread_mutex_unlock(&environment_lock);

	if (!env->als_received_at) {
		last_als_lux = UINT32_MAX;
		last_als_cct = UINT32_MAX;
	} else {
		uint32_t active_cct = input26_env3_active_cct(&env3);
		uint64_t als_ts = (active_cct != 0 && env3.cct_received_at > env->als_received_at) ?
		    env3.cct_received_at : env->als_received_at;
		if (!als_service) {
			als_service = make_service_ext(client, "Annibale ambient light sensor",
			    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_ALS, true, false);
			if (als_service) {
				say("input26: ALS service registered (source_flags=%#x sensor_type=%d)\n",
				    env->sample.source_flags, HID_ALS_SENSOR_TYPE_COLOR);
			}
		}
		if (als_service && (env->sample.als_lux != last_als_lux || active_cct != last_als_cct)) {
			IOHIDEventRef ev = create_als_color_event(als_ts, env->sample.als_lux,
			    env->sample.clear_raw, env->sample.ir_raw, active_cct);
			if (ev) {
				if (IOHIDVirtualServiceClientDispatchEvent(als_service, ev)) {
					if (last_als_lux == UINT32_MAX) {
						say("input26: dispatched initial ALS lux=%u cct=%uK\n",
						    env->sample.als_lux, active_cct);
					}
					last_als_lux = env->sample.als_lux;
					last_als_cct = active_cct;
				}
				CFRelease(ev);
			}
		}
	}

	int mode = atomic_load(&prox_detection_mode);
	uint32_t mode_generation = atomic_load(&prox_mode_generation);
	if (!edge_generation_seen || edge_generation != env2->generation) {
		edge_generation = env2->generation;
		edge_generation_seen = true;
		edge_have_sequence = false;
		if (env2->edge_count) {
			last_edge_sequence = env2->edges[env2->edge_count - 1].sequence;
			edge_have_sequence = true;
		}
	}
	if (mode == 0) {
		/* DetectionMode 0 ends the proximity reports, and the kernel then stops the sensor. The
		 * last delivered state is forgotten, so that the first reading under a later mode is
		 * published even if it is the same. */
		last_prox_near = UINT32_MAX;
		last_prox_generation = mode_generation;
		if (env2->edge_count) {
			edge_generation = env2->generation;
			edge_generation_seen = true;
			last_edge_sequence = env2->edges[env2->edge_count - 1].sequence;
			edge_have_sequence = true;
		}
		return;
	}

	if (prox_service && env2->edge_count) {
		uint32_t first = 0;
		if (edge_have_sequence) {
			while (first < env2->edge_count &&
			    !sequence_after(env2->edges[first].sequence, last_edge_sequence)) {
				first++;
			}
		}
		for (uint32_t i = first; i < env2->edge_count; i++) {
			const struct annibale_environment_edge_v1 *edge = &env2->edges[i];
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
	if (!env->prox_received_at) {
		last_prox_near = UINT32_MAX;
	} else if (prox_service && (env->sample.prox_near != last_prox_near ||
	    mode_generation != last_prox_generation)) {
		if (dispatch_prox_event(prox_service, env->prox_received_at, env->sample.prox_near != 0)) {
			say("input26: dispatched proximity near=%u (mode=%#x)\n", env->sample.prox_near, mode);
			last_prox_near = env->sample.prox_near;
			last_prox_generation = mode_generation;
		}
	}
}
