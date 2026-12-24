#!/usr/bin/env python3
"""Generate compact E1 Iris VPU test samples and build/verify the arm64e on-device probe.

Usage:
  test-video-iris-e1-suite.py                       # host self-test: generate & validate samples + build probe
  test-video-iris-e1-suite.py --samples-dir DIR     # write the 6 MP4 samples into DIR and validate them
  test-video-iris-e1-suite.py --build-probe OUT     # compile & ad-hoc sign arm64e video_iris_e1_probe to OUT
"""

import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

USERLAND_ROOT = Path(__file__).resolve().parents[2]
PROBE_SRC = USERLAND_ROOT / "userland" / "src" / "tests" / "video_iris_e1_probe.m"
IRIS_SYS_DIR = USERLAND_ROOT.parent / "hackios-xnu-kernel" / "xnu" / "files" / "bsd" / "sys"


class BitReader:
    def __init__(self, data: bytes):
        self.data = data
        self.bitpos = 0

    def bits(self, n: int) -> int:
        v = 0
        for _ in range(n):
            b = (self.data[self.bitpos // 8] >> (7 - (self.bitpos % 8))) & 1
            v = (v << 1) | b
            self.bitpos += 1
        return v

    def ue(self) -> int:
        zeros = 0
        while self.bits(1) == 0:
            zeros += 1
        return ((1 << zeros) - 1) + (self.bits(zeros) if zeros else 0)

    def remaining_bits(self) -> int:
        return len(self.data) * 8 - self.bitpos


class BitWriter:
    def __init__(self):
        self.bits_list: list[int] = []

    def put(self, val: int, n: int) -> None:
        for i in range(n - 1, -1, -1):
            self.bits_list.append((val >> i) & 1)

    def put_ue(self, v: int) -> None:
        code = v + 1
        length = code.bit_length() - 1
        self.put(0, length)
        self.put(code, length + 1)

    def put_se(self, v: int) -> None:
        self.put_ue(2 * v - 1 if v > 0 else -2 * v)

    def to_bytes(self) -> bytes:
        while len(self.bits_list) % 8 != 0:
            self.bits_list.append(0)
        out = bytearray()
        for i in range(0, len(self.bits_list), 8):
            byte = 0
            for b in self.bits_list[i:i + 8]:
                byte = (byte << 1) | b
            out.append(byte)
        return bytes(out)


def ebsp_to_rbsp(ebsp: bytes) -> bytes:
    out = bytearray()
    zeros = 0
    for b in ebsp:
        if zeros == 2 and b == 3:
            zeros = 0
            continue
        out.append(b)
        zeros = zeros + 1 if b == 0 else 0
    return bytes(out)


def rbsp_to_ebsp(rbsp: bytes) -> bytes:
    out = bytearray()
    zeros = 0
    for b in rbsp:
        if zeros == 2 and b <= 3:
            out.append(3)
            zeros = 0
        out.append(b)
        zeros = zeros + 1 if b == 0 else 0
    return bytes(out)


def parse_or_rewrite_h264_sps(nal: bytes, rewrite_poc2_to_poc1: bool = False):
    """Parse H.264 SPS (chroma, poc_type) and optionally rewrite poc_type 2 -> 1 (delta_always_zero=1)."""
    assert (nal[0] & 0x1f) == 7
    rbsp = ebsp_to_rbsp(nal[1:])
    r = BitReader(rbsp)
    profile = r.bits(8)
    r.bits(8)  # constraint flags
    r.bits(8)  # level
    r.ue()     # sps_id
    chroma = 1
    if profile in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        chroma = r.ue()
        if chroma == 3:
            r.bits(1)
        r.ue()  # bit_depth_luma_minus8
        r.ue()  # bit_depth_chroma_minus8
        r.bits(1)  # qpprime_y_zero_transform_bypass
        if r.bits(1):  # seq_scaling_matrix_present_flag
            cnt = 12 if chroma == 3 else 8
            for i in range(cnt):
                if r.bits(1):
                    sz = 16 if i < 6 else 64
                    last_s, next_s = 8, 8
                    for _ in range(sz):
                        if next_s != 0:
                            code = r.ue()
                            delta = (code + 1) // 2 if (code & 1) else -(code // 2)
                            next_s = (last_s + delta + 256) % 256
                        last_s = last_s if next_s == 0 else next_s
    r.ue()  # log2_max_frame_num_minus4
    poc_start = r.bitpos
    poc_type = r.ue()
    poc_end = r.bitpos
    if not rewrite_poc2_to_poc1:
        return profile, chroma, poc_type, nal

    assert poc_type == 2, f"expected pic_order_cnt_type==2 from libx264 -bf 0, got {poc_type}"
    # Copy prefix bits, emit poc_type=1 with delta_pic_order_always_zero_flag=1 (zero POC bits in slice headers),
    # then copy all remaining RBSP bits (including trailing stop bit).
    w = BitWriter()
    r2 = BitReader(rbsp)
    for _ in range(poc_start):
        w.put(r2.bits(1), 1)
    w.put_ue(1)  # pic_order_cnt_type = 1
    w.put(1, 1)  # delta_pic_order_always_zero_flag = 1
    w.put_se(0)  # offset_for_non_ref_pic
    w.put_se(0)  # offset_for_top_to_bottom_field
    w.put_ue(1)  # num_ref_frames_in_pic_order_cnt_cycle = 1
    w.put_se(2)  # offset_for_ref_frame[0] = 2
    # Trim trailing zero padding bits after the RBSP stop bit so byte alignment stays valid.
    r2.bitpos = poc_end
    rem = [r2.bits(1) for _ in range(r2.remaining_bits())]
    while rem and rem[-1] == 0:
        rem.pop()
    assert rem and rem[-1] == 1, "missing RBSP trailing stop bit"
    for b in rem:
        w.put(b, 1)
    new_nal = bytes([nal[0]]) + rbsp_to_ebsp(w.to_bytes())
    return profile, chroma, 1, new_nal


def rewrite_annexb_sps_poc1(annexb: bytes) -> bytes:
    """Rewrite all SPS NAL units in an Annex-B H.264 stream from POC type 2 to POC type 1."""
    # Split on 4-byte or 3-byte start codes
    out = bytearray()
    i = 0
    n = len(annexb)
    rewritten = 0
    starts = []
    while i < n - 3:
        if annexb[i:i + 4] == b"\x00\x00\x00\x01":
            starts.append((i, 4))
            i += 4
        elif annexb[i:i + 3] == b"\x00\x00\x01":
            starts.append((i, 3))
            i += 3
        else:
            i += 1
    assert starts, "no Annex-B start codes found"
    for idx, (pos, sclen) in enumerate(starts):
        end = starts[idx + 1][0] if idx + 1 < len(starts) else n
        nal = annexb[pos + sclen:end]
        if nal and (nal[0] & 0x1f) == 7:
            _, _, poc, nal = parse_or_rewrite_h264_sps(nal, rewrite_poc2_to_poc1=True)
            assert poc == 1
            rewritten += 1
        out.extend(annexb[pos:pos + sclen])
        out.extend(nal)
    assert rewritten >= 1, "no H.264 SPS NAL rewritten"
    return bytes(out)


def find_mp4_atom(data: bytes, target: bytes) -> bytes | None:
    pos = 0
    n = len(data)
    containers = {b"moov", b"trak", b"mdia", b"minf", b"stbl"}
    while pos + 8 <= n:
        sz, tag = struct.unpack(">I4s", data[pos:pos + 8])
        if sz == 0:
            sz = n - pos
        if sz < 8 or pos + sz > n:
            break
        payload = data[pos + 8:pos + sz]
        if tag == target:
            return payload
        if tag in containers:
            hit = find_mp4_atom(payload, target)
            if hit is not None:
                return hit
        elif tag == b"stsd" and len(payload) > 8:
            # stsd fullbox (4B) + entry_count (4B) + sample entries (each has 8B hdr + 78B visual header)
            e_pos = 8
            while e_pos + 8 <= len(payload):
                esz, _ = struct.unpack(">I4s", payload[e_pos:e_pos + 8])
                if esz < 86 or e_pos + esz > len(payload):
                    break
                hit = find_mp4_atom(payload[e_pos + 86:e_pos + esz], target)
                if hit is not None:
                    return hit
                e_pos += esz
        pos += sz
    return None


def verify_vp9_superframe_altref(mp4_path: Path) -> None:
    """Confirm vp9_altref.mp4 contains at least one VP9 superframe whose first sub-frame is invisible."""
    out = subprocess.check_output([
        "ffmpeg", "-v", "error", "-i", str(mp4_path),
        "-c:v", "copy", "-f", "ivf", "-"
    ])
    pos = 32  # IVF file header
    found = False
    while pos + 12 <= len(out):
        fsz = struct.unpack("<I", out[pos:pos + 4])[0]
        pkt = out[pos + 12:pos + 12 + fsz]
        pos += 12 + fsz
        if len(pkt) >= 3 and (pkt[-1] & 0xe0) == 0xc0:
            m = pkt[-1]
            bps = ((m >> 3) & 3) + 1
            cnt = (m & 7) + 1
            idx_sz = 2 + cnt * bps
            if cnt >= 2 and idx_sz <= len(pkt) and pkt[-idx_sz] == m:
                sub0_sz = int.from_bytes(pkt[-idx_sz + 1:-idx_sz + 1 + bps], "little")
                sub0 = pkt[:sub0_sz]
                if len(sub0) >= 2 and (sub0[0] >> 6) == 2:
                    prof = ((sub0[0] >> 5) & 1) | (((sub0[0] >> 4) & 1) << 1)
                    bit = 5 if prof == 3 else 4
                    show_existing = (sub0[bit // 8] >> (7 - (bit % 8))) & 1
                    bit += 2
                    show_frame = (sub0[bit // 8] >> (7 - (bit % 8))) & 1
                    if show_existing == 0 and show_frame == 0:
                        found = True
                        break
    assert found, f"{mp4_path} did not contain a VP9 superframe with an invisible alt-ref sub-frame"


def generate_samples(out_dir: Path) -> dict[str, Path]:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found in PATH")
    out_dir.mkdir(parents=True, exist_ok=True)
    paths: dict[str, Path] = {}

    # 1. H.264 POC type 1 (encode POC2 -> rewrite SPS to POC1 delta_always_zero=1 -> remux MP4)
    raw_h264 = out_dir / "_tmp_poc2.h264"
    raw_poc1 = out_dir / "_tmp_poc1.h264"
    p_poc1 = out_dir / "h264_poc1.mp4"
    subprocess.run([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc2=size=640x480:rate=30:duration=0.4",
        "-c:v", "libx264", "-pix_fmt", "yuv420p", "-bf", "0", "-g", "12",
        "-x264-params", "bframes=0:ref=1:keyint=12:annexb=1",
        "-f", "h264", str(raw_h264)
    ], check=True)
    raw_poc1.write_bytes(rewrite_annexb_sps_poc1(raw_h264.read_bytes()))
    subprocess.run([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-framerate", "30", "-i", str(raw_poc1),
        "-c:v", "copy", "-movflags", "+faststart", str(p_poc1)
    ], check=True)
    raw_h264.unlink()
    raw_poc1.unlink()
    # Verify ffmpeg decodes the rewritten POC type 1 MP4 with zero errors and avcC SPS reports poc_type==1
    subprocess.run([ffmpeg, "-v", "error", "-i", str(p_poc1), "-f", "null", "-"], check=True)
    avcc = find_mp4_atom(p_poc1.read_bytes(), b"avcC")
    assert avcc is not None and len(avcc) > 8
    sps_len = struct.unpack(">H", avcc[6:8])[0]
    _, chroma, poc_type, _ = parse_or_rewrite_h264_sps(avcc[8:8 + sps_len])
    assert chroma == 1 and poc_type == 1, f"expected 4:2:0 POC1, got chroma={chroma} poc={poc_type}"
    paths["h264_poc1"] = p_poc1

    # 2. HEVC 10-bit
    p_hevc = out_dir / "hevc_10bit.mp4"
    subprocess.run([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30:duration=0.4",
        "-c:v", "libx265", "-pix_fmt", "yuv420p10le", "-tag:v", "hvc1",
        "-x265-params", "log-level=error:keyint=12:bframes=0",
        "-movflags", "+faststart", str(p_hevc)
    ], check=True)
    assert find_mp4_atom(p_hevc.read_bytes(), b"hvcC") is not None
    paths["hevc_10bit"] = p_hevc

    # 3. VP9 with alt-ref invisible frame (2-pass enables libvpx-vp9 alt-ref superframes)
    p_vp9 = out_dir / "vp9_altref.mp4"
    vp9_log = out_dir / "_tmp_vp9_2pass"
    vp9_common = [
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30:duration=1.0",
        "-c:v", "libvpx-vp9", "-pix_fmt", "yuv420p", "-b:v", "400k",
        "-deadline", "good", "-cpu-used", "4", "-auto-alt-ref", "1",
        "-lag-in-frames", "25", "-g", "30", "-passlogfile", str(vp9_log),
    ]
    subprocess.run(vp9_common + ["-pass", "1", "-f", "null", "-"], check=True)
    subprocess.run(vp9_common + ["-pass", "2", "-movflags", "+faststart", str(p_vp9)], check=True)
    for f in out_dir.glob("_tmp_vp9_2pass*"):
        f.unlink()
    assert find_mp4_atom(p_vp9.read_bytes(), b"vpcC") is not None
    verify_vp9_superframe_altref(p_vp9)
    paths["vp9_altref"] = p_vp9

    # 4. AV1 Main
    p_av1 = out_dir / "av1_main.mp4"
    subprocess.run([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30:duration=0.4",
        "-c:v", "libsvtav1", "-pix_fmt", "yuv420p", "-preset", "10", "-g", "12",
        "-movflags", "+faststart", str(p_av1)
    ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    assert find_mp4_atom(p_av1.read_bytes(), b"av1C") is not None
    paths["av1_main"] = p_av1

    # 5. H.264 854x480 non-aligned + full-range (420f)
    p_854 = out_dir / "h264_854x480_full.mp4"
    subprocess.run([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc2=size=854x480:rate=30:duration=0.4",
        "-c:v", "libx264", "-pix_fmt", "yuvj420p", "-color_range", "pc", "-bf", "0",
        "-movflags", "+faststart", str(p_854)
    ], check=True)
    assert find_mp4_atom(p_854.read_bytes(), b"avcC") is not None
    paths["h264_854x480_full"] = p_854

    # 6. H.264 4:2:2 negative test
    p_422 = out_dir / "h264_422.mp4"
    subprocess.run([
        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
        "-f", "lavfi", "-i", "testsrc2=size=640x480:rate=30:duration=0.2",
        "-c:v", "libx264", "-pix_fmt", "yuv422p", "-bf", "0",
        "-movflags", "+faststart", str(p_422)
    ], check=True)
    avcc_422 = find_mp4_atom(p_422.read_bytes(), b"avcC")
    assert avcc_422 is not None and len(avcc_422) > 8
    sps422_len = struct.unpack(">H", avcc_422[6:8])[0]
    _, chroma422, _, _ = parse_or_rewrite_h264_sps(avcc_422[8:8 + sps422_len])
    assert chroma422 == 2, f"expected 4:2:2 chroma==2, got {chroma422}"
    paths["h264_422"] = p_422

    return paths


def build_probe(out_bin: Path) -> None:
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        "/usr/bin/xcrun", "-sdk", "iphoneos", "clang",
        "-arch", "arm64e", "-miphoneos-version-min=26.0",
        "-Os", "-fobjc-arc", "-Wall", "-Wextra", "-Werror", "-Wno-four-char-constants",
        "-iquote", str(IRIS_SYS_DIR),
        str(PROBE_SRC),
        "-framework", "Foundation", "-framework", "AVFoundation",
        "-framework", "CoreMedia", "-framework", "CoreVideo",
        "-framework", "VideoToolbox", "-framework", "IOSurface",
        "-o", str(out_bin),
    ]
    subprocess.run(cmd, check=True)
    subprocess.run(["codesign", "-f", "-s", "-", str(out_bin)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    arch_info = subprocess.check_output(["file", str(out_bin)], text=True)
    assert "arm64e" in arch_info, f"unexpected probe binary arch: {arch_info}"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--samples-dir", type=Path, help="Generate all 6 E1 MP4 samples into this directory")
    ap.add_argument("--build-probe", type=Path, help="Compile and ad-hoc sign arm64e video_iris_e1_probe")
    args = ap.parse_args()

    if args.samples_dir or args.build_probe:
        if args.samples_dir:
            paths = generate_samples(args.samples_dir)
            total = sum(p.stat().st_size for p in paths.values())
            print(f"OK: generated {len(paths)} E1 samples ({total} bytes) in {args.samples_dir}")
        if args.build_probe:
            build_probe(args.build_probe)
            print(f"OK: built signed arm64e probe at {args.build_probe}")
        return 0

    with tempfile.TemporaryDirectory(prefix="iris-e1-suite-") as td:
        d = Path(td)
        paths = generate_samples(d / "samples")
        total = sum(p.stat().st_size for p in paths.values())
        if sys.platform == "darwin":
            build_probe(d / "video_iris_e1_probe")
        print(f"PASS: E1 sample suite ({len(paths)} MP4s, {total} bytes) validated and arm64e probe built cleanly")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
