#!/usr/bin/env python3
"""Host ASan+UBSan unit test for air_metal_clear.inc resolve format compatibility,
fbfetch DontCare zero-clear, and rwa_texture_copy_stencil() (separate Depth32Float + Stencil8).
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import tempfile

AIR_DIR = pathlib.Path(__file__).resolve().parents[1] / "air"
CLEAR_INC = AIR_DIR / "air_metal_clear.inc"


def cut_func(src: str, sig_re: str) -> str:
    m = re.search(sig_re, src, re.M)
    assert m, f"pattern not found: {sig_re}"
    i = src.index("{", m.end() - 1)
    depth = 0
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start() : i + 1]
        i += 1
    raise AssertionError(f"unterminated function for {sig_re}")


HARNESS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define RWA_LOCKED do { } while (0)
#define RWA_MAX_COLOR_ATTACHMENTS 8
#define PIPE_CLEAR_COLOR0 (1u << 2)
#define PIPE_MASK_S 0x20u
#define PIPE_TEX_FILTER_NEAREST 0

enum pipe_format {
   PIPE_FORMAT_B8G8R8A8_UNORM = 1,
   PIPE_FORMAT_R8G8B8A8_UNORM = 2,
   PIPE_FORMAT_B8G8R8A8_SRGB = 3,
   PIPE_FORMAT_R8G8B8A8_SRGB = 4,
   PIPE_FORMAT_R16G16B16A16_FLOAT = 5,
   PIPE_FORMAT_R8_UNORM = 6,
   PIPE_FORMAT_Z32_FLOAT_S8X24_UINT = 7,
   PIPE_FORMAT_Z32_FLOAT = 8,
};

union pipe_color_union {
   float f[4];
   unsigned ui[4];
};

struct pipe_box {
   int x, y, z, width, height, depth;
};

struct pipe_resource {
   enum pipe_format format;
   unsigned nr_samples;
};

struct pipe_blit_info {
   struct {
      struct pipe_resource *resource;
      unsigned level;
      enum pipe_format format;
      struct pipe_box box;
   } src, dst;
   unsigned mask;
   unsigned filter;
};

struct clear_rec {
   unsigned buffers;
   unsigned mask;
   union pipe_color_union color;
};

static struct clear_rec g_clears[8];
static unsigned g_clear_count;
static struct pipe_blit_info g_last_blit;
static unsigned g_blit_count;
static unsigned g_written_count;
static struct rwa_texture *g_last_written;
static bool g_fail_backing;

struct pipe_context {
   void (*clear)(struct pipe_context *, unsigned, unsigned, unsigned, void *,
                 const union pipe_color_union *, double, unsigned);
   void (*blit)(struct pipe_context *, const struct pipe_blit_info *);
};

static void
mock_clear(struct pipe_context *pipe, unsigned buffers, unsigned mask, unsigned smask,
           void *scissor, const union pipe_color_union *color, double d, unsigned s)
{
   (void)pipe; (void)smask; (void)scissor; (void)d; (void)s;
   assert(g_clear_count < 8);
   g_clears[g_clear_count++] = (struct clear_rec){
      .buffers = buffers, .mask = mask, .color = *color
   };
}

static void
mock_blit(struct pipe_context *pipe, const struct pipe_blit_info *info)
{
   (void)pipe;
   g_last_blit = *info;
   g_blit_count++;
}

struct rwa_device {
   struct pipe_context *pipe;
};

struct rwa_texture_shape {
   unsigned pixel_format;
   unsigned width, height;
};

struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct rwa_texture_shape shape;
   unsigned first_level, first_layer;
   const char *format_name;
};

struct rwa_draw {
   struct rwa_texture *const *color;
   unsigned color_count;
};

static void say(char *why, size_t sz, const char *fmt, ...) {
   if (!why || !sz) return;
   va_list ap; va_start(ap, fmt);
   vsnprintf(why, sz, fmt, ap);
   va_end(ap);
}

static void rwa_deferred_drain_locked(struct rwa_device *d) { (void)d; }
static bool rgb2p_full(unsigned fmt) { return fmt == 542; }
static bool rgb2p_format(unsigned fmt) { return fmt == 540 || fmt == 542; }
static unsigned rgb2p_clear_code(unsigned fmt, float v) { (void)fmt; return v == 0.0f ? 0x180u : 0x3ffu; }

static bool format_has_stencil(enum pipe_format f) {
   return f == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
}

static bool texture_require_backing(struct rwa_texture *t, const char *what, char *why, size_t sz) {
   if (g_fail_backing) {
      say(why, sz, "%s has no backing", what);
      return false;
   }
   return t != NULL && t->res != NULL;
}

static void texture_written(struct rwa_texture *t) {
   g_written_count++;
   g_last_written = t;
}

__FUNCS__

int
main(void)
{
   /* 1. resolve_formats_compatible */
   assert(resolve_formats_compatible(PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM));
   assert(resolve_formats_compatible(PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM));
   assert(resolve_formats_compatible(PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_R8G8B8A8_UNORM));
   assert(resolve_formats_compatible(PIPE_FORMAT_R8G8B8A8_SRGB, PIPE_FORMAT_B8G8R8A8_SRGB));
   assert(resolve_formats_compatible(PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_FORMAT_R8G8B8A8_SRGB));
   assert(!resolve_formats_compatible(PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_B8G8R8A8_SRGB));
   assert(!resolve_formats_compatible(PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_R16G16B16A16_FLOAT));
   assert(!resolve_formats_compatible(PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM));

   /* 2. clear_fbfetch_dontcare_attachments */
   struct pipe_context pipe = { .clear = mock_clear, .blit = mock_blit };
   struct rwa_device dev = { .pipe = &pipe };
   struct rwa_texture c0 = { .shape.pixel_format = 80 };
   struct rwa_texture c1 = { .shape.pixel_format = 115 };
   struct rwa_texture c2 = { .shape.pixel_format = 542 };
   struct rwa_texture *colors[3] = { &c0, &c1, &c2 };
   struct rwa_draw d = { .color = colors, .color_count = 3 };

   g_clear_count = 0;
   clear_fbfetch_dontcare_attachments(&pipe, &d, 0x6u);
   assert(g_clear_count == 2);
   assert(g_clears[0].buffers == (PIPE_CLEAR_COLOR0 << 1) && g_clears[0].mask == 0xf0u);
   assert(g_clears[0].color.f[0] == 0.0f && g_clears[0].color.f[3] == 0.0f);
   assert(g_clears[1].buffers == (PIPE_CLEAR_COLOR0 << 2) && g_clears[1].mask == 0xf00u);
   assert(g_clears[1].color.f[0] == 0.0f && g_clears[1].color.f[3] == 1.0f);

   /* 3. rwa_texture_copy_stencil: valid copy, clamping, same-resource no-op, errors */
   struct pipe_resource zres = { .format = PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, .nr_samples = 1 };
   struct pipe_resource sres = { .format = PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, .nr_samples = 1 };
   struct rwa_texture depth = {
      .device = &dev, .res = &zres, .shape = { 252, 640, 480 },
      .first_level = 1, .first_layer = 2, .format_name = "Depth32Float"
   };
   struct rwa_texture stencil = {
      .device = &dev, .res = &sres, .shape = { 253, 800, 320 },
      .first_level = 0, .first_layer = 1, .format_name = "Stencil8"
   };
   char why[256] = { 0 };
   g_blit_count = 0;
   g_written_count = 0;
   assert(rwa_texture_copy_stencil(&stencil, &depth, why, sizeof(why)) == 0);
   assert(g_blit_count == 1 && g_written_count == 1 && g_last_written == &depth);
   assert(g_last_blit.mask == PIPE_MASK_S && g_last_blit.filter == PIPE_TEX_FILTER_NEAREST);
   assert(g_last_blit.src.resource == &sres && g_last_blit.dst.resource == &zres);
   assert(g_last_blit.src.level == 0 && g_last_blit.src.box.z == 1);
   assert(g_last_blit.dst.level == 1 && g_last_blit.dst.box.z == 2);
   assert(g_last_blit.src.box.width == 640 && g_last_blit.src.box.height == 320);

   /* Same resource/level/layer is a no-op */
   assert(rwa_texture_copy_stencil(&depth, &depth, why, sizeof(why)) == 0);
   assert(g_blit_count == 1);

   /* Error cases */
   assert(rwa_texture_copy_stencil(NULL, &depth, why, sizeof(why)) == -1);
   struct rwa_device dev2 = { .pipe = &pipe };
   struct rwa_texture other_dev = depth;
   other_dev.device = &dev2;
   assert(rwa_texture_copy_stencil(&other_dev, &depth, why, sizeof(why)) == -1);

   struct pipe_resource no_stencil_res = { .format = PIPE_FORMAT_Z32_FLOAT, .nr_samples = 1 };
   struct rwa_texture no_stencil = depth;
   no_stencil.res = &no_stencil_res;
   assert(rwa_texture_copy_stencil(&no_stencil, &depth, why, sizeof(why)) == -1);

   struct pipe_resource ms4_res = { .format = PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, .nr_samples = 4 };
   struct rwa_texture ms4 = depth;
   ms4.res = &ms4_res;
   assert(rwa_texture_copy_stencil(&ms4, &depth, why, sizeof(why)) == -1);

   g_fail_backing = true;
   assert(rwa_texture_copy_stencil(&stencil, &depth, why, sizeof(why)) == -1);
   g_fail_backing = false;

   puts("test-air-resolve-stencil: PASS");
   return 0;
}
"""


def main() -> int:
    src = CLEAR_INC.read_text()
    funcs = "\n\n".join([
        cut_func(src, r"static bool\nresolve_formats_compatible\("),
        cut_func(src, r"static void\nclear_fbfetch_dontcare_attachments\("),
        cut_func(src, r"int\nrwa_texture_copy_stencil\("),
    ])
    code = HARNESS.replace("__FUNCS__", funcs)
    with tempfile.TemporaryDirectory(prefix="air-resolve-stencil-") as td:
        tmp = pathlib.Path(td)
        cpath = tmp / "harness.c"
        exe = tmp / "harness"
        cpath.write_text(code)
        subprocess.run(
            [
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                str(cpath), "-o", str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
