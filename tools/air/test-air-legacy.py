#!/usr/bin/env python3
"""Check AIR's legacy LLVM records and the Metal 1.0 sampling ABI."""

import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

import air_env


class Bitstream:
    """Unabbreviated LLVM bitstream records, sufficient for the version 1 fixture."""

    def __init__(self):
        self.bits = []

    def emit(self, value, width):
        self.bits.extend((value >> i) & 1 for i in range(width))

    def vbr(self, value, width):
        mask = (1 << (width - 1)) - 1
        while value > mask:
            self.emit((value & mask) | (mask + 1), width)
            value >>= width - 1
        self.emit(value, width)

    def align(self):
        self.emit(0, -len(self.bits) % 32)

    def record(self, code, *operands):
        self.emit(3, 2)  # UNABBREV_RECORD
        for value in (code, len(operands), *operands):
            self.vbr(value, 6)

    def block(self, block_id, body):
        body.emit(0, 2)  # END_BLOCK
        body.align()
        self.emit(1, 2)  # ENTER_SUBBLOCK
        self.vbr(block_id, 8)
        self.vbr(2, 4)  # abbreviation width
        self.align()
        self.emit(len(body.bits) // 32, 32)
        self.bits.extend(body.bits)

    def to_bytes(self):
        return bytes(sum(b << j for j, b in enumerate(self.bits[i:i + 8]))
                     for i in range(0, len(self.bits), 8))


def version_one_fixture():
    # @seed = internal addrspace(2) constant [2 x i32] [i32 7, i32 11]
    # define i32 @lookup() { ret i32 (load @seed[1]) }
    types, data, md, body, local, names, module, stream = (Bitstream() for _ in range(8))
    types.record(1, 6)               # NUMENTRY
    types.record(7, 32)              # i32 = type 0
    types.record(16)                 # metadata = type 1
    types.record(11, 2, 0)           # [2 x i32] = type 2
    types.record(8, 2, 2)            # pointer to array = type 3
    types.record(21, 0, 0)           # i32 () = type 4
    types.record(8, 0, 2)            # pointer to i32 = type 5
    data.record(1, 2)                # SETTYPE
    data.record(22, 7, 11)           # DATA, value 2
    md.record(1, *b"value")          # STRING_OLD, metadata 0
    md.record(8, 1, 0, 3, 0)         # OLD_NODE: MD 0 and @seed
    md.record(4, *b"legacy.probe")   # NAME
    md.record(10, 1)                 # NAMED_NODE: MD 1
    local.record(1, 0)               # SETTYPE i32
    local.record(2)                  # NULL constant / zero, value 3
    local.record(4, 2)               # INTEGER 1, value 4
    body.record(1, 1)                # DECLAREBLOCKS
    body.block(11, local)
    body.record(30, 5, 2, 1)         # INBOUNDS_GEP_OLD: relative IDs for @seed, 0, 1
    body.record(20, 1, 3, 0)         # LOAD: pointee type comes from GEP
    body.record(10, 1)               # RET
    names.record(1, 0, *b"seed")
    names.record(1, 1, *b"lookup")
    module.record(1, 1)              # VERSION
    module.block(17, types)
    module.record(7, 2, 11, 3, 3, 3, 0)  # GLOBALVAR, no STRTAB prefix
    module.record(8, 4, 0, 0, 0, 0, 0)   # FUNCTION, no STRTAB prefix
    module.block(11, data)
    module.block(15, md)
    module.block(12, body)
    module.block(14, names)
    stream.block(8, module)
    return struct.pack("<I", 0xDEC04342) + stream.to_bytes()


SAMPLE = """
#include <metal_stdlib>
using namespace metal;

fragment float4 legacy_sample(texture2d<float> y [[texture(0)]],
                              texture2d<float> uv [[texture(1)]],
                              constant float4 &bias [[buffer(0)]])
{
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    return y.sample(s, float2(0.25, 0.75)) + uv.sample(s, float2(0.25, 0.75)) + bias;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metal", action="store_true", help="also check a shader built with Xcode's Metal compiler")
    options = parser.parse_args()
    air2nir = air_env.air2nir_path()
    with tempfile.TemporaryDirectory(prefix="air-legacy-") as temp:
        fixture = Path(temp) / "legacy.bc"
        fixture.write_bytes(version_one_fixture())
        ll = subprocess.check_output([air2nir, "--ll", fixture], text=True)
        for expected in ("@seed = internal addrspace(2) constant [2 x i32]",
                         "define i32 @lookup()", "getelementptr inbounds [2 x i32]",
                         "load i32, ptr addrspace(2)", '!{!"value", ptr addrspace(2) @seed}'):
            if expected not in ll:
                raise AssertionError(f"missing {expected!r} in\n{ll}")
        if options.metal:
            shader = Path(temp) / "legacy.air"
            subprocess.run(["xcrun", "--sdk", "iphoneos", "metal", "-x", "metal",
                            "-std=ios-metal1.0", "-target", "air64-apple-ios8.0.0",
                            "-c", "-", "-o", shader], input=SAMPLE, text=True, check=True)
            nir = subprocess.check_output([air2nir, shader], text=True)
            inputs = subprocess.check_output([air2nir, "--interface", shader], text=True)
            if nir.count(" (sampler), 2D") != 2 or "load_ubo" not in nir:
                raise AssertionError(nir)
            if inputs.count("name=legacy_inline_sampler") != 1:
                raise AssertionError(inputs)
    print("test-air-legacy: PASS")


if __name__ == "__main__":
    main()
