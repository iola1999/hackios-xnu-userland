#!/usr/bin/env python3
"""Host ASan+UBSan and subset tests for narrowed AIR->NIR disk cache key."""

import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

USERLAND = Path(__file__).resolve().parents[3]
REPO = USERLAND.parent
AIR_DIR = USERLAND / "tools/mesa/air"
NIRCACHE_INC = AIR_DIR / "air_metal_nircache.inc"
BUILD_AIR_PY = REPO / "tools/k90auto/build-air.py"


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


C_HARNESS = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <dlfcn.h>
#include <mach-o/loader.h>
#endif

#define NIRC_DEFAULT_DIR "/private/var/db/annibale-nircache"

__UUID_FN__
__KEY_FN__
__PATHS_FN__

int main(void) {
    char bucket[PATH_MAX], udir[PATH_MAX], fpath[PATH_MAX], uuid[37];
    assert(setenv("RWA_NIR_CACHE_DIR", "/tmp/test-nirc", 1) == 0);
    assert(nircache_uuid_string(uuid));
    assert(nircache_paths("deadbeef01234567", bucket, sizeof(bucket),
                          udir, sizeof(udir), fpath, sizeof(fpath)));
    printf("UUID=%s\nUDIR=%s\nFPATH=%s\n", uuid, udir, fpath);
    return 0;
}
'''


def compile_and_probe(c_code: str, extra_flags: list[str]) -> dict[str, str]:
    with tempfile.TemporaryDirectory(prefix="air-nircache-key-") as tmp:
        src = Path(tmp) / "probe.c"
        exe = Path(tmp) / "probe"
        src.write_text(c_code)
        subprocess.run(
            [
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                *extra_flags, str(src), "-o", str(exe),
            ],
            check=True,
        )
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
        res: dict[str, str] = {}
        for line in out.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                res[k] = v
        return res


def test_c_key_selection() -> None:
    text = NIRCACHE_INC.read_text()
    code = (
        C_HARNESS
        .replace("__UUID_FN__", extract_fn(text, "static bool\nnircache_uuid_string("))
        .replace("__KEY_FN__", extract_fn(text, "static bool\nnircache_compiler_key("))
        .replace("__PATHS_FN__", extract_fn(text, "static bool\nnircache_paths("))
    )

    # 1. Valid RWA_NIR_COMPILER_ID overrides LC_UUID and stays stable across distinct builds.
    cid = "air-0123456789abcdef0123456789abcdef"
    r1 = compile_and_probe(code, [f'-DRWA_NIR_COMPILER_ID="{cid}"', "-DDUMMY_BUILD=1"])
    r2 = compile_and_probe(code + "\nint extra_sym_for_new_uuid(void) { return 7; }\n",
                           [f'-DRWA_NIR_COMPILER_ID="{cid}"'])
    assert r1["UDIR"] == f"/tmp/test-nirc/{cid}", r1
    assert r2["UDIR"] == f"/tmp/test-nirc/{cid}", r2
    assert r1["FPATH"] == f"/tmp/test-nirc/{cid}/de/deadbeef01234567", r1

    # 2. Invalid compiler IDs (path traversal, too short, empty) fall back to LC_UUID.
    for bad in ("../escape/dir", "short", "", "bad space id"):
        rb = compile_and_probe(code, [f'-DRWA_NIR_COMPILER_ID="{bad}"'])
        assert rb["UDIR"] == f"/tmp/test-nirc/{rb['UUID']}", (bad, rb)

    # 3. Unset RWA_NIR_COMPILER_ID falls back cleanly to LC_UUID.
    rf = compile_and_probe(code, [])
    assert rf["UDIR"] == f"/tmp/test-nirc/{rf['UUID']}", rf
    print("PASS C nircache_compiler_key selection & fallback")


def test_build_air_compiler_subset() -> None:
    spec = importlib.util.spec_from_file_location("build_air", BUILD_AIR_PY)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    assert set(mod.NIR_COMPILER_FILES).issubset(set(mod.FILES))
    for name in mod.NIR_COMPILER_FILES:
        assert (AIR_DIR / name).is_file(), f"missing compiler file {name}"

    # Runtime-only files must NOT be in NIR_COMPILER_FILES.
    runtime_only = (
        "air_metal.c", "air_metal_copy.inc", "air_metal_texture.inc",
        "air_metal_bind.inc", "air_metal_render_draw.inc", "air_metal_fence.inc",
    )
    for name in runtime_only:
        assert name not in mod.NIR_COMPILER_FILES, f"runtime file leaked into compiler subset: {name}"

    with tempfile.TemporaryDirectory(prefix="air-subset-") as tmp:
        src = Path(tmp) / "air"
        shutil.copytree(AIR_DIR, src)
        base = mod.nir_compiler_id(src, "mesa-26.2.5")
        assert base.startswith("air-") and len(base) == 36, base

        # Runtime-only edits must NOT invalidate the NIR compiler cache key.
        for rt in runtime_only:
            p = src / rt
            p.write_text(p.read_text() + "\n/* runtime edit */\n")
            assert mod.nir_compiler_id(src, "mesa-26.2.5") == base, f"{rt} unexpectedly changed key"

        # Compiler edits MUST change the NIR compiler cache key.
        for comp in ("air_to_nir.c", "air_ops.inc", "air_reflection.c", "air_metal_nircache.inc"):
            p = src / comp
            orig = p.read_text()
            p.write_text(orig + "\n/* compiler edit */\n")
            assert mod.nir_compiler_id(src, "mesa-26.2.5") != base, f"{comp} failed to change key"
            p.write_text(orig)

        # Mesa version bump MUST change the NIR compiler cache key.
        assert mod.nir_compiler_id(src, "mesa-26.3.0") != base

        # Header writer is idempotent (avoids spurious rebuilds when key is unchanged).
        out_dir = Path(tmp) / "mesa-air"
        assert mod.write_nir_compiler_key_header(out_dir, base) is True
        assert mod.write_nir_compiler_key_header(out_dir, base) is False
        assert mod.write_nir_compiler_key_header(out_dir, "air-" + "0" * 32) is True
    print("PASS build-air.py NIR_COMPILER_FILES subset & header idempotency")


def main() -> int:
    test_c_key_selection()
    test_build_air_compiler_subset()
    print("ALL NIR CACHE KEY TESTS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
