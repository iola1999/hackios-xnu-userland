#!/usr/bin/env python3
"""Host ASan+UBSan contract tests for AIR buffer copy, buffer-to-texture copy, and compressed readback.

Compiles production do_buffer_copy(), rwa_buffer_copy(), rwa_buffer_copy_nowait(),
rwa_buffer_copy_to_texture() from air_metal_copy.inc and rwa_texture_read() from
air_metal_texels.inc directly against a minimal Gallium/mirror mock under ASan+UBSan,
and verifies mutations are rejected.
"""

from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
AIR_DIR = ROOT / "tools" / "mesa" / "air"


def extract_fn(text: str, marker: str) -> str:
    start = text.index(marker)
    opening = text.index("{", start)
    depth = 0
    for tok in re.finditer(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[{}]',
                           text[opening:], re.S):
        if tok.group() == "{":
            depth += 1
        elif tok.group() == "}":
            depth -= 1
            if depth == 0:
                return text[start:opening + tok.end()]
    raise RuntimeError(f"unmatched braces for {marker}")


HARNESS = r'''
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define RWA_LOCKED ((void)0)

enum pipe_texture_target {
    PIPE_BUFFER = 0,
    PIPE_TEXTURE_1D,
    PIPE_TEXTURE_2D,
    PIPE_TEXTURE_3D,
    PIPE_TEXTURE_CUBE,
    PIPE_TEXTURE_1D_ARRAY,
    PIPE_TEXTURE_2D_ARRAY,
    PIPE_TEXTURE_CUBE_ARRAY,
};

enum pipe_format {
    PIPE_FORMAT_NONE = 0,
    PIPE_FORMAT_R8G8B8A8_UNORM = 1,
    PIPE_FORMAT_ASTC_4x4 = 2,
};

enum { PIPE_MAP_READ = 1, PIPE_MAP_WRITE = 2 };

struct pipe_box { int x, y, z, width, height, depth; };
struct pipe_resource {
    enum pipe_texture_target target;
    enum pipe_format format;
    unsigned width0, height0, depth0, array_size, last_level, nr_samples;
    uint8_t *storage;
    size_t storage_size;
};
struct pipe_transfer {
    unsigned stride;
    size_t layer_stride;
};
struct pipe_context {
    void (*resource_copy_region)(struct pipe_context *, struct pipe_resource *, unsigned,
                                 unsigned, unsigned, unsigned, struct pipe_resource *,
                                 unsigned, const struct pipe_box *);
    void *(*texture_map)(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                         const struct pipe_box *, struct pipe_transfer **);
    void (*texture_unmap)(struct pipe_context *, struct pipe_transfer *);
};

struct rwa_device {
    struct pipe_context *pipe;
    unsigned buffer_textures_count;
    unsigned written_buffer_textures;
};
struct rwa_texture_shape { unsigned pixel_format, width, height, depth; };
struct rwa_buffer {
    struct rwa_device *device;
    struct pipe_resource *res;
    void *map;
    size_t size;
    void *mirror;
    uint64_t mirror_hash;
    bool mirror_hashed;
    bool has_argbuf;
};
struct rwa_texture {
    struct rwa_device *device;
    struct pipe_resource *res;
    struct rwa_texture *chroma;
    struct rwa_texture_shape shape;
    const char *format_name;
    unsigned first_level, num_levels, first_layer, layers;
    bool has_backing;
};
struct rwa_buffer_texture {
    struct rwa_buffer *source;
    struct rwa_texture *texture;
    size_t offset;
    bool written;
    unsigned uploads;
    unsigned downloads;
    uint8_t tex_bytes[256];
    size_t tex_size;
};
struct rwa_btex_pin { struct rwa_buffer_texture *b; };

static void say(char *why, size_t n, const char *fmt, ...) {
    if (!why || !n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, n, fmt, ap);
    va_end(ap);
}

static unsigned util_format_get_blocksize(enum pipe_format f) {
    return f == PIPE_FORMAT_ASTC_4x4 ? 16u : 4u;
}
static unsigned util_format_get_blockwidth(enum pipe_format f) {
    return f == PIPE_FORMAT_ASTC_4x4 ? 4u : 1u;
}
static unsigned util_format_get_blockheight(enum pipe_format f) {
    return f == PIPE_FORMAT_ASTC_4x4 ? 4u : 1u;
}
static size_t util_format_get_stride(enum pipe_format f, unsigned w) {
    return (size_t)DIV_ROUND_UP(w, util_format_get_blockwidth(f)) * util_format_get_blocksize(f);
}
static unsigned util_format_get_nblocksy(enum pipe_format f, unsigned h) {
    return DIV_ROUND_UP(h, util_format_get_blockheight(f));
}
static unsigned u_minify(unsigned v, unsigned level) {
    unsigned r = v >> level;
    return r ? r : 1u;
}
static bool format_is_depth_stencil(enum pipe_format f) { (void)f; return false; }
static bool format_has_depth(enum pipe_format f) { (void)f; return false; }
static bool format_has_stencil(enum pipe_format f) { (void)f; return false; }
static bool rgb2p_format(unsigned f) { (void)f; return false; }
static bool pvrtc_format(unsigned f) { return f >= 160 && f <= 167; }
static unsigned pvrtc_block_width(unsigned f) { return (f & 2) ? 4u : 8u; }
#define PVRTC_BLOCK_HEIGHT 4u
#define PVRTC_BLOCK_BYTES 8u

static bool argbuf_has_encodings(const struct rwa_buffer *b) { return b->has_argbuf; }
static bool texture_require_backing(const struct rwa_texture *t, const char *w, char *why, size_t n) {
    (void)w; (void)why; (void)n;
    return t && t->has_backing;
}
static unsigned texture_levels(const struct rwa_texture *t) {
    return t->num_levels ? t->num_levels : t->res->last_level + 1;
}
static bool resource_level(const struct rwa_texture *t, unsigned *level, char *why, size_t n) {
    if (*level >= texture_levels(t)) { say(why, n, "bad level"); return false; }
    *level += t->first_level;
    return true;
}
static bool texture_box(const struct rwa_texture *t, unsigned level, unsigned layer,
                        const unsigned origin[3], const unsigned size[3], struct pipe_box *box,
                        char *why, size_t n) {
    unsigned o[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, origin ? origin[2] : 0 };
    bool vol = t->res->target == PIPE_TEXTURE_3D;
    unsigned w = u_minify(t->res->width0, level);
    unsigned h = u_minify(t->res->height0, level);
    unsigned d = vol ? u_minify(t->res->depth0, level) : 1;
    unsigned s[3] = { size ? size[0] : w, size ? size[1] : h, size ? size[2] : d };
    if (layer >= t->layers || !s[0] || !s[1] || !s[2] ||
        o[0] + s[0] > w || o[1] + s[1] > h || o[2] + s[2] > d) {
        say(why, n, "bad box");
        return false;
    }
    *box = (struct pipe_box){ (int)o[0], (int)o[1], (int)(vol ? o[2] : t->first_layer + layer),
                              (int)s[0], (int)s[1], (int)(vol ? s[2] : 1) };
    return true;
}
static bool caller_stride(const struct rwa_texture *t, const struct pipe_box *box,
                          size_t stride, size_t *out, char *why, size_t n) {
    size_t least = util_format_get_stride(t->res->format, (unsigned)box->width);
    if (stride == 0) { *out = least; return true; }
    if (stride < least) { say(why, n, "short stride"); return false; }
    *out = stride;
    return true;
}

static uint64_t simple_hash(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
static unsigned g_mirror_pulls;
static void buffer_mirror_pull(struct rwa_buffer *b) {
    if (!b->mirror || !b->map) return;
    uint64_t h = simple_hash(b->mirror, b->size);
    if (b->mirror_hashed && h == b->mirror_hash) return;
    if (b->mirror_hashed) {
        memcpy(b->map, b->mirror, b->size);
        g_mirror_pulls++;
    }
    b->mirror_hash = h;
    b->mirror_hashed = true;
}

static struct rwa_buffer_texture *g_btex[4];
static unsigned g_btex_count;
static unsigned g_finish_calls;
static unsigned g_sync_aliases_calls;
static unsigned g_tex_write_calls;
static uint8_t g_tex_written_slices[4][64];
static unsigned g_tex_written_z[4];

static unsigned buffer_textures_collect(struct rwa_device *d, const struct rwa_buffer *filter,
                                        bool written_only, struct rwa_btex_pin *stack,
                                        unsigned cap, struct rwa_btex_pin **out) {
    (void)d;
    *out = stack;
    unsigned n = 0;
    for (unsigned i = 0; i < g_btex_count && n < cap; i++) {
        struct rwa_buffer_texture *b = g_btex[i];
        if (filter && b->source != filter) continue;
        if (written_only && !b->written) continue;
        stack[n++].b = b;
    }
    return n;
}
static void buffer_textures_release(struct rwa_btex_pin *a, unsigned n, struct rwa_btex_pin *s) {
    (void)a; (void)n; (void)s;
}
static int buffer_texture_download(struct rwa_buffer_texture *b, char *why, size_t n) {
    (void)why; (void)n;
    buffer_mirror_pull(b->source);
    memcpy((uint8_t *)b->source->map + b->offset, b->tex_bytes, b->tex_size);
    if (b->source->mirror) {
        memcpy((uint8_t *)b->source->mirror + b->offset, b->tex_bytes, b->tex_size);
        b->source->mirror_hashed = false;
        buffer_mirror_pull(b->source);
    }
    b->written = false;
    b->downloads++;
    return 0;
}
static int buffer_texture_upload(struct rwa_buffer_texture *b, char *why, size_t n) {
    (void)why; (void)n;
    memcpy(b->tex_bytes, (uint8_t *)b->source->map + b->offset, b->tex_size);
    b->uploads++;
    return 0;
}
static int buffer_texture_sync_aliases(struct rwa_texture *t, char *why, size_t n) {
    (void)t; (void)why; (void)n;
    g_sync_aliases_calls++;
    return 0;
}
static int finish_or_say_why(struct rwa_device *d, bool req, const char *what, char *why, size_t n) {
    (void)d; (void)req; (void)what; (void)why; (void)n;
    g_finish_calls++;
    return 0;
}
static int rwa_texture_write(struct rwa_texture *t, unsigned level, unsigned layer,
                             const unsigned origin[3], const unsigned size[3],
                             const void *bytes, size_t stride, char *why, size_t n) {
    (void)level; (void)layer; (void)why; (void)n;
    assert(g_tex_write_calls < 4);
    size_t least_row = util_format_get_stride(t->res->format, size[0]);
    size_t row = stride ? stride : least_row;
    unsigned rows = util_format_get_nblocksy(t->res->format, size[1]);
    size_t out_off = 0;
    for (unsigned y = 0; y < rows; y++) {
        size_t take = MIN2(least_row, sizeof(g_tex_written_slices[0]) - out_off);
        memcpy(g_tex_written_slices[g_tex_write_calls] + out_off,
               (const uint8_t *)bytes + (size_t)y * row, take);
        out_off += take;
    }
    g_tex_written_z[g_tex_write_calls] = origin[2];
    g_tex_write_calls++;
    return 0;
}

static void mock_copy_region(struct pipe_context *p, struct pipe_resource *dst, unsigned dl,
                             unsigned dx, unsigned dy, unsigned dz,
                             struct pipe_resource *src, unsigned sl, const struct pipe_box *box) {
    (void)p; (void)dl; (void)dy; (void)dz; (void)sl;
    memcpy(dst->storage + dx, src->storage + box->x, (size_t)box->width);
}
static struct pipe_transfer g_xfer;
static void *mock_tex_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                          unsigned usage, const struct pipe_box *box, struct pipe_transfer **out) {
    (void)p; (void)level; (void)usage;
    g_xfer.stride = (unsigned)util_format_get_stride(r->format, r->width0) + 64u; /* aligned pitch > tight */
    g_xfer.layer_stride = (size_t)g_xfer.stride * util_format_get_nblocksy(r->format, r->height0);
    *out = &g_xfer;
    return r->storage + (size_t)box->z * g_xfer.layer_stride;
}
static void mock_tex_unmap(struct pipe_context *p, struct pipe_transfer *x) { (void)p; (void)x; }

__PROD_CODE__

static void test_buffer_copy_sync(struct rwa_device *dev) {
    char why[256] = { 0 };
    uint8_t s_map[64] = { 0 }, s_mir[64] = { 0 };
    uint8_t d_map[64] = { 0 }, d_mir[64] = { 0 };
    struct pipe_resource s_res = { .target = PIPE_BUFFER, .storage = s_map, .storage_size = 64 };
    struct pipe_resource d_res = { .target = PIPE_BUFFER, .storage = d_map, .storage_size = 64 };
    struct rwa_buffer src = { .device = dev, .res = &s_res, .map = s_map, .size = 64, .mirror = s_mir };
    struct rwa_buffer dst = { .device = dev, .res = &d_res, .map = d_map, .size = 64, .mirror = d_mir };

    /* Initial mirror hash captures all-zero creation state. */
    buffer_mirror_pull(&src);
    buffer_mirror_pull(&dst);

    /* Attach a GPU-written buffer-texture to src (bytes 16..31) and a clean one to dst (bytes 0..31). */
    struct rwa_buffer_texture bt_src = { .source = &src, .offset = 16, .written = true, .tex_size = 16 };
    struct rwa_buffer_texture bt_dst = { .source = &dst, .offset = 0, .written = false, .tex_size = 32 };
    memset(bt_src.tex_bytes, 0xCC, 16);
    g_btex[0] = &bt_src; g_btex[1] = &bt_dst; g_btex_count = 2;
    dev->buffer_textures_count = 2;
    dev->written_buffer_textures = 1;

    /* Caller mutates src->mirror[0..15] directly on CPU (no-copy buffer pattern). */
    memset(s_mir, 0xAB, 16);
    g_finish_calls = 0;
    assert(rwa_buffer_copy(&src, 0, &dst, 0, 32, why, sizeof(why)) == 0);
    /* dst must receive mirror edits [0..15] AND GPU-written buffer-texture [16..31] in map, mirror, AND bt_dst! */
    for (int i = 0; i < 16; i++) {
        assert(d_map[i] == 0xAB && d_mir[i] == 0xAB && bt_dst.tex_bytes[i] == 0xAB);
    }
    for (int i = 16; i < 32; i++) {
        assert(d_map[i] == 0xCC && d_mir[i] == 0xCC && bt_dst.tex_bytes[i] == 0xCC);
    }
    assert(bt_src.downloads == 1 && bt_dst.uploads == 1 && g_finish_calls == 1);

    /* Nowait with mirrored dst still syncs dst->mirror; nowait without mirror/btex skips finish. */
    memset(s_mir + 32, 0x55, 16);
    g_finish_calls = 0;
    assert(rwa_buffer_copy_nowait(&src, 32, &dst, 32, 16, why, sizeof(why)) == 0);
    for (int i = 32; i < 48; i++) assert(d_map[i] == 0x55 && d_mir[i] == 0x55);
    assert(g_finish_calls == 1);

    g_btex_count = 0; dev->buffer_textures_count = 0; dev->written_buffer_textures = 0;
    src.mirror = NULL; dst.mirror = NULL;
    g_finish_calls = 0;
    assert(rwa_buffer_copy_nowait(&src, 0, &dst, 0, 16, why, sizeof(why)) == 0);
    assert(g_finish_calls == 0);
}

static void test_buffer_to_texture(struct rwa_device *dev) {
    char why[256] = { 0 };
    uint8_t s_map[512] = { 0 }, s_mir[512] = { 0 };
    struct pipe_resource s_res = { .target = PIPE_BUFFER, .storage = s_map, .storage_size = sizeof(s_map) };
    struct rwa_buffer src = { .device = dev, .res = &s_res, .map = s_map, .size = sizeof(s_map), .mirror = s_mir };
    buffer_mirror_pull(&src);

    /* 3D RGBA8 4x2x3 texture: each slice is 4*4 = 16 B/row * 2 rows = 32 B, padded to bytes_per_image = 64 B. */
    struct pipe_resource t_res = {
        .target = PIPE_TEXTURE_3D, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
        .width0 = 4, .height0 = 2, .depth0 = 3, .array_size = 1, .last_level = 0, .nr_samples = 1
    };
    struct rwa_texture dst = {
        .device = dev, .res = &t_res, .shape = { 70, 4, 2, 3 },
        .format_name = "RGBA8Unorm", .layers = 1, .has_backing = true
    };
    /* Caller writes three distinct slice patterns into s_mir (no-copy backing), leaving s_map all zeros! */
    memset(s_mir + 32 + 0 * 64, 0x11, 32);
    memset(s_mir + 32 + 1 * 64, 0x22, 32);
    memset(s_mir + 32 + 2 * 64, 0x33, 32);

    unsigned origin[3] = { 0, 0, 0 }, size[3] = { 4, 2, 3 };
    g_tex_write_calls = 0; g_sync_aliases_calls = 0; g_mirror_pulls = 0;
    assert(rwa_buffer_copy_to_texture(&src, 32, 16, 64, &dst, 0, 0, origin, size, why, sizeof(why)) == 0);
    assert(g_mirror_pulls == 1 && g_sync_aliases_calls == 1 && g_tex_write_calls == 3);
    assert(g_tex_written_z[0] == 0 && g_tex_written_slices[0][0] == 0x11 && g_tex_written_slices[0][31] == 0x11);
    assert(g_tex_written_z[1] == 1 && g_tex_written_slices[1][0] == 0x22 && g_tex_written_slices[1][31] == 0x22);
    assert(g_tex_written_z[2] == 2 && g_tex_written_slices[2][0] == 0x33 && g_tex_written_slices[2][31] == 0x33);

    /* Reject short bytes_per_image and OOB source offset. */
    assert(rwa_buffer_copy_to_texture(&src, 32, 16, 24, &dst, 0, 0, origin, size, why, sizeof(why)) != 0);
    assert(rwa_buffer_copy_to_texture(&src, 400, 16, 64, &dst, 0, 0, origin, size, why, sizeof(why)) != 0);

    /* Tight final row on 2D copy: 2 rows, bpr=32, least_row=16 -> needs 32 + 16 = 48 bytes at offset 464. */
    struct pipe_resource t2_res = {
        .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R8G8B8A8_UNORM,
        .width0 = 4, .height0 = 2, .depth0 = 1, .array_size = 1, .last_level = 0, .nr_samples = 1
    };
    struct rwa_texture dst2 = {
        .device = dev, .res = &t2_res, .shape = { 70, 4, 2, 1 },
        .format_name = "RGBA8Unorm", .layers = 1, .has_backing = true
    };
    unsigned size2[3] = { 4, 2, 1 };
    g_tex_write_calls = 0;
    assert(rwa_buffer_copy_to_texture(&src, 464, 32, 0, &dst2, 0, 0, origin, size2, why, sizeof(why)) == 0);
    assert(g_tex_write_calls == 1);
    assert(rwa_buffer_copy_to_texture(&src, 465, 32, 0, &dst2, 0, 0, origin, size2, why, sizeof(why)) != 0);
}

static void test_compressed_texture_read(struct rwa_device *dev) {
    char why[256] = { 0 };
    /* 16x16 ASTC_4x4 = 4x4 blocks = 64 bytes/row (tight), 4 block rows = 256 bytes total.
     * Mapped storage has stride = 64 + 64 = 128 bytes/row -> 512 bytes total. */
    size_t map_stride = 128;
    uint8_t *gpu_mem = calloc(4, map_stride);
    assert(gpu_mem != NULL);
    for (unsigned by = 0; by < 4; by++)
        memset(gpu_mem + by * map_stride, (int)(0x40 + by), 64);

    struct pipe_resource astc_res = {
        .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_ASTC_4x4,
        .width0 = 16, .height0 = 16, .depth0 = 1, .array_size = 1, .last_level = 0, .nr_samples = 1,
        .storage = gpu_mem, .storage_size = 4 * map_stride
    };
    struct rwa_texture tex = {
        .device = dev, .res = &astc_res, .shape = { 204, 16, 16, 1 },
        .format_name = "ASTC_4x4_LDR", .layers = 1, .has_backing = true
    };

    /* Exact 256-byte heap buffer: ASan immediately aborts if rwa_texture_read uses texel width/height. */
    uint8_t *out = calloc(1, 256);
    assert(out != NULL);
    unsigned origin[3] = { 0, 0, 0 }, size[3] = { 16, 16, 1 };
    assert(rwa_texture_read(&tex, 0, 0, origin, size, out, 64, why, sizeof(why)) == 0);
    for (unsigned by = 0; by < 4; by++)
        for (unsigned x = 0; x < 64; x++)
            assert(out[by * 64 + x] == (uint8_t)(0x40 + by));
    free(out);
    free(gpu_mem);
}

int main(void) {
    struct pipe_context pipe = {
        .resource_copy_region = mock_copy_region,
        .texture_map = mock_tex_map,
        .texture_unmap = mock_tex_unmap,
    };
    struct rwa_device dev = { .pipe = &pipe };
    test_buffer_copy_sync(&dev);
    test_buffer_to_texture(&dev);
    test_compressed_texture_read(&dev);
    puts("AIR buffer copy sync, buffer-to-texture copy, and compressed readback: PASS");
    return 0;
}
'''

MUTATIONS = (
    ("buffer_copy skips src mirror pull", "   buffer_mirror_pull(src);\n   if (dst != src)",
     "   if (dst != src)"),
    ("buffer_copy skips dst mirror writeback", "      if (dst->mirror && dst->map) {",
     "      if (false && dst->mirror && dst->map) {"),
    ("b2t skips src mirror pull", "   buffer_mirror_pull(src);\n   if (__atomic_load_n(&device->written_buffer_textures",
     "   if (__atomic_load_n(&device->written_buffer_textures"),
    ("b2t ignores bytes_per_image", "base + (size_t)z * slice_stride",
     "base + (size_t)z * 0"),
    ("texture_read uses texel dims on compressed",
     "   size_t texel_row = util_format_get_stride(texture->res->format, box.width);\n"
     "   unsigned rows = util_format_get_nblocksy(texture->res->format, box.height);",
     "   size_t texel_row = (size_t)box.width * util_format_get_blocksize(texture->res->format);\n"
     "   unsigned rows = (unsigned)box.height;"),
)


def run_case(prod_code: str, folder: Path, label: str) -> subprocess.CompletedProcess:
    src = folder / f"{label}.c"
    exe = folder / label
    src.write_text(HARNESS.replace("__PROD_CODE__", prod_code))
    subprocess.run(
        ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
         "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
         str(src), "-o", str(exe)],
        check=True,
    )
    return subprocess.run([str(exe)], capture_output=True, text=True)


def main() -> int:
    copy_text = (AIR_DIR / "air_metal_copy.inc").read_text()
    texels_text = (AIR_DIR / "air_metal_texels.inc").read_text()
    prod_code = "\n\n".join((
        extract_fn(copy_text, "static int\ndo_buffer_copy("),
        extract_fn(copy_text, "int\nrwa_buffer_copy("),
        extract_fn(copy_text, "int\nrwa_buffer_copy_nowait("),
        extract_fn(copy_text, "int\nrwa_buffer_copy_to_texture("),
        extract_fn(texels_text, "int\nrwa_texture_read("),
    ))
    with tempfile.TemporaryDirectory(prefix="air-copy-sync-") as tmp:
        folder = Path(tmp)
        res = run_case(prod_code, folder, "production")
        if res.returncode != 0:
            raise RuntimeError(res.stdout + res.stderr)
        print(res.stdout, end="")
        for label, before, after in MUTATIONS:
            assert prod_code.count(before) == 1, label
            mut = run_case(prod_code.replace(before, after, 1), folder, "mutant")
            assert mut.returncode != 0, f"mutation survived: {label}"
        print(f"AIR copy sync mutations rejected: {len(MUTATIONS)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
