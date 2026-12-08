#!/usr/bin/env python3
"""Host ASan+UBSan test for PVRTC textures in AIR.

Three checks, all against the production sources:
  1. the decoder (air_metal_pvrtc.inc) reproduces texels an Apple GPU decoded from the same
     blocks (M5, macOS Metal, 2026-12-09), recorded below as SHA-256 of the RGBA8 texels;
  2. the decoder agrees texel for texel with a second decoder written here in Python from the
     PVRTC1 format description, on random blocks of all eight formats, levels from 32x32 down to
     1x1, in both block orders;
  3. the upload path (pvrtc_texture_write and texture_box, air_metal_texels.inc) and the
     creation rules (pvrtc_shape_fits and texture_shape_summary, air_metal_allocation.inc),
     with buffers sized exactly as Metal sizes a level so ASan sees any over-read.
"""
from __future__ import annotations

import hashlib
import os
import pathlib
import re
import struct
import subprocess
import tempfile

AIR = pathlib.Path(__file__).resolve().parents[1] / "air"
PVRTC_INC = AIR / "air_metal_pvrtc.inc"
TEXELS_INC = AIR / "air_metal_texels.inc"
ALLOCATION_INC = AIR / "air_metal_allocation.inc"


def cut_func(text: str, marker: str) -> str:
    start = text.index(marker)
    opening = text.index("{", start)
    tokens = re.finditer(
        r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[{}]',
        text[opening:], re.S,
    )
    depth = 0
    for tok in tokens:
        if tok.group() == "{":
            depth += 1
        elif tok.group() == "}":
            depth -= 1
            if depth == 0:
                return text[start:opening + tok.end()]
    raise ValueError(marker)


def xorshift_bytes(seed: int, n: int) -> bytes:
    s, out = seed, bytearray(n)
    for i in range(n):
        s ^= (s << 13) & 0xFFFFFFFF
        s ^= s >> 17
        s ^= (s << 5) & 0xFFFFFFFF
        out[i] = s & 0xFF
    return bytes(out)


def two_bpp(mtl: int) -> bool:
    return mtl in (160, 161, 164, 165)


def pow2_ceil(n: int) -> int:
    p = 1
    while p < n:
        p <<= 1
    return p


def grid(mtl: int, w: int, h: int) -> tuple[int, int]:
    bw = 8 if two_bpp(mtl) else 4
    return pow2_ceil((w + bw - 1) // bw), pow2_ceil((h + 3) // 4)


# What an Apple GPU made of xorshift_bytes(seed) as a whole level: (format, size, bytes per row of
# blocks or 0 for -replaceRegion:'s Morton order, seed, SHA-256 of the w*w RGBA8 texels it read
# back). Rows went through a blit with MTLBlitOptionRowLinearPVRTC.
APPLE_GPU = [
    (166, 8, 0, 1, "937721ad23d76453623648e9e4c59b4f393df47a81851e45f1ac79c4079dc1c9"),
    (166, 4, 0, 2, "26e6e588cf5466fa4d8b976e683a52e4a03d8b1ec97734723484a4615f0668dc"),
    (164, 16, 0, 3, "b856d248b8698d629b4be19ad4001b0fb9eee490c360b281ec4c5c596db7f757"),
    (164, 8, 0, 4, "16f95ca8d5ff4dda47878b49a4b9b271f20dcd573042cc03a861696a33f9d414"),
    (160, 32, 0, 5, "d2eee8ce5986d13969cdbf60ea32f0e17d7d23a1f30b0ba6b96d1e6e6cfe8e71"),
    (162, 16, 48, 6, "0b443a3b284d31011c76ec134244f6fa56357e2e5af212dbe3472e0712d639e1"),
    (166, 32, 0, 7, "c2bcc1acf659670d88b5a6781b75d04399333150c8cfc072fe941bf1417597fd"),
    (166, 2, 8, 8, "cd42a702b6e27258aa6cc4e35fd8cbcf5f1b1105ccf16865b0ddb92372aeb988"),
    (164, 32, 40, 9, "99c203d7b0f400b40e3570faf44abcd6d60185bd36b7e837f18295928d2c12df"),
]


# ---- a second decoder, per texel, from the PVRTC1 format description ----

def color_a(c: int) -> tuple[int, int, int, int]:
    if c & 0x8000:      # opaque: R5 G5 B4
        b4 = (c >> 1) & 15
        return (c >> 10) & 31, (c >> 5) & 31, (b4 << 1) | (b4 >> 3), 15
    r4, g4, b3 = (c >> 8) & 15, (c >> 4) & 15, (c >> 1) & 7     # translucent: A3 R4 G4 B3
    return (r4 << 1) | (r4 >> 3), (g4 << 1) | (g4 >> 3), (b3 << 2) | (b3 >> 1), ((c >> 12) & 7) << 1


def color_b(c: int) -> tuple[int, int, int, int]:
    if c & 0x80000000:  # opaque: R5 G5 B5
        return (c >> 26) & 31, (c >> 21) & 31, (c >> 16) & 31, 15
    r4, g4, b4 = (c >> 24) & 15, (c >> 20) & 15, (c >> 16) & 15  # translucent: A3 R4 G4 B4
    return ((r4 << 1) | (r4 >> 3), (g4 << 1) | (g4 >> 3), (b4 << 1) | (b4 >> 3),
            ((c >> 28) & 7) << 1)


def block_modulation(word: tuple[int, int], two: bool):
    """(mode, values[y][x]): 4bpp values are 2-bit codes; 2bpp values are 2-bit codes at the
    stored texels (None elsewhere) or 0/3 in direct mode."""
    bits, color = word
    mode = color & 1
    if not two:
        return mode, [[(bits >> (2 * (y * 4 + x))) & 3 for x in range(4)] for y in range(4)]
    if mode == 0:
        return 0, [[3 if (bits >> (y * 8 + x)) & 1 else 0 for x in range(8)] for y in range(4)]
    if bits & 1:        # H-only or V-only: the centre texel's low bit says which
        mode = 3 if bits & (1 << 20) else 2
        bits = bits | (1 << 20) if bits & (1 << 21) else bits & ~(1 << 20)
    bits = bits | 1 if bits & 2 else bits & ~1
    values = [[None] * 8 for _ in range(4)]
    for y in range(4):
        for x in range(8):
            if (x ^ y) & 1 == 0:
                values[y][x], bits = bits & 3, bits >> 2
    return mode, values


def model_decode(mtl: int, w: int, h: int, data: bytes, row_bytes: int) -> bytes:
    two = two_bpp(mtl)
    bw, bh = (8 if two else 4), 4
    nx, ny = grid(mtl, w, h)
    words = {}
    for by in range(ny):
        for bx in range(nx):
            if row_bytes:
                at = by * row_bytes + bx * 8
            else:   # Morton, y in the low bit of each pair, the longer side's rest on top
                lo, shift, idx = min(nx, ny), 0, 0
                while (1 << shift) < lo:
                    idx |= ((by >> shift) & 1) << (2 * shift)
                    idx |= ((bx >> shift) & 1) << (2 * shift + 1)
                    shift += 1
                idx |= ((bx if nx > ny else by) >> shift) << (2 * shift)
                at = idx * 8
            words[bx, by] = struct.unpack_from("<II", data, at)
    mods = {k: block_modulation(v, two) for k, v in words.items()}
    rep = (0, 3, 5, 8)

    def code(gx, gy):
        m, values = mods[(gx // bw) % nx, (gy // bh) % ny]
        return values[gy % bh][gx % bw]

    out = bytearray(w * h * 4)
    for y in range(h):
        for x in range(w):
            mode, values = mods[x // bw, y // bh]
            v = values[y % bh][x % bw]
            punch = False
            if not two:
                if mode:
                    weight, punch = (0, 4, 4, 8)[v], v == 2
                else:
                    weight = (0, 3, 5, 8)[v]
            elif mode == 0 or (x ^ y) & 1 == 0:
                weight = rep[v]
            else:
                W, H = nx * bw, ny * bh
                left, right = rep[code((x - 1) % W, y)], rep[code((x + 1) % W, y)]
                up, down = rep[code(x, (y - 1) % H)], rep[code(x, (y + 1) % H)]
                weight = ((up + down + left + right + 2) // 4 if mode == 1 else
                          (left + right + 1) // 2 if mode == 2 else (up + down + 1) // 2)
            px, py = x - bw // 2, y - bh // 2
            bx, by = (px // bw) % nx, (py // bh) % ny
            dx, dy = px % bw, py % bh
            corners = [words[bx, by], words[(bx + 1) % nx, by], words[bx, (by + 1) % ny],
                       words[(bx + 1) % nx, (by + 1) % ny]]
            weights = [(bw - dx) * (bh - dy), dx * (bh - dy), (bw - dx) * dy, dx * dy]
            texel = []
            for c in range(4):
                ends = []
                for colour in (color_a, color_b):
                    s = sum(wt * colour(word[1])[c] for wt, word in zip(weights, corners))
                    if two:
                        ends.append((s >> 7) + (s >> 2) if c < 3 else (s >> 5) + (s >> 1))
                    else:
                        ends.append((s >> 6) + (s >> 1) if c < 3 else (s >> 4) + s)
                texel.append((ends[0] * (8 - weight) + ends[1] * weight) // 8)
            if punch:
                texel[3] = 0
            if mtl <= 163:
                texel[3] = 255
            out[(y * w + x) * 4:(y * w + x) * 4 + 4] = bytes(texel)
    return bytes(out)


# ---- the C side ----

HARNESS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define ALIGN_POT(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define u_minify(v, l) ((v) >> (l) ? (v) >> (l) : 1u)

enum { PIPE_TEXTURE_1D = 1, PIPE_TEXTURE_2D, PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_3D,
       PIPE_TEXTURE_1D_ARRAY, PIPE_TEXTURE_CUBE };
enum { PIPE_MAP_WRITE = 2 };
enum { RWA_TYPE_1D = 0, RWA_TYPE_1D_ARRAY = 1, RWA_TYPE_2D = 2, RWA_TYPE_2D_ARRAY = 3,
       RWA_TYPE_2D_MULTISAMPLE = 4, RWA_TYPE_CUBE = 5, RWA_TYPE_CUBE_ARRAY = 6, RWA_TYPE_3D = 7 };

struct pipe_box { int x, y, z, width, height, depth; };
struct pipe_resource { unsigned target, width0, height0, depth0, last_level; };
struct pipe_context;
struct pipe_context {
   void (*texture_subdata)(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                           const struct pipe_box *, const void *, unsigned, uintptr_t);
};
struct rwa_device { struct pipe_context *pipe; };
struct rwa_texture_shape {
   unsigned pixel_format, type, width, height, depth, array_length, mip_levels, sample_count, usage;
};
struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct rwa_texture_shape shape;
   const char *format_name;
   void *chroma;
   unsigned first_level, num_levels, first_layer, layers;
};
struct rwa_pixel_format { unsigned mtl; const char *name; };

static void say(char *why, size_t n, const char *fmt, ...) {
   if (!why || !n) return;
   va_list ap; va_start(ap, fmt); vsnprintf(why, n, fmt, ap); va_end(ap);
}
static void write_zero_region(const struct rwa_texture *t, unsigned w, unsigned h, unsigned d) {
   (void)t; (void)w; (void)h; (void)d;
}
static const struct rwa_pixel_format *pixel_format(unsigned mtl) {
   static const struct rwa_pixel_format pvrtc = { 166, "MTLPixelFormatPVRTC_RGBA_4BPP" };
   return mtl == 166 ? &pvrtc : NULL;
}
static const char *texture_type_name(unsigned type) {
   return type == RWA_TYPE_2D ? "MTLTextureType2D" : NULL;
}

/* What the last texture_subdata was given. */
static struct pipe_box landed;
static unsigned landed_level, landed_stride, landed_count;
static uint8_t *landed_bytes;
static void record(struct pipe_context *p, struct pipe_resource *r, unsigned level, unsigned usage,
                   const struct pipe_box *box, const void *data, unsigned stride, uintptr_t layer) {
   (void)p; (void)r; (void)usage;
   landed = *box; landed_level = level; landed_stride = stride; landed_count++;
   free(landed_bytes);
   landed_bytes = malloc(layer);
   memcpy(landed_bytes, data, layer);
}

#include "air_metal_pvrtc.inc"
__FUNCS__

static uint8_t *exact(const uint8_t *src, size_t n) {   /* ASan sees a read past n */
   uint8_t *p = malloc(n);
   memcpy(p, src, n);
   return p;
}

static uint8_t *decoded(unsigned mtl, unsigned w, unsigned h, const void *b, size_t row) {
   uint8_t *out = malloc((size_t)w * h * 4);
   assert(pvrtc_decode_level(mtl, w, h, b, row, out, (size_t)w * 4) == 0);
   return out;
}

static int upload(void) {
   static struct pipe_context pipe = { record };
   static struct rwa_device device = { &pipe };
   uint8_t blocks[4096];
   char why[512];
   uint32_t s = 99;
   for (size_t i = 0; i < sizeof(blocks); i++) {
      s ^= s << 13; s ^= s >> 17; s ^= s << 5; blocks[i] = (uint8_t)s;
   }

   /* 64x64 RGBA_4BPP, 7 levels */
   struct pipe_resource res = { PIPE_TEXTURE_2D, 64, 64, 1, 6 };
   struct rwa_texture t = { &device, &res, { 166, RWA_TYPE_2D, 64, 64, 1, 1, 7, 1, 1 },
                            "MTLPixelFormatPVRTC_RGBA_4BPP", NULL, 0, 0, 0, 1 };

   /* every level, its bytes exactly as many as Metal counts (16x16 blocks down to one) */
   for (unsigned level = 0; level < 7; level++) {
      unsigned w = 64u >> level;
      size_t n = pvrtc_level_bytes(166, w, w);
      assert(n == (size_t)DIV_ROUND_UP(w, 4) * DIV_ROUND_UP(w, 4) * 8);
      uint8_t *b = exact(blocks, n);
      unsigned size[3] = { w, w, 1 };
      assert(pvrtc_texture_write(&t, level, 0, NULL, size, b, 0, why, sizeof(why)) == 0);
      assert(landed_level == level && landed.x == 0 && landed.y == 0 && landed.z == 0);
      assert(landed.width == (int)w && landed.height == (int)w && landed.depth == 1);
      assert(landed_stride == w * 4);
      uint8_t *want = decoded(166, w, w, b, 0);
      assert(memcmp(landed_bytes, want, (size_t)w * w * 4) == 0);
      free(want);
      free(b);
   }

   /* a size rounded up to whole blocks is the level; a part or more is refused by name */
   unsigned four[3] = { 4, 4, 1 }, eight[3] = { 8, 8, 1 }, half[3] = { 32, 64, 1 };
   unsigned at[3] = { 4, 0, 0 };
   assert(pvrtc_texture_write(&t, 5, 0, NULL, four, blocks, 0, why, sizeof(why)) == 0);
   assert(landed.width == 2 && landed.height == 2);
   assert(pvrtc_texture_write(&t, 5, 0, NULL, eight, blocks, 0, why, sizeof(why)) == -1);
   assert(strstr(why, "whole"));
   assert(pvrtc_texture_write(&t, 0, 0, NULL, half, blocks, 0, why, sizeof(why)) == -1);
   assert(pvrtc_texture_write(&t, 0, 0, at, NULL, blocks, 0, why, sizeof(why)) == -1);
   assert(strstr(why, "(4, 0, 0)") && strstr(why, "MTLPixelFormatPVRTC_RGBA_4BPP"));

   /* rows of blocks: a blit's stride, too short refused */
   assert(pvrtc_texture_write(&t, 0, 0, NULL, NULL, blocks, 120, why, sizeof(why)) == -1);
   assert(strstr(why, "120 bytes per row"));
   assert(pvrtc_texture_write(&t, 1, 0, NULL, NULL, blocks, 72, why, sizeof(why)) == 0);
   uint8_t *want = decoded(166, 32, 32, blocks, 72);
   assert(memcmp(landed_bytes, want, 32 * 32 * 4) == 0);
   free(want);

   /* the sRGB twin decodes the same values (the sampler converts them); RGB has alpha 1 */
   uint8_t *rgba = decoded(166, 16, 16, blocks, 0), *srgb = decoded(167, 16, 16, blocks, 0);
   uint8_t *rgb = decoded(162, 16, 16, blocks, 0), *rgb_srgb = decoded(163, 16, 16, blocks, 0);
   assert(memcmp(rgba, srgb, 16 * 16 * 4) == 0 && memcmp(rgb, rgb_srgb, 16 * 16 * 4) == 0);
   unsigned translucent = 0;
   for (unsigned i = 0; i < 16 * 16; i++) {
      assert(memcmp(rgba + i * 4, rgb + i * 4, 3) == 0 && rgb[i * 4 + 3] == 255);
      translucent += rgba[i * 4 + 3] != 255;
   }
   assert(translucent > 0);   /* the random blocks did exercise alpha */
   free(rgba); free(srgb); free(rgb); free(rgb_srgb);

   /* a slice of an array, and a view that starts at level 2 */
   struct pipe_resource arr = { PIPE_TEXTURE_2D_ARRAY, 16, 16, 1, 4 };
   struct rwa_texture a = { &device, &arr, { 164, RWA_TYPE_2D_ARRAY, 16, 16, 1, 4, 5, 1, 1 },
                            "MTLPixelFormatPVRTC_RGBA_2BPP", NULL, 0, 0, 0, 4 };
   assert(pvrtc_texture_write(&a, 0, 3, NULL, NULL, blocks, 0, why, sizeof(why)) == 0);
   assert(landed.z == 3 && landed.width == 16);
   assert(pvrtc_texture_write(&a, 0, 4, NULL, NULL, blocks, 0, why, sizeof(why)) == -1);
   struct rwa_texture v = a;
   v.first_level = 2; v.num_levels = 3;
   uint8_t *one = exact(blocks, pvrtc_level_bytes(164, 4, 4));   /* 2bpp 4x4: one block */
   assert(pvrtc_level_bytes(164, 4, 4) == 8);
   assert(pvrtc_texture_write(&v, 0, 0, NULL, NULL, one, 0, why, sizeof(why)) == 0);
   assert(landed_level == 2 && landed.width == 4 && landed.height == 4);
   free(one);

   /* Metal's creation rules, and the descriptor in front of a refusal */
   struct rwa_texture_shape shape = { 166, RWA_TYPE_2D, 64, 64, 1, 1, 7, 1, 1 };
   assert(pvrtc_shape_fits(&shape, "MTLTextureType2D", "PVRTC", why, sizeof(why)));
   shape.type = RWA_TYPE_CUBE;
   assert(pvrtc_shape_fits(&shape, "MTLTextureTypeCube", "PVRTC", why, sizeof(why)));
   shape.type = RWA_TYPE_3D;
   assert(!pvrtc_shape_fits(&shape, "MTLTextureType3D", "PVRTC", why, sizeof(why)) &&
          strstr(why, "PVRTC 3D textures are not supported"));
   shape.type = RWA_TYPE_1D;
   assert(!pvrtc_shape_fits(&shape, "MTLTextureType1D", "PVRTC", why, sizeof(why)) &&
          strstr(why, "MTLTextureType2D[Array] or MTLTextureTypeCube[Array]"));
   shape.type = RWA_TYPE_2D; shape.height = 32;
   assert(!pvrtc_shape_fits(&shape, "MTLTextureType2D", "PVRTC", why, sizeof(why)) &&
          strstr(why, "non-square"));
   shape.width = shape.height = 48;
   assert(!pvrtc_shape_fits(&shape, "MTLTextureType2D", "PVRTC", why, sizeof(why)));
   struct rwa_texture_shape asked = { 166, RWA_TYPE_2D, 1024, 1024, 1, 1, 11, 1, 0x11 };
   texture_shape_summary(&asked, why, sizeof(why));
   assert(strcmp(why, "pixel format 166 (MTLPixelFormatPVRTC_RGBA_4BPP), MTLTextureType2D, "
                      "1024x1024x1, 11 levels, arrayLength 1, sampleCount 1, usage 0x11") == 0);
   asked.pixel_format = 170; asked.type = 12;
   texture_shape_summary(&asked, why, sizeof(why));
   assert(strstr(why, "pixel format 170 (not served), texture type 12, 1024x1024x1"));

   free(landed_bytes);
   printf("upload path: %u writes landed\n", landed_count);
   return 0;
}

/* decode IN OUT: records of five uint32 (format, width, height, row bytes, byte count) and the
 * blocks; the texels of each, one after another. */
static int decode_file(const char *in, const char *out) {
   FILE *fi = fopen(in, "rb"), *fo = fopen(out, "wb");
   uint32_t head[5];
   assert(fi && fo);
   while (fread(head, sizeof(head), 1, fi) == 1) {
      uint8_t *b = malloc(head[4] ? head[4] : 1);
      assert(fread(b, 1, head[4], fi) == head[4]);
      uint8_t *t = decoded(head[0], head[1], head[2], b, head[3]);
      fwrite(t, 1, (size_t)head[1] * head[2] * 4, fo);
      free(t);
      free(b);
   }
   fclose(fi);
   fclose(fo);
   return 0;
}

int main(int argc, char **argv) {
   if (argc == 4 && strcmp(argv[1], "decode") == 0)
      return decode_file(argv[2], argv[3]);
   return upload();
}
"""


def main() -> int:
    texels = TEXELS_INC.read_text()
    allocation = ALLOCATION_INC.read_text()
    funcs = "\n".join([
        cut_func(allocation, "static unsigned\ntexture_levels("),
        cut_func(allocation, "static bool\nresource_level("),
        cut_func(texels, "static bool\ntexture_box("),
        cut_func(texels, "static int\npvrtc_texture_write("),
        cut_func(allocation, "static bool\npvrtc_shape_fits("),
        cut_func(allocation, "static void\ntexture_shape_summary("),
    ])
    with tempfile.TemporaryDirectory() as scratch:
        work = pathlib.Path(scratch)
        source = work / "pvrtc.c"
        exe = work / "pvrtc"
        source.write_text(HARNESS.replace("__FUNCS__", funcs))
        subprocess.run([os.getenv("CC", "cc"), "-std=c11", "-g", "-O1", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-function", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I", str(AIR), str(source), "-o", str(exe)],
                       check=True)
        subprocess.run([exe], check=True)

        cases = []
        for mtl, w, row, seed, _ in APPLE_GPU:
            nx, ny = grid(mtl, w, w)
            cases.append((mtl, w, w, row, xorshift_bytes(seed, row * ny if row else nx * ny * 8)))
        seed = 1000
        for mtl in range(160, 168):
            for w in (32, 16, 8, 4, 2, 1):
                for row_pad in (None, 0, 16):
                    nx, ny = grid(mtl, w, w)
                    row = 0 if row_pad is None else nx * 8 + row_pad
                    seed += 1
                    cases.append((mtl, w, w, row, xorshift_bytes(seed, row * ny if row else nx * ny * 8)))
        blob = b"".join(struct.pack("<5I", m, w, h, r, len(d)) + d for m, w, h, r, d in cases)
        (work / "in").write_bytes(blob)
        subprocess.run([exe, "decode", work / "in", work / "out"], check=True)
        out = (work / "out").read_bytes()

    at, results = 0, []
    for mtl, w, h, _, _ in cases:
        results.append(out[at:at + w * h * 4])
        at += w * h * 4
    assert at == len(out)

    for (mtl, w, row, seed, digest), texels in zip(APPLE_GPU, results):
        got = hashlib.sha256(texels).hexdigest()
        assert got == digest, f"format {mtl} {w}x{w} rows {row} seed {seed}: {got} is not the Apple GPU's"
    print(f"Apple GPU: {len(APPLE_GPU)} levels identical")

    for (mtl, w, h, row, data), texels in zip(cases, results):
        want = model_decode(mtl, w, h, data, row)
        if texels != want:
            first = next(i for i in range(0, len(want), 4) if texels[i:i + 4] != want[i:i + 4])
            raise SystemExit(f"format {mtl} {w}x{h} rows {row}: texel {first // 4} is "
                             f"{list(texels[first:first + 4])}, the model says {list(want[first:first + 4])}")
    print(f"format model: {len(cases)} levels identical")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
