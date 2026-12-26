#!/usr/bin/env python3
"""Host ASan+UBSan unit test for air_render_area.h (scissor-union GMEM renderArea narrowing).

Verifies:
  1. Tile-alignment step calculation: minimum 64x32 outward alignment composed with hardware
     tile alignment via LCM (including Adreno 830's 96x32 -> 192x32).
  2. Clamping to non-multiple framebuffer extents (1206x2622, 2340x1080) and overflow safety.
  3. Full eligibility matrix: Load color + Clear/DontCare depth/stencil qualifies; Clear color,
     Clear+Store depth or stencil, separate stencil store, resolve, MSAA, yInvert/rotated/RGB2P,
     unscissored draw, zero draws, and unbounded ops all fall back to full framebuffer reach.
"""
from __future__ import annotations

import pathlib
import subprocess
import tempfile

AIR_DIR = pathlib.Path(__file__).resolve().parents[1] / "air"

HARNESS = r"""
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "air_render_area.h"

static struct rwa_render_area_pass
base_pass(void)
{
   struct rwa_render_area_pass p;
   memset(&p, 0, sizeof(p));
   p.width = 1206;
   p.height = 2622;
   p.color_count = 1;
   p.color_bound_mask = 1u;
   p.color_load_mask = 1u;
   p.sample_count = 1;
   p.draw_count = 2;
   p.all_draws_scissored = true;
   p.scissor_union = (struct rwa_render_area_rect){ 200, 300, 120, 80 };
   return p;
}

int
main(void)
{
   /* 1. Alignment step calculation */
   assert(rwa_render_area_step(1, 64) == 64);
   assert(rwa_render_area_step(1, 32) == 32);
   assert(rwa_render_area_step(16, 64) == 64);
   assert(rwa_render_area_step(4, 32) == 32);
   assert(rwa_render_area_step(64, 64) == 64);
   assert(rwa_render_area_step(96, 64) == 192);   /* Adreno 830 3-slice 96 px composed with 64 */
   assert(rwa_render_area_step(32, 32) == 32);
   assert(rwa_render_area_step(128, 64) == 128);

   /* 2. Outward alignment and clamping */
   struct rwa_render_area_rect out = { 0 };
   assert(rwa_render_area_align((struct rwa_render_area_rect){ 36, 40, 20, 24 },
                                128, 128, 1, 1, &out));
   assert(out.x == 0 && out.y == 32 && out.width == 64 && out.height == 32);

   assert(rwa_render_area_align((struct rwa_render_area_rect){ 1155, 1050, 94, 25 },
                                2340, 1080, 64, 16, &out));
   assert(out.x == 1152 && out.y == 1024 && out.width == 128 && out.height == 56);

   /* Adreno 830 (96x32) clamps to non-multiple 1206x2622 edge cleanly */
   assert(rwa_render_area_align((struct rwa_render_area_rect){ 1100, 2590, 90, 30 },
                                1206, 2622, 96, 32, &out));
   assert(out.x == 960 && out.y == 2560 && out.width == 246 && out.height == 62);

   /* Full-screen aligned area returns false (no narrowing) */
   assert(!rwa_render_area_align((struct rwa_render_area_rect){ 0, 0, 128, 128 },
                                 128, 128, 16, 4, &out));
   assert(!rwa_render_area_align((struct rwa_render_area_rect){ 10, 10, 110, 110 },
                                 128, 128, 64, 32, &out));

   /* Out-of-bounds, empty, and overflowing hints return false */
   assert(!rwa_render_area_align((struct rwa_render_area_rect){ 200, 0, 10, 10 },
                                 128, 128, 64, 32, &out));
   assert(!rwa_render_area_align((struct rwa_render_area_rect){ 10, 10, 0, 10 },
                                 128, 128, 64, 32, &out));
   assert(rwa_render_area_align((struct rwa_render_area_rect){ 960, 2500, UINT_MAX, UINT_MAX },
                                1206, 2622, 96, 32, &out));
   assert(out.x == 960 && out.y == 2496 && out.width == 246 && out.height == 126);

   /* 3. Eligibility matrix */
   struct rwa_render_area_pass p = base_pass();
   assert(rwa_render_area_narrow(&p, 96, 32, &out));
   assert(out.x == 192 && out.y == 288 && out.width == 192 && out.height == 96);

   /* Load color + Clear+DontCare depth & stencil qualifies */
   p = base_pass();
   p.has_depth = true;
   p.depth_loads = false;
   p.depth_store_dontcare = true;
   p.has_stencil = true;
   p.stencil_loads = false;
   p.stencil_store_dontcare = true;
   assert(rwa_render_area_narrow(&p, 96, 32, &out));

   /* Clear+Store depth rejected */
   p.depth_store_dontcare = false;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   /* Clear+Store stencil rejected */
   p.depth_store_dontcare = true;
   p.stencil_store_dontcare = false;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   /* Separate stencil store rejected */
   p.stencil_store_dontcare = true;
   p.separate_stencil_stores = true;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   /* Clear color attachment rejected */
   p = base_pass();
   p.color_load_mask = 0u;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   /* Resolve, special staging (yInvert/rotated/RGB2P), MSAA rejected */
   p = base_pass();
   p.color_resolve_mask = 1u;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   p = base_pass();
   p.color_special_mask = 1u;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   p = base_pass();
   p.sample_count = 4;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   /* Unscissored draw, zero draws, unbounded op rejected */
   p = base_pass();
   p.all_draws_scissored = false;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   p = base_pass();
   p.draw_count = 0;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   p = base_pass();
   p.has_unbounded_op = true;
   assert(!rwa_render_area_narrow(&p, 96, 32, &out));

   puts("test-air-render-area: PASS");
   return 0;
}
"""


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="air-render-area-") as td:
        tmp = pathlib.Path(td)
        cpath = tmp / "harness.c"
        exe = tmp / "harness"
        cpath.write_text(HARNESS)
        subprocess.run(
            [
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(AIR_DIR),
                str(cpath), "-o", str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
