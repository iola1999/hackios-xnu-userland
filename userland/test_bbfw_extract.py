#!/usr/bin/env python3
"""Check bbfw_extract, which init runs to put the MAV25 images on the data volume (src/boot/bbfw_extract.c)."""
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tempfile
import unittest
import zipfile

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "src/boot/bbfw_extract.c"
spec = importlib.util.spec_from_file_location("mkbbfw", HERE / "mkbbfw.py")
mkbbfw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mkbbfw)

IMAGES = {name: (name.encode() * 4000)[:5000 + 37 * i] for i, name in enumerate(mkbbfw.IMAGES + ("pt.mbn",))}
STORED = "sec.elf"      # kept uncompressed in the test zip, as Options.plist is in Apple's


def make_zip(path):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("Info.plist", plistlib.dumps({"com.apple.EmbeddedSoftwareRestore.Baseband.ChipId": "0x001F30E1"}))
        z.writestr(zipfile.ZipInfo("Options.plist"), b"")
        z.writestr("ignored/", b"")
        for name, data in IMAGES.items():
            z.writestr(name, data, zipfile.ZIP_STORED if name == STORED else zipfile.ZIP_DEFLATED)


class ExtractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory()
        cls.program = Path(cls.scratch.name) / "bbfw_extract"
        compiler = shutil.which("clang") or shutil.which("cc")
        built = compiler and subprocess.run([compiler, "-O1", "-Wall", "-Wextra", "-Werror", "-o", str(cls.program),
                                             str(SOURCE), "-lz"], capture_output=True, text=True)
        if not built or built.returncode != 0:
            cls.scratch.cleanup()
            raise unittest.SkipTest(f"no host C compiler with zlib: {built.stderr if built else 'none'}")

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.zip = Path(self.work.name) / "Mav25.Release.bbfw"
        self.dir = Path(self.work.name) / "var/annibale/baseband/Mav25"
        make_zip(self.zip)

    def tearDown(self):
        self.work.cleanup()

    def run_it(self, zip_path=None):
        return subprocess.run([str(self.program), str(zip_path or self.zip), str(self.dir)], capture_output=True,
                              text=True)

    def assert_complete(self):
        self.assertEqual(sorted(p.name for p in self.dir.iterdir()), sorted(IMAGES))
        for name, data in IMAGES.items():
            self.assertEqual((self.dir / name).read_bytes(), data, name)
            self.assertEqual((self.dir / name).stat().st_mode & 0o7777, 0o644, name)

    def test_every_image_but_the_plists_once(self):
        first = self.run_it()
        self.assertEqual(first.returncode, 0, first.stdout)
        self.assertIn(f"{len(IMAGES)} images in {self.dir}, 0 already in place, {len(IMAGES)} written", first.stdout)
        self.assert_complete()
        self.assertEqual(self.dir.stat().st_mode & 0o7777, 0o755)
        inodes = {p.name: p.stat().st_ino for p in self.dir.iterdir()}
        again = self.run_it()
        self.assertEqual(again.returncode, 0, again.stdout)
        self.assertIn(f"{len(IMAGES)} already in place, 0 written (0 bytes)", again.stdout)
        self.assertEqual({p.name: p.stat().st_ino for p in self.dir.iterdir()}, inodes)

    def test_only_missing_or_short_images_and_a_partial_written_over(self):
        self.assertEqual(self.run_it().returncode, 0)
        inodes = {p.name: p.stat().st_ino for p in self.dir.iterdir()}
        (self.dir / "tz.mbn").unlink()
        with open(self.dir / "qdsp6sw.mbn", "r+b") as f:
            f.truncate(100)                         # what a copy cut short leaves
        (self.dir / ".xbl_sc.elf.partial").write_bytes(b"left by a power cut")
        (self.dir / "xbl_sc.elf").unlink()
        result = self.run_it()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn(f"{len(IMAGES) - 3} already in place, 3 written", result.stdout)
        self.assert_complete()
        kept = {p.name: p.stat().st_ino for p in self.dir.iterdir() if p.name not in ("tz.mbn", "qdsp6sw.mbn", "xbl_sc.elf")}
        self.assertEqual(kept, {n: i for n, i in inodes.items() if n in kept})

    def test_an_image_that_fails_its_crc_gets_no_name(self):
        info = zipfile.ZipFile(self.zip).getinfo(STORED)
        with open(self.zip, "r+b") as f:
            f.seek(info.header_offset + 26)
            name_len, extra_len = struct.unpack("<HH", f.read(4))
            f.seek(info.header_offset + 30 + name_len + extra_len + 10)
            byte = f.read(1)
            f.seek(-1, os.SEEK_CUR)
            f.write(bytes([byte[0] ^ 0xFF]))
        result = self.run_it()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(f"bbfw: {STORED}: size or CRC-32 differs", result.stdout)
        self.assertFalse((self.dir / STORED).exists())
        self.assertEqual([p.name for p in self.dir.iterdir() if p.name.startswith(".")], [])

    def test_no_zip(self):
        result = self.run_it(Path(self.work.name) / "absent.bbfw")
        self.assertEqual(result.returncode, 2)
        self.assertFalse(self.dir.exists())

    def test_init_runs_it_with_mkbbfw_paths(self):
        init = (HERE / "src/boot/init_mount.inc").read_text()
        self.assertIn(f'#define BBFW_ZIP        "/{mkbbfw.BBFW}"', init)
        self.assertIn(f'#define BBFW_IMAGES     "{mkbbfw.TARGET}"', init)
        self.assertIn('in_image("/bin/bbfw_extract")', init)
        self.assertIn("baseband_images();", (HERE / "src/boot/init.c").read_text())
        self.assertIn("for t in hello_dyn bbfw_extract ", (HERE / "build.sh").read_text())
        self.assertIn('"name": "bbfw_extract"', (HERE / "compile_targets.py").read_text())


if __name__ == "__main__":
    unittest.main()
