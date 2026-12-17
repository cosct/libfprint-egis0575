#!/usr/bin/env python3
"""Offline synthetic-only oracle for the pinned EgisTouchFPEngine0575.dll.

Run with an isolated interpreter that already has pefile and Unicorn, e.g.:
  /path/to/venv/bin/python -I tools/egis0575-engine-oracle.py \
      --dll '/absolute/path/x64\\EgisTouchFPEngine0575.dll'
  ... --engine-source /absolute/path/egis0575-engine.c --self-test --verify-repeat
  ... --engine-source /absolute/path/egis0575-engine.c --extract-live \
      --quality-source /absolute/path/egis0575-quality.c

Without --engine-source the tool still checks DLL golden synthetic results.
--extract compares two raw 103x52 synthetic extraction/serialization digests;
--extract-live explicitly changes model5 cfg[2]=1 to compare retained post-Q13
image digests as well (not an assertion about the default model5 policy).
--quality-source compares 33 distinct synthetic images' classes, eight model
features, 15 discriminants, and the pre-threshold class. Error paths compare
only the error code, not uninitialized model state. Native code compiles into
a fresh temporary directory and source/header/compiler digests are reported.
Exit 0 means agreement, 1 means native/DLL differences, 2 means oracle/setup or
DLL-golden-regression failure. No dependency installation is attempted.

The DLL is read as data, mapped at its preferred PE base, and executed only in
Unicorn. DllMain, TLS callbacks, Windows services, devices, and the network are
never invoked. Every PE import is a fatal trap if reached, not a return-zero
stub. The only replaced routines are the DLL's statically linked CRT malloc,
calloc, realloc, free, memcpy/memmove, and memset, at the RVAs listed below.
The real security-cookie checker executes. Each run reports shim/helper counts.
Fresh malloc memory is deliberately zero-filled (not a Windows heap claim),
freed blocks are not reused, stack scratch is zeroed before each top-level call.
No real frames or templates are accepted or emitted; only built-in deterministic
synthetic fixtures, numerical match state, and SHA-256 summaries are supported.

RVA/layout evidence: retained ghidra_dumps/EgisTouchFPEngine0575.c functions
130c0, e600, e890, ab80, b7b0, a3c0, a6c0, 16260, eb20, ebb0. These are local
in-process layouts, NOT the Windows wire/blob encryption format. Successful
synthetic differential tests establish only their explicitly exercised paths.
"""

import sys

if not sys.flags.isolated:
    print("oracle error: run with Python -I before loading any optional dependencies", file=sys.stderr)
    raise SystemExit(2)

import argparse
import collections
import ctypes as C
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

EXPECTED_SHA256 = "4a469f19451e95900effbeecce2abd0660684946881ce4bee5f3590e6111da27"
CRT = {0x1ED60: "malloc", 0x1EE18: "calloc", 0x23AE4: "realloc",
       0x1D45C: "free", 0x1D560: "memcpy/memmove", 0x1DBC0: "memset"}
HELPERS = {0x130C0: "config", 0xAB80: "ordinary", 0xB7B0: "match_wrapper",
           0xA3C0: "rescue_planes", 0xA6C0: "rescue", 0x15B70: "descriptor",
           0x16260: "extract", 0x4540: "area_resample", 0xD110: "enroll_same_placement"}
DESC_BYTES = 61
# Recorded from this pinned DLL on these exact synthetic generators, not from
# the C port. They prevent a broken caller/stub from turning all-zero agreement
# into a passing differential result. Tuple: score, votes, rotation, dx, dy,
# number of descriptor-helper invocations made inside the match itself.
EXPECTED = {
    "ordinary-identical": (1536, 12, 0, 0, 0, 0),
    "ordinary-count4": (512, 4, 0, 0, 0, 0),
    "ordinary-count5": (640, 5, 0, 0, 0, 0),
    "ordinary-count6": (768, 6, 0, 0, 0, 0),
    "ordinary-collision-better": (512, 4, 0, 0, 0, 0),
    "ordinary-collision-equal": (508, 4, 0, 0, 0, 0),
    "ordinary-duplicate-backfill": (768, 6, 0, 0, 0, 0),
    "ordinary-filter-flag": (512, 4, 0, 0, 0, 0),
    "ordinary-filter-angle": (512, 4, 0, 0, 0, 0),
    "ordinary-translation": (1536, 12, 0, 3, -2, 0),
    "ordinary-transform": (768, 6, 6, 9, 6, 0),
    "ordinary-hamming4": (1488, 12, 0, 0, 0, 0),
    "ordinary-budget115": (156, 12, 0, 0, 0, 0),
    "ordinary-budget116": (0, 0, 0, 0, 0, 0),
    "ordinary-ambiguous": (0, 0, 0, 0, 0, 0),
    "ordinary-incompatible-flags": (0, 0, 0, 0, 0, 0),
    "ordinary-unrelated": (0, 0, 0, 0, 0, 0),
    "ordinary-invalid-angle": (0, 0, 0, 0, 0, 0),
    "ordinary-empty": (0, 0, 0, 0, 0, 0),
    "noimage-curvature-mismatch": (638, 5, 0, 0, 0, 0),
    "noimage-angle7": (512, 5, 0, 0, 0, 0),
    "noimage-angle8": (640, 5, 0, 0, 0, 0),
    "noimage-angle-wrap7": (512, 5, 0, 0, 0, 0),
    "noimage-curvature-before-angle": (638, 5, 0, 0, 0, 0),
    "noimage-hamming256": (640, 5, 0, 0, 0, 0),
    "noimage-hamming257": (512, 5, 0, 0, 0, 0),
    "noimage-hamming258": (511, 5, 0, 0, 0, 0),
    "noimage-hamming259": (511, 5, 0, 0, 0, 0),
    "noimage-priority-fb-hamming257": (576, 5, 0, 0, 0, 0),
    "noimage-priority-fb-hamming259": (576, 5, 0, 0, 0, 0),
    "noimage-priority-fb-hamming260": (575, 5, 0, 0, 0, 0),
    "noimage-priority-fd-hamming259": (511, 5, 0, 0, 0, 0),
    "noimage-flag-fd-hamming259": (511, 5, 0, 0, 0, 0),
    "noimage-priority-fb-curvature": (638, 5, 0, 0, 0, 0),
    "noimage-spatial-x3": (512, 5, 0, 0, 0, 0),
    "noimage-spatial-y3": (640, 5, 0, 0, 0, 0),
    "noimage-spatial-diagonal2": (512, 5, 0, 0, 0, 0),
    "noimage-spatial-outside10": (640, 5, 0, 0, 0, 0),
    "noimage-invalid-gallery-angle": (640, 5, 0, 0, 0, 0),
    "noimage-invalid-probe-angle": (640, 5, 0, 0, 0, 0),
    "noimage-strict114": (654, 6, 0, 0, 0, 0),
    "noimage-strict115": (640, 5, 0, 0, 0, 0),
    "noimage-repeated-first114": (654, 6, 0, 0, 0, 0),
    "noimage-repeated-first110": (658, 6, 0, 0, 0, 0),
    "noimage-used-probe-penalty": (512, 5, 0, 0, 0, 0),
    "noimage-repeated-penalty": (384, 5, 0, 0, 0, 0),
    "noimage-penalty-clamp": (0, 5, 0, 0, 0, 0),
    "noimage-invalid-sentinel-rotation": (768, 6, 6, 7, 16, 0),
    "rescue-recompute": (1536, 12, 0, 0, 0, 6),
    "rescue-no-image": (768, 6, 0, 0, 0, 0),
    "rescue-negative-priority": (768, 6, 0, 0, 0, 0),
    "rescue-outside-margin": (768, 6, 0, 0, 0, 0),
}
EXPECTED_ENROLLMENT = {
    # Tuple: same-placement flag, score, votes, rotation, dx, dy.
    "enroll-same": (1, 1536, 12, 0, 0, 0),
    "enroll-shift-x-19": (1, 1536, 12, 0, -19, 0),
    "enroll-shift-x-20": (0, 1536, 12, 0, -20, 0),
    "enroll-shift-x19": (1, 1536, 12, 0, 19, 0),
    "enroll-shift-x20": (0, 1536, 12, 0, 20, 0),
    "enroll-shift-y-19": (1, 1536, 12, 0, 0, -19),
    "enroll-shift-y-20": (0, 1536, 12, 0, 0, -20),
    "enroll-shift-y19": (1, 1536, 12, 0, 0, 19),
    "enroll-shift-y20": (0, 1536, 12, 0, 0, 20),
    "enroll-score240": (1, 240, 2, 0, 0, 0),
    "enroll-score239": (0, 239, 2, 0, 0, 0),
    "enroll-one-vote": (0, 128, 1, 0, 0, 0),
    "enroll-rotation19": (1, 1536, 12, 19, 0, 0),
    "enroll-rotation20": (0, 1536, 12, 20, 0, 0),
    "enroll-rotation340": (0, 1536, 12, 340, 0, 0),
    "enroll-rotation341": (1, 1536, 12, 341, 0, 0),
}


def validate_fixture(name, result):
    keys = ("score", "votes", "rotation", "dx", "dy", "descriptors_recomputed")
    actual = tuple(result[k] for k in keys)
    if actual != EXPECTED[name]:
        raise OracleError(f"DLL synthetic regression {name}: {actual} != {EXPECTED[name]}")
    expected_pairs = {
        "ordinary-collision-better": [[1, 0, 0], [2, 1, 0], [3, 2, 0], [4, 3, 0]],
        "ordinary-collision-equal": [[0, 0, 4], [2, 1, 0], [3, 2, 0], [4, 3, 0]],
        "ordinary-duplicate-backfill": [[i, i, 0] for i in range(1, 6)] + [[0, 0, 0]],
        "ordinary-filter-flag": [[i, i, 0] for i in range(1, 5)],
        "ordinary-filter-angle": [[i, i, 0] for i in range(1, 5)],
    }
    if name.startswith("noimage-"):
        expected_pairs[name] = [[i, i, 0] for i in range(5)]
        if name in ("noimage-strict114", "noimage-repeated-first114"):
            expected_pairs[name].append([5, 5, 114])
        elif name == "noimage-repeated-first110":
            expected_pairs[name].append([5, 5, 110])
        elif name == "noimage-invalid-sentinel-rotation":
            expected_pairs[name] = [[i, i, 0] for i in range(6)]
        if result["rescued"]:
            raise OracleError(f"No-image fixture unexpectedly recomputed a descriptor: {name}")
    if name in expected_pairs and result["pairs"] != expected_pairs[name]:
        raise OracleError(f"DLL synthetic pair order/index regression {name}: {result['pairs']}")
    expected_rescue = int(name.startswith("rescue-") and name != "rescue-no-image")
    if result["rescue_called"] != expected_rescue:
        raise OracleError(f"DLL {name} did not exercise the expected ordinary/rescue path")


def validate_enrollment_fixture(name, match, same_placement):
    keys = ("score", "votes", "rotation", "dx", "dy")
    actual = (same_placement, *(match[key] for key in keys))
    if actual != EXPECTED_ENROLLMENT[name]:
        raise OracleError(f"DLL enrollment regression {name}: {actual} != {EXPECTED_ENROLLMENT[name]}")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def canonical_digest(value):
    return digest(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


class OracleError(RuntimeError):
    pass


class EngineDLL:
    """Small PE64/Windows-x64 call runner; no host execution of DLL code."""

    STACK = 0x70000000
    STACK_SIZE = 0x400000
    HEAP = 0x40000000
    HEAP_SIZE = 0x10000000
    TRAPS = 0x60000000
    STOP = 0x60010000

    def __init__(self, path, instruction_limit=200_000_000):
        try:
            import pefile
            import unicorn as U
            from unicorn import x86_const as X
        except ImportError as exc:
            raise OracleError("Use a Python environment with installed pefile and Unicorn; "
                              "this tool never installs dependencies") from exc
        if not sys.flags.isolated:
            raise OracleError("Run this script with Python -I (isolated import paths)")
        data = Path(path).read_bytes()
        if digest(data) != EXPECTED_SHA256:
            raise OracleError("DLL SHA-256 mismatch; only the pinned engine is supported")
        pe = pefile.PE(data=data)
        if pe.FILE_HEADER.Machine != 0x8664 or pe.OPTIONAL_HEADER.Magic != 0x20B:
            raise OracleError("Expected x86-64 PE32+")
        self.U, self.X = U, X
        self.uc = U.Uc(U.UC_ARCH_X86, U.UC_MODE_64)
        self.base = pe.OPTIONAL_HEADER.ImageBase
        self.uc.mem_map(self.base, (pe.OPTIONAL_HEADER.SizeOfImage + 4095) & ~4095)
        self.uc.mem_write(self.base, pe.get_memory_mapped_image())
        self.uc.mem_map(self.STACK, self.STACK_SIZE)
        self.uc.mem_map(self.HEAP, self.HEAP_SIZE)
        self.uc.mem_map(self.TRAPS, 0x20000)
        self.cursor = self.HEAP
        self.allocations = {}
        self.freed = set()
        self.stub_counts = collections.Counter()
        self.helper_counts = collections.Counter()
        self.descriptor_records = []
        self.limit = instruction_limit
        self.imports = {}
        for descriptor in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
            for imp in descriptor.imports:
                thunk = self.TRAPS + len(self.imports) * 16
                self.imports[thunk] = descriptor.dll.decode() + "!" + (
                    imp.name.decode() if imp.name else "#" + str(imp.ordinal))
                self.write(imp.address, "Q", thunk)
        self.uc.hook_add(U.UC_HOOK_CODE, self._import_trap,
                         begin=self.TRAPS, end=self.STOP - 1)
        for rva in CRT:
            self.uc.hook_add(U.UC_HOOK_CODE, self._crt, rva,
                             begin=self.base + rva, end=self.base + rva)
        for rva in HELPERS:
            self.uc.hook_add(U.UC_HOOK_CODE, self._helper, rva,
                             begin=self.base + rva, end=self.base + rva)
        self.cfg = self.alloc(0xB0)
        self.write(self.base + 0x49F30, "Q", self.cfg)
        if self.call(0x130C0, 5) != 0:
            raise OracleError("Model-5 configuration failed")
        self.config = list(self.read(self.cfg, "44i"))
        self.versions = {"unicorn": U.__version__, "pefile": pefile.__version__}

    def read(self, address, fmt):
        return struct.unpack("<" + fmt, self.uc.mem_read(address, struct.calcsize("<" + fmt)))

    def write(self, address, fmt, *values):
        self.uc.mem_write(address, struct.pack("<" + fmt, *values))

    def alloc(self, size):
        if not 0 <= size <= self.HEAP_SIZE:
            raise OracleError(f"Invalid allocation size {size}")
        address = self.cursor
        self.cursor += (max(size, 1) + 15) & ~15
        if self.cursor > self.HEAP + self.HEAP_SIZE:
            raise OracleError("Synthetic oracle heap exhausted")
        self.allocations[address] = size
        return address

    def put(self, data):
        address = self.alloc(len(data))
        self.uc.mem_write(address, bytes(data))
        return address

    def _import_trap(self, uc, address, size, user_data):
        name = self.imports.get(address, f"unknown thunk {address:#x}")
        raise OracleError(f"Unhandled PE import reached: {name}; no fallback stubs")

    def _helper(self, uc, address, size, rva):
        self.helper_counts[f"{HELPERS[rva]}@{rva:#x}"] += 1
        if rva == 0x15B70:
            self.descriptor_records.append(uc.reg_read(self.X.UC_X86_REG_RCX))

    def _crt(self, uc, address, size, rva):
        X = self.X
        a, b, n = [uc.reg_read(r) for r in (X.UC_X86_REG_RCX, X.UC_X86_REG_RDX,
                                           X.UC_X86_REG_R8)]
        self.stub_counts[f"{CRT[rva]}@{rva:#x}"] += 1
        result = 0
        if rva == 0x1ED60:
            result = self.alloc(a)
        elif rva == 0x1EE18:
            result = self.alloc(a * b)
        elif rva == 0x23AE4:
            if a and (a not in self.allocations or a in self.freed):
                raise OracleError(f"Invalid realloc pointer {a:#x}")
            if b:
                result = self.alloc(b)
                if a:
                    old = min(self.allocations[a], b)
                    if old:
                        uc.mem_write(result, bytes(uc.mem_read(a, old)))
            if a:
                self.freed.add(a)
        elif rva == 0x1D45C:
            if a:
                if a not in self.allocations or a in self.freed:
                    raise OracleError(f"Invalid or duplicate free {a:#x}")
                self.freed.add(a)
        elif rva in (0x1D560, 0x1DBC0):
            if n > self.HEAP_SIZE:
                raise OracleError(f"Invalid CRT memory size {n}")
            if n:
                data = bytes(uc.mem_read(b, n)) if rva == 0x1D560 else bytes([b & 255]) * n
                uc.mem_write(a, data)
            result = a
        rsp = uc.reg_read(X.UC_X86_REG_RSP)
        target = self.read(rsp, "Q")[0]
        uc.reg_write(X.UC_X86_REG_RAX, result)
        uc.reg_write(X.UC_X86_REG_RSP, rsp + 8)
        uc.reg_write(X.UC_X86_REG_RIP, target)

    def call(self, rva, *args):
        X = self.X
        rsp = self.STACK + self.STACK_SIZE - 0x108
        self.uc.mem_write(self.STACK, bytes(self.STACK_SIZE))
        self.write(rsp, "Q", self.STOP)
        for i, reg in enumerate((X.UC_X86_REG_RCX, X.UC_X86_REG_RDX,
                                 X.UC_X86_REG_R8, X.UC_X86_REG_R9)):
            self.uc.reg_write(reg, args[i] if i < len(args) else 0)
        for i, arg in enumerate(args[4:]):
            self.write(rsp + 0x28 + i * 8, "Q", arg)
        self.uc.reg_write(X.UC_X86_REG_RSP, rsp)
        try:
            self.uc.emu_start(self.base + rva, self.STOP, count=self.limit)
        except self.U.UcError as exc:
            rip = self.uc.reg_read(X.UC_X86_REG_RIP)
            raise OracleError(f"Emulation failed at RVA {rip - self.base:#x}: {exc}") from exc
        rip = self.uc.reg_read(X.UC_X86_REG_RIP)
        if rip != self.STOP:
            raise OracleError(f"Instruction limit reached at RVA {rip - self.base:#x}")
        return C.c_int32(self.uc.reg_read(X.UC_X86_REG_RAX) & 0xFFFFFFFF).value

    def feature_set(self, features, width=308, height=154, image=None):
        n = len(features)
        header = self.alloc(0x20 + n * 0x58)
        pointers = header + 0x20
        records = pointers + n * 8
        self.write(header, "iHHBBB", n, width, height, 3, 0x80, 0)
        self.write(header + 0x10, "QQ", self.put(image) if image is not None else 0, pointers)
        for i, feature in enumerate(features):
            p = records + i * 0x50
            self.write(pointers + i * 8, "Q", p)
            self.write(p, "iiiBbh", feature["x"], feature["y"], feature.get("value", 4000),
                       feature.get("flag", 0), feature.get("priority", 0), feature.get("angle", 0))
            desc = bytes(feature["desc"])
            if len(desc) != DESC_BYTES:
                raise OracleError("Expected 61-byte descriptor")
            self.uc.mem_write(p + 0x10, desc + bytes(3))
        return header

    def features(self, header):
        n, w, h, channels, status, _ = self.read(header, "iHHBBB")
        image, ptrs = self.read(header + 0x10, "QQ")
        features = []
        for i in range(n):
            p = self.read(ptrs + i * 8, "Q")[0]
            x, y, value, flag, priority, angle = self.read(p, "iiiBbh")
            features.append(dict(x=x, y=y, value=value, flag=flag, priority=priority,
                                 angle=angle, desc=bytes(self.uc.mem_read(p + 0x10, DESC_BYTES))))
        return features, (w, h, channels, status), image

    def match(self, fixture):
        gallery = self.feature_set(fixture["gallery"])
        probe = self.feature_set(fixture["probe"], image=fixture.get("image"))
        state = self.alloc(0x38)
        before = self.helper_counts.copy()
        descriptor_start = len(self.descriptor_records)
        score = self.call(0xB7B0, gallery, probe, self.cfg, state) if fixture.get("image") else (
            self.call(0xAB80, gallery, probe, self.cfg, state, 0, 0, 0))
        count = self.read(state, "i")[0]
        distances, = self.read(state + 8, "Q")
        rotation, dx, dy = self.read(state + 0x14, "hhh")
        repeat_score, repeat_count = self.read(state + 0x30, "hh")
        gptrs, pptrs = self.read(state + 0x20, "QQ")
        pairs = []
        rescued = 0
        recomputed = set(self.descriptor_records[descriptor_start:])
        gallery_first = self.read(self.read(gallery + 0x18, "Q")[0], "Q")[0] if fixture["gallery"] else 0
        probe_first = self.read(self.read(probe + 0x18, "Q")[0], "Q")[0] if fixture["probe"] else 0
        for i in range(count):
            gp, = self.read(gptrs + i * 8, "Q")
            pp, = self.read(pptrs + i * 8, "Q")
            rescued += int(pp in recomputed)
            pairs.append([(gp - gallery_first) // 0x50, (pp - probe_first) // 0x50,
                          self.read(distances + i * 4, "i")[0]])
        helpers = self.helper_counts - before
        return dict(score=score, votes=count, rotation=rotation, dx=dx, dy=dy, rescued=rescued,
                    repeat_score=repeat_score, repeat_count=repeat_count, pairs=pairs,
                    rescue_called=helpers.get("rescue@0xa6c0", 0),
                    descriptors_recomputed=helpers.get("descriptor@0x15b70", 0))

    def same_placement(self, fixture):
        gallery = self.feature_set(fixture["gallery"])
        probe = self.feature_set(fixture["probe"])
        originals = (self.features(gallery), self.features(probe))
        before = self.helper_counts.copy()
        same = self.call(0xD110, gallery, probe, self.cfg)
        if same not in (0, 1):
            raise OracleError(f"Unexpected DLL same-placement result: {same}")
        if (self.features(gallery), self.features(probe)) != originals:
            raise OracleError("DLL same-placement did not restore input features")
        helpers = self.helper_counts - before
        if helpers["enroll_same_placement@0xd110"] != 1 or helpers["ordinary@0xab80"] != 1:
            raise OracleError("DLL same-placement did not exercise d110/ab80")
        return same

    def extract(self, raw, retain_image=False):
        if len(raw) != 103 * 52:
            raise OracleError("Expected built-in 103x52 synthetic image")
        data = self.alloc(176 * 88)
        self.uc.mem_write(data, raw)
        self.call(0x4540, data, 103, 52, 176, 88)
        self.write(self.cfg + 8, "i", int(retain_image))
        output = self.alloc(8)
        rows = self.put(struct.pack("<88Q", *(data + y * 176 for y in range(88))))
        rc = self.call(0x16260, rows, 176, 88, output, self.cfg)
        self.write(self.cfg + 8, "i", 0)
        if rc:
            raise OracleError(f"DLL extraction failed: {rc}")
        header, = self.read(output, "Q")
        features, meta, image = self.features(header)
        payload = self.alloc(11 + len(features) * 69 + (meta[0] * meta[1] if image else 0))
        size = self.call(0xEC70, header, payload)
        if size < 0:
            raise OracleError(f"DLL serialization failed: {size}")
        serial = bytes(self.uc.mem_read(payload, size))
        # Compare the unencrypted feature-only payload even for cfg[2]=1;
        # source-image retention is an explicit non-default experiment.
        if image:
            serial = serial[:11 + len(features) * 69]
            serial = serial[:1] + b"\x01" + serial[2:]
        summary = dict(count=len(features), width=meta[0], height=meta[1],
                       binarize_status=meta[3], payload_sha256=digest(serial),
                       payload_size=len(serial))
        if retain_image:
            if not image:
                raise OracleError("DLL cfg[2]=1 did not retain a source image")
            summary["image_sha256"] = digest(bytes(self.uc.mem_read(image, meta[0] * meta[1])))
        return features, summary

    def enroll_finalize(self, frames, sample_target=None):
        """Run the bounded model-5 pool/finalize path on synthetic frames."""
        old_samples, = self.read(self.cfg + 0x70, "i")
        self.write(self.cfg + 0x70, "i", sample_target if sample_target is not None else 10)
        context = self.call(0xBFC0)
        steps = []
        try:
            for records in frames:
                feature_set = self.feature_set(records)
                before = self.features(feature_set)
                code = self.call(0xD500, feature_set, context)
                if code not in (0, 3, 4) or self.features(feature_set) != before:
                    raise OracleError(f"DLL pool failed or modified its input: {code}")
                state = dict(code=code)
                for offset in (0, 4, 8, 0xc, 0x10, 0x14, 0x18, 0x1c):
                    state[f"i32_{offset:x}"] = self.read(context + offset, "i")[0]
                state["pooled"] = self.read(context + 4, "i")[0]
                steps.append(state)
            template = self.call(0xC570, context)
            context = 0
            if not template:
                raise OracleError("DLL enrollment finalization failed")
            try:
                count, = self.read(template, "i")
                pointers, = self.read(template + 8, "Q")
                groups = []
                for i in range(count):
                    group, = self.read(pointers + i * 8, "Q")
                    records, meta, image = self.features(group)
                    valid = sum(f["angle"] >= 0 for f in records)
                    if valid < self.config[0x16]:
                        continue
                    output = self.alloc(11 + len(records) * 69)
                    size = self.call(0xEC70, group, output)
                    if size < 0:
                        raise OracleError(f"DLL merged-group serialization failed: {size}")
                    groups.append(dict(count=valid, width=meta[0], height=meta[1],
                                       payload_size=size,
                                       payload_sha256=digest(bytes(self.uc.mem_read(output, size)))))
                return dict(steps=steps, groups=groups,
                            payload_size=32 + sum(g["payload_size"] for g in groups))
            finally:
                self.call(0xEA30, template)
        finally:
            if context:
                self.call(0xC500, context)
            self.write(self.cfg + 0x70, "i", old_samples)

    def report(self):
        return dict(versions=self.versions, crt_shims=dict(self.stub_counts),
                    helper_calls=dict(self.helper_counts),
                    imports_reached=0, pe_import_traps=len(self.imports),
                    heap_model="zero-initialized bump allocations; no reuse", dllmain_called=False)


def lcg_bytes(seed, size):
    data = bytearray()
    for _ in range(size):
        seed = (1664525 * seed + 1013904223) & 0xFFFFFFFF
        data.append(seed >> 24)
    return bytes(data)


def synthetic_image(kind="noise"):
    if kind == "noise":
        return lcg_bytes(0x0575C0DE, 103 * 52)
    return bytes(45 + ((x * x + y * y) // 13 + x // 5 + y // 7) % 2 * 165
                 for y in range(52) for x in range(103))


def synthetic_features(n=12):
    return [dict(x=36 + (i % 6) * 42, y=34 + (i // 6) * 58, value=4000 + i,
                 angle=24, flag=i % 2, priority=0,
                 desc=lcg_bytes(0x05750000 + i * 0x12345, DESC_BYTES)) for i in range(n)]


def enrollment_fixtures(dll):
    """Synthetic boundaries for the DLL's FUN_18000d110 enrollment gate."""
    base = synthetic_features()
    cases = [dict(name="enroll-same", gallery=base, probe=[dict(f) for f in base])]
    for axis, delta in (("x", -19), ("x", -20), ("x", 19), ("x", 20),
                        ("y", -19), ("y", -20), ("y", 19), ("y", 20)):
        probe = [dict(f, **{axis: f[axis] + delta}) for f in base]
        cases.append(dict(name=f"enroll-shift-{axis}{delta}", gallery=base, probe=probe))

    for bits, name in ((8, "enroll-score240"), (9, "enroll-score239")):
        gallery = synthetic_features(2)
        probe = [dict(f) for f in gallery]
        for i, distance in enumerate((bits, 8)):
            descriptor = bytearray(gallery[i]["desc"])
            for bit in range(distance):
                descriptor[bit // 8] ^= 1 << (bit % 8)
            probe[i]["desc"] = bytes(descriptor)
        cases.append(dict(name=name, gallery=gallery, probe=probe))

    gallery = synthetic_features(2)
    probe = [dict(f) for f in gallery]
    probe[1]["flag"] = 2
    cases.append(dict(name="enroll-one-vote", gallery=gallery, probe=probe))

    for delta, expected_rotation in ((19, 19), (20, 20), (-20, 340), (-19, 341)):
        gallery = [dict(f, x=100, y=80) for f in synthetic_features()]
        probe = [dict(f, x=100, y=80, angle=(f["angle"] + delta) % 360)
                 for f in synthetic_features()]
        initial = dll.match(dict(gallery=gallery, probe=probe))
        if initial["rotation"] != expected_rotation:
            raise OracleError(f"Rotation fixture setup changed: {initial}")
        gallery = [dict(f, x=f["x"] + initial["dx"], y=f["y"] + initial["dy"])
                   for f in gallery]
        cases.append(dict(name=f"enroll-rotation{expected_rotation}",
                          gallery=gallery, probe=probe))
    return cases


def synthetic_boundary_features():
    """Mirror only the test's synthetic input formula, not native matching."""
    records = []
    for i in range(6):
        seed = (0x9E3779B9 ^ (i * 0x45D9F3B)) & 0xFFFFFFFF
        descriptor = bytearray()
        for _ in range(DESC_BYTES):
            seed = (seed ^ (seed << 13)) & 0xFFFFFFFF
            seed ^= seed >> 17
            seed = (seed ^ (seed << 5)) & 0xFFFFFFFF
            descriptor.append(seed & 255)
        records.append(dict(x=40 + i * 18, y=40 + i * 9, value=2000 + i,
                            flag=i & 1, angle=32, priority=0, desc=bytes(descriptor)))
    return records


def noimage_fixtures():
    """Five exact anchors plus unmatched records for ab80's non-rescue path.

    Flag 2 separates target descriptor searches from the five anchors (0/1).
    Target descriptors and all image-independent coordinates are generated here,
    not by the native code. High-distance targets cannot become seed pairs.
    """
    seeds = synthetic_features(5)
    target = dict(synthetic_features(6)[5], x=260, y=122, flag=2,
                  desc=lcg_bytes(0xAB800057, DESC_BYTES))

    def flip(data, bits):
        data = bytearray(data)
        for bit in range(bits):
            data[bit // 8] ^= 1 << (bit % 8)
        return bytes(data)

    def make(name, bits=257, priority=0, flag=2, probe_flag=None,
             angle=24, probe_angle=24, dx=0, dy=0):
        gallery = dict(target, priority=priority, flag=flag, angle=angle)
        probe = dict(gallery, x=target["x"] + dx, y=target["y"] + dy,
                     flag=flag if probe_flag is None else probe_flag,
                     angle=probe_angle, desc=flip(target["desc"], bits))
        return dict(name="noimage-" + name, gallery=seeds + [gallery], probe=seeds + [probe])

    # RVA b4a5 subtracts 2 for byte+0xc mismatch; angle > cfg[19]=7
    # skips without penalty. RVA b58f tests gallery byte+0xd == 0xfb (-5),
    # not 0xfd: only when h>256 subtract trunc(h/4) for -5, trunc(h/2) for
    # every other class. These adjust only score; pair acceptance stays h<115.
    cases = [make("curvature-mismatch", probe_flag=3),
             make("angle7", probe_angle=31),
             make("angle8", probe_angle=32),
             make("angle-wrap7", angle=359, probe_angle=6),
             make("curvature-before-angle", probe_flag=3, probe_angle=55),
             *[make(f"hamming{bits}", bits=bits) for bits in (256, 257, 258, 259)],
             *[make(f"priority-fb-hamming{bits}", bits=bits, priority=-5) for bits in (257, 259, 260)],
             make("priority-fd-hamming259", bits=259, priority=-3),
             make("flag-fd-hamming259", bits=259, flag=0xFD),
             make("priority-fb-curvature", priority=-5, probe_flag=3),
             make("spatial-x3", dx=3),
             make("spatial-y3", dy=3),
             make("spatial-diagonal2", dx=2, dy=2),
             make("spatial-outside10", dx=3, dy=1),
             make("invalid-gallery-angle", angle=-1),
             make("invalid-probe-angle", probe_angle=-1)]
    for bits in (114, 115):
        fixture = make(f"strict{bits}", bits=bits)
        # A far, descriptor-identical runner-up rejects the initial ratio seed,
        # but cannot affect the local radius-3 search used by no-image backfill.
        fixture["probe"].append(dict(fixture["probe"][-1], x=18, y=18))
        cases.append(fixture)
    first = make("repeated-first114", bits=114)
    first["probe"].append(dict(first["probe"][-1], x=18, y=18))
    later = dict(first["gallery"][-1], x=261,
                 desc=flip(first["probe"][-2]["desc"], 110))
    first["gallery"].append(later)
    cases.append(first)
    cases.append(dict(name="noimage-repeated-first110", probe=first["probe"],
                      gallery=seeds + [later, first["gallery"][-2]]))
    used = dict(seeds[0], desc=flip(seeds[0]["desc"], 257))
    cases.append(dict(name="noimage-used-probe-penalty", gallery=seeds + [used], probe=seeds))
    cases.append(dict(name="noimage-repeated-penalty", gallery=seeds + [used, dict(used)], probe=seeds))
    large = dict(seeds[0], desc=flip(seeds[0]["desc"], 488))
    cases.append(dict(name="noimage-penalty-clamp", gallery=seeds + [dict(large) for _ in range(3)],
                      probe=seeds))
    rotated_seeds = [dict(f, x=150 + i * 2, y=75 + i % 2 * 2, angle=30)
                     for i, f in enumerate(seeds)]
    rotated_gallery = [dict(f, angle=24) for f in rotated_seeds]
    rotated_target = dict(target, x=154, y=77, angle=353)
    rotated_probe = [dict(f) for f in rotated_seeds]
    rotated_probe.append(dict(rotated_target, angle=-1))
    rotated_gallery.append(rotated_target)
    cases.append(dict(name="noimage-invalid-sentinel-rotation",
                      gallery=rotated_gallery, probe=rotated_probe))
    return cases


def fixtures():
    base = synthetic_features()
    boundary = synthetic_boundary_features()
    moved = [dict(f, x=f["x"] + 3, y=f["y"] - 2, angle=30) for f in base]
    damaged = [dict(f, desc=bytes([f["desc"][0] ^ 0x0F]) + f["desc"][1:]) for f in base]
    wrong = [dict(f, desc=lcg_bytes(0xBAD00000 + i, DESC_BYTES)) for i, f in enumerate(base)]
    invalid = [dict(f, angle=-1) for f in base]
    translated = [dict(f, x=f["x"] + 3, y=f["y"] - 2) for f in base]
    incompatible = [dict(f, flag=1 - f["flag"]) for f in base]
    ambiguous = [dict(f) for f in base for _ in range(2)]

    def flip_bits(f, bits):
        data = bytearray(f["desc"])
        for bit in range(bits):
            data[bit // 8] ^= 1 << (bit % 8)
        return dict(f, desc=bytes(data))

    # Keep collisions below cfg[22]=5 so post-seed expansion cannot hide an
    # incorrect replacement. A better later record repairs an outlier; equal
    # distance must preserve the earlier good-coordinate record.
    collision_better = [dict(damaged[0], x=base[0]["x"] + 30), base[0]] + base[1:4]
    collision_equal = [damaged[0], dict(damaged[0], x=base[0]["x"] + 30)] + base[1:4]
    # The transform fixture intentionally changes angles without rotating the
    # coordinates, so correct geometric rejection must remove some seed pairs.
    return [dict(name="ordinary-identical", gallery=base, probe=base),
            *[dict(name=f"ordinary-count{n}", gallery=base[:n], probe=base[:n]) for n in (4, 5, 6)],
            dict(name="ordinary-collision-better", gallery=collision_better, probe=base[:4]),
            dict(name="ordinary-collision-equal", gallery=collision_equal, probe=base[:4]),
            dict(name="ordinary-duplicate-backfill", gallery=boundary, probe=boundary + [dict(boundary[0])]),
            dict(name="ordinary-filter-flag", gallery=boundary,
                 probe=[dict(boundary[0], flag=1)] + boundary[1:5]),
            dict(name="ordinary-filter-angle", gallery=boundary,
                 probe=[dict(boundary[0], angle=-1)] + boundary[1:5]),
            dict(name="ordinary-translation", gallery=base, probe=translated),
            dict(name="ordinary-transform", gallery=base, probe=moved),
            dict(name="ordinary-hamming4", gallery=base, probe=damaged),
            dict(name="ordinary-budget115", gallery=base, probe=[flip_bits(f, 115) for f in base]),
            dict(name="ordinary-budget116", gallery=base, probe=[flip_bits(f, 116) for f in base]),
            dict(name="ordinary-ambiguous", gallery=base, probe=ambiguous),
            dict(name="ordinary-incompatible-flags", gallery=base, probe=incompatible),
            dict(name="ordinary-unrelated", gallery=base, probe=wrong),
            dict(name="ordinary-invalid-angle", gallery=base, probe=invalid),
            dict(name="ordinary-empty", gallery=[], probe=base)] + noimage_fixtures()


def prepare_rescue(dll):
    image = lcg_bytes(0x575B7B0, 308 * 154)
    base = synthetic_features(12)
    # The descriptor oracle is the DLL itself, not the port under test. Ordinary
    # seeds are six independent random descriptors; rescue targets are sampled
    # on an unrelated deterministic image, well inside the radius-13 margin.
    planes = dll.alloc(0x18)
    image_ptr = dll.put(image)
    dll.call(0xA3C0, planes, image_ptr, 308, 154, dll.cfg)
    gallery = base[:6]
    probe = base[:6] + [dict(f, x=18, y=18, desc=lcg_bytes(0xCCD000 + i, DESC_BYTES))
                        for i, f in enumerate(base[6:])]
    for f in base[6:]:
        record = dll.alloc(0x50)
        dll.write(record + 0xE, "h", f["angle"])
        dll.call(0x15B70, record, planes, f["x"] << 16, f["y"] << 16, dll.cfg)
        gallery.append(dict(f, desc=bytes(dll.uc.mem_read(record + 0x10, DESC_BYTES))))
    skipped = [dict(f, priority=-1) if i >= 6 else dict(f) for i, f in enumerate(gallery)]
    outside = [dict(f, x=5, y=5) if i >= 6 else dict(f) for i, f in enumerate(gallery)]
    return [dict(name="rescue-recompute", gallery=gallery, probe=probe, image=image),
            dict(name="rescue-no-image", gallery=gallery, probe=probe),
            dict(name="rescue-negative-priority", gallery=skipped, probe=probe, image=image),
            dict(name="rescue-outside-margin", gallery=outside, probe=probe, image=image)]


class NativeImage(C.Structure):
    _fields_ = [("width", C.c_int), ("height", C.c_int), ("data", C.POINTER(C.c_uint8))]


class NativeFeature(C.Structure):
    _fields_ = [("x", C.c_int32), ("y", C.c_int32), ("value", C.c_int32),
                ("flag", C.c_uint8), ("angle", C.c_int16), ("desc", C.c_uint8 * DESC_BYTES),
                ("priority", C.c_int8)]


class NativeSet(C.Structure):
    _fields_ = [("count", C.c_int), ("width", C.c_int), ("height", C.c_int),
                ("binarize_status", C.c_uint8), ("features", C.POINTER(NativeFeature)),
                ("match_image", NativeImage)]


class NativeResult(C.Structure):
    _fields_ = [(k, C.c_int) for k in ("score", "votes", "rotation", "dx", "dy", "rescued")]


def native_set(features, image=None):
    records = (NativeFeature * len(features))()
    for record, f in zip(records, features):
        for key in ("x", "y", "value", "flag", "angle", "priority"):
            setattr(record, key, f.get(key, 0))
        record.desc[:] = f["desc"]
    pixels = (C.c_uint8 * len(image)).from_buffer_copy(image) if image is not None else None
    match_image = NativeImage(308, 154, pixels) if pixels is not None else NativeImage()
    return NativeSet(len(features), 308, 154, 0x80, records, match_image), (records, pixels)


def native_match(library, fixture):
    gallery, gr = native_set(fixture["gallery"])
    probe, pr = native_set(fixture["probe"], fixture.get("image"))
    if hasattr(library, "egis0575_e_match_full"):
        fn = library.egis0575_e_match_full
        fn.argtypes = [C.POINTER(NativeSet), C.POINTER(NativeSet), C.POINTER(NativeResult)]
        fn.restype = C.c_int
        result = NativeResult()
        score = fn(C.byref(gallery), C.byref(probe), C.byref(result))
        if score < 0 or score != result.score:
            raise OracleError(f"Native match_full error/inconsistent score: {score}/{result.score}")
        return {key: getattr(result, key) for key, _ in NativeResult._fields_}
    if fixture.get("image"):
        raise OracleError("Native library lacks egis0575_e_match_full for rescue comparison")
    fn = library.egis0575_e_match
    fn.argtypes = [C.POINTER(NativeSet), C.POINTER(NativeSet), C.POINTER(C.c_int)]
    fn.restype = C.c_int
    votes = C.c_int()
    score = fn(C.byref(gallery), C.byref(probe), C.byref(votes))
    return dict(score=score, votes=votes.value)


def native_enroll_same_placement(library, fixture):
    gallery, gr = native_set(fixture["gallery"])
    probe, pr = native_set(fixture["probe"])
    fn = library.egis0575_e_enroll_same_placement
    fn.argtypes = [C.POINTER(NativeSet), C.POINTER(NativeSet), C.POINTER(NativeResult)]
    fn.restype = C.c_int
    result = NativeResult()
    same = fn(C.byref(gallery), C.byref(probe), C.byref(result))
    if same not in (0, 1):
        raise OracleError(f"Native same-placement helper failed: {same}")
    return dict(same_placement=same,
                **{key: getattr(result, key) for key, _ in NativeResult._fields_})


def native_extract(library, raw, retain_image=False):
    pixels = (C.c_uint8 * len(raw)).from_buffer_copy(raw)
    features = NativeSet()
    fn = library.egis0575_e_extract_live if retain_image else library.egis0575_e_extract
    fn.argtypes = [C.POINTER(C.c_uint8), C.POINTER(NativeSet)]
    fn.restype = C.c_int
    if fn(pixels, C.byref(features)):
        raise OracleError("Native extraction failed")
    try:
        output = (C.c_uint8 * (16 + features.count * 69))()
        serialize = library.egis0575_e_serialize
        serialize.argtypes = [C.POINTER(NativeSet), C.POINTER(C.c_uint8), C.c_int]
        serialize.restype = C.c_int
        size = serialize(C.byref(features), output, len(output))
        if size < 5:
            raise OracleError(f"Native serialization failed: {size}")
        summary = dict(count=features.count, width=features.width, height=features.height,
                       binarize_status=features.binarize_status, payload_size=size - 5,
                       payload_sha256=digest(bytes(output[5:size])))
        if retain_image:
            image = features.match_image
            if not image.data or image.width != features.width or image.height != features.height:
                raise OracleError("Native extract_live did not retain a valid source image")
            summary["image_sha256"] = digest(C.string_at(image.data, image.width * image.height))
        return summary
    finally:
        free = C.CDLL(None).free
        free.argtypes = [C.c_void_p]
        free(features.features)
        if features.match_image.data:
            free(features.match_image.data)


class NativeQualityResult(C.Structure):
    _fields_ = [("image_type", C.c_int), ("model_class", C.c_int),
                ("features", C.c_int32 * 8), ("decisions", C.c_int32 * 15),
                ("votes", C.c_int * 6), ("threshold", C.c_uint8),
                ("low", C.c_uint8), ("high", C.c_uint8)]


def quality_fixture(kind, seed, width, height):
    """Independent synthetic formulas retained from the classifier audit."""
    image = bytearray()
    state = seed
    for y in range(height):
        for x in range(width):
            state = (1103515245 * state + 12345) & 0x7FFFFFFF
            if kind == "noise":
                value = (state >> 16) & 255
            elif kind == "ramp":
                value = (x * 2 + y * 3) & 255
            elif kind == "pattern":
                value = 30 + (x * x + y * y + x * y * 3) % 180
            elif kind == "stripes":
                value = 20 + ((x * 7 + y * 3) % 32) * 6
            elif kind == "vertical":
                value = 20 + (x % seed) * 210 // seed
            elif kind == "rings":
                r = math.sqrt((x - width // 2) ** 2 + (y - height // 2) ** 2)
                value = min(255, max(0, int(128 + 80 * math.cos(r * 2 * math.pi / 8))))
            elif kind == "flat":
                value = seed
            elif kind == "levels":
                value = 40 if x < width // 2 else 180
            elif kind == "three":
                value = (40, 90, 180)[x % 3]
            elif kind == "low":
                value = 128 + ((state >> 16) & 3)
            elif kind == "clipped":
                value = 255 if x < width // 2 else (state >> 16) & 255
            else:
                raise OracleError(f"Unknown built-in quality fixture {kind}")
            image.append(value)
    return bytes(image)


def run_quality(dll, library):
    cases = [("noise", 12345, 103, 52), ("ramp", 1, 103, 52),
             ("pattern", 1, 103, 52), ("stripes", 1, 103, 52),
             ("flat", 128, 103, 52), ("three", 1, 176, 88), ("vertical", 4, 176, 88)]
    cases += [(kind, seed, w, h)
              for kind in ("noise", "ramp", "pattern", "stripes", "rings", "low", "clipped", "levels")
              for seed in ((1, 7, 42, 98765) if kind == "noise" else (1,))
              for w, h in ((103, 52), (176, 88))]
    cases += [("flat", seed, 176, 88) for seed in (0, 1, 100, 239, 240, 245, 255)]
    cases = list(dict.fromkeys(cases))  # Do not count three repeated baseline images twice.
    state = {}

    def observe(uc, address, size, user_data):
        if address == dll.base + 0x16680:
            p = uc.reg_read(dll.X.UC_X86_REG_RCX)
            state["model_pointer"] = p
            state["features"] = list(dll.read(dll.read(p + 0x18, "Q")[0], "8i"))
        elif address == dll.base + 0x8E3C:
            p = state["model_pointer"]
            state["model_class"] = C.c_int32(uc.reg_read(dll.X.UC_X86_REG_RAX) & 0xFFFFFFFF).value
            state["decisions"] = list(dll.read(dll.read(p + 8, "Q")[0], "15i"))

    hooks = [dll.uc.hook_add(dll.U.UC_HOOK_CODE, observe,
                             begin=dll.base + rva, end=dll.base + rva)
             for rva in (0x16680, 0x8E3C)]
    results = []
    try:
        for kind, seed, width, height in cases:
            raw = quality_fixture(kind, seed, width, height)
            pixels = (C.c_uint8 * len(raw)).from_buffer_copy(raw)
            native = NativeQualityResult()
            fn = getattr(library, "egis0575_q_classify103" if width == 103 else "egis0575_q_classify176")
            fn.argtypes = [C.POINTER(C.c_uint8), C.POINTER(NativeQualityResult)]
            fn.restype = C.c_int
            native_class = fn(pixels, C.byref(native))
            state.clear()
            dll_class = dll.call(0x4410, dll.put(raw), width, height, 0, 0, 5)
            reference = dict(image_type=dll_class)
            actual = dict(image_type=native_class)
            if dll_class >= 0:
                for key in ("features", "decisions", "model_class"):
                    if key not in state:
                        raise OracleError(f"Quality observation hook not reached: {key}")
                    reference[key] = state[key]
                    actual[key] = getattr(native, key) if key == "model_class" else list(getattr(native, key))
            results.append(dict(name=f"quality-{kind}-{seed}-{width}x{height}",
                                raw_sha256=digest(raw), dll=reference, native=actual,
                                compared_fields=list(reference), equal=reference == actual))
    finally:
        for hook in hooks:
            dll.uc.hook_del(hook)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dll", required=True, type=Path, help="Pinned Windows engine DLL; treated only as PE data")
    parser.add_argument("--engine-source", type=Path, help="Compile this local engine C file in a fresh temporary directory for comparison")
    parser.add_argument("--native-library", type=Path, help="Explicit local engine shared library, alternatively to --engine-source")
    parser.add_argument("--quality-source", type=Path, help="Also compile the experimental quality C module with --engine-source and compare synthetic image statistics/decisions")
    parser.add_argument("--extract", action="store_true", help="Also run full raw extraction on two built-in synthetic frames")
    parser.add_argument("--extract-live", action="store_true", help="Run extraction with explicit non-default DLL cfg[2]=1 and compare retained-image digests")
    parser.add_argument("--verify-repeat", action="store_true", help="Run each DLL match twice from fresh synthetic inputs and require identical state")
    parser.add_argument("--enroll-finalize", action="store_true", help="Run default model-5 pool and final merge on deterministic multi-frame fixtures")
    parser.add_argument("--self-test", action="store_true", help="Also verify import traps and the negative-control regression assertion")
    parser.add_argument("--fixture", action="append", help="Run named fixture only (repeatable)")
    parser.add_argument("--instruction-limit", type=int, default=200_000_000)
    args = parser.parse_args()
    if args.engine_source and args.native_library:
        parser.error("Choose --engine-source or --native-library")
    if args.quality_source and not args.engine_source:
        parser.error("--quality-source requires --engine-source for its native image helpers")
    dll = EngineDLL(args.dll.resolve(), args.instruction_limit)
    self_tests = {}
    if args.self_test:
        try:
            dll.uc.emu_start(dll.TRAPS, dll.STOP, count=1)
        except OracleError as exc:
            if "Unhandled PE import reached" not in str(exc):
                raise
            self_tests["unhandled_import_is_fatal"] = True
        else:
            raise OracleError("Negative control failed: import thunk did not trap")
        bad = dict.fromkeys(("score", "votes", "rotation", "dx", "dy",
                             "descriptors_recomputed", "rescue_called"), 0)
        try:
            validate_fixture("ordinary-identical", bad)
        except OracleError:
            self_tests["all_zero_agreement_is_rejected"] = True
        else:
            raise OracleError("Negative control failed: zero-output fixture was accepted")
    with tempfile.TemporaryDirectory(prefix="egis0575-oracle-") as work:
        library = None
        native_build = None
        if args.engine_source:
            compiler = shutil.which("cc")
            if not compiler:
                raise OracleError("No local C compiler found")
            source = args.engine_source.resolve(strict=True)
            target = Path(work) / "engine.so"
            flags = ["-shared", "-fPIC", "-O2", "-std=c11"]
            source_hash = digest(source.read_bytes())
            header = source.with_suffix(".h")
            header_hash = digest(header.read_bytes()) if header.is_file() else None
            quality_source = args.quality_source.resolve(strict=True) if args.quality_source else None
            extra_sources = [str(quality_source)] if quality_source else []
            quality_header = quality_source.with_suffix(".h") if quality_source else None
            quality_hash = digest(quality_source.read_bytes()) if quality_source else None
            quality_header_hash = digest(quality_header.read_bytes()) if quality_header else None
            subprocess.run([compiler, *flags, str(source), *extra_sources, "-o", str(target)],
                           cwd=work, check=True, capture_output=True, text=True)
            if (digest(source.read_bytes()) != source_hash or
                    (header_hash and digest(header.read_bytes()) != header_hash) or
                    (quality_hash and digest(quality_source.read_bytes()) != quality_hash) or
                    (quality_header_hash and digest(quality_header.read_bytes()) != quality_header_hash)):
                raise OracleError("Native source/header changed during compilation; rerun on a stable revision")
            native_build = dict(source_sha256=source_hash, flags=flags,
                                compiler=subprocess.run([compiler, "--version"], cwd=work, check=True,
                                                        capture_output=True, text=True).stdout.splitlines()[0])
            if header_hash:
                native_build["header_sha256"] = header_hash
            if quality_hash:
                native_build["quality_source_sha256"] = quality_hash
                native_build["quality_header_sha256"] = quality_header_hash
            library = C.CDLL(str(target))
        elif args.native_library:
            target = args.native_library.resolve(strict=True)
            native_build = dict(library_sha256=digest(target.read_bytes()))
            library = C.CDLL(str(target))
        tests = fixtures()
        tests.extend(dict(f, kind="enrollment") for f in enrollment_fixtures(dll))
        if not args.fixture or any(name.startswith("rescue-") for name in args.fixture):
            tests.extend(prepare_rescue(dll))
        available = {f["name"] for f in tests}
        if args.fixture and set(args.fixture) - available:
            raise OracleError("Unknown fixture(s): " + ", ".join(sorted(set(args.fixture) - available)))
        results = []
        differences = []
        for fixture in tests:
            if args.fixture and fixture["name"] not in args.fixture:
                continue
            result = dict(name=fixture["name"], dll=dll.match(fixture))
            is_enrollment = fixture.get("kind") == "enrollment"
            if is_enrollment:
                result["dll_same_placement"] = dll.same_placement(fixture)
                validate_enrollment_fixture(fixture["name"], result["dll"],
                                            result["dll_same_placement"])
            else:
                validate_fixture(fixture["name"], result["dll"])
            if args.verify_repeat:
                if dll.match(fixture) != result["dll"]:
                    raise OracleError(f"Non-reproducible DLL match: {fixture['name']}")
                if is_enrollment and dll.same_placement(fixture) != result["dll_same_placement"]:
                    raise OracleError(f"Non-reproducible DLL enrollment decision: {fixture['name']}")
                result["repeat_equal"] = True
            identity = dict(gallery=[dict(f, desc=f["desc"].hex()) for f in fixture["gallery"]],
                            probe=[dict(f, desc=f["desc"].hex()) for f in fixture["probe"]],
                            image_sha256=digest(fixture["image"]) if fixture.get("image") else None)
            result["fixture_sha256"] = canonical_digest(identity)
            if library:
                if is_enrollment:
                    result["native"] = native_enroll_same_placement(library, fixture)
                    expected = dict(same_placement=result["dll_same_placement"],
                                    **{key: result["dll"][key] for key in
                                       ("score", "votes", "rotation", "dx", "dy", "rescued")})
                else:
                    result["native"] = native_match(library, fixture)
                    expected = result["dll"]
                keys = list(result["native"])
                result["equal"] = all(result["native"][k] == expected[k] for k in keys)
                if not result["equal"]:
                    differences.append(fixture["name"])
            results.append(result)
        quality = run_quality(dll, library) if args.quality_source else []
        differences.extend(case["name"] for case in quality if not case["equal"])
        extraction = []
        enrollment = []
        if args.enroll_finalize:
            def frame_identity(frames):
                return [[dict(f, desc=f["desc"].hex()) for f in frame] for frame in frames]

            for target in (8, 10, 20):
                frames = [synthetic_features() for _ in range(target)]
                enrollment.append(dict(name=f"identical-{target}",
                                       raw_sha256=canonical_digest(frame_identity(frames)),
                                       dll=dll.enroll_finalize(frames, target)))
            shifted = [synthetic_features()]
            shifted.extend([[dict(f, x=f["x"] + 30 * i, y=f["y"] + 17 * i)
                             for f in synthetic_features()] for i in range(1, 10)])
            enrollment.append(dict(name="separated-10", raw_sha256=canonical_digest(frame_identity(shifted)),
                                   dll=dll.enroll_finalize(shifted, 10)))
            if library and hasattr(library, "egis0575_e_enroll_finalize"):
                # The native finalize ABI is intentionally not exposed through
                # ctypes until its ownership contract has a dedicated harness.
                for item in enrollment:
                    item["native"] = "covered by C regression harness"
        if args.extract or args.extract_live:
            for kind in ("noise", "structured"):
                raw = synthetic_image(kind)
                features, summary = dll.extract(raw, retain_image=args.extract_live)
                result = dict(name=kind, raw_sha256=digest(raw), dll=summary,
                              explicit_image_retention=args.extract_live)
                if library:
                    result["native"] = native_extract(library, raw, retain_image=args.extract_live)
                    result["equal"] = result["native"] == summary
                    if not result["equal"]:
                        differences.append("extract-" + kind)
                extraction.append(result)
        report = dict(schema=2, dll_sha256=EXPECTED_SHA256, model=5, config=dll.config,
                      results=results, enrollment=enrollment, extraction=extraction, quality=quality, runtime=dll.report(), differences=differences,
                      self_tests=self_tests, native_build=native_build)
        report["results_sha256"] = canonical_digest(dict(results=results, enrollment=enrollment, extraction=extraction, quality=quality))
        print(json.dumps(report, indent=2, sort_keys=True))
        return 1 if differences else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OracleError, OSError, subprocess.CalledProcessError) as exc:
        print(f"oracle error: {exc}", file=sys.stderr)
        if isinstance(exc, subprocess.CalledProcessError) and exc.stderr:
            print(exc.stderr, file=sys.stderr)
        sys.exit(2)
