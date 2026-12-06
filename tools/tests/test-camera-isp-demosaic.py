#!/usr/bin/env python3
"""Check Bayer focus contrast and compare each demosaiced site to scalar interpolation."""

from pathlib import Path
import subprocess
import tempfile


SERVICES = Path(__file__).resolve().parents[2] / "userland/src/services"
HARNESS = r"""
#include <stdio.h>
#include "camera_isp.c"

static int check_focus(void)
{
    enum { WIDTH = 32, HEIGHT = 32, STRIDE = 44 };
    uint8_t raw[HEIGHT][STRIDE];
    struct annibale_camera_frame f = { .width = WIDTH, .height = HEIGHT, .stride = STRIDE, .black = 64 };
    for (unsigned bayer = 0; bayer < 4; bayer++) {
        int colours[4];
        cfa(bayer, colours);
        f.bayer = bayer;
        for (unsigned dark = 0; dark < 2; dark++) {
            memset(raw, 0xa5, sizeof(raw));
            for (unsigned y = 0; y < HEIGHT; y++) {
                for (unsigned x = 0; x < WIDTH; x++) {
                    unsigned lane = x % 4;
                    uint8_t *group = &raw[y][x / 4 * 5];
                    unsigned green = colours[2 * (y % 2) + x % 2] == 1;
                    unsigned value = green ? (dark ? 3 : f.black + 7 + 2 * (x / 2) + 3 * (y / 2)) : 987;
                    group[lane] = value >> 2;
                    group[4] = (group[4] & ~(3u << (2 * lane))) | ((value & 3) << (2 * lane));
                }
            }
            /* A one-cell offset starts on the second pair of lanes in a RAW10 group. */
            for (unsigned start = 0; start <= 1; start++) {
                unsigned blocks = (WIDTH / 2 - start) / 4;
                float level;
                float pos = (float)start / (WIDTH / 2);
                float contrast = isp_sharpness(&f, raw[0], pos, pos, 1, 1, &level);
                double mean = dark ? 0 : 7 + 5 * (start + (blocks * 4 - 1) / 2.0);
                double steps = blocks * (blocks - 1) * (8 * 8 + 12 * 12);
                float expected = mean ? (float)(steps / (blocks * blocks) / (mean * mean)) : 0;
                if (level != (float)mean || contrast != expected) {
                    fprintf(stderr, "focus: Bayer %u, dark %u, start %u, level %g, contrast %g\n",
                            bayer, dark, start, level, contrast);
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int check_plane_expansion(void)
{
    enum { HEIGHT = 7, MAX_STRIDE = 144 };
    uint16_t storage[HEIGHT * MAX_STRIDE / 2], expected[HEIGHT * MAX_STRIDE / 2];
    uint8_t *actual = (uint8_t *)storage;
    for (unsigned width = 1; width <= 65; width++) {
        unsigned stride = 2 * width + 12;
        for (unsigned duplicate = 0; duplicate <= 1; duplicate++) {
            for (unsigned i = 0; i < sizeof(storage); i++)
                actual[i] = (uint8_t)(17 * i + i / stride);
            memcpy(expected, storage, sizeof(storage));
            for (unsigned y = 0; y < HEIGHT; y++) {
                unsigned input_row = duplicate ? y / 2 : y;
                for (unsigned x = 0; x < width; x++)
                    expected[y * stride / 2 + x] = (uint16_t)actual[input_row * stride + x] << 8;
            }
            isp_expand_10bit_plane(actual, stride, width, HEIGHT, duplicate);
            if (memcmp(storage, expected, sizeof(storage))) {
                fprintf(stderr, "plane expansion: width %u, duplicate %u\n", width, duplicate);
                return 1;
            }
        }
    }
    return 0;
}

int main(void)
{
    if (check_focus() || check_plane_expansion())
        return 1;
    struct isp isp;
    isp_init(&isp);
    unsigned rows = 0;
    for (unsigned width = 1; width <= 21; width++) {
        for (unsigned bayer = 0; bayer < 4; bayer++) {
            struct annibale_camera_frame f = { .width = width, .height = 7, .bayer = bayer, .black = 64 };
            int colours[4];
            cfa(bayer, colours);
            for (unsigned configuration = 0; configuration < 4; configuration++) {
                isp.lsc.on = configuration & 1;
                isp.wb[0] = 1.17f;
                isp.wb[2] = 1.31f;
                isp.ccm[0][1] = (configuration & 2) ? -0.17f : 0;
                for (unsigned c = 0; c < 3; c++)
                    for (unsigned y = 0; y < LSC_H; y++)
                        for (unsigned x = 0; x < LSC_W; x++)
                            isp.lsc.gain[c][y][x] = 1.0f + ((x + y * 5 + c * 7) % 19) / 32.0f;
                struct pipe pipeline;
                pipe_init(&isp, &pipeline, f.black);
                for (unsigned y = 0; y < f.height; y++) {
                    int pixels[3][21];
                    const int *lines[3] = { pixels[0], pixels[1], pixels[2] };
                    for (unsigned dy = 0; dy < 3; dy++) {
                        int row = (int)y + (int)dy - 1;
                        row = row < 0 ? 0 : row >= (int)f.height ? (int)f.height - 1 : row;
                        for (unsigned x = 0; x < width; x++)
                            pixels[dy][x] = ((x * 97 + row * 163) ^ (x * row * 5)) & 1023;
                    }
                    uint8_t actual[3 * 21 + 3], expected[sizeof(actual)];
                    memset(actual, 0xa5, sizeof(actual));
                    memset(expected, 0xa5, sizeof(expected));
                    full_line(&isp, &f, lines, y, colours, &pipeline, actual);
                    for (unsigned x = 0; x < width; x++) {
                        float value[3], gain[3] = {1, 1, 1};
                        border_rgb(lines, x, y, width, f.height, colours, value);
                        if (isp.lsc.on)
                            lsc_at(&isp, width > 1 ? (float)x / (width - 1) : 0,
                                   (float)y / (f.height - 1), gain);
                        pixel(&isp, &pipeline, value[0] * gain[0], value[1] * gain[1],
                              value[2] * gain[2], expected + 3 * x);
                    }
                    if (memcmp(actual, expected, sizeof(actual))) {
                        fprintf(stderr, "width %u, row %u, Bayer %u, configuration %u\n",
                                width, y, bayer, configuration);
                        return 1;
                    }
                    rows++;
                }
            }
        }
    }
    printf("%u rows matched\n", rows);
    return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        source, binary = work / "demosaic.c", work / "demosaic"
        source.write_text(HARNESS)
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fblocks",
                        "-I", str(SERVICES), str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
