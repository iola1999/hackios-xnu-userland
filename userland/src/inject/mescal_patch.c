/* mescal_patch.c: see mescal_patch.h. */
#include "mescal_patch.h"

#include <string.h>

/* AArch64 absolute branch: LDR X16, #8 ; BR X16 ; .quad target. */
#define INSN_LDR_X16_PCREL8 0x58000050u
#define INSN_BR_X16         0xD61F0200u

/*
 * Reject any instruction whose behaviour depends on its own address, because it
 * would change meaning once relocated into the trampoline. This is a deny list
 * of the PC-relative encodings: unconditional B/BL, conditional B, compare and
 * test branches, ADR/ADRP, and the PC-relative literal loads. Everything else
 * (the register saves and moves that make up the prologue here) is accepted.
 */
int
mescal_insn_is_position_independent(uint32_t insn)
{
	if ((insn & 0x7C000000u) == 0x14000000u)
		return 0; /* B (0x14...) and BL (0x94...) share bits 26..30 */
	if ((insn & 0xFF000010u) == 0x54000000u)
		return 0; /* B.cond */
	if ((insn & 0x7E000000u) == 0x34000000u)
		return 0; /* CBZ / CBNZ */
	if ((insn & 0x7E000000u) == 0x36000000u)
		return 0; /* TBZ / TBNZ */
	if ((insn & 0x1F000000u) == 0x10000000u)
		return 0; /* ADR / ADRP */
	if ((insn & 0x3B000000u) == 0x18000000u)
		return 0; /* LDR (literal), incl. LDRSW/prefetch literal */
	return 1;
}

static void
put_u32(void *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void
put_u64(void *p, uint64_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void
build_abs_branch(uint8_t out[MESCAL_PATCH_BYTES], uint64_t target)
{
	put_u32(out + 0, INSN_LDR_X16_PCREL8);
	put_u32(out + 4, INSN_BR_X16);
	put_u64(out + 8, target);
}

int
mescal_install_entry_hook(const mescal_mem_ops *ops, uint64_t fn,
                          uint64_t hook_addr, uint64_t tramp_addr,
                          void *tramp_buf, size_t tramp_cap,
                          size_t page_size)
{
	if (ops == NULL || ops->protect == NULL || ops->read == NULL || ops->write == NULL)
		return -1;
	if (fn == 0u || hook_addr == 0u || tramp_addr == 0u || tramp_buf == NULL)
		return -1;
	if (tramp_cap < MESCAL_TRAMPOLINE_BYTES)
		return -1;
	if (page_size == 0u || (page_size & (page_size - 1u)) != 0u)
		return -1;

	uint8_t prologue[MESCAL_PATCH_BYTES];
	if (ops->read(fn, prologue, sizeof(prologue)) != 0)
		return -2;

	for (size_t i = 0; i < MESCAL_PATCH_BYTES; i += 4u) {
		uint32_t insn;
		memcpy(&insn, prologue + i, sizeof(insn));
		if (!mescal_insn_is_position_independent(insn))
			return -3; /* fail-closed: leave fn untouched */
	}

	/* Trampoline: the relocated prologue, then a branch back to fn+16. */
	uint8_t tramp[MESCAL_TRAMPOLINE_BYTES];
	memcpy(tramp, prologue, MESCAL_PATCH_BYTES);
	build_abs_branch(tramp + MESCAL_PATCH_BYTES, fn + MESCAL_PATCH_BYTES);
	memcpy(tramp_buf, tramp, MESCAL_TRAMPOLINE_BYTES);
	if (ops->write(tramp_addr, tramp, MESCAL_TRAMPOLINE_BYTES) != 0)
		return -4;

	/* Entry: absolute branch to the hook. Keep the page writable only here. */
	uint8_t entry[MESCAL_PATCH_BYTES];
	build_abs_branch(entry, hook_addr);

	uint64_t fn_page = fn & ~((uint64_t)page_size - 1u);
	int span = ((fn & ((uint64_t)page_size - 1u)) + MESCAL_PATCH_BYTES > page_size) ? 2 : 1;
	size_t prot_len = (size_t)span * page_size;

	if (ops->protect(fn_page, prot_len, 1) != 0)
		return -5;
	int wrc = ops->write(fn, entry, MESCAL_PATCH_BYTES);
	int prc = ops->protect(fn_page, prot_len, 0);
	if (wrc != 0 || prc != 0)
		return -6;

	uint8_t check[MESCAL_PATCH_BYTES];
	if (ops->read(fn, check, sizeof(check)) != 0)
		return -7;
	if (memcmp(check, entry, sizeof(check)) != 0)
		return -8;

	return 0;
}
