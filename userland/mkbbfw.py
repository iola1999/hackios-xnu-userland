#!/usr/bin/env python3
"""Put the MAV25 baseband firmware folder into the boot volume, where CommCenter's baseband manager looks for it.

usage: mkbbfw.py IOS_ROOTFS BOOT_TREE [--out DIR] [--copy] [--link TARGET] [--prefs DIR]
       mkbbfw.py --prefs DIR

BOOT_TREE is the root of the boot volume that init moves to /private/preboot when the iOS volume on the flash is the root
(build.sh FLASHBOOT=1: flashboot/). The folder made in it is

  BOOT_TREE/<boot-manifest-hash>/usr/local/standalone/firmware/Baseband/Mav25

with Info.plist and Options.plist of the system volume's /usr/standalone/update/Mav25.Release.bbfw (a zip) as files, and
one symbolic link per image to TARGET/<image> (default /private/var/annibale/baseband/Mav25): the images are about 204 MB
and the boot volume, which stays in memory, has a few MiB. --out DIR extracts the images into DIR, to be copied to
TARGET on the data volume; --copy puts the images themselves into the folder instead of links. Every file of the zip
other than the two plists is an image here, the way the restore saves them; IMAGES are the ones BBUpdater checks.

--prefs DIR writes DIR/com.apple.AppleBasebandManager.plist (build.sh: root/etc). A line of var.skel.extra copies it to
PREFS_TARGET on the data volume, owned by _wireless (25), the user CommCenter runs as. BootControllerLegacy::bootModem
(libBasebandManager 0x2a25dd710) reads boot::debugArguments through ctu::cf::plist_adapter, whose copyCFTypeRef is
CFPreferencesCopyValue(key, "com.apple.AppleBasebandManager", kCFPreferencesCurrentUser, kCFPreferencesCurrentHost):
the by-host domain, which CoreFoundation keeps in Library/Preferences/ByHost/<domain>.<host>.plist of the user's home
(0x183567864), with an empty host identifier on iOS (_CFXPreferencesGetByHostIdentifierString), hence the "..plist".
A file in Library/Preferences itself is never read. The value goes to BBUpdater as DebugArgs; a release BBUpdater takes
-B, -l, -v and -x (libBBUpdaterDynamic 0x20e030ad0). -l and -v gate BBUpdater's own lines (ABM's default,
"-l 0xffffffff -v 0 -N", keeps everything above level 0 out); BBUpdater writes them to a log sink when one is registered
and otherwise to standard output (0x20e1288b8), which mkjobs.py sends to the console. -B oslog sends the modem's boot
log (BBUBootLogger) to os_log.

Why that folder (iOS 26.6.2, 23G90):
  - libBasebandManager BootControllerLegacy::prepare (0x2a25dd5b4) stat()s capabilities::radio::personalizedFirmwarePath()
    and, when it is missing, ends the boot with "modem boot up failure [Baseband Firmware Path Not Found]".
  - libTelephonyCapabilities personalizedFirmwarePath (0x1cde36d20) is lookupPathForPersonalizedData(1) of MSUDataAccessor,
    plus "/Mav25", the suffix of TelephonyRadiosGetRadio() 18, which libTelephonyUtil gives the hardware model V57
    (vendor 1, so no "/Baseband" in between).
  - MSUDataAccessor's data type 1 is "/usr/local/standalone/firmware/Baseband" under the personalized root, which is
    "/private/preboot/" plus IODeviceTree:/chosen boot-manifest-hash written with "%02X" per byte.
On an iPhone the restore fills this folder from the same zip (BBUEUR25UpdateSource::saveImages).

Why every image: before it opens a channel, BBUpdater's bootupInternal (libBBUpdaterDynamic 0x20e037410) asks
BBUEUR25UpdateSource (0x20e067068) whether each image of IMAGES was loaded; the source loads them from the folder with
fopen(), which follows the links (0x20e069adc, 0x20e07f0a8). One missing image fails the boot with "Miss images for
bootupInternal", reported as "Assertion failure ( fPhases.size() )" because the feedback phase was never begun. The EFS
images and mdmddr.mbn are made by BBUpdater itself when absent.

Why System/Library/Caches/apticket.der beside it: BBUpdater's FDR setup (libBBUpdaterDynamic 0x20e13348c) takes the
APTicket from the updater options, or else opens lookupPathForPersonalizedData(2), this file under the same personalized
root; a missing file ends the boot with kBBUReturnAPTicketFileInitFailed (110) before the first Sahara Hello. The file
is read whole into a CFData at that point (0x20e133650). An iPhone's ticket is Apple-signed for its ECID; this one is an
unsigned IM4M naming the loader's simulated identity (xnuloader identity v57: ApChipID 0x8150, ApBoardID 0x08,
unique-chip-id), for the original baseband path the user authorized on 2026-12-07.
"""
import os
import plistlib
import sys
import zipfile
from pathlib import Path

# hackios-xnu-kernel xnuloader/loader_05_layout_run_kernel.inc: the 48-byte /chosen boot-manifest-hash
BOOT_MANIFEST_HASH = b"annibale".ljust(48, b"\0")
CHIP_ID = 0x001F30E1                    # com.apple.EmbeddedSoftwareRestore.Baseband.ChipId of MAV25
BBFW = "usr/standalone/update/Mav25.Release.bbfw"
FOLDER = "usr/local/standalone/firmware/Baseband/Mav25"
TARGET = "/private/var/annibale/baseband/Mav25"
PLISTS = ("Info.plist", "Options.plist")
PREFS = "com.apple.AppleBasebandManager.plist"
PREFS_TARGET = "/private/var/wireless/Library/Preferences/ByHost/com.apple.AppleBasebandManager..plist"
DEBUG_ARGUMENTS = "-l 0xffffffff -v 6 -B oslog"
# xnuloader: identity v57 (loader_01_base_log_dt.inc) and /chosen unique-chip-id (loader_05_layout_run_kernel.inc)
AP_CHIP_ID, AP_BOARD_ID, AP_ECID = 0x8150, 0x08, 0x0000414E4E30001
APTICKET = "System/Library/Caches/apticket.der"
IMAGES = ("sequencer_ram.elf", "signed_firmware_soc_view.elf", "xbl_sc.elf", "xbl_support.elf", "xbl_cfg.elf",
          "apdp.mbn", "devcfg.mbn", "sec.elf", "hyp.mbn", "aop.mbn", "aop_devcfg.mbn", "apps.mbn", "qdsp6sw.mbn",
          "qdsp6sw_dtbs.elf", "tz.mbn", "acdb.mbn", "multi_image.mbn", "multi_image_qti.mbn", "bbcfg.mbn", "uefi.elf",
          "shrm.elf", "cpucp.elf", "qupv3fw.elf")


def der(tag, body):
    """One DER element: TAG bytes, definite length, BODY."""
    size = len(body)
    length = bytes([size]) if size < 0x80 else bytes([0x80 | ((size.bit_length() + 7) // 8)]) + size.to_bytes(
        (size.bit_length() + 7) // 8, "big")
    return tag + length + body


def private_tag(name):
    """A constructed private-class tag numbered by a four-character IMG4 name (high-tag-number form)."""
    number, digits = int.from_bytes(name.encode(), "big"), []
    while True:
        digits.insert(0, number & 0x7F)
        number >>= 7
        if not number:
            break
    return bytes([0xFF] + [d | 0x80 for d in digits[:-1]] + digits[-1:])


def integer(value):
    return der(b"\x02", value.to_bytes(value.bit_length() // 8 + 1, "big"))


def ia5(text):
    return der(b"\x16", text.encode())


def named(name, value):
    return der(private_tag(name), der(b"\x30", ia5(name) + value))


def apticket():
    """An unsigned IM4M: MANB holding MANP with the loader's chip, board and ECID."""
    props = b"".join(named(n, integer(v)) for n, v in
                     (("BORD", AP_BOARD_ID), ("CEPO", 0), ("CHIP", AP_CHIP_ID), ("ECID", AP_ECID), ("SDOM", 1)))
    manifest = named("MANB", der(b"\x31", named("MANP", der(b"\x31", props))))
    return der(b"\x30", ia5("IM4M") + integer(0) + der(b"\x31", manifest) + der(b"\x04", b"") + der(b"\x30", b""))


def folder(boot_tree):
    return Path(boot_tree) / "".join(f"{b:02X}" for b in BOOT_MANIFEST_HASH) / FOLDER


def main(argv):
    args = list(argv)
    options = {}
    for flag in ("--out", "--link", "--prefs"):
        if flag in args:
            i = args.index(flag)
            options[flag] = args[i + 1]
            del args[i:i + 2]
    copy = "--copy" in args
    args = [a for a in args if a != "--copy"]
    if "--prefs" in options:
        prefs = Path(options["--prefs"])
        prefs.mkdir(parents=True, exist_ok=True)
        (prefs / PREFS).write_bytes(plistlib.dumps({"boot::debugArguments": DEBUG_ARGUMENTS}, fmt=plistlib.FMT_BINARY))
        print(f"  baseband manager preferences: {prefs / PREFS}, for {PREFS_TARGET}")
        if not args and not copy and len(options) == 1:
            return
    if len(args) != 2:
        sys.exit(__doc__.split("\n\n")[1])
    rootfs, boot_tree = Path(args[0]), args[1]
    with zipfile.ZipFile(rootfs / BBFW) as bbfw:
        info = plistlib.loads(bbfw.read("Info.plist"))
        chip = int(info.get("com.apple.EmbeddedSoftwareRestore.Baseband.ChipId", "0"), 16)
        if chip != CHIP_ID:
            sys.exit(f"mkbbfw.py: {BBFW} is for chip 0x{chip:x}, not MAV25 (0x{CHIP_ID:x})")
        missing = [name for name in PLISTS + IMAGES if name not in bbfw.namelist()]
        if missing:
            sys.exit(f"mkbbfw.py: not in {BBFW}: {' '.join(missing)}")
        images = [name for name in bbfw.namelist() if name not in PLISTS and not name.endswith("/")]
        dest = folder(boot_tree)
        dest.mkdir(parents=True, exist_ok=True)
        ticket = dest.parents[len(Path(FOLDER).parts) - 1] / APTICKET
        ticket.parent.mkdir(parents=True, exist_ok=True)
        ticket.write_bytes(apticket())
        for name in [*PLISTS, *images]:
            entry = dest / name
            if entry.is_symlink() or entry.exists():
                entry.unlink()
            if copy or name in PLISTS:
                entry.write_bytes(bbfw.read(name))
            else:
                os.symlink(f"{options.get('--link', TARGET)}/{name}", entry)
        size = 0
        if "--out" in options:
            out = Path(options["--out"])
            out.mkdir(parents=True, exist_ok=True)
            for name in images:
                data = bbfw.read(name)
                (out / name).write_bytes(data)
                size += len(data)
    version = info.get("com.apple.EmbeddedSoftwareRestore.Baseband.Version", "?")
    where = "files" if copy else f"links to {options.get('--link', TARGET)}"
    print(f"  baseband firmware {version}: {dest.relative_to(boot_tree)}, {len(images)} images as {where}"
          + (f"; {size} bytes of images in {options['--out']}" if "--out" in options else ""))


if __name__ == "__main__":
    main(sys.argv[1:])
