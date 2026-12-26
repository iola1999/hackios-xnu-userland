#!/usr/bin/env python3
"""Host ASan+UBSan tests for input26_als_color.h CIE 1931 colorimetry and v3 ABI parity."""
from pathlib import Path
import subprocess
import tempfile

USERLAND_ROOT = Path(__file__).resolve().parents[2]
SERVICES = USERLAND_ROOT / "userland/src/services"
KERNEL_SENSORS_H = USERLAND_ROOT.parent / "hackios-xnu-kernel/xnu/files/bsd/sys/annibale_sensors.h"

CHECK = r'''
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "input26_als_color.h"

static void
assert_near(double actual, double expected, double tol, const char *label)
{
	if (!isfinite(actual) || fabs(actual - expected) > tol) {
		fprintf(stderr, "FAIL %s: actual=%.6f expected=%.6f tol=%.6f\n",
		    label, actual, expected, tol);
		assert(0);
	}
}

static void
test_reference_illuminants(void)
{
	/* Standard CIE reference illuminants (CIE 15:2004 / Kang et al. 2002). */
	struct {
		double cct;
		double x;
		double y;
		double tol;
		const char *name;
	} refs[] = {
		{ 2000.0, 0.52669, 0.41331, 0.0020, "2000K Planckian" },
		{ 2856.0, 0.44758, 0.40745, 0.0010, "2856K CIE Illuminant A" },
		{ 3500.0, 0.40530, 0.39072, 0.0020, "3500K warm halogen" },
		{ 5003.0, 0.34567, 0.35850, 0.0010, "5003K CIE D50" },
		{ 6504.0, 0.31271, 0.32902, 0.0005, "6504K CIE D65" },
		{ 7504.0, 0.29902, 0.31485, 0.0010, "7504K CIE D75" },
		{ 10000.0, 0.27880, 0.29197, 0.0005, "10000K CIE D-series" },
	};

	for (size_t i = 0; i < sizeof(refs) / sizeof(refs[0]); i++) {
		struct input26_cie_xy xy = input26_cct_to_cie_xy(refs[i].cct);
		assert_near(xy.x, refs[i].x, refs[i].tol, refs[i].name);
		assert_near(xy.y, refs[i].y, refs[i].tol, refs[i].name);
	}
}

static void
check_monotonic_range(int t_start, int t_end, int step)
{
	double prev_x = 1.0;
	double prev_zx = 0.0;
	for (int t = t_start; t <= t_end; t += step) {
		struct input26_cie_xy xy = input26_cct_to_cie_xy((double)t);
		assert(isfinite(xy.x) && isfinite(xy.y));
		assert(xy.x > 0.2 && xy.x < 0.65);
		assert(xy.y > 0.2 && xy.y < 0.50);
		assert(xy.x + xy.y < 0.99);
		assert(xy.x < prev_x);
		prev_x = xy.x;

		struct input26_cie_xyz xyz = input26_xy_lux_to_xyz(xy, 500.0);
		assert_near(xyz.y, 500.0, 1e-9, "Y equals lux");
		double sum = xyz.x + xyz.y + xyz.z;
		assert_near(xyz.x / sum, xy.x, 1e-12, "round-trip x");
		assert_near(xyz.y / sum, xy.y, 1e-12, "round-trip y");
		double zx = xyz.z / xyz.x;
		assert(zx > prev_zx);
		prev_zx = zx;
	}
}

static void
test_monotonicity_and_knots(void)
{
	/* Strict monotonicity within both the Planckian locus [1667, 3999] and CIE D-series [4000, 25000]. */
	check_monotonic_range(1667, 3999, 50);
	check_monotonic_range(4000, 25000, 100);

	/* Piecewise continuity across internal knots (2222 K, 7000 K) and bounded 4000 K locus switch. */
	struct input26_cie_xy p_lo = input26_cct_to_cie_xy(2221.9);
	struct input26_cie_xy p_hi = input26_cct_to_cie_xy(2222.1);
	assert(fabs(p_lo.x - p_hi.x) < 1e-4 && fabs(p_lo.y - p_hi.y) < 1e-3);

	struct input26_cie_xy d_lo = input26_cct_to_cie_xy(6999.9);
	struct input26_cie_xy d_hi = input26_cct_to_cie_xy(7000.1);
	assert(fabs(d_lo.x - d_hi.x) < 1e-4 && fabs(d_lo.y - d_hi.y) < 1e-4);

	struct input26_cie_xy s_lo = input26_cct_to_cie_xy(3999.9);
	struct input26_cie_xy s_hi = input26_cct_to_cie_xy(4000.0);
	assert(fabs(s_lo.x - s_hi.x) < 0.005 && fabs(s_lo.y - s_hi.y) < 0.010);
}

static void
test_fallbacks_and_clamps(void)
{
	/* Missing, zero, negative, NaN, and Inf CCT fall back to neutral CIE D65. */
	const double invalid_ccts[] = { 0.0, -1.0, -6500.0, NAN, INFINITY, -INFINITY };
	for (size_t i = 0; i < sizeof(invalid_ccts) / sizeof(invalid_ccts[0]); i++) {
		struct input26_cie_xy xy = input26_cct_to_cie_xy(invalid_ccts[i]);
		assert(xy.x == INPUT26_CIE_D65_X && xy.y == INPUT26_CIE_D65_Y);
	}

	/* Clamping at [1667 K, 25000 K]. */
	struct input26_cie_xy min_xy = input26_cct_to_cie_xy(INPUT26_CCT_MIN_K);
	struct input26_cie_xy low_xy = input26_cct_to_cie_xy(1000.0);
	assert(low_xy.x == min_xy.x && low_xy.y == min_xy.y);

	struct input26_cie_xy max_xy = input26_cct_to_cie_xy(INPUT26_CCT_MAX_K);
	struct input26_cie_xy hi_xy = input26_cct_to_cie_xy(60000.0);
	assert(hi_xy.x == max_xy.x && hi_xy.y == max_xy.y);

	/* Zero, negative, NaN, Inf lux yield (0, 0, 0). */
	const double bad_lux[] = { 0.0, -10.0, NAN, INFINITY, -INFINITY };
	for (size_t i = 0; i < sizeof(bad_lux) / sizeof(bad_lux[0]); i++) {
		struct input26_cie_xyz xyz = input26_cct_lux_to_xyz(5000, bad_lux[i]);
		assert(xyz.x == 0.0 && xyz.y == 0.0 && xyz.z == 0.0);
	}

	/* Degenerate chromaticity guards. */
	struct input26_cie_xyz zero_y = input26_xy_lux_to_xyz((struct input26_cie_xy){ 0.3, 0.0 }, 100.0);
	assert(zero_y.x == 0.0 && zero_y.y == 0.0 && zero_y.z == 0.0);
	struct input26_cie_xyz sum_over = input26_xy_lux_to_xyz((struct input26_cie_xy){ 0.7, 0.5 }, 100.0);
	assert(sum_over.x == 0.0 && sum_over.y == 0.0 && sum_over.z == 0.0);
}

static void
test_env3_helpers_and_abi(void)
{
	assert(sizeof(struct annibale_environment_snapshot_v3) == 168);
	assert(offsetof(struct annibale_environment_snapshot_v3, cct_received_at) == 144);
	assert(offsetof(struct annibale_environment_snapshot_v3, cct_kelvin) == 152);
	assert(offsetof(struct annibale_environment_snapshot_v3, cct_status) == 156);
	assert(offsetof(struct annibale_environment_snapshot_v3, cct_flags) == 160);
	assert(offsetof(struct annibale_environment_snapshot_v3, reserved) == 164);

	assert(input26_env3_active_cct(NULL) == 0);
	struct annibale_environment_snapshot_v3 s;
	memset(&s, 0, sizeof(s));
	assert(input26_env3_active_cct(&s) == 0);
	s.cct_received_at = 100;
	s.cct_kelvin = 4500;
	assert(input26_env3_active_cct(&s) == 0); /* valid bit not set */
	s.v2.valid = ANNIBALE_ENV_VALID_FRONT_CCT;
	assert(input26_env3_active_cct(&s) == 4500);
	s.cct_received_at = 0;
	assert(input26_env3_active_cct(&s) == 0);
}

int main(void)
{
	test_reference_illuminants();
	test_monotonicity_and_knots();
	test_fallbacks_and_clamps();
	test_env3_helpers_and_abi();
	printf("PASS: input26_als_color CIE 1931 Planckian/daylight colorimetry and v3 ABI (ASan+UBSan)\n");
	return 0;
}
'''


def main() -> None:
    if KERNEL_SENSORS_H.exists():
        kh = KERNEL_SENSORS_H.read_text()
        uh = (SERVICES / "input26_als_color.h").read_text()
        for token in (
            "ANNIBALE_ENV_VALID_FRONT_CCT",
            "_IOR('S', 15, struct annibale_environment_snapshot_v3)",
        ):
            assert token in kh and token in uh, f"kernel/userland ABI token mismatch: {token}"

    with tempfile.TemporaryDirectory(prefix="input26-als-color-") as tmp:
        src = Path(tmp) / "color.c"
        exe = src.with_suffix("")
        src.write_text(CHECK)
        subprocess.run(
            [
                "clang",
                "-std=c11",
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                "-I",
                str(SERVICES),
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
