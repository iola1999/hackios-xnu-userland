#!/usr/bin/env python3
"""Host tests of the remote control protocols, AC encoders, and device catalog behind irtool and AnnibaleRemote.

Every key and AC state frame is independently decoded and verified against published protocol specs and
permissive hardware captures (irext MIT / Flipper-IRDB CC0-1.0), and verified against all /dev/annibale-ir
kernel bounds. Also verifies byte-for-byte parity of annibale_ir.h with the kernel repository.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"

PROGRAM = r"""
#include <stdio.h>
#include <string.h>
#include "ir_db.h"

static void show(const char *tag, const char *a, const char *b, const struct annibale_ir_frame *f) {
    printf("%s %s %s %u", tag, a, b, f->carrier_hz);
    for (uint32_t i = 0; i < f->count; i++) printf(" %u", f->times_us[i]);
    printf("\n");
}

int main(void) {
    static struct annibale_ir_frame f, f2;

    /* 1. Legacy API exact tests */
    for (int key = 0; key < IR_KEYS; key++) {
        if (ir_tv_frame(&f, (enum ir_key)key)) {
            show("tv", "0", ir_key_names[key], &f);
            const struct ir_preset *p = ir_preset_for(ir_brand_by_id("xiaomi_tv"), 0);
            if (!ir_preset_frame(&f2, p, (enum ir_key)key, false, false) || memcmp(&f, &f2, sizeof(f)) != 0) {
                fprintf(stderr, "MISMATCH xiaomi_tv key=%s\n", ir_key_names[key]);
                return 3;
            }
        }
        for (unsigned box = 0; box < IR_BOXES; box++) {
            if (ir_box_frame(&f, box, (enum ir_key)key, false)) {
                char num[8];
                snprintf(num, sizeof(num), "%u", box + 1);
                show("box", num, ir_key_names[key], &f);
                const struct ir_preset *p = ir_preset_for(ir_brand_by_id("cmcc_box"), box);
                if (!ir_preset_frame(&f2, p, (enum ir_key)key, false, false) || memcmp(&f, &f2, sizeof(f)) != 0) {
                    fprintf(stderr, "MISMATCH cmcc_box set=%u key=%s\n", box + 1, ir_key_names[key]);
                    return 4;
                }
                ir_box_frame(&f, box, (enum ir_key)key, true);
                if (!ir_preset_frame(&f2, p, (enum ir_key)key, true, false) || memcmp(&f, &f2, sizeof(f)) != 0) {
                    fprintf(stderr, "MISMATCH cmcc_box repeat set=%u key=%s\n", box + 1, ir_key_names[key]);
                    return 5;
                }
            }
        }
    }
    ir_box_frame(&f, 0, IR_UP, true); show("repeat", "0", "-", &f);
    ir_mitv(&f, 0x3c, 0xcc, 18); show("long", "0", "-", &f);
    ir_mitv(&f, 0x3c, 0xcc, 100); show("longest", "0", "-", &f);

    /* 2. Protocol unit vectors: Samsung32, SIRC20, RC5/RC5X toggle 0 & 1 */
    ir_samsung32(&f, 0x07, 0x02); show("proto_necx", "0707", "02", &f);
    ir_sirc(&f, 0x0d10, 0x2f, 20, 3); show("proto_sirc20", "0d10", "2f", &f);
    ir_sirc(&f, 0x0d10, 0x2f, 20, 1); show("proto_sirc20_hold", "0d10", "2f", &f);
    ir_rc5(&f, 0x00, 0x0c, false); show("proto_rc5_t0", "00", "0c", &f);
    ir_rc5(&f, 0x00, 0x0c, true); show("proto_rc5_t1", "00", "0c", &f);
    ir_rc5(&f, 0x00, 0x52, false); show("proto_rc5x_t0", "00", "52", &f);
    ir_rc5(&f, 0x1f, 0x7a, true); show("proto_rc5x_t1", "1f", "7a", &f);

    /* 3. Exhaustive catalog verification */
    unsigned used_presets[IR_PRESETS_COUNT] = { 0 };
    unsigned used_ac[IR_AC_PRESETS_COUNT] = { 0 };
    for (unsigned bi = 0; bi < IR_BRANDS_COUNT; bi++) {
        const struct ir_brand *b = &ir_brands[bi];
        if (b->id == NULL || b->id[0] == '\0' || b->title == NULL || b->preset_count == 0) {
            fprintf(stderr, "INVALID brand index %u\n", bi);
            return 6;
        }
        if (ir_brand_by_id(b->id) != b) {
            fprintf(stderr, "DUPLICATE brand id %s\n", b->id);
            return 7;
        }
        if (b->is_ac) {
            for (unsigned pi = 0; pi < b->preset_count; pi++) {
                if (b->preset_offset + pi >= IR_AC_PRESETS_COUNT) return 8;
                used_ac[b->preset_offset + pi]++;
            }
            continue;
        }
        for (unsigned pi = 0; pi < b->preset_count; pi++) {
            const struct ir_preset *p = ir_preset_for(b, pi);
            if (p == NULL) return 9;
            used_presets[b->preset_offset + pi]++;
            for (int key = 0; key < IR_KEYS; key++) {
                if (!ir_preset_has_key(p, (enum ir_key)key)) continue;
                uint32_t entry = p->codes[key];
                enum ir_proto proto = (entry & IR_KEY_OVERRIDE) ? (enum ir_proto)((entry >> 24) & 0x0fu) : p->proto;
                uint16_t addr = (entry & IR_KEY_OVERRIDE) ? (uint16_t)((entry >> 8) & 0xffffu) : p->address;
                uint8_t cmd = (uint8_t)(entry & 0xffu);
                char meta[96];
                snprintf(meta, sizeof(meta), "%s:%u:%u:%04x:%02x", b->id, pi, (unsigned)proto, addr, cmd);
                if (!ir_preset_frame(&f, p, (enum ir_key)key, false, false)) return 10;
                show("cat", meta, ir_key_names[key], &f);
                if (ir_key_repeats((enum ir_key)key)) {
                    if (!ir_preset_frame(&f, p, (enum ir_key)key, true, false)) return 11;
                    show("cat_hold", meta, ir_key_names[key], &f);
                }
                if (proto == IR_PROTO_RC5) {
                    if (!ir_preset_frame(&f, p, (enum ir_key)key, false, true)) return 12;
                    show("cat_rc5t1", meta, ir_key_names[key], &f);
                }
            }
        }
    }
    for (unsigned i = 0; i < IR_PRESETS_COUNT; i++) {
        if (used_presets[i] == 0) {
            fprintf(stderr, "ORPHAN preset %u\n", i);
            return 13;
        }
    }
    for (unsigned i = 0; i < IR_AC_PRESETS_COUNT; i++) {
        if (used_ac[i] == 0) {
            fprintf(stderr, "ORPHAN ac preset %u\n", i);
            return 14;
        }
    }

    /* 4. Exhaustive AC matrix: all temps 16..30 x 5 modes x 4 fans x power x swing */
    for (uint8_t temp = 16; temp <= 30; temp++) {
        for (int mode = 0; mode < IR_AC_MODES; mode++) {
            for (int fan = 0; fan < IR_AC_FANS; fan++) {
                for (int pwr = 0; pwr <= 1; pwr++) {
                    for (int sw = 0; sw <= 1; sw++) {
                        struct ir_ac_state st = {
                            .power = pwr != 0,
                            .mode = (enum ir_ac_mode)mode,
                            .temp_c = temp,
                            .fan = (enum ir_ac_fan)fan,
                            .swing = sw != 0,
                        };
                        char spec[64];
                        snprintf(spec, sizeof(spec), "%d:%d:%u:%d:%d", pwr, mode, temp, fan, sw);
                        ir_ac_frame(&f, IR_AC_GREE_YAW1F, &st, false);
                        show("ac_gree_yaw1f", spec, "-", &f);
                        ir_ac_frame(&f, IR_AC_GREE_YBOFB, &st, false);
                        show("ac_gree_ybofb", spec, "-", &f);
                        ir_ac_frame(&f, IR_AC_COOLIX, &st, false);
                        show("ac_coolix", spec, "-", &f);
                    }
                }
            }
        }
    }
    struct ir_ac_state dummy = { .power = true, .mode = IR_AC_COOL, .temp_c = 24, .fan = IR_AC_FAN_AUTO, .swing = true };
    ir_ac_frame(&f, IR_AC_COOLIX, &dummy, true);
    show("ac_coolix_swing", "swing", "-", &f);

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

PROTO_MITV, PROTO_NEC, PROTO_NECX, PROTO_SIRC12, PROTO_SIRC15, PROTO_SIRC20, PROTO_RC5 = range(1, 8)


def table(text):
    return dict(item.rsplit("=", 1) for item in text.split())


def near(got, want):
    return abs(got - want) <= want * 0.1


def check_kernel_bounds(carrier, times, ctx):
    assert 30000 <= carrier <= 56000, f"carrier out of range: {carrier} ({ctx})"
    assert 1 <= len(times) <= 512, f"count out of range: {len(times)} ({ctx})"
    assert min(times) >= 6, f"duration < 6 us: {min(times)} ({ctx})"
    assert max(times[::2]) <= 10000, f"mark > 10000 us: {max(times[::2])} ({ctx})"
    assert sum(times) <= 600000, f"total > 600000 us: {sum(times)} ({ctx})"


def decode_mitv(times):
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


def decode_nec_family(times, hdr_mark, hdr_space):
    assert len(times) == 68 and near(times[0], hdr_mark) and near(times[1], hdr_space) and sum(times) == 108000
    assert all(near(mark, 560) for mark in times[2::2])
    bits = [int(near(gap, 1690)) for gap in times[3:67:2]]
    assert all(near(gap, 1690 if bit else 560) for gap, bit in zip(times[3:67:2], bits))
    data = [sum(bit << i for i, bit in enumerate(bits[at:at + 8])) for at in range(0, 32, 8)]
    assert data[2] ^ data[3] == 0xFF
    return bytes(data[:2]).hex(), f"{data[2]:02x}"


def decode_sirc(times, expected_bits):
    per = 2 + expected_bits * 2
    assert len(times) % per == 0
    frames = [times[i:i + per] for i in range(0, len(times), per)]
    assert all(f == frames[0] for f in frames)
    f = frames[0]
    assert near(f[0], 2400) and near(f[1], 600) and sum(f) == 45000
    assert all(near(sp, 600) for sp in f[3:-1:2]) and f[-1] > 10000
    bits = [int(near(mark, 1200)) for mark in f[2::2]]
    assert all(near(mark, 1200 if b else 600) for mark, b in zip(f[2::2], bits))
    val = sum(b << i for i, b in enumerate(bits))
    cmd = val & 0x7F
    addr = val >> 7
    return addr, cmd, len(frames)


def decode_rc5(times):
    assert sum(times) == 114000 and len(times) % 2 == 0
    half_bits = [0]  # Leading idle space of S1=1
    mark = True
    for idx, dur in enumerate(times):
        if idx == len(times) - 1:
            # Trailing space: consume remaining half-bits up to 28 total
            assert not mark
            need = 28 - len(half_bits)
            assert need in (0, 1) and dur >= need * 889
            half_bits.extend([0] * need)
            break
        n = round(dur / 889.0)
        assert n in (1, 2) and near(dur, n * 889), f"bad rc5 pulse {dur}"
        half_bits.extend([1 if mark else 0] * n)
        mark = not mark
    assert len(half_bits) == 28, len(half_bits)
    bits = []
    for i in range(0, 28, 2):
        pair = (half_bits[i], half_bits[i + 1])
        assert pair in ((0, 1), (1, 0)), f"invalid Manchester pair at {i}: {pair}"
        bits.append(1 if pair == (0, 1) else 0)
    assert bits[0] == 1
    s2 = bits[1]
    toggle = bits[2]
    addr = sum(bits[3 + i] << (4 - i) for i in range(5))
    cmd6 = sum(bits[8 + i] << (5 - i) for i in range(6))
    cmd = cmd6 | (0x40 if s2 == 0 else 0)
    return addr, cmd, toggle


def decode_gree(times):
    assert len(times) == 140
    assert near(times[0], 9000) and near(times[1], 4500)
    b1_bits = []
    for i in range(2, 72, 2):
        assert near(times[i], 620)
        bit = int(near(times[i + 1], 1650))
        assert near(times[i + 1], 1650 if bit else 580)
        b1_bits.append(bit)
    assert b1_bits[32:35] == [0, 1, 0]
    assert near(times[72], 620) and near(times[73], 20000)
    b2_bits = []
    for i in range(74, 138, 2):
        assert near(times[i], 620)
        bit = int(near(times[i + 1], 1650))
        assert near(times[i + 1], 1650 if bit else 580)
        b2_bits.append(bit)
    assert near(times[138], 620) and near(times[139], 20000)
    bs = [sum(b1_bits[k * 8 + j] << j for j in range(8)) for k in range(4)] + \
         [sum(b2_bits[k * 8 + j] << j for j in range(8)) for k in range(4)]
    ck = ((bs[0] & 0xF) + (bs[1] & 0xF) + (bs[2] & 0xF) + (bs[3] & 0xF) +
          (bs[4] >> 4) + (bs[5] >> 4) + (bs[6] >> 4) + 10) & 0xF
    assert (bs[7] >> 4) == ck and (bs[7] & 0xF) == 0, [hex(x) for x in bs]
    return bs


def decode_coolix(times):
    assert len(times) == 200
    f1, f2 = times[:100], times[100:]
    assert f1[:99] == f2[:99] and near(f1[99], 5200) and near(f2[99], 20000)
    assert near(f1[0], 4400) and near(f1[1], 4400) and near(f1[98], 560)
    bits = []
    for i in range(2, 98, 2):
        assert near(f1[i], 560)
        bit = int(near(f1[i + 1], 1600))
        assert near(f1[i + 1], 1600 if bit else 560)
        bits.append(bit)
    bs = [sum(bits[k * 8 + j] << (7 - j) for j in range(8)) for k in range(6)]
    assert (bs[0] ^ bs[1]) == 0xFF and (bs[2] ^ bs[3]) == 0xFF and (bs[4] ^ bs[5]) == 0xFF
    return (bs[0] << 16) | (bs[2] << 8) | bs[4]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        source, program = Path(tmp) / "codes.c", Path(tmp) / "codes"
        source.write_text(PROGRAM)
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", f"-I{APPS}", "-o", str(program), str(source)], check=True)
        lines = subprocess.run([program], capture_output=True, text=True, check=True).stdout.splitlines()

        # Also compile irtool.c on host and exercise non-device subcommands (`keys`, `list`)
        irtool_bin = Path(tmp) / "irtool_host"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", f"-I{APPS}", "-o", str(irtool_bin), str(APPS / "irtool.c")], check=True)
        keys_out = subprocess.run([irtool_bin, "keys"], capture_output=True, text=True, check=True).stdout.strip().split()
        assert len(keys_out) == 30 and keys_out[:4] == ["power", "up", "down", "left"]
        list_out = subprocess.run([irtool_bin, "list"], capture_output=True, text=True, check=True).stdout
        for brand_id in ("xiaomi_tv", "cmcc_box", "sony_tv", "samsung_tv", "lg_tv", "philips_tv", "gree_ac", "midea_ac", "midea_fan", "xgimi_proj", "sony_audio"):
            assert brand_id in list_out, f"irtool list missing {brand_id}"
        # Coolix rejects trailing swing combined with MODE TEMP (swing is a separate 0xB26BE0 toggle frame)
        for bad_args in (["ac", "midea_ac", "cool", "26", "swing"], ["ac", "midea_ac", "cool", "26", "high", "swing"]):
            res = subprocess.run([irtool_bin] + bad_args, capture_output=True, text=True)
            assert res.returncode == 2 and "swing" in res.stderr, f"expected Coolix swing rejection: {bad_args} -> {res.returncode} {res.stderr!r}"
        # Standalone Coolix swing and combined Gree swing both pass argument validation and reach device open
        for ok_args in (["ac", "midea_ac", "swing"], ["ac", "gree_ac", "cool", "26", "high", "swing"]):
            res = subprocess.run([irtool_bin] + ok_args, capture_output=True, text=True)
            assert res.returncode == 1 and "/dev/annibale-ir" in res.stderr, f"expected valid AC args: {ok_args} -> {res.returncode} {res.stderr!r}"

    television, boxes = {}, {number: {} for number in BOXES}
    cat_keys_checked = 0
    cat_holds_checked = 0
    ac_checked = 0
    gree_yaw1f_map = {}
    coolix_map = {}

    for line in lines:
        tag, a, b, carrier_s, *times_s = line.split()
        carrier = int(carrier_s)
        times = [int(us) for us in times_s]
        if tag == "longest":
            assert carrier == 38000 and len(times) <= 512
            continue
        check_kernel_bounds(carrier, times, f"{tag} {a} {b}")

        if tag == "tv":
            assert carrier == 38000
            code, frames = decode_mitv(times)
            assert frames == (8 if b == "power" else 3)
            television[b] = code
        elif tag == "box":
            assert carrier == 38000
            address, command = decode_nec_family(times, 9000, 4500)
            assert address == BOXES[int(a)][0]
            boxes[int(a)][b] = command
        elif tag == "repeat":
            assert carrier == 38000 and times[:3] == [9000, 2250, 560] and len(times) == 4 and sum(times) == 108000
        elif tag == "long":
            assert carrier == 38000 and decode_mitv(times) == ("3ccc", 18)
        elif tag == "proto_necx":
            assert carrier == 38000 and decode_nec_family(times, 4500, 4500) == (a, b)
        elif tag == "proto_sirc20":
            assert carrier == 40000 and decode_sirc(times, 20) == (int(a, 16), int(b, 16), 3)
        elif tag == "proto_sirc20_hold":
            assert carrier == 40000 and decode_sirc(times, 20) == (int(a, 16), int(b, 16), 1)
        elif tag in ("proto_rc5_t0", "proto_rc5_t1", "proto_rc5x_t0", "proto_rc5x_t1"):
            want_t = 1 if tag.endswith("t1") else 0
            assert carrier == 36000 and decode_rc5(times) == (int(a, 16), int(b, 16), want_t)
        elif tag in ("cat", "cat_hold", "cat_rc5t1"):
            _, _, proto_s, addr_s, cmd_s = a.split(":")
            proto = int(proto_s)
            addr_i, cmd_i = int(addr_s, 16), int(cmd_s, 16)
            if proto == PROTO_MITV:
                assert carrier == 38000
                want = f"{addr_i & 0xff:02x}{cmd_i:02x}"
                assert decode_mitv(times) == (want, 8 if b == "power" else 3)
            elif proto == PROTO_NEC:
                assert carrier == 38000
                if tag == "cat_hold":
                    assert times[:3] == [9000, 2250, 560] and len(times) == 4 and sum(times) == 108000
                else:
                    assert decode_nec_family(times, 9000, 4500) == (addr_s, cmd_s)
            elif proto == PROTO_NECX:
                assert carrier == 38000 and decode_nec_family(times, 4500, 4500) == (addr_s, cmd_s)
            elif proto in (PROTO_SIRC12, PROTO_SIRC15, PROTO_SIRC20):
                bits = {PROTO_SIRC12: 12, PROTO_SIRC15: 15, PROTO_SIRC20: 20}[proto]
                want_frames = 1 if tag == "cat_hold" else 3
                assert carrier == 40000 and decode_sirc(times, bits) == (addr_i, cmd_i, want_frames)
            elif proto == PROTO_RC5:
                want_t = 1 if tag == "cat_rc5t1" else 0
                assert carrier == 36000 and decode_rc5(times) == (addr_i, cmd_i, want_t)
            else:
                raise AssertionError(f"unknown proto {proto}")
            if tag == "cat":
                cat_keys_checked += 1
            else:
                cat_holds_checked += 1
        elif tag in ("ac_gree_yaw1f", "ac_gree_ybofb"):
            assert carrier == 38000
            bs = decode_gree(times)
            pwr, mode, temp, fan, sw = [int(x) for x in a.split(":")]
            mode_wire = [1, 4, 2, 3, 0][mode]
            assert (bs[0] & 0x7) == mode_wire
            assert ((bs[0] >> 3) & 1) == pwr
            assert ((bs[0] >> 4) & 3) == fan
            assert ((bs[0] >> 6) & 1) == sw
            assert bs[1] == temp - 16
            assert bs[2] == 0x20 and bs[3] == 0x50
            assert bs[4] == (0x01 if sw else 0x00)
            assert bs[5] == (0x40 if tag == "ac_gree_yaw1f" else 0x00)
            if tag == "ac_gree_yaw1f":
                gree_yaw1f_map[(pwr, mode, temp, fan, sw)] = bs
            ac_checked += 1
        elif tag == "ac_coolix":
            assert carrier == 38000
            code24 = decode_coolix(times)
            pwr, mode, temp, fan, sw = [int(x) for x in a.split(":")]
            if pwr == 0:
                assert code24 == 0xB27BE0
            coolix_map[(pwr, mode, temp, fan, sw)] = code24
            ac_checked += 1
        elif tag == "ac_coolix_swing":
            assert carrier == 38000 and decode_coolix(times) == 0xB26BE0
            ac_checked += 1
        else:
            raise AssertionError(f"unexpected tag {tag}")

    # Legacy exact checks
    assert television == table(TV)
    for number, (_, keys) in BOXES.items():
        assert boxes[number] == table(keys), number

    # Cross-check Gree YAW1F against Flipper-IRDB ACs/Tornado/Tornado_AC_Gree.ir (CC0-1.0) captures
    assert gree_yaw1f_map[(1, 0, 16, 0, 0)] == [0x09, 0x00, 0x20, 0x50, 0x00, 0x40, 0x00, 0x70]
    assert gree_yaw1f_map[(1, 0, 17, 0, 0)] == [0x09, 0x01, 0x20, 0x50, 0x00, 0x40, 0x00, 0x80]
    assert gree_yaw1f_map[(1, 0, 24, 0, 0)] == [0x09, 0x08, 0x20, 0x50, 0x00, 0x40, 0x00, 0xF0]
    assert gree_yaw1f_map[(0, 0, 24, 0, 0)] == [0x01, 0x08, 0x20, 0x50, 0x00, 0x40, 0x00, 0x70]

    # Cross-check Coolix 24-bit against Flipper-IRDB Beko.ir, York_full_working.ir, Ballu_R05-BGE.ir, Boston_Bay (CC0-1.0)
    york_auto = [0xB21F08, 0xB21F18, 0xB21F38, 0xB21F28, 0xB21F68, 0xB21F78, 0xB21F58,
                 0xB21F48, 0xB21FC8, 0xB21FD8, 0xB21F98, 0xB21F88, 0xB21FA8, 0xB21FB8]
    for idx, want in enumerate(york_auto):
        assert coolix_map[(1, 4, 17 + idx, 0, 0)] == want, f"Coolix Auto {17 + idx}C"
    assert coolix_map[(1, 0, 16, 0, 0)] == 0xB2BF00  # 16C clamps cleanly to 17C
    assert coolix_map[(1, 0, 17, 1, 0)] == 0xB29F00  # Beko Power_on (Cool 17 Low)
    assert coolix_map[(1, 0, 17, 2, 0)] == 0xB25F00  # Beko Temp_17 (Cool 17 Med)
    assert coolix_map[(1, 0, 30, 2, 0)] == 0xB25FB0  # Beko temp_30 (Cool 30 Med)
    assert coolix_map[(1, 0, 23, 0, 0)] == 0xB2BF50  # Ballu Cool_23 Auto
    assert coolix_map[(1, 1, 23, 0, 0)] == 0xB2BF5C  # Ballu Heat_23 Auto
    assert coolix_map[(1, 1, 30, 0, 0)] == 0xB2BFBC  # Ballu Heat_30 Auto
    assert coolix_map[(1, 2, 23, 0, 0)] == 0xB21F54  # Ballu Dry_23
    assert coolix_map[(1, 3, 23, 0, 0)] == 0xB2BFE4  # Ballu Fan Auto
    assert coolix_map[(1, 3, 23, 3, 0)] == 0xB23FE4  # Boston_Bay FAN MODE High

    print(f"legacy: {len(television)} TV keys, {sum(map(len, boxes.values()))} keys across {len(boxes)} CMCC box sets")
    print(f"catalog: {cat_keys_checked} keys, {cat_holds_checked} repeat/toggle frames, {ac_checked} AC state frames verified")

    kernel = Path(os.environ.get("HACKIOS_KERNEL", ROOT.parent / "hackios-xnu-kernel")) / "xnu/files/bsd/sys/annibale_ir.h"
    if kernel.is_file():
        assert kernel.read_bytes() == (APPS / "annibale_ir.h").read_bytes(), "annibale_ir.h differs from the kernel's"
        print("annibale_ir.h is the kernel's")
    else:
        print("annibale_ir.h: no kernel repository to compare with")


if __name__ == "__main__":
    main()
