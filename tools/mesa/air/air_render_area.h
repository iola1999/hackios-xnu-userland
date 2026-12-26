/* Copyright © 2026 Darwin on annibale contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef AIR_RENDER_AREA_H
#define AIR_RENDER_AREA_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Scissor-union GMEM render-area narrowing and tile alignment helpers.
 *
 * Metal render passes carry no explicit renderArea rectangle. When every draw in a pass is
 * bounded by an explicit scissor rectangle and every attachment's load/store actions preserve
 * pixels outside that union (every color attachment loads, any depth or stencil attachment
 * loads or discards its store, no resolves, no MSAA, no yInvert/rotated/RGB2P staging), a
 * tiled GPU can restrict GMEM restore/store/render tiles to the outward-aligned scissor union.
 */

#define RWA_RENDER_AREA_MIN_ALIGN_W 64u
#define RWA_RENDER_AREA_MIN_ALIGN_H 32u

struct rwa_render_area_rect {
   unsigned x;
   unsigned y;
   unsigned width;
   unsigned height;
};

struct rwa_render_area_pass {
   unsigned width;
   unsigned height;
   unsigned color_count;
   unsigned color_bound_mask;       /* bit i: color attachment i is bound */
   unsigned color_load_mask;        /* bit i: color attachment i has MTLLoadActionLoad */
   unsigned color_resolve_mask;     /* bit i: color attachment i has a resolve target */
   unsigned color_special_mask;     /* bit i: yInvert, rotated storage, or RGB2P attachment */
   bool has_depth;
   bool depth_loads;
   bool depth_store_dontcare;
   bool has_stencil;
   bool stencil_loads;
   bool stencil_store_dontcare;
   bool separate_stencil_stores;
   unsigned sample_count;           /* 0 or 1 = single-sample */
   unsigned draw_count;
   bool all_draws_scissored;
   bool has_unbounded_op;           /* tile dispatch, ICB, deferred store/resolve change */
   struct rwa_render_area_rect scissor_union;
};

static inline unsigned
rwa_render_area_gcd(unsigned a, unsigned b)
{
   while (b != 0) {
      unsigned t = a % b;
      a = b;
      b = t;
   }
   return a ? a : 1u;
}

static inline unsigned
rwa_render_area_step(unsigned hw_align, unsigned min_align)
{
   if (hw_align <= 1u)
      return min_align;
   /* Combine hardware tile alignment (for example Adreno 830's 3-slice 96 px width) with the
    * minimum narrowed alignment (64x32) via LCM so both hardware bin boundaries and UBWC
    * macrotile rules are satisfied simultaneously. */
   unsigned g = rwa_render_area_gcd(hw_align, min_align);
   uint64_t lcm = ((uint64_t)hw_align / g) * min_align;
   return lcm > 4096u ? hw_align : (unsigned)lcm;
}

static inline bool
rwa_render_area_pass_eligible(const struct rwa_render_area_pass *p)
{
   if (!p || p->width == 0 || p->height == 0)
      return false;
   if (p->sample_count > 1u)
      return false;
   if (p->draw_count == 0 || !p->all_draws_scissored || p->has_unbounded_op)
      return false;
   if (p->scissor_union.width == 0 || p->scissor_union.height == 0)
      return false;
   if (p->color_bound_mask == 0 && !p->has_depth && !p->has_stencil)
      return false;
   if (p->color_resolve_mask != 0 || p->color_special_mask != 0)
      return false;
   if ((p->color_bound_mask & ~p->color_load_mask) != 0)
      return false;
   if (p->has_depth && !p->depth_loads && !p->depth_store_dontcare)
      return false;
   if (p->has_stencil && !p->stencil_loads && !p->stencil_store_dontcare)
      return false;
   if (p->separate_stencil_stores)
      return false;
   return true;
}

/*
 * Expand `hint` outward to multiples of the narrowed tile step (at least 64x32, composed with
 * hw_align_w/h via LCM) and clamp to [0, fb_width] x [0, fb_height]. Returns false if the
 * clamped hint is empty or covers the full framebuffer (no narrowing gained).
 */
static inline bool
rwa_render_area_align(struct rwa_render_area_rect hint, unsigned fb_width, unsigned fb_height,
                      unsigned hw_align_w, unsigned hw_align_h,
                      struct rwa_render_area_rect *out)
{
   if (!out || fb_width == 0 || fb_height == 0 || hint.width == 0 || hint.height == 0)
      return false;
   if (hint.x >= fb_width || hint.y >= fb_height)
      return false;

   uint64_t x0 = hint.x;
   uint64_t y0 = hint.y;
   uint64_t x1 = x0 + hint.width;
   uint64_t y1 = y0 + hint.height;
   if (x1 > fb_width)
      x1 = fb_width;
   if (y1 > fb_height)
      y1 = fb_height;
   if (x1 <= x0 || y1 <= y0)
      return false;

   unsigned gx = rwa_render_area_step(hw_align_w, RWA_RENDER_AREA_MIN_ALIGN_W);
   unsigned gy = rwa_render_area_step(hw_align_h, RWA_RENDER_AREA_MIN_ALIGN_H);

   uint64_t ax0 = x0 - (x0 % gx);
   uint64_t ay0 = y0 - (y0 % gy);
   uint64_t ax1 = ((x1 + gx - 1u) / gx) * gx;
   uint64_t ay1 = ((y1 + gy - 1u) / gy) * gy;
   if (ax1 > fb_width)
      ax1 = fb_width;
   if (ay1 > fb_height)
      ay1 = fb_height;

   out->x = (unsigned)ax0;
   out->y = (unsigned)ay0;
   out->width = (unsigned)(ax1 - ax0);
   out->height = (unsigned)(ay1 - ay0);

   return !(out->x == 0 && out->y == 0 && out->width == fb_width && out->height == fb_height);
}

static inline bool
rwa_render_area_narrow(const struct rwa_render_area_pass *p,
                       unsigned hw_align_w, unsigned hw_align_h,
                       struct rwa_render_area_rect *out)
{
   if (!rwa_render_area_pass_eligible(p))
      return false;
   return rwa_render_area_align(p->scissor_union, p->width, p->height,
                                hw_align_w, hw_align_h, out);
}

#endif /* AIR_RENDER_AREA_H */
