#!/usr/bin/env python3
"""Check the MAV25 firmware folder mkbbfw.py puts into the boot volume."""
import importlib.util
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest
import zipfile

SCRIPT = Path(__file__).with_name("mkbbfw.py")
HASH = "616E6E6962616C65" + "00" * 40
FOLDER = Path(HASH) / "usr/local/standalone/firmware/Baseband/Mav25"
LOADER = Path(__file__).resolve().parents[2] / "hackios-xnu-kernel/xnuloader/loader_05_layout_run_kernel.inc"
SKELETON_EXTRA = Path(__file__).with_name("var.skel.extra")
TEMPLATE = Path(__file__).resolve().parents[1] / "ios26/var.skel"   # made by ios26/full-system.py
spec = importlib.util.spec_from_file_location("mkbbfw", SCRIPT)
mkbbfw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mkbbfw)


def make_rootfs(directory, chip="0x001F30E1", drop=()):
    rootfs = Path(directory) / "rootfs"
    bbfw = rootfs / "usr/standalone/update/Mav25.Release.bbfw"
    bbfw.parent.mkdir(parents=True)
    with zipfile.ZipFile(bbfw, "w") as z:
        z.writestr("Info.plist", plistlib.dumps({
            "com.apple.EmbeddedSoftwareRestore.Baseband.ChipId": chip,
            "com.apple.EmbeddedSoftwareRestore.Baseband.Version": "1.70.01"}))
        z.writestr("Options.plist", b"")
        for name in mkbbfw.IMAGES + ("restorexbl_sc.elf", "pt.mbn"):
            if name not in drop:
                z.writestr(name, b"\x7fELF" + name.encode())
    return rootfs


def run(*args):
    return subprocess.run([sys.executable, str(SCRIPT), *map(str, args)], capture_output=True, text=True)


class FirmwareFolderTest(unittest.TestCase):
    def test_plists_as_files_and_images_as_links_into_the_data_volume(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory) / "boot"
            self.assertEqual(run(make_rootfs(directory), boot).returncode, 0)
            dest = boot / FOLDER
            self.assertEqual({p.name for p in dest.iterdir()},
                             set(mkbbfw.PLISTS + mkbbfw.IMAGES) | {"restorexbl_sc.elf", "pt.mbn"})
            self.assertFalse((dest / "Info.plist").is_symlink())
            self.assertEqual(os.readlink(dest / "qdsp6sw.mbn"), "/private/var/annibale/baseband/Mav25/qdsp6sw.mbn")

    def test_link_names_another_target_and_copy_puts_the_images_in_place(self):
        with tempfile.TemporaryDirectory() as directory:
            rootfs, boot = make_rootfs(directory), Path(directory) / "boot"
            self.assertEqual(run(rootfs, boot, "--link", "/elsewhere").returncode, 0)
            self.assertEqual(os.readlink(boot / FOLDER / "tz.mbn"), "/elsewhere/tz.mbn")
            self.assertEqual(run(rootfs, boot, "--copy").returncode, 0)
            self.assertEqual((boot / FOLDER / "tz.mbn").read_bytes(), b"\x7fELFtz.mbn")

    def test_refuses_another_chip_and_an_incomplete_firmware(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory) / "boot"
            self.assertNotEqual(run(make_rootfs(directory, chip="0x00012345"), boot).returncode, 0)
            self.assertFalse(boot.exists())
        with tempfile.TemporaryDirectory() as directory:
            result = run(make_rootfs(directory, drop=("shrm.elf",)), Path(directory) / "boot")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("shrm.elf", result.stderr)

    def test_prefs_carry_the_bbupdater_log_arguments(self):
        with tempfile.TemporaryDirectory() as directory:
            prefs, alone = Path(directory) / "prefs", Path(directory) / "alone"
            self.assertEqual(run(make_rootfs(directory), Path(directory) / "boot", "--prefs", prefs).returncode, 0)
            self.assertEqual(run("--prefs", alone).returncode, 0)
            for where in (prefs, alone):
                data = plistlib.loads((where / "com.apple.AppleBasebandManager.plist").read_bytes())
                self.assertEqual(data, {"boot::debugArguments": "-l 0xffffffff -v 6 -B oslog"})

    def test_data_volume_template_gives_the_prefs_to_wireless_by_host(self):
        lines = [line.split("\t") for line in SKELETON_EXTRA.read_text().splitlines() if line and line[0] != "#"]
        copy = [f for f in lines if f[0] == "f" and f[-1] == "/etc/" + mkbbfw.PREFS]
        self.assertEqual(copy, [["f", "600", "25", "25", mkbbfw.PREFS_TARGET, "/etc/" + mkbbfw.PREFS]])
        self.assertEqual(Path(mkbbfw.PREFS_TARGET).parent.name, "ByHost")
        # init stops at the first directory it cannot make: every parent comes first, from the template or here
        template = [line.split("\t") for line in TEMPLATE.read_text().splitlines()] if TEMPLATE.is_file() else []
        made = {f[-1] for f in template if f[0] == "d"} | {"/private/var"}
        for f in lines:
            if f[0] == "d":
                if template:
                    self.assertIn(str(Path(f[-1]).parent), made, f[-1])
                made.add(f[-1])
        wireless = [f for f in lines if f[0] == "d" and f[-1].startswith("/private/var/wireless/")]
        self.assertEqual({tuple(f[1:4]) for f in wireless}, {("755", "25", "25")})
        self.assertIn(str(Path(mkbbfw.PREFS_TARGET).parent), made)
        # build.sh writes the file into the root image before it makes the image
        build = (Path(__file__).with_name("build.sh")).read_text()
        self.assertLess(build.index("mkbbfw.py --prefs root/etc"), build.index("-o root$V.apfs"))

    @unittest.skipUnless(LOADER.is_file(), "the loader source is beside this repository only in the workspace")
    def test_hash_is_the_loaders(self):
        match = re.search(r"manifest_hash\[48\] = \{([^}]*)\}", LOADER.read_text())
        self.assertIsNotNone(match)
        values = bytes(int(v, 0) for v in match.group(1).split(",") if v.strip()).ljust(48, b"\0")
        self.assertEqual(values.hex().upper(), HASH)


if __name__ == "__main__":
    unittest.main()
