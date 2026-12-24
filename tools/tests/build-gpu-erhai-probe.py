#!/usr/bin/env python3
"""Build the on-device arm64e GPU/Mesa verification probe (A1/A2/B1/B2/B3).

Assembles custom AIR LLVM IR shaders via llvm-as, packs them into a valid iOS 26
MTLB container, self-checks the container against tools/metallib.py and K90's
real air_metallib_parse + air_module_read (with ASan/UBSan), and cross-compiles
gpu_erhai_probe.m into an ad-hoc signed arm64e iOS 26 binary.

Usage:
    python3 tools/tests/build-gpu-erhai-probe.py --output out/gpu_erhai_probe
    python3 tools/tests/build-gpu-erhai-probe.py --self-test   # verify only, no persistent output
"""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
USERLAND_ROOT = HERE.parents[1]
AIR_DIR = USERLAND_ROOT / "tools/mesa/air"

AIR_HEADER = """\
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-ios26.6.0"
"""

AIR_COMMON_MD = """\
!llvm.module.flags = !{!0, !1, !2, !3, !4, !5}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{i32 7, !"air.max_device_buffers", i32 31}
!1 = !{i32 7, !"air.max_constant_buffers", i32 31}
!2 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!3 = !{i32 7, !"air.max_textures", i32 128}
!4 = !{i32 7, !"air.max_read_write_textures", i32 8}
!5 = !{i32 7, !"air.max_samplers", i32 16}
!6 = !{i32 2, i32 8, i32 0}
!7 = !{!"Metal", i32 4, i32 0, i32 0}
"""

# 1. A1 (0044 UBO >1 KiB 64-bit base + 0045 64-bit loop pointer phi + 0047 loop exit jp)
SHADER_PHI64_UBO = AIR_HEADER + """
define void @probe_phi64_ubo(ptr addrspace(1) %out, ptr addrspace(1) %src, ptr addrspace(2) %ubo, i32 %tid) {
entry:
  ; Read >1 KiB constant buffer offset (1536 bytes = 384 * 4) for 0044
  %ubo_p0 = getelementptr inbounds i32, ptr addrspace(2) %ubo, i64 384
  %bias = load i32, ptr addrspace(2) %ubo_p0, align 4
  %ubo_p1 = getelementptr inbounds i32, ptr addrspace(2) %ubo, i64 385
  %limit = load i32, ptr addrspace(2) %ubo_p1, align 4
  %tid64 = zext i32 %tid to i64
  %start_ptr = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %tid64
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %i_next, %latch ]
  %acc = phi i32 [ %bias, %entry ], [ %acc_next, %latch ]
  %p = phi ptr addrspace(1) [ %start_ptr, %entry ], [ %p_next, %latch ]
  %cond_done = icmp uge i32 %i, %limit
  br i1 %cond_done, label %exit, label %body

body:
  %v = load i32, ptr addrspace(1) %p, align 4
  %early = icmp eq i32 %v, 999999
  br i1 %early, label %exit, label %choose

choose:
  %bit = and i32 %i, 1
  %odd = icmp ne i32 %bit, 0
  br i1 %odd, label %step2, label %step1

step1:
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %p, i64 1
  %a1 = add i32 %acc, %v
  br label %latch

step2:
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %p, i64 2
  %v2 = shl i32 %v, 1
  %a2 = add i32 %acc, %v2
  br label %latch

latch:
  %p_next = phi ptr addrspace(1) [ %p1, %step1 ], [ %p2, %step2 ]
  %acc_next = phi i32 [ %a1, %step1 ], [ %a2, %step2 ]
  %i_next = add i32 %i, 1
  br label %loop

exit:
  %res = phi i32 [ %acc, %loop ], [ %acc, %body ]
  %out_p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %tid64
  store i32 %res, ptr addrspace(1) %out_p, align 4
  ret void
}

!air.kernel = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_phi64_ubo, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15, !16}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!15 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 2048, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"uint", !"air.arg_name", !"ubo"}
!16 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
"""

# 2. A1 (0046 compute subgroup invocation from hardware getfiberid + shuffle on non-aligned dispatch)
SHADER_FIBER_ID = AIR_HEADER + """
declare i32 @air.simd_shuffle.i32(i32, i16)

define void @probe_fiber_id(ptr addrspace(1) %out, i32 %tid, i32 %lane) {
entry:
  %val = add i32 %tid, 100
  %lane16 = trunc i32 %lane to i16
  %shuf = call i32 @air.simd_shuffle.i32(i32 %val, i16 %lane16)
  %packed = shl i32 %lane, 16
  %res = or i32 %packed, %shuf
  %idx = zext i32 %tid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  store i32 %res, ptr addrspace(1) %p, align 4
  ret void
}

!air.kernel = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_fiber_id, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!14 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!15 = !{i32 2, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"lane"}
"""

# 3. A1 (0043 compute shader samgq per-thread gradient sampling)
SHADER_SAMGQ_COMPUTE = AIR_HEADER + """
declare { <4 x float>, i8 } @air.sample_texture_2d_grad.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, <2 x float>, <2 x float>, float, i1, <2 x i32>)

define void @probe_samgq_compute(ptr addrspace(1) %tex, ptr addrspace(2) %samp, ptr addrspace(1) %out, <2 x i32> %gid) {
entry:
  %x = extractelement <2 x i32> %gid, i32 0
  %y = extractelement <2 x i32> %gid, i32 1
  %xf = sitofp i32 %x to float
  %yf = sitofp i32 %y to float
  %xh = fadd float %xf, 5.000000e-01
  %yh = fadd float %yf, 5.000000e-01
  %u = fdiv float %xh, 1.700000e+01
  %v = fdiv float %yh, 5.000000e+00
  %uv0 = insertelement <2 x float> undef, float %u, i32 0
  %uv = insertelement <2 x float> %uv0, float %v, i32 1
  ; Per-thread varying gradients so samgq must not share across quad
  %gx = fmul float %xh, 9.765625e-04
  %gy = fmul float %yh, 9.765625e-04
  %ddx0 = insertelement <2 x float> zeroinitializer, float %gx, i32 0
  %ddy0 = insertelement <2 x float> zeroinitializer, float %gy, i32 1
  %s = call { <4 x float>, i8 } @air.sample_texture_2d_grad.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, <2 x float> %ddx0, <2 x float> %ddy0, float 0.000000e+00, i1 false, <2 x i32> zeroinitializer)
  %c = extractvalue { <4 x float>, i8 } %s, 0
  %row = mul i32 %y, 17
  %lin = add i32 %row, %x
  %idx = zext i32 %lin to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %idx
  store <4 x float> %c, ptr addrspace(1) %p, align 16
  ret void
}

!air.kernel = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_samgq_compute, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15, !16}
!13 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!14 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!15 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!16 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
"""

# 4. B2 / 0049: Compute texture write to non-4-row-aligned linear IOSurface
SHADER_WRITE_TEX = AIR_HEADER + """
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)

define void @probe_write_tex(ptr addrspace(1) %tex, ptr addrspace(2) %params, <2 x i32> %gid) {
entry:
  %col = load <4 x float>, ptr addrspace(2) %params, align 16
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %tex, <2 x i32> %gid, <4 x float> %col, i32 0, i32 0)
  ret void
}

!air.kernel = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_write_tex, !11, !12}
!11 = !{}
!12 = !{!13, !14, !15}
!13 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"tex"}
!14 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4", !"air.arg_name", !"params"}
!15 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
"""

# 5a. A2 (0048 A830 32768 degenerate triangles quirk) + 0049 unpadded linear IOSurface render target
SHADER_VERT_DGEN = AIR_HEADER + """
define <4 x float> @probe_vert_dgen(ptr addrspace(1) %verts, i32 %vid) {
entry:
  %idx = zext i32 %vid to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %verts, i64 %idx
  %pos = load <4 x float>, ptr addrspace(1) %p, align 16
  ret <4 x float> %pos
}

!air.vertex = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_vert_dgen, !11, !12}
!11 = !{!13}
!12 = !{!14, !15}
!13 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!14 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"verts"}
!15 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
"""

# 5b. Fragment shader for 0048 / 0049
SHADER_FRAG_DGEN = AIR_HEADER + """
define <4 x float> @probe_frag_dgen(ptr addrspace(2) %color) {
entry:
  %c = load <4 x float>, ptr addrspace(2) %color, align 16
  ret <4 x float> %c
}

!air.fragment = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_frag_dgen, !11, !12}
!11 = !{!13}
!12 = !{!14}
!13 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!14 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
"""

# 6. A1 (0042 graceful compile error without abort)
SHADER_BAD_COMPILE = AIR_HEADER + """
declare i32 @air.unsupported_probe_intrinsic.i32(i32)

define void @probe_bad_compile(ptr addrspace(1) %out, i32 %tid) {
entry:
  %v = call i32 @air.unsupported_probe_intrinsic.i32(i32 %tid)
  store i32 %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_bad_compile, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!14 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
"""

# 7. B3 (--hang-test only): GPU infinite spin loop until sentinel 0xdeadbeef
SHADER_HANG_SPIN = AIR_HEADER + """
define void @probe_hang_spin(ptr addrspace(1) %flag, ptr addrspace(1) %out) {
entry:
  br label %spin

spin:
  %acc = phi i32 [ 0, %entry ], [ %next, %spin ]
  %v = load volatile i32, ptr addrspace(1) %flag, align 4
  %next = add i32 %acc, %v
  %done = icmp eq i32 %v, -559038737
  br i1 %done, label %exit, label %spin

exit:
  store i32 %next, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!10}
""" + AIR_COMMON_MD + """
!10 = !{ptr @probe_hang_spin, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"flag"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
"""

SHADERS = [
    ("probe_phi64_ubo", 2, SHADER_PHI64_UBO),
    ("probe_fiber_id", 2, SHADER_FIBER_ID),
    ("probe_samgq_compute", 2, SHADER_SAMGQ_COMPUTE),
    ("probe_write_tex", 2, SHADER_WRITE_TEX),
    ("probe_vert_dgen", 0, SHADER_VERT_DGEN),
    ("probe_frag_dgen", 1, SHADER_FRAG_DGEN),
    ("probe_bad_compile", 2, SHADER_BAD_COMPILE),
    ("probe_hang_spin", 2, SHADER_HANG_SPIN),
]


def find_llvm_as() -> str:
    found = shutil.which("llvm-as")
    if found:
        return found
    for cand in (
        "/opt/homebrew/opt/llvm/bin/llvm-as",
        "/opt/homebrew/opt/llvm@21/bin/llvm-as",
        "/opt/homebrew/opt/llvm@20/bin/llvm-as",
        "/opt/homebrew/opt/llvm@22/bin/llvm-as",
    ):
        if Path(cand).is_file():
            return cand
    raise RuntimeError("llvm-as not found in PATH or /opt/homebrew/opt/llvm*/bin")


def tag(name: bytes, payload: bytes) -> bytes:
    assert len(name) == 4
    return name + struct.pack("<H", len(payload)) + payload


def pack_metallib(llvm_as: str, tmpdir: Path) -> bytes:
    entries = []
    pub_sec = bytearray()
    prv_sec = bytearray()
    bc_sec = bytearray()

    for name, ftype, ir in SHADERS:
        ll = tmpdir / f"{name}.ll"
        bc = tmpdir / f"{name}.bc"
        ll.write_text(ir)
        subprocess.run([llvm_as, str(ll), "-o", str(bc)], check=True)
        raw_bc = bc.read_bytes()
        if raw_bc[:4] == b"\xde\xc0\x17\x0b":
            wrapped = raw_bc
        else:
            if len(raw_bc) & 3:
                raw_bc += b"\x00" * (4 - (len(raw_bc) & 3))
            wrapped = struct.pack("<IIIII", 0x0B17C0DE, 0, 20, len(raw_bc), 0xFFFFFFFF) + raw_bc

        pub_rel = len(pub_sec)
        prv_rel = len(prv_sec)
        bc_rel = len(bc_sec)
        pub_sec += struct.pack("<I", 8) + b"ENDT"
        prv_sec += struct.pack("<I", 8) + b"ENDT"
        bc_sec += wrapped

        body = (
            tag(b"NAME", name.encode("utf-8") + b"\x00")
            + tag(b"TYPE", bytes([ftype]))
            + tag(b"HASH", hashlib.sha256(wrapped).digest())
            + tag(b"OFFT", struct.pack("<QQQ", pub_rel, prv_rel, bc_rel))
            + tag(b"VERS", struct.pack("<HHHH", 2, 8, 4, 0))
            + tag(b"MDSZ", struct.pack("<Q", len(wrapped)))
            + b"ENDT"
        )
        entries.append(struct.pack("<I", 4 + len(body)) + body)

    funcs_entries = b"".join(entries)
    funcs_off = 0x58
    funcs_len = len(funcs_entries)  # MTLB excludes the 4-byte count prefix from funcs_len
    header_ext = tag(b"UUID", hashlib.sha256(bytes(bc_sec)).digest()[:16]) + b"ENDT"
    pub_off = funcs_off + 4 + funcs_len + len(header_ext)
    prv_off = pub_off + len(pub_sec)
    bc_off = prv_off + len(prv_sec)
    total = bc_off + len(bc_sec)

    hdr = (
        b"MTLB"
        + struct.pack("<HHHHHH", 1, 2, 9, 0x8200, 26, 6)
        + struct.pack(
            "<QQQQQQQQQ",
            total,
            funcs_off,
            funcs_len,
            pub_off,
            len(pub_sec),
            prv_off,
            len(prv_sec),
            bc_off,
            len(bc_sec),
        )
    )
    assert len(hdr) == 0x58
    return hdr + struct.pack("<I", len(entries)) + funcs_entries + header_ext + bytes(pub_sec) + bytes(prv_sec) + bytes(bc_sec)


AIR_VERIFY_C = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metallib.c"
#include "air_bitcode.c"
#include "air_module.c"

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *fp = fopen(argv[1], "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    rewind(fp);
    void *buf = malloc((size_t)sz);
    assert(buf && fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);

    struct air_metallib lib;
    const char *err = NULL;
    if (!air_metallib_parse(NULL, buf, (size_t)sz, &lib, &err)) {
        fprintf(stderr, "air_metallib_parse failed: %s\n", err ? err : "?");
        return 1;
    }
    assert(lib.num_functions == 8);
    for (unsigned i = 0; i < lib.num_functions; i++) {
        const struct air_metallib_function *f = &lib.functions[i];
        struct air_module *m = air_module_read(NULL, f->bitcode, f->bitcode_size, &err);
        if (!m) {
            fprintf(stderr, "air_module_read failed for %s: %s\n", f->name, err ? err : "?");
            return 1;
        }
        assert(m->num_functions >= 1);
    }
    free(buf);
    printf("air_metallib_parse + air_module_read: all %u shaders OK\n", lib.num_functions);
    return 0;
}
"""

STUB_MACROS = """\
#pragma once
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define ALIGN_POT(x, pot) (((x) + (pot) - 1) & ~((pot) - 1))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
"""

STUB_RALLOC = """\
#pragma once
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static inline void *ralloc_size(const void *ctx, size_t sz) { (void)ctx; return malloc(sz ? sz : 1); }
static inline void *rzalloc_size(const void *ctx, size_t sz) { (void)ctx; return calloc(1, sz ? sz : 1); }
static inline void *reralloc_size(const void *ctx, void *p, size_t sz) { (void)ctx; return realloc(p, sz ? sz : 1); }
static inline char *ralloc_strndup(const void *ctx, const char *s, size_t n) {
    (void)ctx; char *d = (char *)calloc(1, n + 1); if (d && s) memcpy(d, s, n); return d;
}
static inline char *ralloc_strdup(const void *ctx, const char *s) { return s ? ralloc_strndup(ctx, s, strlen(s)) : NULL; }
static inline char *ralloc_asprintf(const void *ctx, const char *fmt, ...) {
    (void)ctx; va_list ap; va_start(ap, fmt); int n = vsnprintf(NULL, 0, fmt, ap); va_end(ap);
    char *d = (char *)calloc(1, (size_t)n + 1);
    va_start(ap, fmt); vsnprintf(d, (size_t)n + 1, fmt, ap); va_end(ap);
    return d;
}
static inline void ralloc_free(void *p) { (void)p; }
static inline void *rerzalloc_size(const void *ctx, void *p, size_t old_sz, size_t new_sz) {
    (void)ctx;
    unsigned char *d = (unsigned char *)calloc(1, new_sz ? new_sz : 1);
    if (d && p && old_sz) memcpy(d, p, old_sz < new_sz ? old_sz : new_sz);
    free(p);
    return d;
}
#define rzalloc(ctx, type) ((type *)rzalloc_size(ctx, sizeof(type)))
#define rzalloc_array(ctx, type, n) ((type *)rzalloc_size(ctx, sizeof(type) * (size_t)(n)))
#define ralloc_array(ctx, type, n) ((type *)ralloc_size(ctx, sizeof(type) * (size_t)(n)))
#define reralloc(ctx, p, type, n) ((type *)reralloc_size(ctx, p, sizeof(type) * (size_t)(n)))
#define rerzalloc(ctx, p, type, old_n, new_n) ((type *)rerzalloc_size(ctx, p, sizeof(type) * (size_t)(old_n), sizeof(type) * (size_t)(new_n)))
"""

STUB_NIR_AIR = """\
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct air_metallib_function {
    char *name;
    int type;
    const uint8_t *bitcode;
    size_t bitcode_size;
};
struct air_metallib {
    uint16_t version_major, version_minor;
    unsigned num_functions;
    struct air_metallib_function *functions;
};
bool air_metallib_parse(void *mem_ctx, const void *data, size_t size,
                        struct air_metallib *lib, const char **error);
"""


def verify_metallib(mlib_path: Path, tmpdir: Path) -> None:
    sys.path.insert(0, str(USERLAND_ROOT / "tools"))
    import metallib  # type: ignore

    _, _, funcs = metallib.parse(str(mlib_path))
    assert len(funcs) == len(SHADERS), f"expected {len(SHADERS)} funcs, got {len(funcs)}"

    inc = tmpdir / "inc"
    (inc / "util").mkdir(parents=True, exist_ok=True)
    (inc / "util/macros.h").write_text(STUB_MACROS)
    (inc / "util/ralloc.h").write_text(STUB_RALLOC)
    (inc / "nir_air.h").write_text(STUB_NIR_AIR)
    for fn in ("air_metallib.c", "air_bitcode.h", "air_bitcode.c",
               "air_module.h", "air_module.c", "air_module_function.inc", "air_module_metadata.inc"):
        (inc / fn).write_text((AIR_DIR / fn).read_text())
    verifier = inc / "verify_air.c"
    verifier.write_text(AIR_VERIFY_C)
    vbin = tmpdir / "verify_air"
    subprocess.run(
        [
            "clang", "-std=c11", "-O1", "-fsanitize=address,undefined",
            f"-I{inc}", str(verifier), "-o", str(vbin),
        ],
        check=True,
    )
    res = subprocess.run([str(vbin), str(mlib_path)], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError("verify_air failed:\n" + res.stdout + res.stderr)
    print(res.stdout.strip())

    if sys.platform == "darwin":
        mtl_src = tmpdir / "verify_mtl.m"
        mtl_src.write_text(
            "#import <Foundation/Foundation.h>\n#import <Metal/Metal.h>\n#include <stdio.h>\n"
            "int main(int argc, char **argv) { @autoreleasepool {\n"
            "  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); if (!d) return 0;\n"
            "  NSData *data = [NSData dataWithContentsOfFile:@(argv[1])];\n"
            "  dispatch_data_t dd = dispatch_data_create(data.bytes, data.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);\n"
            "  NSError *err = nil; id<MTLLibrary> lib = [d newLibraryWithData:dd error:&err];\n"
            "  if (!lib) { fprintf(stderr, \"newLibraryWithData: %s\\n\", err.description.UTF8String); return 1; }\n"
            "  if (lib.functionNames.count != 8) { fprintf(stderr, \"count=%lu\\n\", (unsigned long)lib.functionNames.count); return 1; }\n"
            "  printf(\"Metal.framework newLibraryWithData: all %lu funcs OK\\n\", (unsigned long)lib.functionNames.count);\n"
            "} return 0; }\n"
        )
        mtl_bin = tmpdir / "verify_mtl"
        subprocess.run(
            ["clang", "-fobjc-arc", str(mtl_src), "-framework", "Foundation", "-framework", "Metal", "-o", str(mtl_bin)],
            check=True,
        )
        mres = subprocess.run([str(mtl_bin), str(mlib_path)], capture_output=True, text=True)
        if mres.returncode != 0:
            raise RuntimeError("verify_mtl failed:\n" + mres.stdout + mres.stderr)
        if mres.stdout.strip():
            print(mres.stdout.strip())


def write_metallib_header(data: bytes, out_h: Path) -> None:
    lines = ["/* Generated by build-gpu-erhai-probe.py */", "#pragma once", "#include <stddef.h>", "#include <stdint.h>"]
    lines.append(f"static const uint8_t kProbeMetallib[{len(data)}] = {{")
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    out_h.write_text("\n".join(lines) + "\n")


def compile_arm64e(header_dir: Path, out_bin: Path) -> None:
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "/usr/bin/xcrun", "-sdk", "iphoneos", "clang",
        "-arch", "arm64e", "-miphoneos-version-min=26.0", "-Os", "-fobjc-arc",
        "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations",
        f"-I{header_dir}",
        str(HERE / "gpu_erhai_probe.m"),
        "-framework", "Foundation", "-framework", "Metal",
        "-framework", "IOSurface", "-framework", "IOKit",
        "-o", str(out_bin),
    ]
    subprocess.run(cmd, check=True)
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", str(out_bin)], check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--output", type=Path, help="Output arm64e executable path")
    ap.add_argument("--self-test", action="store_true", help="Verify metallib + arm64e compile in temp dir")
    args = ap.parse_args()

    llvm_as = find_llvm_as()
    with tempfile.TemporaryDirectory(prefix="gpu-erhai-probe-") as td:
        tmp = Path(td)
        mlib_bytes = pack_metallib(llvm_as, tmp)
        mlib_path = tmp / "probe.metallib"
        mlib_path.write_bytes(mlib_bytes)
        verify_metallib(mlib_path, tmp)
        write_metallib_header(mlib_bytes, tmp / "gpu_erhai_probe_metallib.h")
        out_bin = args.output if args.output else (tmp / "gpu_erhai_probe")
        compile_arm64e(tmp, out_bin)
        print(f"arm64e probe compiled and signed: {out_bin} ({out_bin.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
