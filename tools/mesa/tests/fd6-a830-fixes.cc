/* SPDX-License-Identifier: MIT */

/* Host regression cases for rebase-26/0048 (A830 PC_DGEN_RAST_CNTL quirk in
 * Gallium fd6_rasterizer) and rebase-26/0049 (Gallium unpadded linear import
 * sysmem_only flag in fd6_resource).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drm-uapi/drm_fourcc.h"
#include "frontend/winsys_handle.h"

#include "freedreno_context.h"
#include "freedreno_resource.h"
#include "freedreno_screen.h"
#include "a6xx/fd6_blitter.h"
#include "a6xx/fd6_rasterizer.h"
#include "a6xx/fd6_resource.h"

unsigned
fd6_tile_mode_for_format(const struct fd_dev_info *info, enum pipe_format pfmt)
{
   (void)info;
   (void)pfmt;
   return TILE6_3;
}

unsigned
fd6_tile_mode(const struct pipe_resource *tmpl)
{
   (void)tmpl;
   return TILE6_3;
}

/* Minimal standalone stubs so fd6_rasterizer.cc and fd6_resource.cc link
 * without a DRM device or air runtime.
 */
extern "C" {

int fd_mesa_debug = 0;

void rwa_copy_rect_guard(const void *src, long stride, unsigned rows, unsigned len);
void
rwa_copy_rect_guard(const void *src, long stride, unsigned rows, unsigned len)
{
   (void)src;
   (void)stride;
   (void)rows;
   (void)len;
}

static void
stub_ring_destroy(struct fd_ringbuffer *ring)
{
   free(ring->start);
   free(ring);
}

static const struct fd_ringbuffer_funcs stub_ring_funcs = {
   .destroy = stub_ring_destroy,
};

struct fd_ringbuffer *
fd_ringbuffer_new_object(struct fd_pipe *pipe, uint32_t size)
{
   (void)pipe;
   struct fd_ringbuffer *ring = (struct fd_ringbuffer *)calloc(1, sizeof(*ring));
   uint32_t *buf = (uint32_t *)calloc(1, size + 64);
   ring->start = buf;
   ring->cur = buf;
   ring->end = buf + (size + 64) / sizeof(uint32_t);
   ring->size = size;
   ring->flags = _FD_RINGBUFFER_OBJECT;
   ring->funcs = &stub_ring_funcs;
   ring->refcnt = 1;
   return ring;
}

struct fd_ringbuffer *
fd_ringbuffer_sink(void)
{
   abort();
}

uint32_t
fd_bo_size(struct fd_bo *bo)
{
   return bo->size;
}

int
fd_bo_get_metadata(struct fd_bo *bo, void *metadata, uint32_t size)
{
   (void)bo;
   (void)metadata;
   (void)size;
   return -1;
}

struct fd_bo *
_fd_bo_new(struct fd_device *dev, uint32_t size, uint32_t flags)
{
   (void)dev;
   (void)size;
   (void)flags;
   return NULL;
}

void
_fd_bo_set_name(struct fd_bo *bo, const char *fmt, va_list ap)
{
   (void)bo;
   (void)fmt;
   (void)ap;
}

void
fd_resource_uncompress(struct fd_context *ctx, struct fd_resource *rsc, bool linear)
{
   (void)ctx;
   (void)rsc;
   (void)linear;
}

const char *
util_str_tex_target(unsigned value, bool shortened)
{
   (void)value;
   (void)shortened;
   return "2d";
}

} /* extern "C" */

static unsigned failures;

static void
check(const char *name, bool pass)
{
   printf("%s: %s\n", pass ? "PASS" : "FAIL", name);
   failures += !pass;
}

/* Extract the value written to a given 32-bit register inside a single
 * CP_CONTEXT_REG_BUNCH packet emitted by fd_crb.
 */
static bool
find_crb_reg(const struct fd_ringbuffer *ring, uint32_t reg, uint32_t *out)
{
   const uint32_t *p = ring->start;
   const uint32_t *end = ring->cur;
   if (p >= end)
      return false;
   /* Skip CP_CONTEXT_REG_BUNCH type-7 header dword. */
   p++;
   while (p + 1 < end) {
      if (p[0] == reg) {
         *out = p[1];
         return true;
      }
      p += 2;
   }
   return false;
}

/* 0048: A830 emits POLYMODE6_LINES in PC_DGEN_RAST_CNTL for filled triangles,
 * while VPC_RAST_CNTL and GRAS_RAST_CNTL keep POLYMODE6_TRIANGLES; A829 does
 * not remap; PIPE_POLYGON_MODE_POINT keeps POLYMODE6_POINTS on A830.
 */
static void
case_rasterizer_quirk(void)
{
   struct {
      const char *label;
      uint64_t chip_id;
      unsigned fill_front;
      uint32_t expect_vpc;
      uint32_t expect_pc;
      uint32_t expect_gras;
   } cases[] = {
      {"a830-fill", 0xffff44050000ULL, PIPE_POLYGON_MODE_FILL,
       POLYMODE6_TRIANGLES, POLYMODE6_LINES, POLYMODE6_TRIANGLES},
      {"a829-fill", 0x44030a20ULL, PIPE_POLYGON_MODE_FILL,
       POLYMODE6_TRIANGLES, POLYMODE6_TRIANGLES, POLYMODE6_TRIANGLES},
      {"a830-point", 0xffff44050000ULL, PIPE_POLYGON_MODE_POINT,
       POLYMODE6_POINTS, POLYMODE6_POINTS, POLYMODE6_POINTS},
   };

   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      const struct fd_dev_id id = {.chip_id = cases[i].chip_id};
      struct fd_screen *screen = (struct fd_screen *)calloc(1, sizeof(*screen));
      screen->dev_id = &id;
      screen->info = fd_dev_info_raw(&id);

      struct fd_context *ctx = (struct fd_context *)calloc(1, sizeof(*ctx));
      ctx->screen = screen;

      struct pipe_rasterizer_state cso = {};
      cso.fill_front = cases[i].fill_front;
      cso.fill_back = cases[i].fill_front;
      cso.line_width = 1.0f;
      cso.point_size = 1.0f;

      struct fd_ringbuffer *ring =
         __fd6_setup_rasterizer_stateobj<A8XX>(ctx, &cso, false, false);

      uint32_t vpc = ~0u, pc = ~0u, gras = ~0u;
      bool has_vpc = find_crb_reg(ring, VPC_RAST_CNTL(A8XX, POLYMODE6_POINTS).reg, &vpc);
      bool has_pc = find_crb_reg(ring, PC_DGEN_RAST_CNTL(A8XX, POLYMODE6_POINTS).reg, &pc);
      bool has_gras = find_crb_reg(ring, GRAS_RAST_CNTL(A8XX, POLYMODE6_POINTS).reg, &gras);

      printf("%s: vpc=%u pc=%u gras=%u\n", cases[i].label, vpc, pc, gras);
      char msg[96];
      snprintf(msg, sizeof(msg), "%s VPC_RAST_CNTL=%u", cases[i].label, cases[i].expect_vpc);
      check(msg, has_vpc && vpc == cases[i].expect_vpc);
      snprintf(msg, sizeof(msg), "%s PC_DGEN_RAST_CNTL=%u", cases[i].label, cases[i].expect_pc);
      check(msg, has_pc && pc == cases[i].expect_pc);
      snprintf(msg, sizeof(msg), "%s GRAS_RAST_CNTL=%u", cases[i].label, cases[i].expect_gras);
      check(msg, has_gras && gras == cases[i].expect_gras);

      stub_ring_destroy(ring);
      free(ctx);
      free(screen);
   }
}

/* 0049: imported linear textures with height % 4 != 0 must set sysmem_only
 * even when the underlying BO is larger than layout.size (e.g., an MTLBuffer
 * alias or multi-plane IOSurface), while 4-aligned heights keep GMEM eligible.
 */
static void
case_linear_import_sysmem(void)
{
   const struct fd_dev_id id = {.chip_id = 0xffff44050000ULL};
   struct fd_screen *screen = (struct fd_screen *)calloc(1, sizeof(*screen));
   screen->dev_id = &id;
   screen->info = fd_dev_info_raw(&id);
   fd6_resource_screen_init<A8XX>(&screen->base);

   struct {
      const char *label;
      enum pipe_format fmt;
      unsigned width;
      unsigned height;
      unsigned stride;
      uint32_t bo_size;
      bool expect_ok;
      bool expect_sysmem;
   } cases[] = {
      /* 45x42 RGBA8888 inside a 1 MiB BO: layout.size (44*256=11264) < bo_size,
       * yet height 42 has no 4-row vertical padding in the caller's buffer.
       */
      {"odd-height-in-large-bo", PIPE_FORMAT_R8G8B8A8_UNORM, 45, 42, 256,
       1024 * 1024, true, true},
      /* 64x64 RGBA8888 inside a 1 MiB BO: height is 4-aligned, GMEM is safe. */
      {"aligned-height-in-large-bo", PIPE_FORMAT_R8G8B8A8_UNORM, 64, 64, 256,
       1024 * 1024, true, false},
      /* 45x42 RGBA16F inside a 16 KiB IOSurface (0005 case): rows_end=16128 <=
       * 16384 < layout.size=16896.
       */
      {"odd-height-end-of-bo", PIPE_FORMAT_R16G16B16A16_FLOAT, 45, 42, 384,
       16384, true, true},
   };

   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      struct fd_bo bo = {};
      bo.size = cases[i].bo_size;

      struct fd_resource *rsc = (struct fd_resource *)calloc(1, sizeof(*rsc));
      rsc->b.b.screen = &screen->base;
      rsc->b.b.target = PIPE_TEXTURE_2D;
      rsc->b.b.format = cases[i].fmt;
      rsc->b.b.width0 = cases[i].width;
      rsc->b.b.height0 = cases[i].height;
      rsc->b.b.depth0 = 1;
      rsc->b.b.array_size = 1;
      rsc->b.b.last_level = 0;
      rsc->b.b.nr_samples = 0;
      rsc->b.b.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
      rsc->bo = &bo;

      struct winsys_handle wh = {};
      wh.type = WINSYS_HANDLE_TYPE_KMS;
      wh.stride = cases[i].stride;
      wh.offset = 0;
      wh.modifier = DRM_FORMAT_MOD_LINEAR;

      bool ok = screen->layout_resource_for_handle(rsc, &wh);
      printf("%s: ok=%d sysmem_only=%d layout.size=%llu bo_size=%u\n",
             cases[i].label, ok, rsc->sysmem_only,
             (unsigned long long)rsc->layout.size, bo.size);
      char msg[96];
      snprintf(msg, sizeof(msg), "%s import ok=%d", cases[i].label, cases[i].expect_ok);
      check(msg, ok == cases[i].expect_ok);
      snprintf(msg, sizeof(msg), "%s sysmem_only=%d", cases[i].label, cases[i].expect_sysmem);
      check(msg, rsc->sysmem_only == cases[i].expect_sysmem);
      free(rsc);
   }
   free(screen);
}

int
main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: %s <rasterizer-quirk|linear-import-sysmem>\n", argv[0]);
      return 2;
   }
   if (!strcmp(argv[1], "rasterizer-quirk")) {
      case_rasterizer_quirk();
   } else if (!strcmp(argv[1], "linear-import-sysmem")) {
      case_linear_import_sysmem();
   } else {
      fprintf(stderr, "unknown case %s\n", argv[1]);
      return 2;
   }
   printf("%s failures=%u\n", argv[1], failures);
   return failures ? 1 : 0;
}
