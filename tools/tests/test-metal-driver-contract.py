#!/usr/bin/env python3
"""Static Metal driver contract check against the iOS 26.6.2 (23G90) dyld shared cache.

Reads the split arm64e dyld shared cache directly (Metal.framework, MetalTools.framework,
AGXMetalG18P.bundle, IOGPU.framework) and the linked AnnibaleMetal arm64e bundle binary to verify:

  1. External imports: every linked dylib and imported symbol exists in the 23G90 export tries.
  2. ObjC ABI encodings: every method implemented by AnnibaleMetal matches the system base class
     and protocol type encodings (outside the small known ABI-compatible pointer/sign baseline).
  3. Required protocol coverage: every @required method of each MTL*SPI / MTL* protocol is either
     implemented by AnnibaleMetal or answered by a non-abstract _MTL* base method (detecting base
     methods that unconditionally call doesNotRecognizeSelector:). Any new regression fails.

Usage:
  test-metal-driver-contract.py [--cache DIR] [--driver PATH] [--list] [--strict-required]
                                [--strict-encodings]

Defaults to ios26/23G90__iPhone18,3 and userland/obj/AnnibaleMetal (override with IOS26_DSC /
ANNIBALE_METAL_BIN). Exits 0 with SKIP when either local artifact is absent.
"""

import argparse
from collections import Counter
import functools
import mmap
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
LC_SEGMENT_64 = 0x19
LC_REEXPORT_DYLIB = 0x8000001F
LC_EXPORTS_TRIE = 0x80000033

CACHE_IMAGES = (
    "IOGPU.framework/IOGPU",
    "AGXMetalG18P.bundle/AGXMetalG18P",
    "MetalTools.framework/MetalTools",
    "Metal.framework/Metal",
)

# Driver class -> (Metal.framework base class, primary SPI/public protocol).
OBJECTS = {
    "AnnibaleMetalDevice": ("_MTLDevice", "MTLDeviceSPI"),
    "AnnibaleMetalCommandQueue": ("_MTLCommandQueue", "MTLCommandQueueSPI"),
    "AnnibaleMetalCommandBuffer": ("_MTLCommandBuffer", "MTLCommandBufferSPI"),
    "AnnibaleMetalRenderEncoder": ("_MTLCommandEncoder", "MTLRenderCommandEncoderSPI"),
    "AnnibaleMetalComputeEncoder": ("_MTLCommandEncoder", "MTLComputeCommandEncoderSPI"),
    "AnnibaleMetalBlitEncoder": ("_MTLCommandEncoder", "MTLBlitCommandEncoderSPI"),
    "AnnibaleMetalBuffer": ("_MTLResource", "MTLBufferSPI"),
    "AnnibaleMetalTexture": ("_MTLResource", "MTLTextureSPI"),
    "AnnibaleMetalHeap": ("_MTLHeap", "MTLHeapSPI"),
    "AnnibaleMetalSampler": ("_MTLSamplerState", "MTLSamplerStateSPI"),
    "AnnibaleMetalDepthStencilState": ("_MTLDepthStencilState", "MTLDepthStencilStateSPI"),
    "AnnibaleMetalRenderPipeline": ("_MTLRenderPipelineState", "MTLRenderPipelineStateSPI"),
    "AnnibaleMetalComputePipeline": ("_MTLComputePipelineState", "MTLComputePipelineStateSPI"),
    "AnnibaleMetalArgumentEncoder": ("_MTLIndirectArgumentEncoder", "MTLArgumentEncoder"),
    "AnnibaleMetalResidencySet": ("_MTLObjectWithLabel", "MTLResidencySetSPI"),
}

# Known ABI-compatible encoding differences (opaque void* vs typed struct*, NSUInteger vs NSInteger
# on 64-bit arm64). Any other encoding difference fails immediately.
KNOWN_BENIGN_ENCODINGS = {
    ("AnnibaleMetalDevice", "newBufferWithIOSurface:"),
    ("AnnibaleMetalDevice", "newTextureWithDescriptor:iosurface:plane:"),
    ("AnnibaleMetalRenderEncoder", "setVertexAmplificationCount:viewMappings:"),
    ("AnnibaleMetalHeap", "type"),
}

# Current baseline of @required selectors on iOS 26.6.2 (23G90) not yet implemented by AnnibaleMetal
# (mostly Metal 4 / placement-sparse / acceleration structures / attributeStride / blit extensions).
# Any newly missing or regressing required selector outside this baseline fails the test.
KNOWN_MISSING_REQUIRED = {
    "AnnibaleMetalDevice": {
        "functionHandleWithFunction:",
        "functionHandleWithFunction:resourceIndex:",
        "newTextureWithDescriptor:iosurface:plane:slice:",
        "supportsPlacementSparse",
    },
    "AnnibaleMetalCommandBuffer": {
        "encodeConditionalAbortEvent:",
    },
    "AnnibaleMetalRenderEncoder": {
        "barrierAfterQueueStages:beforeStages:",
        "insertSplit",
        "setColorAttachmentMap:",
        "setDepthTestMinBound:maxBound:",
        "setToolsDispatchBufferSPI:atIndex:stages:",
        "setVertexBuffer:offset:attributeStride:atIndex:",
        "setVertexBufferOffset:attributeStride:atIndex:",
        "setVertexBuffers:offsets:attributeStrides:withRange:",
        "setVertexBytes:length:attributeStride:atIndex:",
        "useResidencySet:",
        "useResidencySets:count:",
    },
    "AnnibaleMetalComputeEncoder": {
        "barrierAfterQueueStages:beforeStages:",
        "insertSplit",
        "setBuffer:offset:attributeStride:atIndex:",
        "setBufferOffset:attributeStride:atIndex:",
        "setBuffers:offsets:attributeStrides:withRange:",
        "setBytes:length:attributeStride:atIndex:",
        "setToolsDispatchBufferSPI:atIndex:",
        "useResidencySet:",
        "useResidencySets:count:",
    },
    "AnnibaleMetalBlitEncoder": {
        "barrierAfterQueueStages:beforeStages:",
        "copyFromTensor:sourceSlice:toTensor:destinationSlice:",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:",
        "copyIndirectCommandBuffer:sourceRange:destination:destinationIndex:",
        "fillBuffer:range:pattern4:",
        "fillTexture:level:slice:region:bytes:length:",
        "fillTexture:level:slice:region:color:",
        "fillTexture:level:slice:region:color:pixelFormat:",
        "getTextureAccessCounters:region:mipLevel:slice:resetCounters:countersBuffer:countersBufferOffset:",
        "insertSplit",
        "invalidateCompressedTexture:",
        "invalidateCompressedTexture:slice:level:",
        "optimizeContentsForTexture:readAccessPattern:readAccessor:",
        "optimizeContentsForTexture:readAccessPattern:readAccessor:slice:level:",
        "optimizeIndirectCommandBuffer:withRange:",
        "resetCommandsInBuffer:withRange:",
        "resetTextureAccessCounters:region:mipLevel:slice:",
        "resolveCounters:inRange:destinationBuffer:destinationOffset:",
        "sampleCountersInBuffer:atSampleIndex:withBarrier:",
        "synchronizeResource:",
        "synchronizeTexture:slice:level:",
        "updateFence:",
        "waitForFence:",
    },
    "AnnibaleMetalBuffer": {
        "_aneIOSurface",
        "setOwnerWithIdentity:",
        "sparseBufferTier",
    },
    "AnnibaleMetalTexture": {
        "newTextureViewWithDescriptor:",
        "setOwnerWithIdentity:",
        "sparseSurfaceDefaultValue",
        "sparseTextureTier",
    },
    "AnnibaleMetalHeap": {
        "newAccelerationStructureWithDescriptor:",
        "newAccelerationStructureWithDescriptor:offset:",
        "newAccelerationStructureWithSize:",
        "newAccelerationStructureWithSize:offset:",
        "newAccelerationStructureWithSize:offset:resourceIndex:",
        "newAccelerationStructureWithSize:resourceIndex:",
    },
    "AnnibaleMetalDepthStencilState": {
        "gpuResourceID",
        "resourceIndex",
        "uniqueIdentifier",
    },
    "AnnibaleMetalRenderPipeline": {
        "functionHandleWithBinaryFunction:stage:",
        "functionHandleWithName:stage:",
        "functionReflectionWithFunctionDescriptor:stage:",
        "newRenderPipelineDescriptorForSpecialization",
        "newRenderPipelineStateWithBinaryFunctions:error:",
        "reflectionForFunctionDescriptor:",
    },
    "AnnibaleMetalComputePipeline": {
        "functionHandleWithBinaryFunction:",
        "functionHandleWithName:",
        "functionReflectionWithFunctionDescriptor:",
        "newComputePipelineStateWithBinaryFunctions:error:",
    },
    "AnnibaleMetalArgumentEncoder": {
        "setDepthStencilState:atIndex:",
        "setDepthStencilStates:withRange:",
    },
}


def read_uleb128(data, pos):
    val = 0
    shift = 0
    while True:
        b = data[pos]
        val |= (b & 0x7F) << shift
        pos += 1
        shift += 7
        if b < 0x80:
            return val, pos


class ObjCMetadataReader:
    """Common Mach-O and Objective-C runtime metadata parser."""

    def read_cstring(self, addr):
        chunks = []
        cur = addr
        while True:
            part = self.read(cur, 64)
            nul = part.find(b"\x00")
            if nul != -1:
                chunks.append(part[:nul])
                return b"".join(chunks).decode("utf-8", "replace")
            chunks.append(part)
            cur += len(part)

    def read_u32(self, addr):
        return struct.unpack("<I", self.read(addr, 4))[0]

    def read_u64(self, addr):
        return struct.unpack("<Q", self.read(addr, 8))[0]

    def iter_load_commands(self, header):
        ncmds = self.read_u32(header + 16)
        pos = header + 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack("<II", self.read(pos, 8))
            yield cmd, pos, cmdsize
            pos += cmdsize

    def section_map(self, header):
        out = {}
        for cmd, pos, _ in self.iter_load_commands(header):
            if cmd != LC_SEGMENT_64:
                continue
            nsects = self.read_u32(pos + 64)
            for idx in range(nsects):
                raw = self.read(pos + 72 + 80 * idx, 80)
                secname = raw[:16].split(b"\x00", 1)[0].decode("utf-8", "replace")
                vmaddr, vmsize = struct.unpack_from("<QQ", raw, 32)
                out[secname] = (vmaddr, vmsize)
        return out

    def parse_method_list(self, addr):
        if not addr:
            return []
        entsize_flags, count = struct.unpack("<II", self.read(addr, 8))
        if (addr & 1) or not (entsize_flags & 0x80000000):
            return self.parse_non_relative_methods(addr, count)
        return [self.parse_relative_method(addr + 8 + 12 * i, entsize_flags) for i in range(count)]

    def parse_class(self, addr):
        ro_ptr = self.read_ptr(addr + 32) & ~7
        name_ptr = self.read_ptr(ro_ptr + 24)
        super_ptr = self.read_ptr(addr + 8)
        methods_ptr = self.read_ptr(ro_ptr + 32)
        return self.read_cstring(name_ptr), super_ptr, self.parse_method_list(methods_ptr)

    def parse_classes(self, header):
        start, size = self.section_map(header).get("__objc_classlist", (0, 0))
        return [self.parse_class(self.read_ptr(start + off)) for off in range(0, size, 8)]


class SplitSharedCache(ObjCMetadataReader):
    """Read-only mmap view of an arm64e split dyld shared cache."""

    def __init__(self, directory):
        main = Path(directory) / "dyld_shared_cache_arm64e"
        if not main.is_file():
            raise FileNotFoundError(f"missing {main}")
        self._mmaps = []
        self._maps = []
        self._map_file(main)
        head = self._mmaps[0]
        sub_off, sub_cnt = struct.unpack_from("<II", head, 0x188)
        for i in range(sub_cnt):
            suffix = head[sub_off + 56 * i + 24 : sub_off + 56 * i + 56].split(b"\x00", 1)[0].decode()
            self._map_file(main.with_name(main.name + suffix))
        self._maps.sort(key=lambda item: item[0])
        self.base = self._maps[0][0]
        img_off, img_cnt = struct.unpack_from("<II", head, 0x1C0)
        self.images = {}
        for i in range(img_cnt):
            addr, _, _, path_off, _ = struct.unpack_from("<QQQII", head, img_off + 32 * i)
            end = head.find(b"\x00", path_off)
            self.images[head[path_off:end].decode()] = addr
        opt_off = struct.unpack_from("<Q", head, 0x1D0)[0]
        self.sel_base = self.base + self.read_u64(self.base + opt_off + 48)

    def close(self):
        for mm in self._mmaps:
            mm.close()
        self._mmaps.clear()

    def _map_file(self, path):
        with open(path, "rb") as f:
            mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        self._mmaps.append(mm)
        map_off, map_cnt = struct.unpack_from("<II", mm, 0x10)
        for i in range(map_cnt):
            addr, size, fileoff, _, _ = struct.unpack_from("<QQQII", mm, map_off + 32 * i)
            self._maps.append((addr, size, fileoff, mm))

    def read(self, addr, size):
        lo, hi = 0, len(self._maps)
        while hi - lo > 1:
            mid = (lo + hi) // 2
            if self._maps[mid][0] <= addr:
                lo = mid
            else:
                hi = mid
        start, length, fileoff, mm = self._maps[lo]
        if not (start <= addr < start + length):
            raise KeyError(hex(addr))
        off = fileoff + (addr - start)
        return mm[off : off + size]

    def read_ptr(self, addr):
        raw = self.read_u64(addr)
        return self.base + (raw & 0x3FFFFFFFF) if raw else 0

    def parse_relative_method(self, at, flags):
        name_rel, types_rel, imp_rel = struct.unpack("<iii", self.read(at, 12))
        sel = self.read_cstring(self.sel_base + name_rel) if (flags & 0x40000000) else self.read_cstring(self.read_ptr(at + name_rel))
        enc = self.read_cstring(self.sel_base + types_rel) if (flags & 0x20000000) else self.read_cstring(at + 4 + types_rel)
        return sel, enc, at + 8 + imp_rel

    def parse_non_relative_methods(self, addr, count):
        if not (addr & 1):
            out = []
            for i in range(count):
                e = addr + 8 + 24 * i
                out.append((self.read_cstring(self.read_ptr(e)), self.read_cstring(self.read_ptr(e + 8)), self.read_ptr(e + 16)))
            return out
        base = addr & ~1
        _, list_count = struct.unpack("<II", self.read(base, 8))
        out = []
        for i in range(list_count):
            entry = base + 8 + 8 * i
            rel = struct.unpack("<q", self.read(entry, 8))[0] >> 16
            try:
                out.extend(self.parse_method_list(entry + rel))
            except KeyError:
                pass
        return out

    def find_image(self, suffix):
        for path, addr in self.images.items():
            if path.endswith("/" + suffix):
                return addr
        raise KeyError(suffix)

    def parse_protocols(self, header):
        start, size = self.section_map(header).get("__objc_protolist", (0, 0))
        out = {}
        for off in range(0, size, 8):
            proto = self.read_ptr(start + off)
            parents_ptr = self.read_ptr(proto + 16)
            pcount = self.read_u64(parents_ptr) if parents_ptr else 0
            parents = [self.read_cstring(self.read_ptr(self.read_ptr(parents_ptr + 8 + 8 * k) + 8)) for k in range(pcount)]
            name = self.read_cstring(self.read_ptr(proto + 8))
            req = self.parse_method_list(self.read_ptr(proto + 24))
            opt = self.parse_method_list(self.read_ptr(proto + 40))
            out[name] = (parents, req, opt)
        return out

    def stub_selector(self, addr):
        try:
            adrp, load = struct.unpack("<II", self.read(addr, 8))
        except KeyError:
            return None
        if (adrp & 0x9F00001F) != 0x90000001:
            return None
        imm = ((adrp >> 5) & 0x7FFFF) << 2 | ((adrp >> 29) & 3)
        page = (addr & ~0xFFF) + (((imm ^ (1 << 20)) - (1 << 20)) << 12)
        if (load & 0xFFC003FF) == 0x91000021:
            return self.read_cstring(page + ((load >> 10) & 0xFFF))
        if (load & 0xFFC003FF) == 0xF9400021:
            return self.read_cstring(self.read_ptr(page + ((load >> 10) & 0xFFF) * 8))
        return None

    def is_abstract_method(self, imp):
        for i in range(40):
            word = self.read_u32(imp + 4 * i)
            if (word & 0x7C000000) == 0x14000000:
                delta = ((word & 0x3FFFFFF) ^ (1 << 25)) - (1 << 25)
                if self.stub_selector(imp + 4 * (i + delta)) == "doesNotRecognizeSelector:":
                    return True
                if (word >> 31) == 0:
                    return False
            if word in (0xD65F03C0, 0xD65F0FFF):
                return False
        return False

    @functools.lru_cache(maxsize=None)
    def exports(self, path):
        header = self.images[path]
        names = set()
        trie = None
        linkedit_bias = 0
        for cmd, pos, _ in self.iter_load_commands(header):
            if cmd == LC_SEGMENT_64 and self.read(pos + 8, 10) == b"__LINKEDIT":
                vmaddr, _, fileoff = struct.unpack("<QQQ", self.read(pos + 24, 24))
                linkedit_bias = vmaddr - fileoff
            elif cmd == LC_EXPORTS_TRIE:
                trie = struct.unpack("<II", self.read(pos + 8, 8))
            elif cmd == LC_REEXPORT_DYLIB:
                reexp = self.read_cstring(pos + self.read_u32(pos + 8))
                if reexp in self.images:
                    names |= self.exports(reexp)
        if trie and trie[1]:
            blob = self.read(linkedit_bias + trie[0], trie[1])
            stack = [(0, b"")]
            while stack:
                at, prefix = stack.pop()
                term_sz, at = read_uleb128(blob, at)
                if term_sz:
                    names.add(prefix.decode("utf-8", "replace"))
                at += term_sz
                child_cnt = blob[at]
                at += 1
                for _ in range(child_cnt):
                    end = blob.index(b"\x00", at)
                    edge = blob[at:end]
                    child_off, at = read_uleb128(blob, end + 1)
                    stack.append((child_off, prefix + edge))
        return names


class LinkedMachO(ObjCMetadataReader):
    """Linked arm64e Mach-O bundle with chained fixups."""

    def __init__(self, path):
        self.data = Path(path).read_bytes()
        self.segments = []
        ncmds = struct.unpack_from("<I", self.data, 16)[0]
        pos = 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", self.data, pos)
            if cmd == LC_SEGMENT_64:
                self.segments.append(struct.unpack_from("<QQQ", self.data, pos + 24))
            pos += cmdsize
        self.header = next(vmaddr for vmaddr, _, fileoff in self.segments if fileoff == 0)

    def read(self, addr, size):
        for vmaddr, vmsize, fileoff in self.segments:
            if vmaddr <= addr < vmaddr + vmsize:
                off = fileoff + (addr - vmaddr)
                return self.data[off : off + size]
        raise KeyError(hex(addr))

    def read_ptr(self, addr):
        raw = self.read_u64(addr)
        if not raw or ((raw >> 62) & 1):
            return 0
        mask = 0xFFFFFFFF if (raw >> 63) else 0x7FFFFFFFFFF
        return self.header + (raw & mask)

    def parse_relative_method(self, at, _flags):
        name_rel, types_rel, imp_rel = struct.unpack("<iii", self.read(at, 12))
        return self.read_cstring(self.read_ptr(at + name_rel)), self.read_cstring(at + 4 + types_rel), at + 8 + imp_rel

    def parse_non_relative_methods(self, addr, count):
        out = []
        for i in range(count):
            e = addr + 8 + 24 * i
            out.append((self.read_cstring(self.read_ptr(e)), self.read_cstring(self.read_ptr(e + 8)), self.read_ptr(e + 16)))
        return out

    def methods_by_class(self):
        out = {name: {sel: enc for sel, enc, _ in methods} for name, _, methods in self.parse_classes(self.header)}
        start, size = self.section_map(self.header).get("__objc_catlist", (0, 0))
        for off in range(0, size, 8):
            cat = self.read_ptr(start + off)
            cls_ptr = self.read_ptr(cat + 8)
            if cls_ptr:
                cls_name = self.parse_class(cls_ptr)[0]
                out.setdefault(cls_name, {}).update({sel: enc for sel, enc, _ in self.parse_method_list(self.read_ptr(cat + 16))})
        return out


def normalize_encoding(enc):
    """Strip ObjC class/struct tag names and const qualifiers that do not affect arm64e ABI."""
    return re.sub(r'"[^"]*"|(?<=[\^{])\w+(?==)|r', "", enc).replace("{=", "{?=")


def resolve_default_cache():
    env = os.environ.get("IOS26_DSC")
    if env:
        return Path(env)
    for cand in (
        ROOT / "ios26/23G90__iPhone18,3",
        ROOT.parent / "hackios-xnu-kernel/ios26/23G90__iPhone18,3",
    ):
        if (cand / "dyld_shared_cache_arm64e").is_file():
            return cand
    return None


def resolve_default_driver():
    env = os.environ.get("ANNIBALE_METAL_BIN")
    if env:
        return Path(env)
    cand = ROOT / "userland/obj/AnnibaleMetal"
    return cand if cand.is_file() else None


def run_self_tests():
    assert normalize_encoding('@24@0:8@"MTLTextureDescriptor"16') == "@24@0:8@16"
    assert normalize_encoding("v32@0:8r^{_MTLRegion={?=QQQ}{?=QQQ}}16") == "v32@0:8^{?={?=QQQ}{?=QQQ}}16"
    assert read_uleb128(b"\x80\x01", 0) == (128, 2)


def run_contract_check(cache_dir, driver_path, list_methods, strict_required, strict_encodings):
    cache = SplitSharedCache(cache_dir)
    try:
        protocols = {}
        for img_name in CACHE_IMAGES:
            protocols.update(cache.parse_protocols(cache.find_image(img_name)))
        metal_hdr = cache.find_image("Metal.framework/Metal")
        metal_classes = {name: (parent, methods) for name, parent, methods in cache.parse_classes(metal_hdr)}

        def proto_ancestry(proto_name):
            pending, found = [proto_name], []
            while pending:
                cur = pending.pop()
                if cur in protocols and cur != "NSObject" and cur not in found:
                    found.append(cur)
                    pending.extend(protocols[cur][0])
            return found

        def proto_methods(proto_name):
            req, opt = {}, {}
            for one in proto_ancestry(proto_name):
                req.update({sel: enc for sel, enc, _ in protocols[one][1]})
                opt.update({sel: enc for sel, enc, _ in protocols[one][2]})
            return req, {sel: enc for sel, enc in opt.items() if sel not in req}

        def base_methods(cls_name):
            found = {}
            cur = cls_name
            while cur in metal_classes:
                parent, methods = metal_classes[cur]
                for sel, enc, imp in methods:
                    found.setdefault(sel, (enc, imp))
                cur = cache.parse_class(parent)[0] if parent else None
            return found

        driver = LinkedMachO(driver_path)
        own_by_class = driver.methods_by_class()
        errors = []
        notes = []

        # 1. Coverage & encoding checks
        for cls_name, (base_name, proto_name) in OBJECTS.items():
            if cls_name not in own_by_class:
                errors.append(f"{cls_name}: class missing from {driver_path.name}")
                continue
            own = own_by_class[cls_name]
            inherited = base_methods(base_name)
            required, optional = proto_methods(proto_name)
            if not required:
                errors.append(f"{cls_name}: protocol {proto_name} not found in shared cache")
                continue

            baseline_missing = KNOWN_MISSING_REQUIRED.get(cls_name, set())
            actual_missing = set()
            counts = Counter()

            for sel in sorted({**required, **optional}):
                is_req = sel in required
                if sel in own:
                    kind = "implemented"
                elif sel in inherited and not cache.is_abstract_method(inherited[sel][1]):
                    kind = "inherited"
                else:
                    kind = "raising" if sel in inherited else "missing"
                    if is_req:
                        actual_missing.add(sel)
                        if strict_required or sel not in baseline_missing:
                            errors.append(f"{cls_name}: required selector {sel} is {kind}")
                counts[kind] += 1
                if list_methods:
                    req_tag = "req" if is_req else "opt"
                    print(f"{cls_name}\t{req_tag}\t{kind}\t{sel}")

            fixed = sorted(baseline_missing - actual_missing)
            if fixed:
                notes.append(f"{cls_name}: {len(fixed)} baseline-missing selector(s) now answered: {', '.join(fixed[:5])}")

            sys_encodings = {sel: enc for sel, (enc, _) in inherited.items()}
            sys_encodings.update(required)
            sys_encodings.update(optional)
            for sel, enc in sorted(own.items()):
                if sel in sys_encodings and normalize_encoding(enc) != normalize_encoding(sys_encodings[sel]):
                    msg = f"-[{cls_name} {sel}] encoding {enc} != system {sys_encodings[sel]}"
                    if strict_encodings or (cls_name, sel) not in KNOWN_BENIGN_ENCODINGS:
                        errors.append(msg)
                    else:
                        notes.append(f"known benign encoding: {msg}")

            print(
                f"{cls_name}: req={len(required)} missing_req={len(actual_missing)} "
                + ", ".join(f"{cnt} {k}" for k, cnt in sorted(counts.items()))
            )

        # 2. External library & symbol import checks
        otool_out = subprocess.run(["xcrun", "otool", "-L", str(driver_path)], check=True, capture_output=True, text=True).stdout
        nm_out = subprocess.run(["xcrun", "nm", "-m", "--undefined-only", str(driver_path)], check=True, capture_output=True, text=True).stdout
        dylibs = re.findall(r"^\t(\S+) \(compatibility", otool_out, re.M)
        missing_libs = [p for p in dylibs if p not in cache.images]
        for lib in missing_libs:
            errors.append(f"import: linked dylib {lib} not in shared cache")
        available = set()
        for lib in dylibs:
            if lib in cache.images:
                available |= cache.exports(lib)
        wanted = [line.split("external ")[1].split()[0] for line in nm_out.splitlines() if "(from" in line]
        for sym in wanted:
            if sym not in available:
                errors.append(f"import: symbol {sym} not exported by linked dylibs in shared cache")
        print(f"imports: {len(dylibs)} dylibs, {len(wanted)} external symbols checked against 23G90 DSC")

        for note in notes:
            print(f"NOTE: {note}")
        for err in errors:
            print(f"FAIL: {err}", file=sys.stderr)
        return 1 if errors else 0
    finally:
        cache.close()


def main():
    run_self_tests()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cache", type=Path, default=None, help="23G90 split dyld shared cache directory")
    ap.add_argument("--driver", type=Path, default=None, help="linked arm64e AnnibaleMetal binary")
    ap.add_argument("--list", action="store_true", help="print per-selector status table")
    ap.add_argument("--strict-required", action="store_true", help="fail on any missing/raising required method")
    ap.add_argument("--strict-encodings", action="store_true", help="fail even on known benign encoding diffs")
    args = ap.parse_args()

    cache_dir = args.cache or resolve_default_cache()
    driver_path = args.driver or resolve_default_driver()
    if cache_dir is None or not (cache_dir / "dyld_shared_cache_arm64e").is_file():
        print("SKIP: 23G90 dyld_shared_cache_arm64e not found (set IOS26_DSC or --cache)")
        return 0
    if driver_path is None or not driver_path.is_file():
        print("SKIP: AnnibaleMetal binary not found (build userland or set ANNIBALE_METAL_BIN)")
        return 0
    return run_contract_check(cache_dir, driver_path, args.list, args.strict_required, args.strict_encodings)


if __name__ == "__main__":
    sys.exit(main())
