#ifndef INPUT26_ALS_COLOR_H
#define INPUT26_ALS_COLOR_H

/*
 * Color ambient light sensor (ALS) ABI definitions and CIE 1931 colorimetry
 * conversion for input26-service (REDMI K90 / annibale).
 *
 * 23G90 CoreBrightness contract:
 *   - Built-in color ALS HID service (page 0xFF00, usage 4) advertises
 *     ALSSensorType = 9 (int), Placement = 1 (top/front), Orientation = 1.
 *   - Type-12 ambient light IOHIDEvents carry ColorSpace = 1 (CIE 1931 XYZ)
 *     in field 0xc0006 and tristimulus components (X, Y, Z) in fields
 *     0xc0007..0xc0009 scaled with Y equal to illuminance in lux (field
 *     0xc000b).
 *
 * Chromaticity model:
 *   - Warm range [1667 K, 4000 K): Planckian blackbody locus cubic
 *     approximation (Kang et al., Color Research & Application, 2002).
 *   - Cool range [4000 K, 25000 K]: CIE D-series daylight locus (CIE 15:2004).
 *   - Missing or non-positive CCT (0 K): CIE Standard Illuminant D65
 *     (x = 0.31271, y = 0.32902) so True Tone stays neutral until a front
 *     CCT reading arrives.
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/ioctl.h>

/* 23G90 CoreBrightness color ALS service type and event color space */
#define HID_ALS_SENSOR_TYPE_COLOR       9
#define HID_ALS_COLOR_SPACE_XYZ         1

/* IOHIDEventTypeAmbientLightSensor (12 -> 0xC0000) field selectors */
#define FIELD_ALS_RAW_CH0               0xc0001
#define FIELD_ALS_RAW_CH1               0xc0002
#define FIELD_ALS_BRIGHTNESS_CHANGED    0xc0005
#define FIELD_ALS_COLOR_SPACE           0xc0006
#define FIELD_ALS_COLOR_COMP0           0xc0007
#define FIELD_ALS_COLOR_COMP1           0xc0008
#define FIELD_ALS_COLOR_COMP2           0xc0009
#define FIELD_ALS_ILLUMINANCE           0xc000b

/* Sample source flags of /dev/annibale-sensors (bsd/sys/annibale_sensors.h).
 * The ALS service is registered only while one of these bits is set: the
 * compile-time placeholder carries none of them, so without real hardware data
 * the system never hears of an ambient light sensor and auto-brightness gets no
 * input. INJECTED covers ALS-carrying writes only. */
#define SENSOR_SRC_HW_I2C               0x02
#define SENSOR_SRC_ADSP_SSC             0x04
#define SENSOR_SRC_INJECTED             0x08
#define SENSOR_SRC_ALS_PUBLISH          (SENSOR_SRC_HW_I2C | SENSOR_SRC_ADSP_SSC | SENSOR_SRC_INJECTED)

#define ANNIBALE_ENV_VALID_FRONT_ALS    (1u << 0)
#define ANNIBALE_ENV_VALID_FRONT_IR     (1u << 1)
#define ANNIBALE_ENV_VALID_BACK_RAW     (1u << 2)
#define ANNIBALE_ENV_VALID_FRONT_CCT    (1u << 3)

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
_Static_assert(sizeof(struct annibale_sensor_sample) == 32, "annibale sensor sample size");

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

struct annibale_environment_snapshot_v3 {
	struct annibale_environment_snapshot_v2 v2;
	uint64_t cct_received_at;
	uint32_t cct_kelvin;
	uint32_t cct_status;
	uint32_t cct_flags;
	uint32_t reserved;
};
#define ANNIBALE_SENSORS_GET_ENVIRONMENT_V3 _IOR('S', 15, struct annibale_environment_snapshot_v3)
_Static_assert(sizeof(struct annibale_environment_snapshot_v3) == 168, "environment v3 ABI");

/* CIE 1931 Standard Illuminant D65 neutral chromaticity (6504 K). */
#define INPUT26_CIE_D65_X               0.31271
#define INPUT26_CIE_D65_Y               0.32902

#define INPUT26_CCT_MIN_K               1667.0
#define INPUT26_CCT_PLANCK_MID_K        2222.0
#define INPUT26_CCT_DAYLIGHT_SPLIT_K    4000.0
#define INPUT26_CCT_DAYLIGHT_MID_K      7000.0
#define INPUT26_CCT_MAX_K               25000.0

struct input26_cie_xy {
	double x;
	double y;
};

struct input26_cie_xyz {
	double x;
	double y;
	double z;
};

/*
 * Convert correlated color temperature in Kelvin to CIE 1931 (x, y)
 * chromaticity. Non-positive or non-finite CCT returns neutral D65 daylight;
 * positive values outside [1667 K, 25000 K] are clamped to those bounds.
 */
static inline struct input26_cie_xy
input26_cct_to_cie_xy(double cct_kelvin)
{
	struct input26_cie_xy out = { INPUT26_CIE_D65_X, INPUT26_CIE_D65_Y };

	if (!isfinite(cct_kelvin) || cct_kelvin <= 0.0) {
		return out;
	}
	double T = cct_kelvin;
	if (T < INPUT26_CCT_MIN_K) {
		T = INPUT26_CCT_MIN_K;
	} else if (T > INPUT26_CCT_MAX_K) {
		T = INPUT26_CCT_MAX_K;
	}

	double t = 1000.0 / T;
	double x;
	double y;
	if (T < INPUT26_CCT_DAYLIGHT_SPLIT_K) {
		/* Planckian blackbody locus (Kang et al., 2002). */
		x = ((-0.2661239 * t - 0.2343589) * t + 0.8776956) * t + 0.179910;
		if (T < INPUT26_CCT_PLANCK_MID_K) {
			y = ((-1.1063814 * x - 1.34811020) * x + 2.18555832) * x - 0.20219683;
		} else {
			y = ((-0.9549476 * x - 1.37418593) * x + 2.09137015) * x - 0.16748867;
		}
	} else {
		/* CIE D-series daylight locus (CIE 15:2004). */
		if (T <= INPUT26_CCT_DAYLIGHT_MID_K) {
			x = ((-4.6070 * t + 2.9678) * t + 0.09911) * t + 0.244063;
		} else {
			x = ((-2.0064 * t + 1.9018) * t + 0.24748) * t + 0.237040;
		}
		y = (-3.000 * x + 2.870) * x - 0.275;
	}

	if (!isfinite(x) || !isfinite(y) || y <= 1e-6 || x < 0.0 || x + y >= 1.0) {
		return out;
	}
	out.x = x;
	out.y = y;
	return out;
}

/*
 * Convert CIE 1931 (x, y) chromaticity and illuminance (lux) to CIE 1931 XYZ
 * tristimulus values with Y = lux, matching CoreBrightness color space 1.
 * Zero or non-finite lux produces (0, 0, 0).
 */
static inline struct input26_cie_xyz
input26_xy_lux_to_xyz(struct input26_cie_xy xy, double lux)
{
	struct input26_cie_xyz out = { 0.0, 0.0, 0.0 };

	if (!isfinite(lux) || lux <= 0.0 || !isfinite(xy.x) || !isfinite(xy.y) || xy.y <= 1e-6) {
		return out;
	}
	double inv_y = lux / xy.y;
	out.x = xy.x * inv_y;
	out.y = lux;
	out.z = (1.0 - xy.x - xy.y) * inv_y;
	if (!isfinite(out.x) || !isfinite(out.z) || out.x < 0.0 || out.z < 0.0) {
		out.x = out.y = out.z = 0.0;
	}
	return out;
}

static inline struct input26_cie_xyz
input26_cct_lux_to_xyz(uint32_t cct_kelvin, double lux)
{
	return input26_xy_lux_to_xyz(input26_cct_to_cie_xy((double)cct_kelvin), lux);
}

static inline uint32_t
input26_env3_active_cct(const struct annibale_environment_snapshot_v3 *env3)
{
	if (!env3 || !env3->cct_received_at ||
	    (env3->v2.valid & ANNIBALE_ENV_VALID_FRONT_CCT) == 0 ||
	    env3->cct_kelvin == 0) {
		return 0;
	}
	return env3->cct_kelvin;
}

#endif /* INPUT26_ALS_COLOR_H */
