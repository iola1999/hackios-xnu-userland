#!/usr/bin/env python3
"""Host tests of the remote control codes (userland/src/apps/ir_codes.h) behind irtool and the remote control app.

Every key's frame is taken apart by a decoder of its own and compared with the codes published for these
devices, and has to stay within what /dev/annibale-ir accepts. The device's header is compared with the
kernel's when that repository is found: next to this one, or at HACKIOS_KERNEL.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"

PROGRAM = r"""
#include <stdio.h>
#include "ir_codes.h"
static void show(const char *what, unsigned box, int key, const struct annibale_ir_frame *f) {
    printf("%s %u %s %u", what, box, key < 0 ? "-" : ir_key_names[key], f->carrier_hz);
    for (uint32_t i = 0; i < f->count; i++) printf(" %u", f->times_us[i]);
    printf("\n");
}
int main(void) {
    static struct annibale_ir_frame f;
    for (int key = 0; key < IR_KEYS; key++) {
        if (ir_tv_frame(&f, key)) show("tv", 0, key, &f);
        for (unsigned box = 0; box < IR_BOXES; box++) if (ir_box_frame(&f, box, key, false)) show("box", box + 1, key, &f);
    }
    ir_box_frame(&f, 0, IR_UP, true); show("repeat", 0, -1, &f);
    ir_mitv(&f, 0x3c, 0xcc, 18); show("long", 0, -1, &f);
    ir_mitv(&f, 0x3c, 0xcc, 100); show("longest", 0, -1, &f);
    return 0;
}
"""

ARROWS = "power=dc up=ca down=d2 left=99 right=c1 ok=ce vol+=80 vol-=81 "
FEW = "power=dc up=ca ok=ce"
TV = ("power=3ccc up=8605 down=8606 left=860b right=860c ok=860d back=8607 home=8608 menu=8604 vol+=860e vol-=860f mute=86a1 "
      "source=8601 settings=86a4 0=86ca 1=86c1 2=86c2 3=86c3 4=86c4 5=86c5 6=86c6 7=86c7 8=86c8 9=86c9")
BOXES = {
    1: ("22dd", ARROWS + "back=95 menu=82 home=88 mute=9c settings=8d ch+=85 ch-=86 0=87 1=92 2=93 3=cc 4=8e 5=8f 6=c8 7=8a 8=8b 9=c4"),
    2: ("b34c", ARROWS + "back=c5 menu=82 home=88"),
    3: ("b24d", ARROWS + "back=c5 menu=88"),
    4: ("00ff", "power=18 up=46 down=16 left=47 right=15 ok=55 back=40 menu=04 home=4e vol+=14 vol-=10"),
    5: ("01fd", FEW), 6: ("00ff", FEW), 7: ("b14e", FEW), 8: ("3bc4", FEW),
}


def table(text):
    return dict(item.rsplit("=", 1) for item in text.split())


def near(got, want):
    return abs(got - want) <= want * 0.1


def mitv(times):
    """The address and command of a run of equal frames, and how many."""
    assert len(times) % 24 == 0
    frames = [times[i:i + 24] for i in range(0, len(times), 24)]
    assert all(frame == frames[0] for frame in frames)
    frame = frames[0]
    assert near(frame[0], 1000) and near(frame[1], 580) and all(near(mark, 580) for mark in frame[2::2]) and frame[23] > 10000
    value = 0
    for gap in frame[3:23:2]:
        value = value << 2 | [580, 870, 1160, 1450].index(gap)
    digits = f"{value:05x}"
    check = 0
    for digit in digits:
        check ^= int(digit, 16)
    assert check == 0, digits
    return digits[:4], len(frames)


def nec(times):
    assert len(times) == 68 and near(times[0], 9000) and near(times[1], 4500) and sum(times) == 108000
    assert all(near(mark, 560) for mark in times[2::2])
    bits = [int(near(gap, 1690)) for gap in times[3:67:2]]
    assert all(near(gap, 1690 if bit else 560) for gap, bit in zip(times[3:67:2], bits))
    data = [sum(bit << i for i, bit in enumerate(bits[at:at + 8])) for at in range(0, 32, 8)]
    assert data[2] ^ data[3] == 0xFF
    return bytes(data[:2]).hex(), f"{data[2]:02x}"


def main():
    with tempfile.TemporaryDirectory() as tmp:
        source, program = Path(tmp) / "codes.c", Path(tmp) / "codes"
        source.write_text(PROGRAM)
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", f"-I{APPS}", "-o", str(program), str(source)], check=True)
        lines = subprocess.run([program], capture_output=True, text=True, check=True).stdout.splitlines()

    television, boxes = {}, {number: {} for number in BOXES}
    for line in lines:
        what, box, key, carrier, *times = line.split()
        times = [int(us) for us in times]
        # annibale_ir.h: ANNIBALE_IR_TIMES_MAX, _TIME_MIN, _MARK_MAX, _TOTAL_MAX
        limits = len(times) <= 512 and min(times) >= 6 and max(times[::2]) <= 10000 and sum(times) <= 600000
        assert carrier == "38000"
        if what == "longest":
            assert len(times) <= 512
            continue
        assert limits, line[:60]
        if what == "tv":
            code, frames = mitv(times)
            assert frames == (8 if key == "power" else 3)
            television[key] = code
        elif what == "box":
            address, command = nec(times)
            assert address == BOXES[int(box)][0]
            boxes[int(box)][key] = command
        elif what == "repeat":
            assert times[:3] == [9000, 2250, 560] and len(times) == 4 and sum(times) == 108000
        elif what == "long":
            assert mitv(times) == ("3ccc", 18)
    assert television == table(TV)
    for number, (_, keys) in BOXES.items():
        assert boxes[number] == table(keys), number
    print(f"{len(television)} keys of the television, {sum(map(len, boxes.values()))} of {len(boxes)} box code sets")

    kernel = Path(os.environ.get("HACKIOS_KERNEL", ROOT.parent / "hackios-xnu-kernel")) / "xnu/files/bsd/sys/annibale_ir.h"
    if kernel.is_file():
        assert kernel.read_bytes() == (APPS / "annibale_ir.h").read_bytes(), "annibale_ir.h differs from the kernel's"
        print("annibale_ir.h is the kernel's")
    else:
        print("annibale_ir.h: no kernel repository to compare with")


if __name__ == "__main__":
    main()
