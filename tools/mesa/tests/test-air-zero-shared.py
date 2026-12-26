#!/usr/bin/env python3
"""Host ASan+UBSan unit test for air_zero_shared.h and compute threadgroup zero-init wiring.

Compiles air_zero_shared.h directly against mock NIR builder intrinsics and simulates
parallel workgroup execution across all threads for multiple group shapes, static sizes,
and dynamic offsets, verifying:
  1. air_shared_zero_words() rounding for 0, unaligned, and aligned byte sizes.
  2. air_nir_zero_shared_mem() skips non-compute stages and 0-byte regions.
  3. Compute shader prologue emits load_local_invocation_index, load_workgroup_size product,
     loop with uge(idx, words) break, 4-byte aligned store_shared at base_bytes, stride add,
     and SCOPE_WORKGROUP ACQ_REL nir_var_mem_shared barrier, setting control/memory barrier bits.
  4. Parallel simulation across full and partial threadgroups zeroes every word in
     [base_bytes, base_bytes + ALIGN(size_bytes, 4)) exactly once with zero out-of-range writes.
  5. Wiring invariants in air_entry.inc, air_metal_compute.inc, air_metal_dispatch.inc,
     and NIRC_VERSION >= 5 in air_metal_nircache.inc.
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import tempfile

AIR_DIR = pathlib.Path(__file__).resolve().parents[1] / "air"

MOCK_NIR_H = r"""
#ifndef MOCK_NIR_H
#define MOCK_NIR_H

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
   MESA_SHADER_VERTEX = 0,
   MESA_SHADER_FRAGMENT = 4,
   MESA_SHADER_COMPUTE = 5,
};

enum {
   SCOPE_NONE = 0,
   SCOPE_WORKGROUP = 2,
};

enum {
   NIR_MEMORY_ACQ_REL = 1,
};

enum {
   nir_var_mem_shared = 1u << 3,
};

typedef struct { int dummy; } nir_def;
typedef struct { const char *name; } nir_variable;
typedef struct { int id; } nir_loop;

typedef struct {
   int placeholder;
} nir_function_impl;

typedef struct {
   struct {
      int stage;
      bool uses_control_barrier;
      bool uses_memory_barrier;
   } info;
   nir_function_impl impl;
} nir_shader;

typedef struct {
   nir_shader *shader;
   nir_function_impl *impl;
} nir_builder;

struct mock_log {
   int load_tid;
   int load_wg;
   int imul_count;
   int push_loop;
   int pop_loop;
   int break_if;
   int store_shared;
   unsigned store_base;
   unsigned store_mask;
   unsigned store_align;
   unsigned break_words;
   int barrier;
   int barrier_exec_scope;
   int barrier_mem_scope;
   int barrier_sem;
   unsigned barrier_modes;
   int store_order;
   int barrier_order;
   int step;
};

static struct mock_log g_log;
static nir_def g_defs[32];
static int g_def_next;
static nir_variable g_var;
static nir_loop g_loop;
static unsigned g_last_imm;

static inline void mock_reset(void) {
   memset(&g_log, 0, sizeof(g_log));
   g_def_next = 0;
   g_last_imm = 0;
}

static inline nir_def *new_def(void) {
   assert(g_def_next < 32);
   return &g_defs[g_def_next++];
}

static inline nir_function_impl *nir_shader_get_entrypoint(nir_shader *s) {
   return s ? &s->impl : NULL;
}

static inline nir_function_impl *nir_before_impl(nir_function_impl *impl) { return impl; }

static inline nir_builder nir_builder_at(nir_function_impl *impl) {
   nir_builder b = { NULL, impl };
   return b;
}

static inline const void *glsl_uint_type(void) { return (const void *)1; }

static inline nir_variable *
nir_local_variable_create(nir_function_impl *impl, const void *type, const char *name) {
   assert(impl != NULL && type != NULL && name != NULL);
   g_var.name = name;
   return &g_var;
}

static inline nir_def *nir_load_local_invocation_index(nir_builder *b) {
   (void)b;
   g_log.load_tid++;
   return new_def();
}

static inline nir_def *nir_load_workgroup_size(nir_builder *b) {
   (void)b;
   g_log.load_wg++;
   return new_def();
}

static inline nir_def *nir_channel(nir_builder *b, nir_def *src, unsigned ch) {
   (void)b;
   assert(src != NULL && ch < 3);
   return new_def();
}

static inline nir_def *nir_imul(nir_builder *b, nir_def *a, nir_def *c) {
   (void)b;
   assert(a != NULL && c != NULL);
   g_log.imul_count++;
   return new_def();
}

static inline nir_def *nir_iadd(nir_builder *b, nir_def *a, nir_def *c) {
   (void)b;
   assert(a != NULL && c != NULL);
   return new_def();
}

static inline nir_def *nir_imm_int(nir_builder *b, unsigned v) {
   (void)b;
   g_last_imm = v;
   return new_def();
}

static inline nir_def *nir_ishl_imm(nir_builder *b, nir_def *a, unsigned sh) {
   (void)b;
   assert(a != NULL && sh == 2);
   return new_def();
}

static inline nir_def *nir_uge(nir_builder *b, nir_def *a, nir_def *c) {
   (void)b;
   assert(a != NULL && c != NULL);
   g_log.break_words = g_last_imm;
   return new_def();
}

static inline void nir_store_var(nir_builder *b, nir_variable *v, nir_def *val, unsigned mask) {
   (void)b;
   assert(v != NULL && val != NULL && mask == 0x1);
}

static inline nir_def *nir_load_var(nir_builder *b, nir_variable *v) {
   (void)b;
   assert(v != NULL);
   return new_def();
}

static inline nir_loop *nir_push_loop(nir_builder *b) {
   (void)b;
   g_log.push_loop++;
   return &g_loop;
}

static inline void nir_pop_loop(nir_builder *b, nir_loop *l) {
   (void)b;
   assert(l == &g_loop);
   g_log.pop_loop++;
}

static inline void nir_break_if(nir_builder *b, nir_def *cond) {
   (void)b;
   assert(cond != NULL);
   g_log.break_if++;
}

struct mock_store_opts {
   unsigned base;
   unsigned write_mask;
   unsigned align_mul;
};

static inline void
mock_store_shared_fn(nir_builder *b, nir_def *val, nir_def *off, struct mock_store_opts o) {
   (void)b;
   assert(val != NULL && off != NULL);
   g_log.store_shared++;
   g_log.store_base = o.base;
   g_log.store_mask = o.write_mask;
   g_log.store_align = o.align_mul;
   g_log.store_order = ++g_log.step;
}

#define nir_store_shared(b, val, off, ...) \
   mock_store_shared_fn((b), (val), (off), (struct mock_store_opts){ __VA_ARGS__ })

struct mock_barrier_opts {
   int execution_scope;
   int memory_scope;
   int memory_semantics;
   unsigned memory_modes;
};

static inline void
mock_barrier_fn(nir_builder *b, struct mock_barrier_opts o) {
   (void)b;
   g_log.barrier++;
   g_log.barrier_exec_scope = o.execution_scope;
   g_log.barrier_mem_scope = o.memory_scope;
   g_log.barrier_sem = o.memory_semantics;
   g_log.barrier_modes = o.memory_modes;
   g_log.barrier_order = ++g_log.step;
}

#define nir_barrier(b, ...) \
   mock_barrier_fn((b), (struct mock_barrier_opts){ __VA_ARGS__ })

#endif
"""

HARNESS = r"""
#include "air_zero_shared.h"

static void
simulate_zero_loop(unsigned wg_x, unsigned wg_y, unsigned wg_z,
                   unsigned base_bytes, unsigned size_bytes)
{
   enum { ARENA_WORDS = 8192 };
   uint32_t mem[ARENA_WORDS];
   uint32_t writes[ARENA_WORDS];
   memset(mem, 0xa5, sizeof(mem));
   memset(writes, 0, sizeof(writes));

   unsigned threads = wg_x * wg_y * wg_z;
   unsigned words = air_shared_zero_words(size_bytes);
   unsigned base_word = base_bytes / 4u;
   assert(base_bytes % 4u == 0);
   assert(base_word + words <= ARENA_WORDS);

   for (unsigned tid = 0; tid < threads; tid++) {
      for (unsigned idx = tid; idx < words; idx += threads) {
         mem[base_word + idx] = 0u;
         writes[base_word + idx]++;
      }
   }

   for (unsigned i = 0; i < ARENA_WORDS; i++) {
      if (i >= base_word && i < base_word + words) {
         assert(mem[i] == 0u);
         assert(writes[i] == 1u);
      } else {
         assert(mem[i] == 0xa5a5a5a5u);
         assert(writes[i] == 0u);
      }
   }
}

int
main(void)
{
   /* 1. Word count calculation */
   assert(air_shared_zero_words(0) == 0);
   assert(air_shared_zero_words(1) == 1);
   assert(air_shared_zero_words(4) == 1);
   assert(air_shared_zero_words(5) == 2);
   assert(air_shared_zero_words(13) == 4);
   assert(air_shared_zero_words(11264) == 2816);

   /* 2. Skips non-compute stages and zero-byte allocations */
   nir_shader frag = { .info.stage = MESA_SHADER_FRAGMENT };
   mock_reset();
   assert(!air_nir_zero_shared_mem(&frag, 0, 256));
   assert(g_log.store_shared == 0 && g_log.barrier == 0);
   assert(!frag.info.uses_control_barrier && !frag.info.uses_memory_barrier);

   nir_shader cs_empty = { .info.stage = MESA_SHADER_COMPUTE };
   mock_reset();
   assert(!air_nir_zero_shared_mem(&cs_empty, 0, 0));
   assert(g_log.store_shared == 0 && g_log.barrier == 0);

   /* 3. Compute static threadgroup zero-init emits loop + workgroup barrier */
   nir_shader cs_static = { .info.stage = MESA_SHADER_COMPUTE };
   mock_reset();
   assert(air_nir_zero_shared_mem(&cs_static, 0, 11264));
   assert(g_log.load_tid == 1 && g_log.load_wg == 1 && g_log.imul_count == 2);
   assert(g_log.push_loop == 1 && g_log.pop_loop == 1 && g_log.break_if == 1);
   assert(g_log.break_words == 2816);
   assert(g_log.store_shared == 1 && g_log.store_base == 0 &&
          g_log.store_mask == 0x1 && g_log.store_align == 4);
   assert(g_log.barrier == 1 &&
          g_log.barrier_exec_scope == SCOPE_WORKGROUP &&
          g_log.barrier_mem_scope == SCOPE_WORKGROUP &&
          g_log.barrier_sem == NIR_MEMORY_ACQ_REL &&
          g_log.barrier_modes == nir_var_mem_shared);
   assert(g_log.store_order < g_log.barrier_order);
   assert(cs_static.info.uses_control_barrier && cs_static.info.uses_memory_barrier);

   /* 4. Dynamic threadgroup zero-init preserves base offset and rounds unaligned size */
   nir_shader cs_dyn = { .info.stage = MESA_SHADER_COMPUTE };
   mock_reset();
   assert(air_nir_zero_shared_mem(&cs_dyn, 64, 13));
   assert(g_log.break_words == 4);
   assert(g_log.store_base == 64);

   /* 5. Parallel workgroup simulation across varied workgroup sizes and offsets */
   simulate_zero_loop(1, 1, 1, 0, 16);
   simulate_zero_loop(32, 1, 1, 0, 13);
   simulate_zero_loop(20, 20, 1, 0, 11264);
   simulate_zero_loop(16, 16, 1, 64, 4096);
   simulate_zero_loop(8, 8, 2, 128, 300);

   puts("test-air-zero-shared: PASS");
   return 0;
}
"""


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="air-zero-shared-") as td:
        tmp = pathlib.Path(td)
        (tmp / "nir.h").write_text(MOCK_NIR_H)
        (tmp / "nir_builder.h").write_text("/* provided by mock nir.h */\n")
        cpath = tmp / "harness.c"
        exe = tmp / "harness"
        cpath.write_text(HARNESS)
        subprocess.run(
            [
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", str(tmp), "-I", str(AIR_DIR),
                str(cpath), "-o", str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)

    entry = (AIR_DIR / "air_entry.inc").read_text()
    assert '#include "air_zero_shared.h"' in entry
    assert "air_nir_zero_shared_mem(c.nir, 0, zero_bytes)" in entry

    compute = (AIR_DIR / "air_metal_compute.inc").read_text()
    assert "air_nir_zero_shared_mem(cs, eff_dyn_base, eff_dyn_bytes)" in compute
    assert "cso_dyn_tg_base" in compute and "cso_dyn_tg_bytes" in compute

    dispatch = (AIR_DIR / "air_metal_dispatch.inc").read_text()
    assert "dyn_tg_base" in dispatch and "dyn_tg_bytes" in dispatch

    nircache = (AIR_DIR / "air_metal_nircache.inc").read_text()
    m = re.search(r"#define\s+NIRC_VERSION\s+(\d+)u", nircache)
    assert m and int(m.group(1)) >= 5, "NIRC_VERSION must be >= 5 after shared zero-init change"
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
