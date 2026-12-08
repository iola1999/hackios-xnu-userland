#!/usr/bin/env python3
"""Host ASan+UBSan test: vertex buffers bound by rwa_render_draw give their GEM handles back.

The vertex-buffer block of air_metal_render_draw.inc is compiled against Mesa 26's own
util_set_vertex_buffers_mask (what freedreno's set_vertex_buffers runs) and the real
freedreno_bo.c, freedreno_bo_cache.c and freedreno_bo_heap.c over the mock kernel of
test-fd-bo-cache-reuse.py. 48480-byte buffers (flags 0x110, the ones Honor of Kings leaked)
are drawn from while a submit naming them is in flight, then destroyed. Once the submit
retires and the cache's 3 s window passes, every one of them must be closed.

--air-file runs another copy of air_metal_render_draw.inc (for example the version before
the fix, which must fail); --mutations checks that putting a reference back in the stream
or quad entries is caught.
"""

import argparse
import importlib.util
import re
import subprocess
import sys
import tempfile
from pathlib import Path

TESTS = Path(__file__).resolve().parent
AIR = TESTS.parent / "air"
PATCHES = TESTS.parent / "rebase-26"


def load_bo_cache_test():
    """The mock kernel, fake clock and tree paths of test-fd-bo-cache-reuse.py."""
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("bo_cache_test", TESTS / "test-fd-bo-cache-reuse.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


BO_TEST = load_bo_cache_test()

BO_API_C = r"""
static struct fd_device *g_dev;
static struct fd_pipe_control g_ctrl = { .fence = 2 };
static struct fd_pipe g_pipe;
static struct fd_fence g_fence;

void t_init(void) {
    reset_counters();
    g_dev = make_test_device();
    g_pipe = (struct fd_pipe){ .dev = g_dev, .refcnt = 10, .control = &g_ctrl };
    g_fence = (struct fd_fence){ .refcnt = 1000, .pipe = &g_pipe, .ufence = 5 };
}
void t_fini(void) { destroy_test_device(g_dev); }
void t_set_time(long sec) { g_fake_sec = sec; }
/* rwa_buffer_create's flags: PIPE_BIND_SHARED from a page up and a buffer */
void *t_bo_new(unsigned size) { return fd_bo_new(g_dev, size, FD_BO_SHARED | FD_BO_HINT_BUFFER, "mtl"); }
/* what a submit does to every bo it names: a reference in its table and its fence */
void t_bo_submit(void *bo) {
    fd_bo_ref(bo);
    simple_mtx_lock(&fence_lock);
    fd_bo_add_fence(bo, &g_fence);
    simple_mtx_unlock(&fence_lock);
}
void t_bo_del(void *bo) { fd_bo_del(bo); }
void t_retire(void) { g_ctrl.fence = 6; }
unsigned t_made(void) { return g_backend_new_calls; }
unsigned t_closed(void) { return g_backend_close_calls; }
"""

VB_C = r"""
#define _DARWIN_C_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/u_inlines.h"
#include "air_metal.h"

void t_init(void);
void t_fini(void);
void t_set_time(long sec);
void *t_bo_new(unsigned size);
void t_bo_submit(void *bo);
void t_bo_del(void *bo);
void t_retire(void);
unsigned t_made(void);
unsigned t_closed(void);

void debug_describe_resource(char *buf, const struct pipe_resource *ptr) { (void)buf; (void)ptr; }

/* from the Mesa tree: */
@UTIL_SET_VERTEX_BUFFERS_MASK@

/* fd_set_vertex_buffers, as far as references go (freedreno_state.c) */
static struct pipe_vertex_buffer ctx_vb[PIPE_MAX_ATTRIBS];
static uint32_t ctx_vb_mask;
static void
fd_like_set_vertex_buffers(struct pipe_context *pctx, unsigned count,
                           const struct pipe_vertex_buffer *vb)
{
    (void)pctx;
    util_set_vertex_buffers_mask(ctx_vb, &ctx_vb_mask, vb, count);
}

struct t_resource {
    struct pipe_resource base;
    void *bo;
};
static unsigned g_destroyed;
static void
t_resource_destroy(struct pipe_screen *screen, struct pipe_resource *prsc)
{
    (void)screen;
    t_bo_del(((struct t_resource *)prsc)->bo);   /* fd_resource_destroy */
    free(prsc);
    g_destroyed++;
}
static struct pipe_resource *
t_resource_new(struct pipe_screen *screen, unsigned size)
{
    struct t_resource *r = calloc(1, sizeof(*r));
    assert(r);
    pipe_reference_init(&r->base.reference, 1);
    r->base.screen = screen;
    r->base.target = PIPE_BUFFER;
    r->base.width0 = size;
    r->bo = t_bo_new(size);
    assert(r->bo);
    return &r->base;
}

/* only what the block below reads of these: */
struct rwa_buffer { struct pipe_resource *res; };
@RWA_VERTEX_STATE@
struct rwa_render { struct rwa_vertex_state vstate; struct pipe_resource *vbuf; void *velem; };
static void state_vertex_elements(void *device, void *velem) { (void)device; (void)velem; }

static void
air_bind_vertex_buffers(struct pipe_context *pipe, void *device, const struct rwa_render *render,
                        const struct rwa_draw *draw)
{
    const struct rwa_vertex_state *vst = &render->vstate;
@AIR_BLOCK@
}

int main(void) {
    enum { N = 64, DRAWS = 3, QUAD_DRAWS = 1000, SIZE = 48480 };
    struct pipe_screen screen = { 0 };
    screen.resource_destroy = t_resource_destroy;
    struct pipe_context pipe = { 0 };
    pipe.screen = &screen;
    pipe.set_vertex_buffers = fd_like_set_vertex_buffers;

    t_init();
    t_set_time(100);
    struct rwa_render render = { 0 };
    render.vbuf = t_resource_new(&screen, 64);   /* the device's quad, the pipeline's reference */

    /* stage_in from buffer index 0: what a Unity vertex descriptor binds */
    render.vstate.count = 1;
    render.vstate.stream_mask = 1;
    render.vstate.stream_count = 1;
    void *bos[N];
    for (unsigned i = 0; i < N; i++) {
        struct pipe_resource *res = t_resource_new(&screen, SIZE);   /* rwa_buffer_create */
        bos[i] = ((struct t_resource *)res)->bo;
        t_bo_submit(bos[i]);
        struct rwa_buffer buffer = { .res = res };
        struct rwa_vertex_stream stream = { .buffer = &buffer, .offset = 0 };
        struct rwa_draw draw = { .vertex_streams = &stream, .vertex_stream_count = 1 };
        for (unsigned d = 0; d < DRAWS; d++)
            air_bind_vertex_buffers(&pipe, NULL, &render, &draw);
        pipe_resource_reference(&res, NULL);   /* rwa_buffer_destroy */
    }

    /* a pipeline with no vertex streams reads the quad */
    render.vstate.count = 0;
    struct rwa_draw quad_draw = { 0 };
    for (unsigned d = 0; d < QUAD_DRAWS; d++)
        air_bind_vertex_buffers(&pipe, NULL, &render, &quad_draw);
    long long quad_refs = render.vbuf->reference.count;
    pipe.set_vertex_buffers(&pipe, 0, NULL);   /* rwa_render_destroy */
    long long quad_unbound = render.vbuf->reference.count;
    unsigned made = t_made(), closed_in_flight = t_closed();

    /* the submit retires (fd_submit_sp_destroy drops its table) */
    t_retire();
    for (unsigned i = 0; i < N; i++)
        t_bo_del(bos[i]);
    unsigned closed_in_window = t_closed();   /* idle in the bo cache, inside its 3 s */

    /* any later free past the window expires them */
    t_set_time(105);
    t_bo_del(t_bo_new(4096));
    unsigned closed = t_closed();

    printf("quad references after %u draws: %lld, after the unbind: %lld (want 2 and 1)\n",
           (unsigned)QUAD_DRAWS, quad_refs, quad_unbound);
    printf("%u buffers drawn from and destroyed: %u resources destroyed\n", (unsigned)N, g_destroyed);
    printf("after the submit retired and 5 s passed: %u of %u BOs closed\n", closed, (unsigned)N);
    assert(quad_refs == 2 && quad_unbound == 1);
    assert(g_destroyed == N);
    assert(made == N + 1 && closed_in_flight == 0 && closed_in_window == 0);
    assert(closed == N);

    pipe_resource_reference(&render.vbuf, NULL);
    t_fini();
    printf("test-air-vertex-buffer-refs: ALL PASS\n");
    return 0;
}
"""

MUTATIONS = {
    "stream_reference": ("vbs[k].buffer.resource = s->buffer->res;",
                         "pipe_resource_reference(&vbs[k].buffer.resource, s->buffer->res);"),
    "quad_reference": ("vbs[0].buffer.resource = render->vbuf;",
                       "pipe_resource_reference(&vbs[0].buffer.resource, render->vbuf);"),
}


def extract_function(text: str, signature: str) -> str:
    start = text.index(signature)
    depth, i, comment = 0, text.index("{", start), False
    while True:
        two = text[i:i + 2]
        if comment:
            if two == "*/":
                comment, i = False, i + 1
        elif two == "/*":
            comment, i = True, i + 1
        elif text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1


def sources(mesa_dir: Path, air_file: Path, mutation: tuple[str, str] | None) -> str:
    fd_state = (mesa_dir / "src/gallium/drivers/freedreno/freedreno_state.c").read_text()
    # the contract the AIR block is written for: freedreno keeps its own references
    assert "util_set_vertex_buffers_mask(so->vb, &so->enabled_mask, vb, count);" in fd_state, \
        "fd_set_vertex_buffers changed: re-check who owns the references in air_metal_render_draw.inc"
    mask = extract_function((mesa_dir / "src/gallium/auxiliary/util/u_helpers.c").read_text(),
                            "void util_set_vertex_buffers_mask(")
    assert "pipe_vertex_buffer_reference(&dst[i], &src[i]);" in mask, \
        "util_set_vertex_buffers_mask no longer references: re-check air_metal_render_draw.inc"
    state = re.search(r"^struct rwa_vertex_state \{.*?^\};", (AIR / "air_metal_reflect_vertex.inc").read_text(),
                      re.S | re.M)
    block = re.search(r"^[ \t]*struct pipe_vertex_buffer vbs\[PIPE_MAX_ATTRIBS\] = \{ 0 \};.*?"
                      r"pipe->set_vertex_buffers\(pipe, nvb, vbs\);", air_file.read_text(), re.S | re.M)
    assert state and block, "vertex state or vertex-buffer block not found"
    code = block.group(0)
    if mutation:
        assert mutation[0] in code, f"mutation target missing: {mutation[0]}"
        code = code.replace(mutation[0], mutation[1], 1)
    return (VB_C.replace("@UTIL_SET_VERTEX_BUFFERS_MASK@", mask)
                .replace("@RWA_VERTEX_STATE@", state.group(0))
                .replace("@AIR_BLOCK@", code))


def run(mesa_dir: Path, build_dir: Path, air_file: Path, mutation=None) -> int:
    with tempfile.TemporaryDirectory() as td:
        tdir = Path(td)
        drm = tdir / "drm"
        drm.mkdir()
        names = ["freedreno_bo.c", "freedreno_bo_cache.c", "freedreno_bo_heap.c", "freedreno_priv.h",
                 "freedreno_drmif.h"]
        for name in names:
            (drm / name).write_text((mesa_dir / "src/freedreno/drm" / name).read_text())
        for name in BO_TEST.LATER:   # as test-fd-bo-cache-reuse.py: patches the tree may lack yet
            patch = ["patch", "-s", "--forward", "--fuzz=0", "--batch", "--no-backup-if-mismatch",
                     "-d", str(drm), "-p4"]
            with open(PATCHES / name, "rb") as stream:
                missing = subprocess.run([*patch, "--dry-run"], stdin=stream, capture_output=True).returncode == 0
            if missing:
                with open(PATCHES / name, "rb") as stream:
                    subprocess.run(patch, stdin=stream, check=True)
        (tdir / "bo.c").write_text(BO_TEST.HARNESS_C.split("int main(void) {")[0] + BO_API_C)
        (tdir / "vb.c").write_text(sources(mesa_dir, air_file, mutation))

        inc = []
        for sub in ["src/freedreno/drm", "src/freedreno", "src/freedreno/registers",
                    "src/freedreno/registers/adreno", "src/freedreno/common", "include", "src",
                    "src/gallium/include", "src/gallium/auxiliary", "src/util/format"]:
            inc += [f"-I{build_dir / sub}", f"-I{mesa_dir / sub}"]
        inc = [f"-I{drm}", *inc, f"-I{mesa_dir / 'src/annibale-drm'}", f"-I{build_dir / 'src/util'}", f"-I{AIR}"]
        cflags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
                  "-Wno-missing-field-initializers", "-fsanitize=address,undefined", "-fno-sanitize=vla-bound",
                  "-DHAVE_PTHREAD=1", "-DHAVE_STRUCT_TIMESPEC=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_FREEDRENO",
                  "-D__APPLE__", *inc]
        objs = []
        for src, extra in [(drm / "freedreno_bo_cache.c", ["-Dclock_gettime=test_clock_gettime"]),
                           (drm / "freedreno_bo_heap.c", []), (drm / "freedreno_bo.c", []),
                           (mesa_dir / "src/util/vma.c", []), (tdir / "bo.c", []), (tdir / "vb.c", [])]:
            obj = tdir / f"{src.stem}.o"
            subprocess.run(["clang", "-c", *cflags, *extra, str(src), "-o", str(obj)], check=True)
            objs.append(str(obj))
        binary = tdir / "test_bin"
        subprocess.run(["clang", "-fsanitize=address,undefined", *objs, "-lpthread", "-o", str(binary)], check=True)
        res = subprocess.run([str(binary)], capture_output=True, text=True)
        if mutation is None:
            sys.stdout.write(res.stdout)
            if res.returncode != 0:
                sys.stderr.write(res.stderr[-4000:])
        return res.returncode


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mesa-dir", type=Path, default=BO_TEST.MESA)
    ap.add_argument("--build-dir", type=Path, default=BO_TEST.BUILD)
    ap.add_argument("--air-file", type=Path, default=AIR / "air_metal_render_draw.inc")
    ap.add_argument("--mutations", action="store_true")
    args = ap.parse_args()
    rc = run(args.mesa_dir, args.build_dir, args.air_file)
    if rc != 0:
        raise SystemExit(f"vertex buffer reference check failed with rc={rc}")
    if args.mutations:
        for name, mutation in MUTATIONS.items():
            assert run(args.mesa_dir, args.build_dir, args.air_file, mutation) != 0, f"mutation {name} escaped"
        print(f"vertex buffer reference mutations detected: {len(MUTATIONS)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
