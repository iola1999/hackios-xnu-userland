#!/usr/bin/env python3
"""Host test for the entry-hook installer (src/inject/mescal_patch.c).

Runs the byte-building and the fail-closed refusal against a flat arena under
ASan/UBSan, using the real first 16 bytes of WDSJWTMescalSigner.sign from 23G90.
It does not patch live code, resolve symbols, or run the hook; those are device
concerns verified by the on-device probe.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "userland/src/inject/mescal_patch.c"
INC = ROOT / "userland/src/inject"

# WDSJWTMescalSigner.sign prologue (23G90, unslid 0x1b857b70c), read with dsc.py:
# PACIBSP; STR X28,[SP,#-0x60]!; STP X27,X26,[SP,#0x10]; STP X25,X24,[SP,#0x20].
REAL_PROLOGUE = "0x7f,0x23,0x03,0xd5, 0xfc,0x0f,0x1a,0xf8, 0xfb,0x6b,0x01,0xa9, 0xf9,0x63,0x02,0xa9"

TEST = r'''
#include "mescal_patch.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

static uint8_t arena[0x8000];
static const uint64_t BASE = 0x100000000ull;
static int protect_fail = 0, protect_calls = 0;

static int a_protect(uint64_t addr, size_t size, int writable) {
    (void)addr; (void)size; (void)writable; protect_calls++;
    return protect_fail ? -1 : 0;
}
static int a_read(uint64_t addr, void *buf, size_t size) {
    if (addr < BASE || addr - BASE + size > sizeof(arena)) return -1;
    memcpy(buf, arena + (addr - BASE), size); return 0;
}
static int a_write(uint64_t addr, const void *buf, size_t size) {
    if (addr < BASE || addr - BASE + size > sizeof(arena)) return -1;
    memcpy(arena + (addr - BASE), buf, size); return 0;
}
static const mescal_mem_ops OPS = { a_protect, a_read, a_write };

static const uint8_t REAL[16] = { ''' + REAL_PROLOGUE + r''' };

static uint32_t rd32(uint64_t off) { uint32_t v; memcpy(&v, arena + off, 4); return v; }
static uint64_t rd64(uint64_t off) { uint64_t v; memcpy(&v, arena + off, 8); return v; }

int main(void) {
    /* Classifier: PC-relative encodings rejected, prologue ops accepted. */
    assert(!mescal_insn_is_position_independent(0x14000005u)); /* B */
    assert(!mescal_insn_is_position_independent(0x94000005u)); /* BL */
    assert(!mescal_insn_is_position_independent(0x54000000u)); /* B.cond */
    assert(!mescal_insn_is_position_independent(0x34000040u)); /* CBZ */
    assert(!mescal_insn_is_position_independent(0x36000040u)); /* TBZ */
    assert(!mescal_insn_is_position_independent(0x90000000u)); /* ADRP */
    assert(!mescal_insn_is_position_independent(0x10000000u)); /* ADR */
    assert(!mescal_insn_is_position_independent(0x58000050u)); /* LDR literal */
    assert(mescal_insn_is_position_independent(0xd503237fu));  /* PACIBSP */
    assert(mescal_insn_is_position_independent(0xa9016bfbu));  /* STP */
    assert(mescal_insn_is_position_independent(0xaa1403f8u));  /* MOV X24,X20 */
    assert(mescal_insn_is_position_independent(0xf81a0ffcu));  /* STR X28 pre-index */

    const uint64_t fn = BASE + 0x100;
    const uint64_t tramp = BASE + 0x2000;
    const uint64_t hook = 0xC0FFEE0012345678ull;
    const size_t page = 0x4000;

    /* Success: real prologue installs cleanly. */
    memset(arena, 0, sizeof(arena));
    memcpy(arena + 0x100, REAL, 16);
    uint8_t trampbuf[MESCAL_TRAMPOLINE_BYTES];
    protect_fail = 0; protect_calls = 0;
    int rc = mescal_install_entry_hook(&OPS, fn, hook, tramp, trampbuf, sizeof(trampbuf), page);
    assert(rc == 0);
    /* Entry: LDR X16,#8 ; BR X16 ; .quad hook */
    assert(rd32(0x100) == 0x58000050u);
    assert(rd32(0x104) == 0xD61F0200u);
    assert(rd64(0x108) == hook);
    /* Trampoline: original 16 bytes, then LDR/BR, then .quad fn+16 */
    assert(memcmp(arena + 0x2000, REAL, 16) == 0);
    assert(rd32(0x2010) == 0x58000050u);
    assert(rd32(0x2014) == 0xD61F0200u);
    assert(rd64(0x2018) == fn + 16);
    assert(memcmp(trampbuf, arena + 0x2000, MESCAL_TRAMPOLINE_BYTES) == 0);
    /* Page was made writable then restored (two protect calls). */
    assert(protect_calls == 2);

    /* Refusal: a PC-relative instruction in the prologue leaves fn untouched. */
    memset(arena, 0, sizeof(arena));
    uint8_t bad[16]; memcpy(bad, REAL, 16);
    uint32_t bl = 0x94000010u; memcpy(bad + 4, &bl, 4); /* 2nd word is a BL */
    memcpy(arena + 0x100, bad, 16);
    protect_fail = 0; protect_calls = 0;
    rc = mescal_install_entry_hook(&OPS, fn, hook, tramp, trampbuf, sizeof(trampbuf), page);
    assert(rc == -3);
    assert(memcmp(arena + 0x100, bad, 16) == 0); /* unchanged */
    assert(protect_calls == 0);                  /* never made writable */

    /* Protect failure: refuse and leave the entry unchanged. */
    memset(arena, 0, sizeof(arena));
    memcpy(arena + 0x100, REAL, 16);
    protect_fail = 1; protect_calls = 0;
    rc = mescal_install_entry_hook(&OPS, fn, hook, tramp, trampbuf, sizeof(trampbuf), page);
    assert(rc == -5);
    assert(memcmp(arena + 0x100, REAL, 16) == 0);

    /* Too-small trampoline buffer rejected. */
    uint8_t small[8];
    rc = mescal_install_entry_hook(&OPS, fn, hook, tramp, small, sizeof(small), page);
    assert(rc == -1);

    printf("mescal-patch: all checks passed\n");
    return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        test_c = tmp / "test.c"
        test_c.write_text(TEST)
        binary = tmp / "t"
        subprocess.run(["cc", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-Wall", "-Wextra", "-Werror", "-O1", "-I", str(INC),
                        str(test_c), str(SRC), "-o", str(binary)], check=True)
        r = subprocess.run([str(binary)], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        if r.returncode != 0:
            sys.exit(1)


if __name__ == "__main__":
    main()
