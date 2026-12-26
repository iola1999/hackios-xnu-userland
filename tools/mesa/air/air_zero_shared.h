/* Copyright © 2026 Darwin on annibale contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef AIR_ZERO_SHARED_H
#define AIR_ZERO_SHARED_H

#include "nir.h"
#include "nir_builder.h"

/*
 * Metal guarantees that threadgroup (workgroup shared) memory reads zero until a thread writes
 * it, while Gallium/ir3 leaves on-chip local memory uninitialized across workgroups. Prepend a
 * parallel workgroup zero-fill loop over [base_bytes, base_bytes + ALIGN_POT(size_bytes, 4))
 * followed by a workgroup control+memory barrier at the top of the compute entry point, before
 * any partial-grid early return in the kernel body so every lane participates in zeroing and
 * reaches the barrier.
 */
static inline unsigned
air_shared_zero_words(unsigned size_bytes)
{
   if (size_bytes == 0)
      return 0;
   return (size_bytes + 3u) / 4u;
}

static inline bool
air_nir_zero_shared_mem(nir_shader *nir, unsigned base_bytes, unsigned size_bytes)
{
   if (!nir || nir->info.stage != MESA_SHADER_COMPUTE || size_bytes == 0)
      return false;

   unsigned words = air_shared_zero_words(size_bytes);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl)
      return false;

   nir_builder zb = nir_builder_at(nir_before_impl(impl));
   nir_def *tid = nir_load_local_invocation_index(&zb);
   nir_def *wg = nir_load_workgroup_size(&zb);
   nir_def *threads = nir_imul(&zb,
                               nir_imul(&zb, nir_channel(&zb, wg, 0),
                                             nir_channel(&zb, wg, 1)),
                               nir_channel(&zb, wg, 2));

   nir_variable *idx_var =
      nir_local_variable_create(impl, glsl_uint_type(), "__air_tg_zero_idx");
   nir_store_var(&zb, idx_var, tid, 0x1);

   nir_loop *loop = nir_push_loop(&zb);
   {
      nir_def *idx = nir_load_var(&zb, idx_var);
      nir_break_if(&zb, nir_uge(&zb, idx, nir_imm_int(&zb, words)));
      nir_def *byte_off = nir_ishl_imm(&zb, idx, 2);
      nir_store_shared(&zb, nir_imm_int(&zb, 0), byte_off,
                       .base = base_bytes, .write_mask = 0x1, .align_mul = 4);
      nir_store_var(&zb, idx_var, nir_iadd(&zb, idx, threads), 0x1);
   }
   nir_pop_loop(&zb, loop);

   nir_barrier(&zb,
               .execution_scope = SCOPE_WORKGROUP,
               .memory_scope = SCOPE_WORKGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL,
               .memory_modes = nir_var_mem_shared);
   nir->info.uses_control_barrier = true;
   nir->info.uses_memory_barrier = true;
   return true;
}

#endif /* AIR_ZERO_SHARED_H */
