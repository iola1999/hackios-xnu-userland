/*
 * mescal_patch.h: install a fail-closed entry hook on an arm64 function.
 *
 * WDSJWTMescalSigner.sign is defined inside WeatherDaemon and called from
 * WeatherDaemon itself, so dyld interposition (which only rebinds imports)
 * cannot reach it. The weather signing path is Swift, so method_setImplementation
 * cannot reach it either. The only in-process seam is rewriting the function's
 * entry, the same mechanism AGENTS.md section 6 authorises for CommCenter.
 *
 * This module builds the entry stub and the call-through trampoline and verifies
 * the overwritten prologue words are position-independent before touching
 * anything. The memory primitives are injected so the byte-building and the
 * refusal logic are unit-tested on the host (tools/tests/test-mescal-patch.py)
 * against a plain buffer; the device binds vm_protect-backed primitives.
 *
 * It installs the branch only; it does not read arguments, build Swift values,
 * or change any activation, authentication, carrier, certificate or FairPlay
 * behaviour. On any mismatch it writes nothing and returns non-zero so the
 * caller leaves the original untouched.
 */
#ifndef ANNIBALE_MESCAL_PATCH_H
#define ANNIBALE_MESCAL_PATCH_H

#include <stddef.h>
#include <stdint.h>

/* Bytes overwritten at the entry and the fixed trampoline size. */
#define MESCAL_PATCH_BYTES 16u
#define MESCAL_TRAMPOLINE_BYTES 32u

/*
 * Memory primitives. protect(addr, size, writable): writable != 0 asks for a
 * private writable copy of the page (VM_PROT_READ|WRITE|COPY), writable == 0
 * restores read/execute. read/write move size bytes. Each returns 0 on success.
 */
typedef struct {
	int (*protect)(uint64_t addr, size_t size, int writable);
	int (*read)(uint64_t addr, void *buf, size_t size);
	int (*write)(uint64_t addr, const void *buf, size_t size);
} mescal_mem_ops;

/*
 * Install an entry hook on fn:
 *   - read the first 16 bytes (4 instructions) of fn,
 *   - refuse (return < 0) unless all four are position-independent (no B, BL,
 *     B.cond, CBZ/CBNZ, TBZ/TBNZ, ADR, ADRP, or PC-relative LDR), so relocating
 *     them to the trampoline keeps their meaning,
 *   - fill tramp_buf with the four relocated instructions followed by an
 *     absolute branch to fn+16, and write it to tramp_addr,
 *   - overwrite fn's first 16 bytes with an absolute branch to hook_addr,
 *     making fn's page writable across the write and restoring it after,
 *   - read the entry back and confirm it matches.
 *
 * tramp_cap must be at least MESCAL_TRAMPOLINE_BYTES. page_size must be a power
 * of two. Returns 0 on success, negative on refusal or any primitive failure;
 * nothing is written to fn unless every earlier step succeeded.
 */
int mescal_install_entry_hook(const mescal_mem_ops *ops, uint64_t fn,
                              uint64_t hook_addr, uint64_t tramp_addr,
                              void *tramp_buf, size_t tramp_cap,
                              size_t page_size);

/* Expose the position-independence test for direct host coverage. */
int mescal_insn_is_position_independent(uint32_t insn);

#endif /* ANNIBALE_MESCAL_PATCH_H */
