#!/usr/bin/env python3
"""Host ASan+UBSan tests for camera_isp.c AE convergence, ADRC damping, readback gating, and whole lamp flashes."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SERVICES = ROOT / "userland/src/services"

HARNESS = r"""
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "camera_isp.h"

static struct annibale_camera_frame make_back_frame(uint32_t lines, uint32_t gain, uint32_t fll)
{
    struct annibale_camera_frame f;
    memset(&f, 0, sizeof(f));
    f.width = 2560;
    f.height = 1920;
    f.stride = 3200;
    f.black = 64;
    f.exposure_lines = lines;
    f.line_ns = 5333;
    f.gain = gain;
    f.gain_unity = 256;
    f.gain_max = 4096;
    f.frame_lines = fll;
    f.frame_lines_min = 6250;
    f.frame_lines_max = 12500;
    f.margin = 32;
    return f;
}

static struct annibale_camera_frame make_front_frame(uint32_t lines, uint32_t gain, uint32_t fll)
{
    struct annibale_camera_frame f = make_back_frame(lines, gain, fll);
    f.width = 2592;
    f.height = 1458;
    f.stride = 3240;
    f.line_ns = 10000;
    f.gain_max = 4088;
    f.frame_lines_min = 3333;
    f.frame_lines_max = 6666;
    f.margin = 4;
    return f;
}

struct camera {
    struct isp isp;
    struct annibale_camera_frame shown[3];      /* a command is in the pixels two frames on */
    unsigned commands, line_changes;
    double level;                               /* of the last frame, with digital gain */
};

static void start(struct camera *c, bool front, uint32_t mains_hz)
{
    memset(c, 0, sizeof(*c));
    isp_init(&c->isp);
    c->isp.mains_hz = mains_hz;
    for (int i = 0; i < 3; i++)         /* the kernel's defaults: the whole frame */
        c->shown[i] = front ? make_front_frame(3329, 1024, 3333) : make_back_frame(6218, 256, 6250);
}

/* One frame of a scene that gives LIGHT 10-bit steps in a millisecond at gain 1. */
static void frame(struct camera *c, double light)
{
    struct annibale_camera_frame f = c->shown[2];
    struct annibale_camera_command cmd;
    struct isp_stats st;
    memset(&st, 0, sizeof(st));
    st.key = light * f.exposure_lines * f.line_ns / 1e6 * f.gain / f.gain_unity;
    st.key = st.key > 959 ? 959 : st.key;
    st.bright = st.key * 1.4 > 959 ? 959 : st.key * 1.4;
    c->shown[2] = c->shown[1];
    c->shown[1] = c->shown[0];
    if (isp_ae(&c->isp, &f, &st, &cmd)) {
        /* as cam_native_exposure_set(): nothing AE asks for may be clamped there */
        uint32_t fll = cmd.c > f.frame_lines_min ? cmd.c : f.frame_lines_min;
        assert(fll <= f.frame_lines_max && cmd.a >= 4 && cmd.a <= fll - f.margin);
        assert(cmd.b >= f.gain_unity && cmd.b <= f.gain_max);
        c->commands++;
        c->line_changes += cmd.a != c->shown[0].exposure_lines;
        c->shown[0].exposure_lines = cmd.a;
        c->shown[0].gain = cmd.b;
        c->shown[0].frame_lines = fll;
    }
    c->level = st.key * c->isp.digital;
}

/* How much the rows differ under a lamp that goes all but dark between its flashes. */
static double stripes(const struct annibale_camera_frame *f, uint32_t mains_hz)
{
    double x = M_PI * 2 * mains_hz * f->exposure_lines * f->line_ns / 1e9;
    return fabs(sin(x) / x);
}

/* The frame's length that AE chose before it kept to whole flashes. */
static uint32_t length_before(const struct annibale_camera_frame *f, double want)
{
    uint32_t fast = f->frame_lines_min - f->margin, longest = 2 * f->frame_lines_min - f->margin;
    double lines = want / 16;
    return want <= fast * 16.0 ? f->frame_lines_min : (lines > longest ? longest : lines < fast ? fast : (uint32_t)lines) + f->margin;
}

static void check_flashes(bool front, uint32_t mains_hz)
{
    struct camera c;
    double flash_ms = 500.0 / mains_hz, worst = 0;
    unsigned shorter = 0, whole = 0, longer = 0;

    /* from sunlight to a dark room, and back in steps of a few percent */
    start(&c, front, mains_hz);
    for (int turn = 0; turn < 2; turn++) {
        for (double e = 0; e <= 13; e += 0.05) {
            double light = 400 * exp2(turn ? e - 13 : -e);
            for (int i = 0; i < 40; i++)
                frame(&c, light);
            const struct annibale_camera_frame *f = &c.shown[2];
            double ms = f->exposure_lines * (double)f->line_ns / 1e6;
            double want = (double)f->exposure_lines * f->gain / f->gain_unity * c.isp.digital;
            assert(!memcmp(&c.shown[0], f, sizeof(*f)));                /* settled */
            /* 0.18 of white, within what AE leaves alone (6 %), as far as gains and exposures go */
            if (c.isp.digital < 4 && ms > 0.1)
                assert(c.level > 0.18 * 959 * 0.94 && c.level < 0.18 * 959 * 1.07);
            if (ms < flash_ms * 0.99) {
                shorter++;
                /* daylight: any exposure, and gain for no more than the fraction of a line */
                assert(f->gain <= f->gain_unity * (1 + 1.0 / f->exposure_lines) + 1);
            } else {
                double s = stripes(f, mains_hz);
                worst = s > worst ? s : worst;
                whole++;
                assert(s < 0.011);
            }
            longer += f->frame_lines > f->frame_lines_min;
            assert(f->frame_lines <= length_before(f, want));           /* no fewer frames a second */
        }
    }
    printf("%s camera, %u Hz: %u scenes below one flash, %u of whole flashes, %u of them in longer frames, stripes at most %.2f%%\n",
        front ? "front" : "back", mains_hz, shorter, whole, longer, worst * 100);
    assert(shorter > 50 && whole > 150 && longer > 20);

    /* light that wavers by 4 % either way where one more flash comes to fit, or the frame gets longer: once at most */
    for (double at = 0.9 * flash_ms; at < 60 * 16; at *= 1.013) {
        start(&c, front, mains_hz);
        for (int i = 0; i < 60; i++)
            frame(&c, 0.18 * 959 / at);
        c.line_changes = 0;
        for (int i = 0; i < 600; i++)
            frame(&c, 0.18 * 959 / at * (1 + 0.04 * sin(i / 9.0)));
        if (c.shown[0].exposure_lines * (double)c.shown[0].line_ns / 1e6 > flash_ms * 1.02)
            assert(c.line_changes <= 1);
    }

    /* the slider: each stop of bias is a stop of level */
    for (int ev = -2; ev <= 2; ev++) {
        start(&c, front, mains_hz);
        c.isp.bias = exp2(ev);
        for (int i = 0; i < 60; i++)
            frame(&c, 6);
        double target = 0.18 * 959 * exp2(ev);
        if (target * 1.4 < 0.9 * 959)
            assert(c.level > target * 0.94 && c.level < target * 1.07);
        assert(stripes(&c.shown[2], mains_hz) < 0.011 || c.shown[2].exposure_lines * (double)c.shown[2].line_ns / 1e6 < flash_ms);
    }
}

int main(void)
{
    struct isp isp;
    struct annibale_camera_command cmd;
    struct isp_stats st;

    /* 1. Large bright-to-target jump (>2 EV) uses 0.85 adaptive damping and converges monotonically. */
    isp_init(&isp);
    double scene_light = 0.05; /* bright outdoor scene: initial level ~1243 >> target ~173 */
    uint32_t lines = 6218, gain = 1024, fll = 6250;
    bool first_step_checked = false;
    int steps = 0;
    for (int iter = 0; iter < 12; iter++) {
        struct annibale_camera_frame f = make_back_frame(lines, gain, fll);
        double level = scene_light * (double)lines * gain / 256.0;
        memset(&st, 0, sizeof(st));
        st.key = level;
        st.bright = level * 1.4;
        if (!isp_ae(&isp, &f, &st, &cmd)) {
            break;
        }
        if (!first_step_checked) {
            /* With ratio=0.25 and damp=0.85, new exposure is ~0.308x of old (faster than 0.7 -> 0.379x). */
            double old_ev = (double)lines * gain / 256.0;
            double new_ev = (double)cmd.a * cmd.b / 256.0;
            assert(new_ev < old_ev * 0.34);
            first_step_checked = true;
        }
        /* Simulate 2-frame readback lag: pending returns false while frame still has old exposure. */
        assert(isp_ae_pending(&isp, &f));
        assert(!isp_ae(&isp, &f, &st, &cmd));
        lines = cmd.a;
        gain = cmd.b;
        fll = cmd.c ? cmd.c : 6250;
        steps++;
    }
    assert(first_step_checked && steps > 0 && steps <= 5);

    /* 2. Backlit highlight scene: ADRC drc ramps smoothly via EMA instead of jumping to 2.0 in 1 frame. */
    isp_init(&isp);
    struct annibale_camera_frame bf = make_back_frame(3000, 256, 6250);
    memset(&st, 0, sizeof(st));
    st.key = 60.0;
    st.bright = 920.0;
    float drc0 = isp.drc;
    assert(isp_ae(&isp, &bf, &st, &cmd));
    float drc1 = isp.drc;
    assert(drc1 > drc0 && drc1 < 1.35f); /* smoothed EMA step, not instant jump to 2.0 */
    for (int i = 0; i < 20; i++) {
        isp.ae_wait = 0;
        (void)isp_ae(&isp, &bf, &st, &cmd);
    }
    assert(isp.drc >= 1.90f && isp.drc <= 2.01f);

    /* 3. Extreme dark scene: ramps analog gain -> frame_lines extension -> digital gain <= 4x. */
    isp_init(&isp);
    struct annibale_camera_frame df = make_back_frame(6218, 4096, 6250);
    memset(&st, 0, sizeof(st));
    st.key = 10.0;
    st.bright = 20.0;
    assert(isp_ae(&isp, &df, &st, &cmd));
    assert(cmd.c > 6250 && cmd.c <= 12500);
    assert(cmd.b == 4096);
    assert(isp.digital >= 1.0f && isp.digital <= 4.0f);

    /* 4. A frame's whole length at the right level already: corrected once, to three flashes, and left. */
    for (int front = 0; front < 2; front++) {
        struct camera c;
        start(&c, front, 50);
        double light = 0.18 * 959 / (front ? 33.29 * 4 : 33.16);
        assert(stripes(&c.shown[2], 50) > 0.07);
        for (int i = 0; i < 100; i++)
            frame(&c, light);
        assert(c.commands == 1 && c.shown[2].exposure_lines == (front ? 3000u : 5625u));
        assert(c.level > 0.18 * 959 * 0.98 && c.level < 0.18 * 959 * 1.02);
        /* at 60 Hz that length is four flashes: nothing to correct */
        start(&c, front, 60);
        for (int i = 0; i < 100; i++)
            frame(&c, light);
        assert(c.commands == 0);
    }

    /* 5. Every scene, both cameras, both mains. */
    for (int front = 0; front < 2; front++) {
        check_flashes(front, 50);
        check_flashes(front, 60);
    }
    assert(isp_mains_hz("CN") == 50 && isp_mains_hz("US") == 60 && isp_mains_hz("TW") == 60 && isp_mains_hz("VI") == 60);
    assert(isp_mains_hz("JP") == 50 && isp_mains_hz(NULL) == 50 && isp_mains_hz("") == 50 && isp_mains_hz("SS") == 50);

    puts("camera_isp AE convergence and ADRC damping checks passed");
    return 0;
}
"""


class CameraIspAeTest(unittest.TestCase):
    def test_ae_convergence_and_adrc(self):
        with tempfile.TemporaryDirectory(prefix="camera-isp-ae-") as tmp:
            d = Path(tmp)
            (d / "harness.c").write_text(HARNESS)
            binary = d / "camera_isp_ae_test"
            subprocess.run([
                "xcrun", "--sdk", "macosx", "clang", "-O1", "-Wall", "-Wextra", "-Werror",
                "-fblocks", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-I", str(SERVICES),
                str(SERVICES / "camera_isp.c"), str(d / "harness.c"),
                "-lm", "-o", str(binary),
            ], check=True)
            res = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("passed", res.stdout)
            print(res.stdout, end="")


if __name__ == "__main__":
    unittest.main(verbosity=2)
