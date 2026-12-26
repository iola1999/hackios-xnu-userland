#!/usr/bin/env python3
"""Host ASan+UBSan and arm64e cross-compile tests for dynamic per-device APTicket sync.

Verifies:
  1. C bbfw_build_apticket_der() (userland/src/boot/bbfw_apticket.h) is byte-for-byte
     identical to Python mkbbfw.apticket() across 16 chip/board/ECID edge cases (0, 0x7f,
     0x80, 0xff, 53-bit derived ECIDs, 64-bit sign-bit boundary, UINT64_MAX).
  2. mkbbfw.py creates System/Library/Caches/apticket.der as a symlink to
     <parent_of_TARGET>/apticket.der in default mode and writes concrete DER bytes in --copy
     mode (including cleanly replacing an existing dangling symlink on mode switch).
  3. bbfw_extract atomically writes <parent_of_DIR>/apticket.der (0644), preserves inode on
     second idempotent run, overwrites a stale/mismatched apticket.der, and never logs the ECID.
  4. Real iPhoneOS arm64e compile+link of bbfw_extract.c with -DBBFW_HAS_IOKIT -Wall -Wextra
     -Werror -framework CoreFoundation -framework IOKit -lz into a temporary directory.
"""
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
USERLAND = ROOT / "userland"
BOOT_DIR = USERLAND / "src/boot"

spec = importlib.util.spec_from_file_location("mkbbfw", USERLAND / "mkbbfw.py")
mkbbfw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mkbbfw)

VECTORS = [
    (0x8150, 0x08, 0x0000414E4E30001),
    (0x8150, 0x08, 0),
    (0x8150, 0x08, 1),
    (0x8150, 0x08, 0x7F),
    (0x8150, 0x08, 0x80),
    (0x8150, 0x08, 0xFF),
    (0x8150, 0x08, 0x7FFF),
    (0x8150, 0x08, 0x8000),
    (0x8150, 0x08, 0x0001000000000000),
    (0x8150, 0x08, 0x001FFFFFFFFFFFFF),
    (0x8150, 0x08, 0x001A2B3C4D5E6F70),
    (0x8150, 0x08, 0x007FFFFFFFFFFFFF),
    (0x8150, 0x08, 0x0080000000000000),
    (0x8150, 0x08, 0x7FFFFFFFFFFFFFFF),
    (0x8150, 0x08, 0x8000000000000000),
    (0x8015, 0x06, 0xFFFFFFFFFFFFFFFF),
]

HARNESS_C = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "bbfw_apticket.h"

int
main(int argc, char **argv)
{
	assert(argc == 4);
	uint32_t chip = (uint32_t)strtoul(argv[1], NULL, 0);
	uint32_t board = (uint32_t)strtoul(argv[2], NULL, 0);
	uint64_t ecid = strtoull(argv[3], NULL, 0);
	uint8_t buf[BBFW_APTICKET_MAX_SIZE];

	/* Tiny capacity must fail cleanly without overflow */
	assert(bbfw_build_apticket_der(chip, board, ecid, buf, 16u) == 0u);

	size_t n = bbfw_build_apticket_der(chip, board, ecid, buf, sizeof(buf));
	assert(n > 64u && n <= sizeof(buf));
	for (size_t i = 0u; i < n; i++) {
		printf("%02x", buf[i]);
	}
	putchar('\n');
	return 0;
}
'''


def test_der_parity(tmpdir: Path) -> None:
    harness = tmpdir / "der_harness.c"
    binary = tmpdir / "der_harness"
    harness.write_text(HARNESS_C)
    subprocess.run(
        ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wconversion",
         "-fsanitize=address,undefined", f"-I{BOOT_DIR}", str(harness), "-o", str(binary)],
        check=True,
    )
    for chip, board, ecid in VECTORS:
        expected = mkbbfw.apticket(chip_id=chip, board_id=board, ecid=ecid).hex()
        got = subprocess.run(
            [str(binary), hex(chip), hex(board), hex(ecid)],
            capture_output=True, text=True, check=True,
        ).stdout.strip()
        assert got == expected, f"DER mismatch for chip={chip:#x} board={board:#x} ecid={ecid:#x}"
    print(f"  [PASS] C vs Python IM4M APTicket DER parity ({len(VECTORS)}/{len(VECTORS)} vectors)")


def make_test_rootfs(root: Path) -> Path:
    rootfs = root / "rootfs"
    bbfw = rootfs / mkbbfw.BBFW
    bbfw.parent.mkdir(parents=True)
    with zipfile.ZipFile(bbfw, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("Info.plist", plistlib.dumps({
            "com.apple.EmbeddedSoftwareRestore.Baseband.ChipId": "0x001F30E1",
            "com.apple.EmbeddedSoftwareRestore.Baseband.Version": "1.70.01",
        }))
        z.writestr("Options.plist", b"")
        for name in mkbbfw.IMAGES:
            z.writestr(name, b"\x7fELF" + name.encode())
    return rootfs


def test_mkbbfw_symlink_and_copy(tmpdir: Path) -> None:
    rootfs = make_test_rootfs(tmpdir)
    boot = tmpdir / "boot"
    h = "".join(f"{b:02X}" for b in mkbbfw.BOOT_MANIFEST_HASH)
    ticket = boot / h / mkbbfw.APTICKET

    subprocess.run([sys.executable, str(USERLAND / "mkbbfw.py"), str(rootfs), str(boot)],
                   check=True, capture_output=True)
    assert ticket.is_symlink()
    assert os.readlink(ticket) == "/private/var/annibale/baseband/apticket.der"

    subprocess.run([sys.executable, str(USERLAND / "mkbbfw.py"), str(rootfs), str(boot), "--link", "/custom/Mav25"],
                   check=True, capture_output=True)
    assert ticket.is_symlink()
    assert os.readlink(ticket) == "/custom/apticket.der"

    # Switching from symlink mode to --copy must unlink the dangling symlink and write DER bytes.
    subprocess.run([sys.executable, str(USERLAND / "mkbbfw.py"), str(rootfs), str(boot), "--copy"],
                   check=True, capture_output=True)
    assert not ticket.is_symlink()
    assert ticket.read_bytes() == mkbbfw.apticket()
    print("  [PASS] mkbbfw.py apticket.der symlink, custom --link & --copy mode switching")


def test_bbfw_extract_apticket_sync(tmpdir: Path) -> None:
    prog = tmpdir / "bbfw_extract"
    subprocess.run(
        ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=address,undefined", str(BOOT_DIR / "bbfw_extract.c"), "-lz", "-o", str(prog)],
        check=True,
    )
    rootfs = tmpdir / "rootfs"
    bbfw_zip = rootfs / mkbbfw.BBFW
    img_dir = tmpdir / "var/annibale/baseband/Mav25"
    ticket = img_dir.parent / "apticket.der"

    r1 = subprocess.run([str(prog), str(bbfw_zip), str(img_dir)], capture_output=True, text=True, check=True)
    assert ticket.is_file() and not ticket.is_symlink()
    assert (ticket.stat().st_mode & 0o7777) == 0o644
    assert ticket.read_bytes() == mkbbfw.apticket()
    assert "apticket.der synced" in r1.stdout
    assert "414e4e30001" not in r1.stdout.lower()

    # Second run must be idempotent (preserve inode and skip rewrite).
    ino1 = ticket.stat().st_ino
    r2 = subprocess.run([str(prog), str(bbfw_zip), str(img_dir)], capture_output=True, text=True, check=True)
    assert ticket.stat().st_ino == ino1
    assert "apticket.der synced" not in r2.stdout

    # Stale/different-ECID apticket.der must be atomically replaced.
    ticket.write_bytes(mkbbfw.apticket(ecid=0x00123456789ABCDE))
    r3 = subprocess.run([str(prog), str(bbfw_zip), str(img_dir)], capture_output=True, text=True, check=True)
    assert ticket.read_bytes() == mkbbfw.apticket()
    assert "apticket.der synced" in r3.stdout
    assert not (img_dir.parent / ".apticket.der.partial").exists()
    print("  [PASS] bbfw_extract atomic apticket.der sync, idempotency, stale overwrite & no-ECID log")


def test_iphoneos_arm64e_compile(tmpdir: Path) -> None:
    if sys.platform != "darwin" or not shutil.which("xcrun"):
        print("  [SKIP] iPhoneOS SDK cross-compile requires macOS xcrun")
        return
    sdk_probe = subprocess.run(["/usr/bin/xcrun", "--sdk", "iphoneos", "--show-sdk-path"],
                               capture_output=True, text=True)
    if sdk_probe.returncode != 0:
        print("  [SKIP] iphoneos SDK not installed")
        return
    out = tmpdir / "bbfw_extract_arm64e"
    subprocess.run(
        ["/usr/bin/xcrun", "-sdk", "iphoneos", "clang", "-arch", "arm64e",
         "-miphoneos-version-min=26.0", "-Os", "-Wall", "-Wextra", "-Werror",
         "-DBBFW_HAS_IOKIT", "-lz", "-framework", "CoreFoundation", "-framework", "IOKit",
         str(BOOT_DIR / "bbfw_extract.c"), "-o", str(out)],
        check=True,
    )
    assert out.is_file() and out.stat().st_size > 8192
    print("  [PASS] real iPhoneOS arm64e compile+link of bbfw_extract (-DBBFW_HAS_IOKIT, -Werror)")


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="bbfw-ap-t-") as td:
        tmpdir = Path(td)
        test_der_parity(tmpdir)
        test_mkbbfw_symlink_and_copy(tmpdir)
        test_bbfw_extract_apticket_sync(tmpdir)
        test_iphoneos_arm64e_compile(tmpdir)
    print("PASS: all bbfw apticket dynamic sync tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
