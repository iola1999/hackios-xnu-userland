static void
resolve_blit(struct pipe_context *pipe, struct pipe_resource *from, unsigned from_level,
             unsigned from_layer, unsigned from_format, struct pipe_resource *into,
             unsigned into_level, unsigned into_layer, unsigned into_format,
             unsigned width, unsigned height, bool yinvert)
{
   int src_y = 0;
   int src_height = (int)height;
   if (yinvert) {
      src_y = (int)height;
      src_height = -(int)height;
   }
   pipe->blit(pipe, &(struct pipe_blit_info){
      .src = { .resource = from, .level = from_level, .format = from_format,
               .box = { .x = 0, .y = src_y, .z = (int)from_layer,
                        .width = (int)width, .height = src_height, .depth = 1 } },
      .dst = { .resource = into, .level = into_level, .format = into_format,
               .box = { .x = 0, .y = 0, .z = (int)into_layer,
                        .width = (int)width, .height = (int)height, .depth = 1 } },
      .mask = PIPE_MASK_RGBA,
      .filter = PIPE_TEX_FILTER_NEAREST,
   });
}

/* OpenGL ES MSAA renderbuffers are frequently RGBA8 while the CAEAGLLayer IOSurface drawable
 * is BGRA8 (or sRGB equivalents). Gallium's pipe->blit handles RGBA<->BGRA channel swizzle
 * during resolve natively; reject mismatched channel layouts or precisions loudly. */
static bool
resolve_formats_compatible(enum pipe_format src, enum pipe_format dst)
{
   if (src == dst)
      return true;
   if ((src == PIPE_FORMAT_R8G8B8A8_UNORM && dst == PIPE_FORMAT_B8G8R8A8_UNORM) ||
       (src == PIPE_FORMAT_B8G8R8A8_UNORM && dst == PIPE_FORMAT_R8G8B8A8_UNORM))
      return true;
   if ((src == PIPE_FORMAT_R8G8B8A8_SRGB && dst == PIPE_FORMAT_B8G8R8A8_SRGB) ||
       (src == PIPE_FORMAT_B8G8R8A8_SRGB && dst == PIPE_FORMAT_R8G8B8A8_SRGB))
      return true;
   return false;
}

static int
resolve_color_attachments(struct pipe_context *pipe, const struct rwa_draw *draw,
                          unsigned color_flipped_mask, char *why, size_t why_size)
{
   if (!draw->resolve) return 0;
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *into = draw->resolve[i];

      if (!into || !draw->color[i])
         continue;
      struct pipe_resource *from = draw->color[i]->res;
      /* CoreAnimation names a resolve texture on passes whose attachment is NOT
       * multisampled -- measured: 354 times in one 420 s run, all of them with
       * storeAction 2 on a one-sample target. The driver records those as an end-of-pass
       * copy and does not pass them here. A descriptor resolve without yInvert and with
       * identical format that does reach this helper is still skipped; explicit SPI
       * resolves, cross-format RGBA<->BGRA resolves, and y-inverted resolves execute below. */
      bool yinvert = (draw->resolve_yinvert_mask & (1u << i)) != 0;
      bool color_flipped = yinvert && (color_flipped_mask & (1u << i)) != 0;
      enum pipe_format src_fmt = texture_format(draw->color[i]);
      enum pipe_format dst_fmt = texture_format(into);
      if (from->nr_samples <= 1 && !yinvert && src_fmt == dst_fmt)
         continue;
      unsigned width = draw->color[i]->shape.width;
      unsigned height = draw->color[i]->shape.height;
      if (into->res->nr_samples > 1 || into->shape.width != width ||
          into->shape.height != height ||
          !resolve_formats_compatible(src_fmt, dst_fmt)) {
         say(why, why_size, "the resolve texture of colour attachment %u is %ux%u of "
                            "format %u with %u samples, and the attachment is %ux%u "
                            "of format %u with %u", i, into->shape.width,
             into->shape.height, into->shape.pixel_format, into->res->nr_samples,
             width, height, draw->color[i]->shape.pixel_format, from->nr_samples);
         return -1;
      }
      if (from == into->res &&
          draw->color[i]->first_level == into->first_level &&
          draw->color[i]->first_layer == into->first_layer) {
         if (!yinvert || color_flipped) {
            texture_written(into);
            continue;
         }
         struct pipe_resource tmpl = {
            .target = PIPE_TEXTURE_2D,
            .format = from->format,
            .width0 = width,
            .height0 = height,
            .depth0 = 1,
            .array_size = 1,
            .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
            .usage = PIPE_USAGE_DEFAULT,
         };
         struct pipe_resource *stage =
            draw->color[i]->device->screen->resource_create(draw->color[i]->device->screen,
                                                            &tmpl);
         if (!stage) {
            say(why, why_size, "out of memory staging y-inverted resolve of colour attachment %u",
                i);
            return -1;
         }
         resolve_blit(pipe, from, draw->color[i]->first_level,
                      draw->color[i]->first_layer, texture_format(draw->color[i]),
                      stage, 0, 0, stage->format, width, height, false);
         resolve_blit(pipe, stage, 0, 0, stage->format, into->res, into->first_level,
                      into->first_layer, texture_format(into), width, height, true);
         pipe_resource_reference(&stage, NULL);
         texture_written(into);
         continue;
      }
      /* GLD's yInvert resolve variant means the destination's row order is the source's
       * reverse. Gallium spells a flipped read as a negative source height whose y is the
       * one-past-end coordinate, the same form the state tracker emits for a reverse blit.
       */
      texture_written(into);
      resolve_blit(pipe, from, draw->color[i]->first_level, draw->color[i]->first_layer,
                   texture_format(draw->color[i]), into->res, into->first_level,
                   into->first_layer, texture_format(into), width, height,
                   yinvert && !color_flipped);
   }
   return 0;
}

/* Render-pass clears run without a pipeline or shader bindings. */
static void
clear_bound_attachments(struct pipe_context *pipe, const struct rwa_draw *draw)
{
   struct rwa_color_clear color_clears[RWA_MAX_COLOR_ATTACHMENTS];
   unsigned color_clear_count = rwa_color_clear_plan(draw->color_count, draw->discard,
                                                     draw->clear_color, color_clears);
   for (unsigned n = 0; n < color_clear_count; n++) {
      const struct rwa_color_clear *item = &color_clears[n];
      union pipe_color_union clear = { 0 };
      struct rwa_texture *target = draw->color[item->attachment];
      if (!target)
         continue;
      for (unsigned c = 0; c < 4; c++) {
         if (target && rgb2p_full(target->shape.pixel_format))
            clear.f[c] = c == 3 ? 1.0f : item->rgba[c];   /* 542 has no alpha to clear */
         else if (target && rgb2p_format(target->shape.pixel_format))
            clear.ui[c] = c == 3 ? 1 : rgb2p_clear_code(target->shape.pixel_format, item->rgba[c]);
         else
            clear.f[c] = item->rgba[c];
      }
      pipe->clear(pipe, PIPE_CLEAR_COLOR0 << item->attachment, item->write_mask, 0xff, NULL, &clear,
                  0.0, 0);
   }

   unsigned depth_stencil_mask = 0;
   if (draw->clear_depth && draw->depth && format_has_depth(draw->depth->res->format))
      depth_stencil_mask |= PIPE_CLEAR_DEPTH;
   if (draw->clear_stencil && draw->depth && format_has_stencil(draw->depth->res->format))
      depth_stencil_mask |= PIPE_CLEAR_STENCIL;
   union pipe_color_union unused = { 0 };
   if (depth_stencil_mask)
      pipe->clear(pipe, depth_stencil_mask, 0xf, 0xff, NULL, &unused,
                  draw->clear_depth ? (double)*draw->clear_depth : 0.0,
                  draw->clear_stencil ? *draw->clear_stencil & 0xff : 0);
}

/* Zero-fill MTLLoadActionDontCare color attachments that a fragment shader reads in place via
 * framebuffer fetch ([[color(n)]]), keeping unread DontCare attachments unallocated in GMEM. */
static void
clear_fbfetch_dontcare_attachments(struct pipe_context *pipe, const struct rwa_draw *draw,
                                   unsigned mask)
{
   for (unsigned i = 0; mask && i < draw->color_count && i < RWA_MAX_COLOR_ATTACHMENTS; i++) {
      if (!(mask & (1u << i)))
         continue;
      struct rwa_texture *target = draw->color[i];
      if (!target)
         continue;
      union pipe_color_union clear = { 0 };
      if (rgb2p_full(target->shape.pixel_format)) {
         clear.f[3] = 1.0f;
      } else if (rgb2p_format(target->shape.pixel_format)) {
         for (unsigned c = 0; c < 3; c++)
            clear.ui[c] = rgb2p_clear_code(target->shape.pixel_format, 0.0f);
         clear.ui[3] = 1;
      }
      pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, 0xfu << (i * 4), 0xff, NULL, &clear, 0.0, 0);
   }
}

/* Copy the stencil aspect between two stencil-capable textures (for example separate
 * Depth32Float and Stencil8 attachments backed by PIPE_FORMAT_Z32_FLOAT_S8X24_UINT). */
int
rwa_texture_copy_stencil(struct rwa_texture *src, struct rwa_texture *dst,
                         char *why, size_t why_size)
{
   if (!src || !dst) {
      say(why, why_size, "stencil copy requires source and destination textures");
      return -1;
   }
   if (src->device != dst->device) {
      say(why, why_size, "stencil copy textures belong to different devices");
      return -1;
   }
   struct rwa_device *device = src->device;
   RWA_LOCKED;
   rwa_deferred_drain_locked(device);
   if (!texture_require_backing(src, "stencil copy source", why, why_size) ||
       !texture_require_backing(dst, "stencil copy destination", why, why_size))
      return -1;
   if (!format_has_stencil(src->res->format) || !format_has_stencil(dst->res->format)) {
      say(why, why_size, "stencil copy requires stencil-capable formats (%s -> %s)",
          src->format_name ? src->format_name : "?",
          dst->format_name ? dst->format_name : "?");
      return -1;
   }
   unsigned src_samples = src->res->nr_samples > 1 ? src->res->nr_samples : 1;
   unsigned dst_samples = dst->res->nr_samples > 1 ? dst->res->nr_samples : 1;
   if (src_samples != dst_samples) {
      say(why, why_size, "stencil copy sample count mismatch (%u -> %u)",
          src_samples, dst_samples);
      return -1;
   }
   unsigned width = MIN2(src->shape.width, dst->shape.width);
   unsigned height = MIN2(src->shape.height, dst->shape.height);
   if (width == 0 || height == 0)
      return 0;
   if (src->res == dst->res && src->first_level == dst->first_level &&
       src->first_layer == dst->first_layer)
      return 0;
   device->pipe->blit(device->pipe, &(struct pipe_blit_info){
      .src = { .resource = src->res, .level = src->first_level, .format = src->res->format,
               .box = { .x = 0, .y = 0, .z = (int)src->first_layer,
                        .width = (int)width, .height = (int)height, .depth = 1 } },
      .dst = { .resource = dst->res, .level = dst->first_level, .format = dst->res->format,
               .box = { .x = 0, .y = 0, .z = (int)dst->first_layer,
                        .width = (int)width, .height = (int)height, .depth = 1 } },
      .mask = PIPE_MASK_S,
      .filter = PIPE_TEX_FILTER_NEAREST,
   });
   texture_written(dst);
   return 0;
}

int
rwa_render_clear(struct rwa_device *device, const struct rwa_draw *draw, char *why, size_t why_size)
{
   RWA_LOCKED;
   rwa_deferred_drain_locked(device);
   if (!device || !draw || draw->color_count > PIPE_MAX_COLOR_BUFS ||
       (draw->color_count && !draw->color)) {
      say(why, why_size, "invalid clear pass");
      return -1;
   }
   unsigned mask = draw->clear_color ? (draw->discard >> 8) & 0xffu : 0;
   if (draw->clear_color && !mask) mask = 1;
   for (unsigned i = 0; i < draw->color_count; i++) {
      if ((mask & (1u << i)) && !draw->color[i]) {
         say(why, why_size, "clear attachment is missing");
         return -1;
      }
   }
   struct pipe_context *pipe = device->pipe;
   struct pipe_framebuffer_state fb = { .nr_cbufs = draw->color_count };
   /* Validate all attachments before changing the context or acquiring references. */
   for (unsigned i = 0; i <= draw->color_count; i++) {
      struct rwa_texture *t = i == draw->color_count ? draw->depth : draw->color[i];
      if (!t) continue;
      if (rgb2p_format(t->shape.pixel_format) && !t->rgb2p_pass_open) {
         say(why, why_size, "RGB2P clear requires a begun pass");
         return -1;
      }
      if (t->device != device) {
         say(why, why_size, "clear attachment belongs to another device");
         return -1;
      }
      if (!texture_require_backing(t, "clear attachment", why, why_size)) return -1;
      unsigned samples = t->res->nr_samples ? t->res->nr_samples : 1;
      if (!attachment_shape_fits(t, samples, "clear attachment", why, why_size)) return -1;
      unsigned bind = i == draw->color_count ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET;
      if (!(t->res->bind & bind)) {
         say(why, why_size, "clear attachment lacks render-target binding");
         return -1;
      }
      if (fb.samples && fb.samples != samples) {
         say(why, why_size, "clear attachments have different sample counts");
         return -1;
      }
      fb.samples = samples;
      fb.width = fb.width ? MIN2(fb.width, t->shape.width) : t->shape.width;
      fb.height = fb.height ? MIN2(fb.height, t->shape.height) : t->shape.height;
   }
   for (unsigned i = 0; i <= draw->color_count; i++) {
      struct rwa_texture *t = i == draw->color_count ? draw->depth : draw->color[i];
      if (!t) continue;
      struct pipe_surface *surf = i == draw->color_count ? &fb.zsbuf : &fb.cbufs[i];
      pipe_surface_init(pipe, surf, t->res, t->first_level, t->first_layer);
      surf->format = i == draw->color_count ? t->res->format : texture_format(t);
   }
   state_framebuffer(device, &fb);
   clear_bound_attachments(pipe, draw);
   for (unsigned i = 0; i < draw->color_count; i++) {
      if (draw->color[i] && (mask & (1u << i))) texture_written(draw->color[i]);
      pipe_resource_reference(&fb.cbufs[i].texture, NULL);
   }
   if (draw->depth && ((draw->clear_depth && format_has_depth(draw->depth->res->format)) ||
                       (draw->clear_stencil && format_has_stencil(draw->depth->res->format))))
      texture_written(draw->depth);
   pipe_resource_reference(&fb.zsbuf.texture, NULL);
   return resolve_color_attachments(pipe, draw, 0, why, why_size);
}
