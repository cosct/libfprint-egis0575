#!/usr/bin/env python3
"""Offline, synthetic-only oracle for the pinned Windows EgisTouchFP0575.dll.

Run with an existing isolated Python environment containing pefile and Unicorn:
  /path/to/python -I tools/egis0575-preprocess-oracle.py --dll /path/to/DLL
  ... --preprocess-source /repo/libfprint/libfprint/drivers/egis0575/egis0575-preprocess.c \
      --self-test --verify-repeat

Default: 125 fixtures, 105 native C comparisons when a source is supplied;
20 fixed minimum-zero sum/mean cases have independent controls, not a native API.
--corners adds 48 fixed-103x52 pure 7a34 scalar/image cases; --corner-stages adds
12 fixed 5910 resamples and 12 real 5910 -> 14e80 model3 four-byte observations.
Select these alone with --stage normalize_corners, or --stage area_resample
--stage corner_scores. Model3's real scalar return is reported but never compared
to corner_scores' native success code: only bytes at 0/9/40/49 are compared.
--repair adds only the fixed-103x52 pure 4cb0/4e54/5254 entries. Every mask has
5356 explicit logical bytes and one explicit pad byte (0/1/2/255). Interpolation
passes full-width current-row pointers, with bins 0..7; direction returns the
encoded 120-bin value or 255, not degrees. Repair's algorithm remaining count is
separate from the native C API status. A read-only hook at the real 4f6c LFENCE
records nonzero packed-mask ADD32 wrap acceptance without changing execution.
Dense nonzero-round repair is excluded from agreement under the default budget.
The calibrated C host wrapper is tested only as a host composition control, never
as dynamic B848 parity. No runtime/v7 or full preprocessing profile is selected.
--profiles adds an independent fixed supplied-frame hybrid report; --profiles-only
omits legacy fixtures. Statistics/minimum/pair prepass are explicit static-D,
vertical flip is host code, and confirmed pure steps including AD80 run in Unicorn.
C receives the observed AD80 result and does not compute quality. Hybrid goldens
are not Windows-wrapper goldens; wrapper comparison count stays 0 and full-profile
agreement stays null. Partial/budget-stopped executions are never counted as passes.
Recorded legacy goldens came from this pinned DLL, never from the C port. Integer pixel
controls preserve i32 wrap/truncation. Fixed-5356 invert uses NOT for flag zero,
and 255-min(255,3*p) for every nonzero flag. Otsu excludes p>=240 and keeps the
first strict unsigned best; row-reset bands and linear bands are distinct inputs.
These are selected pure stages, NOT a complete Windows preprocessing profile.
Native code compiles only the explicit repository C port and named dependencies
into a fresh temporary directory; source/header/compiler digests are reported.

The Windows DLL is read as PE data and executes only inside Unicorn, never in
this process. No DllMain, TLS callback, service, device or network is invoked.
All import thunks are fatal if reached. Only the verified CRT entries below are
replaced; other helpers execute their original bytes. The synthetic TEB contains
only GS:0x10 StackLimit for the real _alloca_probe; it is not a Windows runtime.
Malloc uses bounded zero-filled bump allocations, with no reuse or OOM emulation.
Stack scratch and registers are reset before each named, allowlisted call.
No input image/template files, arbitrary function addresses or vendor writes are
supported. Successful synthetic tests do not establish live-device equivalence.
Exit 0 means the requested checks passed, 1 means native differences, and 2 means
setup/emulation/regression failure. No dependencies are installed by this tool.
"""

import sys

if not sys.flags.isolated:
    print("oracle error: run with Python -I before loading optional dependencies", file=sys.stderr)
    raise SystemExit(2)

import argparse
import collections
from contextlib import contextmanager, nullcontext
import ctypes as C
from dataclasses import dataclass
import gc
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

EXPECTED_SHA256 = "1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b"
EXPECTED_BASE = 0x180000000
# IDA d144c4ff695b: actual CRT JMP thunks and overlap-safe copy body.
# IAT RVAs: free 232e0, malloc 232f0, memset 23390, calloc 232d8.
# 21930 is an internal rep-movsb path, NOT another standard-ABI entry.
CRT = {0x208B8: "free", 0x208BE: "malloc", 0x208C4: "memset",
       0x208CA: "calloc", 0x21950: "memcpy/memmove"}


@dataclass(frozen=True)
class Stage:
    rva: int
    args: tuple
    result: str
    rax_argument: bool = False


# Only evidence-backed pure stage signatures may be added here. There is no
# command-line RVA, signature, parameter or external fixture override.
STAGES = {
    "add_offset": Stage(0x5B9C, ("ptr", "i32", "i32", "i32"), "void"),
    "contrast_gain": Stage(0x5B4C, ("ptr", "i32", "i32", "i32"), "void"),
    "otsu": Stage(0x57D0, ("ptr", "i32", "i32"), "u8"),
    "gain": Stage(0x4C40, ("ptr", "i32", "i32", "i32"), "i32"),
    "contrast": Stage(0x4C74, ("ptr", "i32", "i32", "i32"), "void"),
    "sum": Stage(0x5154, ("ptr", "i32", "i32", "i32", "i32"), "u32"),
    "mean": Stage(0x5124, ("ptr", "i32", "i32", "i32", "i32"), "u32"),
    "invert": Stage(0xACF4, ("ptr", "i32"), "void"),
    "normalize_corners": Stage(0x7A34, ("ptr", "i32", "i32", "i32"), "u32"),
    "area_resample": Stage(0x5910, ("ptr", "i32", "i32", "i32", "i32"), "void"),
    "quality_model3": Stage(0x14E80, ("ptr", "i32", "i32", "ptr", "i32"), "i32"),
    # Confirmed Windows-x64 ABI from the repair math agent. Row pointers are
    # 64-bit; disassembler casts to _DWORD are not the calling convention.
    "repair_pixels": Stage(0x4CB0, ("ptr", "i32", "i32", "ptr", "i32"), "i32"),
    "repair_direction": Stage(0x4E54, ("ptr", "ptr", "i32", "i32", "i32", "i32", "i32"), "u32"),
    "repair_interpolate": Stage(0x5254, ("ptr", "ptr", "i32", "i32", "i32", "i32", "i32"), "i32"),
    # AD80: raw103x52, guarded i32 corner4/8 outputs, ignored full-width R9,
    # optional i32 mean output in stack argument five. Original bytes only.
    "profile_quality": Stage(0xAD80, ("ptr", "ptr", "ptr", "u64", "ptr"), "i32"),
    # 154E8: raw103x52, w=103, h=52, optional i32 detect_percentage output -> i32 ridge_bands.
    "finger_check": Stage(0x154E8, ("ptr", "i32", "i32", "ptr"), "i32"),
}
# Repair is fixed at 103x52/window16 with explicit mask[N]. The verified
# maximum direction mask read is N=5356, never the heap canary at N+1.
REPAIR_STAGE_NAMES = ("repair_pixels", "repair_direction", "repair_interpolate")
REPAIR_WIDTH, REPAIR_HEIGHT = 103, 52
REPAIR_PIXELS = REPAIR_WIDTH * REPAIR_HEIGHT
REPAIR_PADS = (0, 1, 2, 255)

# B848 depends on entry R10 (see eh575-calibration-evidence.py); 85d0 is a hardware entry, and
# 7d04 depends on TLS/hardware and can divide by zero on all-bad masks:
# none is callable or replaced by this runner.
# sum/mean fixtures use only (image,103,52,103,0). Invert is fixed at 5356
# bytes, not a generic image helper; nonzero flags invoke the real AD3C path.
_CRT_CALLS = {
    "malloc": Stage(0x208BE, ("u64",), "ptr"),
    "calloc": Stage(0x208CA, ("u64", "u64"), "ptr"),
    "free": Stage(0x208B8, ("ptr",), "void"),
    "memset": Stage(0x208C4, ("ptr", "i32", "u64"), "ptr"),
    "memmove": Stage(0x21950, ("ptr", "ptr", "u64"), "ptr"),
}
# These real helpers are used only by the loader self-test, never replaced.
_RUNTIME_CALLS = {
    "stack_probe": Stage(0x20F00, ("u64",), "u64", rax_argument=True),
    "security_cookie": Stage(0x20970, ("u64",), "void"),
}


class OracleError(RuntimeError):
    pass


def digest(data):
    return hashlib.sha256(data).hexdigest()


def canonical_digest(value):
    return digest(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


def synthetic_image(kind, width, height):
    """Fixed integer-only generators; never reads an input image or template."""
    if (width, height) not in ((103, 52), (176, 88)):
        raise OracleError("Unsupported built-in synthetic dimensions")
    if kind not in ("black", "white", "mid", "ramp", "levels", "checker", "noise", "cutoff", "bands", "spike", "linear-bands", "flat244", "flat245", "corner-contrast", "oblique", "hstripes", "dark-corners", "modular"):
        raise OracleError(f"Unknown built-in synthetic image {kind!r}")
    state, image = 0x0575C0DE, bytearray()
    for y in range(height):
        for x in range(width):
            state = (1664525 * state + 1013904223) & 0xFFFFFFFF
            value = {"black": 0, "white": 255, "mid": 128,
                     "ramp": (x * 3 + y * 5) & 255,
                     "levels": 40 if x < width // 2 else 180,
                     "checker": 30 if ((x // 3 + y // 5) & 1) else 220,
                     "noise": state >> 24,
                     "cutoff": 239 if x < width // 2 else 240,
                     "bands": (0, 64, 128, 239, 240, 255)[x % 6],
                     "spike": 0 if (x, y) == (width // 2, height // 2) else 255,
                     "linear-bands": (0, 64, 128, 239, 240, 255)[(y * width + x) % 6],
                     "flat244": 244, "flat245": 245,
                     "corner-contrast": (35, 80, 150, 215)[int(x >= width // 2) + 2 * int(y >= height // 2)]
                                        + (3 * x + 5 * y) % 21 - 10,
                     "oblique": 20 + ((x * 7 + y * 3) % 32) * 6,
                     "hstripes": 220 if ((y // 2) & 1) else 20,
                     "dark-corners": 40 if ((x < 24 or x >= width - 24) and (y < 14 or y >= height - 14)) else 200,
                     "modular": 30 + (x * x + y * y + x * y * 3) % 180}[kind]
            image.append(value)
    return bytes(image)


def image_summary(image):
    if not image:
        raise OracleError("No pixels returned by synthetic stage")
    return dict(image_sha256=digest(image), pixel_count=len(image), minimum=min(image),
                maximum=max(image), pixel_sum=sum(image), nonzero=sum(value != 0 for value in image),
                distinct_values=len(set(image)))


def repair_mask(kind):
    """Explicit synthetic logical mask bytes, never a boolean normalization."""
    mask = bytearray(REPAIR_PIXELS)
    center = 26 * REPAIR_WIDTH + 51
    if kind == "clear":
        pass
    elif kind == "center-one":
        mask[center] = 1
    elif kind == "center-two":
        mask[center] = 2
    elif kind == "one-two":
        mask[center - 1:center + 2] = bytes((1, 2, 1))
    elif kind == "nonbool":
        for index, value in ((0, 255), (1, 2), (102, 255), (103, 1),
                             (center - 1, 255), (center, 1), (center + 1, 2),
                             (REPAIR_PIXELS - 2, 2), (REPAIR_PIXELS - 1, 1)):
            mask[index] = value
    elif kind == "adjacent":
        mask[center - 1:center + 3] = bytes((1, 1, 255, 1))
    elif kind == "cluster":
        for dy in (-1, 0, 1):
            mask[center + dy * REPAIR_WIDTH - 1:center + dy * REPAIR_WIDTH + 2] = bytes((1, 1, 1))
    elif kind in ("two-source", "center-only", "last-column-only"):
        mask[:] = bytes([1]) * REPAIR_PIXELS
        index = center + 1 if kind == "two-source" else center if kind == "center-only" else 26 * REPAIR_WIDTH + 102
        mask[index] = 2 if kind == "two-source" else 0
    elif kind == "pad-gate":
        # Only gradient (101,50) can pass. Its bottom LE32 includes explicit
        # mask[N], so pad zero permits a gradient and nonzero pads exclude it.
        mask[:] = bytes([2]) * REPAIR_PIXELS
        for x, y in ((101, 49), (102, 49), (0, 50), (101, 50),
                     (102, 50), (0, 51), (101, 51), (102, 51)):
            mask[y * REPAIR_WIDTH + x] = 0
    elif kind == "row-seam":
        mask[26 * REPAIR_WIDTH - 1:26 * REPAIR_WIDTH + 2] = bytes((1, 2, 1))
    elif kind == "edges":
        for x, y in ((0, 0), (102, 0), (0, 51), (102, 51),
                     (0, 26), (102, 26), (51, 0), (51, 51)):
            mask[y * REPAIR_WIDTH + x] = 1
    elif kind in ("packed-wrap", "packed-nowrap"):
        # At gradient (51,26), LE32 loads start at column50. The ignored
        # low byte is col50; two col53 bytes can wrap the masked sum to 0.
        mask[25 * REPAIR_WIDTH + 53] = 128
        mask[26 * REPAIR_WIDTH + 53] = 128 if kind == "packed-wrap" else 127
        mask[26 * REPAIR_WIDTH + 55] = 1
    elif kind == "all-one":
        mask[:] = bytes([1]) * REPAIR_PIXELS
    elif kind == "all-two":
        mask[:] = bytes([2]) * REPAIR_PIXELS
    elif kind == "all-255":
        mask[:] = bytes([255]) * REPAIR_PIXELS
    else:
        raise OracleError(f"Unknown built-in repair mask {kind!r}")
    return bytes(mask)


def explicit_mask_storage(logical, pad):
    if not isinstance(logical, bytes) or len(logical) != REPAIR_PIXELS:
        raise OracleError("Repair mask requires exactly 5356 explicit logical bytes")
    if type(pad) is not int or pad not in REPAIR_PADS:
        raise OracleError("Repair mask requires an explicit built-in padding byte 0/1/2/255")
    return logical + bytes([pad])


def mask_summary(storage):
    if not isinstance(storage, bytes) or len(storage) != REPAIR_PIXELS + 1:
        raise OracleError("Repair mask readback requires all 5356 logical bytes plus explicit padding")
    logical = storage[:-1]
    return dict(logical_mask_sha256=digest(logical), mask_storage_sha256=digest(storage),
                logical_mask_length=len(logical), mask_storage_length=len(storage),
                padding=storage[-1], mask_value_counts=dict(sorted(collections.Counter(logical).items())))


def repair_fixtures():
    """Named, bounded synthetic inputs for the three confirmed pure Win64 ABIs."""
    result = []
    cases = (("clear", "noise"), ("center-one", "noise"), ("center-two", "ramp"),
             ("one-two", "checker"), ("nonbool", "noise"), ("row-seam", "levels"),
             ("adjacent", "checker"), ("cluster", "noise"), ("all-two", "noise"),
             ("edges", "ramp"))
    for mask_kind, image_kind in cases:
        for pad in REPAIR_PADS:
            for rounds in (0, 1, 2):
                result.append(dict(name=f"repair_pixels-{mask_kind}-103x52-r{rounds}-pad{pad}",
                                   stage="repair_pixels", kind=image_kind, mask_kind=mask_kind,
                                   width=103, height=52, pad=pad, rounds=rounds))
    for pad in REPAIR_PADS:
        result.append(dict(name=f"repair_pixels-all-one-103x52-r0-pad{pad}", stage="repair_pixels",
                           kind="noise", mask_kind="all-one", width=103, height=52, pad=pad, rounds=0))
    original_points = ((51, 26, "center-one", "noise"), (0, 0, "edges", "ramp"),
                       (102, 51, "nonbool", "noise"))
    direction_points = ((51, 26, "clear", "black"), (51, 26, "clear", "ramp"),
                        (51, 26, "all-one", "noise"), (51, 26, "all-two", "noise"),
                        (51, 26, "all-255", "noise"), (51, 26, "packed-wrap", "noise"),
                        (51, 26, "packed-nowrap", "noise"), (102, 51, "pad-gate", "noise"),
                        (51, 26, "nonbool", "noise"), (0, 26, "row-seam", "levels"))
    interpolate_points = ((102, 0, "edges", "noise"), (0, 51, "edges", "noise"),
                          (51, 26, "all-one", "noise"), (51, 26, "all-two", "noise"),
                          (51, 26, "all-255", "noise"), (51, 26, "two-source", "noise"),
                          (51, 26, "center-only", "noise"), (101, 26, "last-column-only", "noise"),
                          (0, 26, "row-seam", "linear-bands"), (51, 26, "nonbool", "noise"))
    for stage, extra in (("repair_direction", direction_points), ("repair_interpolate", interpolate_points)):
        for x, y, mask_kind, kind in original_points + extra:
            suffix = "" if (x, y, mask_kind, kind) in original_points else f"-{kind}"
            for pad in REPAIR_PADS:
                bins = (None,) if stage == "repair_direction" else range(8)
                for bin_value in bins:
                    bin_suffix = "" if bin_value is None else f"-bin{bin_value}"
                    result.append(dict(name=f"{stage}-{mask_kind}{suffix}-103x52-{x}x{y}-pad{pad}{bin_suffix}",
                                       stage=stage, kind=kind, mask_kind=mask_kind, width=103, height=52,
                                       pad=pad, x=x, y=y, window=16 if stage == "repair_direction" else None,
                                       bin=bin_value))
    return result


def validate_repair_spec(fixture):
    if fixture["stage"] not in REPAIR_STAGE_NAMES or (fixture["width"], fixture["height"]) != (103, 52):
        raise OracleError("Repair supports only the three fixed-103x52 pure stages")
    if type(fixture["pad"]) is not int or fixture["pad"] not in REPAIR_PADS:
        raise OracleError("Repair requires an explicit padding byte 0/1/2/255")
    if fixture["stage"] == "repair_pixels":
        if type(fixture["rounds"]) is not int or fixture["rounds"] not in (0, 1, 2):
            raise OracleError("Repair rounds must be signed i32 0/1/2")
    else:
        if (type(fixture["x"]) is not int or not 0 <= fixture["x"] < REPAIR_WIDTH or
                type(fixture["y"]) is not int or not 0 <= fixture["y"] < REPAIR_HEIGHT):
            raise OracleError("Repair coordinates are signed i32 inside 103x52")
        if fixture["stage"] == "repair_direction":
            if type(fixture["window"]) is not int or fixture["window"] != 16:
                raise OracleError("Repair direction requires signed i32 window 16")
        elif type(fixture["bin"]) is not int or not 0 <= fixture["bin"] < 8:
            raise OracleError("Repair interpolation requires signed i32 bin 0..7")


def repair_fixture_identity(fixture):
    validate_repair_spec(fixture)
    image = synthetic_image(fixture["kind"], 103, 52)
    storage = explicit_mask_storage(repair_mask(fixture["mask_kind"]), fixture["pad"])
    return dict(fixture, input_sha256=digest(image), input_mask=mask_summary(storage))


class GuardedNativeBytes:
    """Fully initialized caller-owned storage; pad is data, not a canary."""

    def __init__(self, data):
        if not isinstance(data, bytes) or not data:
            raise OracleError("Native synthetic storage requires explicit nonempty bytes")
        self.length = len(data)
        self.storage = (C.c_uint8 * (self.length + 32))()
        self.storage[:] = bytes([0xA5]) * len(self.storage)
        self.storage[16:16 + self.length] = data
        self.address = C.addressof(self.storage) + 16
        self.pointer = C.cast(self.address, C.POINTER(C.c_uint8))

    def read(self):
        if (bytes(self.storage[:16]) != bytes([0xA5]) * 16 or
                bytes(self.storage[-16:]) != bytes([0xA5]) * 16):
            raise OracleError("Native synthetic image/mask storage guard overwritten")
        return bytes(self.storage[16:16 + self.length])


def assert_repair_readonly(name, image_before, mask_before, image_after, mask_after):
    if image_after != image_before or mask_after != mask_before:
        raise OracleError(f"Readonly repair helper changed image or logical mask/padding: {name}")


def compare_repair_state(reference_image, reference_mask, candidate_image, candidate_mask):
    """Compare independent full logical arrays, including mask[N], not digests."""
    if (len(reference_image), len(candidate_image), len(reference_mask), len(candidate_mask)) != (
            REPAIR_PIXELS, REPAIR_PIXELS, REPAIR_PIXELS + 1, REPAIR_PIXELS + 1):
        raise OracleError("Repair comparisons require exact image and logical-mask-plus-pad lengths")
    result = dict(image_equal=reference_image == candidate_image,
                  mask_storage_equal=reference_mask == candidate_mask,
                  padding_equal=reference_mask[-1] == candidate_mask[-1])
    for label, reference, candidate in (("image", reference_image, candidate_image),
                                         ("mask", reference_mask, candidate_mask)):
        indices = [index for index, values in enumerate(zip(reference, candidate)) if values[0] != values[1]]
        result[label + "_different_bytes"] = len(indices)
        if indices:
            index = indices[0]
            result["first_" + label + "_difference"] = dict(index=index, padding=index == REPAIR_PIXELS,
                                                           dll=reference[index], native=candidate[index])
    return result


def compare_repair_outputs(reference, reference_image, reference_mask, candidate, candidate_image, candidate_mask):
    state = compare_repair_state(reference_image, reference_mask, candidate_image, candidate_mask)
    state.update(native_api_status_zero=candidate["return_code"] == 0,
                 scalar_equal=reference["value"] == candidate["value"])
    state["equal"] = all(state[field] for field in
                         ("image_equal", "mask_storage_equal", "padding_equal", "native_api_status_zero", "scalar_equal"))
    return state


class PreprocessDLL:
    """Bounded PE64 runner with a named Windows-x64 ABI allowlist."""

    STACK, STACK_SIZE = 0x70000000, 0x100000
    HEAP, HEAP_SIZE = 0x40000000, 0x2000000
    TRAPS, TRAPS_SIZE = 0x60000000, 0x10000
    STOP, TEB = 0x60010000, 0x61000000
    GUARD = bytes([0xA5]) * 16

    def __init__(self, path, instruction_limit=20_000_000, timeout_ms=3000):
        if not sys.flags.isolated:
            raise OracleError("Run with Python -I")
        if not 1 <= instruction_limit <= 50_000_000 or not 1 <= timeout_ms <= 10_000:
            raise OracleError("Instruction limit must be 1..50000000; timeout 1..10000 ms")
        try:
            import pefile
            import unicorn as U
            from unicorn import x86_const as X
        except ImportError as exc:
            raise OracleError("Use an existing Python environment with pefile and Unicorn; "
                              "this tool does not install dependencies") from exc
        with Path(path).open("rb") as source:
            data = source.read(8 * 1024 * 1024 + 1)
        if len(data) > 8 * 1024 * 1024 or digest(data) != EXPECTED_SHA256:
            raise OracleError("DLL SHA-256 mismatch; only the pinned Windows DLL is supported")
        try:
            pe = pefile.PE(data=data)
        except pefile.PEFormatError as exc:
            raise OracleError(f"Invalid pinned PE: {exc}") from exc
        if pe.FILE_HEADER.Machine != 0x8664 or pe.OPTIONAL_HEADER.Magic != 0x20B:
            raise OracleError("Expected AMD64 PE32+")
        self.base = pe.OPTIONAL_HEADER.ImageBase
        self.image_size = (pe.OPTIONAL_HEADER.SizeOfImage + 4095) & ~4095
        if self.base != EXPECTED_BASE or not 0 < self.image_size <= 8 * 1024 * 1024:
            raise OracleError("Unsupported preferred image base or image size")
        self.U, self.X = U, X
        self.uc = U.Uc(U.UC_ARCH_X86, U.UC_MODE_64)
        self.uc.mem_map(self.base, self.image_size)
        self.uc.mem_write(self.base, pe.get_memory_mapped_image())
        self.uc.mem_map(self.STACK, self.STACK_SIZE, U.UC_PROT_READ | U.UC_PROT_WRITE)
        self.uc.mem_map(self.HEAP, self.HEAP_SIZE, U.UC_PROT_READ | U.UC_PROT_WRITE)
        self.uc.mem_map(self.TRAPS, self.TRAPS_SIZE + 0x1000)
        self.uc.mem_write(self.TRAPS, bytes([0xCC]) * (self.TRAPS_SIZE + 0x1000))
        self.uc.mem_map(self.TEB, 0x1000, U.UC_PROT_READ | U.UC_PROT_WRITE)
        self.write(self.TEB + 0x10, "Q", self.STACK)
        self.uc.reg_write(X.UC_X86_REG_GS_BASE, self.TEB)
        self.uc.hook_add(U.UC_HOOK_MEM_READ | U.UC_HOOK_MEM_WRITE, self._teb_access,
                         begin=self.TEB, end=self.TEB + 0xFFF)
        self.cursor = self.HEAP
        self.allocations = {}
        self.freed = set()
        self.crt_counts = collections.Counter()
        self.helper_counts = collections.Counter()
        self.imports = {}
        self.limit, self.timeout_ms = instruction_limit, timeout_ms
        for descriptor in (*getattr(pe, "DIRECTORY_ENTRY_IMPORT", []),
                           *getattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT", [])):
            for imp in descriptor.imports:
                if len(self.imports) * 16 >= self.TRAPS_SIZE:
                    raise OracleError("Too many PE import thunks")
                thunk = self.TRAPS + len(self.imports) * 16
                name = imp.name.decode("ascii") if imp.name else "#" + str(imp.ordinal)
                self.imports[thunk] = descriptor.dll.decode("ascii") + "!" + name
                self.write(imp.address, "Q", thunk)
        self.uc.hook_add(U.UC_HOOK_CODE, self._import_trap,
                         begin=self.TRAPS, end=self.STOP - 1)
        self.uc.hook_add(U.UC_HOOK_INTR, self._interrupt)
        self.initializers = set()
        if pe.OPTIONAL_HEADER.AddressOfEntryPoint:
            self.initializers.add(self.base + pe.OPTIONAL_HEADER.AddressOfEntryPoint)
        tls = getattr(pe, "DIRECTORY_ENTRY_TLS", None)
        callbacks = tls.struct.AddressOfCallBacks if tls else 0
        if callbacks:
            for index in range(64):
                slot = callbacks + index * 8
                if not self.base <= slot <= self.base + self.image_size - 8:
                    raise OracleError("Invalid PE TLS callback table")
                callback, = self.read(slot, "Q")
                if not callback:
                    break
                if not self.base <= callback < self.base + self.image_size:
                    raise OracleError("Invalid PE TLS callback address")
                self.initializers.add(callback)
            else:
                raise OracleError("Unterminated PE TLS callback table")
        for entry in self.initializers:
            self.uc.hook_add(U.UC_HOOK_CODE, self._initializer_trap,
                             begin=entry, end=entry)
        for instruction in (X.UC_X86_INS_SYSCALL, X.UC_X86_INS_SYSENTER):
            self.uc.hook_add(U.UC_HOOK_INSN, self._system_call, None, 1, 0, instruction)
        self.crt_hooks = {rva: self.uc.hook_add(U.UC_HOOK_CODE, self._crt, rva,
                                              begin=self.base + rva, end=self.base + rva)
                          for rva in CRT}
        for name, spec in STAGES.items():
            self.uc.hook_add(U.UC_HOOK_CODE, self._observe, name,
                             begin=self.base + spec.rva, end=self.base + spec.rva)
        self.versions = {"unicorn": U.__version__, "pefile": pefile.__version__}

    def read(self, address, fmt):
        return struct.unpack("<" + fmt, self.uc.mem_read(address, struct.calcsize("<" + fmt)))

    def write(self, address, fmt, *values):
        self.uc.mem_write(address, struct.pack("<" + fmt, *values))

    def alloc(self, size):
        if type(size) is not int or not 0 <= size <= self.HEAP_SIZE:
            raise OracleError(f"Invalid synthetic allocation size {size}")
        span = (max(size, 1) + 15) & ~15
        start = self.cursor
        if start + 32 + span > self.HEAP + self.HEAP_SIZE:
            raise OracleError("Synthetic oracle heap exhausted")
        address = start + 16
        self.cursor = address + span + 16
        used = max(size, 1)
        self.uc.mem_write(start, self.GUARD + bytes(used) + bytes([0xA5]) * (span - used + 16))
        self.allocations[address] = (size, span)
        return address

    def put(self, data):
        address = self.alloc(len(data))
        if data:
            self.uc.mem_write(address, bytes(data))
        return address

    def put_repair_inputs(self, image, logical_mask, pad):
        if not isinstance(image, bytes) or len(image) != REPAIR_PIXELS:
            raise OracleError("Repair requires exactly 5356 explicit synthetic image bytes")
        storage = explicit_mask_storage(logical_mask, pad)
        return self.put(image), self.put(storage)

    def read_repair_inputs(self, image, mask):
        self._guards()
        return (bytes(self.uc.mem_read(image, REPAIR_PIXELS)),
                bytes(self.uc.mem_read(mask, REPAIR_PIXELS + 1)))

    @contextmanager
    def repair_observation(self, stage, image, mask):
        """Read-only evidence hooks; never patch registers, inputs or DLL bytes."""
        observation = dict(maximum_image_read_index=None, maximum_mask_read_index=None,
                           image_reads=0, mask_reads=0, image_writes=0, mask_writes=0,
                           eligible_gradient_accepts=0, rare_wrap_accept_count=0,
                           rare_wrap_accepts=[], accept_pc_rva="0x4f6c")
        regions = {"image": (image, REPAIR_PIXELS), "mask": (mask, REPAIR_PIXELS + 1)}

        def access(uc, operation, address, size, value, region):
            start, length = regions[region]
            if address < start or address + size > start + length:
                raise OracleError(f"Repair {region} accessed a guard instead of explicit input bytes")
            if operation == self.U.UC_MEM_WRITE:
                if stage != "repair_pixels" or (region == "mask" and address + size > mask + REPAIR_PIXELS):
                    raise OracleError("Repair wrote a readonly image/mask or explicit padding byte")
                observation[region + "_writes"] += 1
            else:
                observation[region + "_reads"] += 1
                key = "maximum_" + region + "_read_index"
                index = address + size - 1 - start
                observation[key] = index if observation[key] is None else max(index, observation[key])

        def accepted(uc, address, size, user_data):
            X = self.X
            x, y, width = [uc.reg_read(register) for register in
                           (X.UC_X86_REG_EBX, X.UC_X86_REG_EDI, X.UC_X86_REG_R13D)]
            delta = uc.reg_read(X.UC_X86_REG_R14)
            row_pointers = [uc.reg_read(register) for register in
                            (X.UC_X86_REG_R12, X.UC_X86_REG_R11, X.UC_X86_REG_R15)]
            expected_rows = [image + ((y + dy) * width + x - 1) for dy in (-1, 0, 1)]
            # Actual readonly execution: R8 starts as image base but is reused
            # as pixel scratch before later accepted gradients (rare x51,y26:
            # R8=163). Recover the base from the full-width middle row instead.
            image_base = row_pointers[1] - (y * width + x - 1)
            if (width != REPAIR_WIDTH or not 0 < x < 102 or not 0 < y < 51 or
                    image_base != image or (image_base + delta) & ((1 << 64) - 1) != mask or
                    row_pointers != expected_rows or uc.reg_read(X.UC_X86_REG_ECX) != 0):
                raise OracleError("Repair LFENCE register/pointer evidence differs from the confirmed ABI")
            words = [self.read((pointer + delta) & ((1 << 64) - 1), "I")[0] & 0xFFFFFF00
                     for pointer in row_pointers]
            if sum(words) & 0xFFFFFFFF:
                raise OracleError("Repair LFENCE reached with a nonzero ADD32 mask gate")
            observation["eligible_gradient_accepts"] += 1
            if any(words):
                observation["rare_wrap_accept_count"] += 1
                if len(observation["rare_wrap_accepts"]) < 16:
                    observation["rare_wrap_accepts"].append(dict(x=x, y=y, width=width,
                                                               masked_le32=words, add32_sum=0,
                                                               full_width_row_pointers_verified=True))

        hooks = []
        try:
            for region, (start, length) in regions.items():
                hooks.append(self.uc.hook_add(self.U.UC_HOOK_MEM_READ | self.U.UC_HOOK_MEM_WRITE,
                                              access, region, begin=start - 16, end=start + length + 15))
            hooks.append(self.uc.hook_add(self.U.UC_HOOK_CODE, accepted,
                                          begin=self.base + 0x4F6C, end=self.base + 0x4F6C))
            yield observation
        finally:
            for hook in hooks:
                self.uc.hook_del(hook)

    def _guards(self):
        for address, (size, _) in self.allocations.items():
            if (bytes(self.uc.mem_read(address - 16, 16)) != self.GUARD or
                    bytes(self.uc.mem_read(address + max(size, 1), 16)) != self.GUARD):
                raise OracleError(f"Synthetic heap guard overwritten at {address:#x}")

    def _import_trap(self, uc, address, size, user_data):
        name = self.imports.get(address, f"unknown thunk {address:#x}")
        raise OracleError(f"Unhandled PE import reached: {name}; no fallback stubs")

    def _teb_access(self, uc, access, address, size, value, user_data):
        if access != self.U.UC_MEM_READ or address != self.TEB + 0x10 or size != 8:
            raise OracleError(f"Unsupported synthetic TEB/TLS access at {address - self.TEB:#x}")

    def _initializer_trap(self, uc, address, size, user_data):
        raise OracleError(f"Forbidden DLL/TLS initializer reached at RVA {address - self.base:#x}")

    def _interrupt(self, uc, interrupt, user_data):
        raise OracleError(f"Unexpected emulated interrupt {interrupt}")

    def _system_call(self, uc, user_data):
        raise OracleError("Unexpected emulated system-call instruction")

    def _observe(self, uc, address, size, name):
        self.helper_counts[name] += 1

    def _return(self, value):
        X = self.X
        rsp = self.uc.reg_read(X.UC_X86_REG_RSP)
        if not self.STACK <= rsp < self.STACK + self.STACK_SIZE - 7:
            raise OracleError("CRT return stack is outside synthetic stack")
        target, = self.read(rsp, "Q")
        if value is not None:
            self.uc.reg_write(X.UC_X86_REG_RAX, value)
        self.uc.reg_write(X.UC_X86_REG_RSP, rsp + 8)
        self.uc.reg_write(X.UC_X86_REG_RIP, target)

    def _crt(self, uc, address, size, rva):
        X = self.X
        a, b, n = [uc.reg_read(reg) for reg in
                   (X.UC_X86_REG_RCX, X.UC_X86_REG_RDX, X.UC_X86_REG_R8)]
        self.crt_counts[f"{CRT[rva]}@{rva:#x}"] += 1
        if rva == 0x208BE:
            result = self.alloc(a)
        elif rva == 0x208CA:
            if a * b > (1 << 64) - 1:
                raise OracleError("CRT calloc size_t multiplication overflow")
            result = self.alloc(a * b)
        elif rva == 0x208B8:
            if a:
                if a not in self.allocations or a in self.freed:
                    raise OracleError(f"Invalid or duplicate CRT free {a:#x}")
                self.freed.add(a)
            result = None  # free is void; do not fabricate a success return value.
        elif rva in (0x208C4, 0x21950):
            if n > self.HEAP_SIZE:
                raise OracleError(f"Invalid CRT memory operation size {n}")
            if n:
                data = (bytes([b & 255]) * n if rva == 0x208C4
                        else bytes(uc.mem_read(b, n)))
                uc.mem_write(a, data)
            result = a
        else:
            raise OracleError(f"Unverified CRT entry {rva:#x}")
        self._return(result)

    @staticmethod
    def _argument(kind, value):
        if kind in ("f32", "f64"):
            if not isinstance(value, (int, float)) or not math.isfinite(value):
                raise OracleError(f"Expected finite {kind} argument")
            try:
                data = struct.pack("<f" if kind == "f32" else "<d", value)
            except (OverflowError, struct.error) as exc:
                raise OracleError(f"Out-of-range {kind} argument") from exc
            return int.from_bytes(data, "little")
        limits = {"i32": (-(1 << 31), (1 << 31) - 1), "u32": (0, (1 << 32) - 1),
                  "u64": (0, (1 << 64) - 1), "ptr": (0, (1 << 64) - 1),
                  "u8": (0, 255)}
        if kind not in limits or type(value) is not int or not limits[kind][0] <= value <= limits[kind][1]:
            raise OracleError(f"Invalid {kind} argument")
        return value & ((1 << 64) - 1)

    def _invoke(self, spec, args):
        if not any(spec is allowed for allowed in
                   (*STAGES.values(), *_CRT_CALLS.values(), *_RUNTIME_CALLS.values())):
            raise OracleError("Unregistered call signature")
        if len(args) != len(spec.args):
            raise OracleError(f"Expected {len(spec.args)} arguments, received {len(args)}")
        X = self.X
        self.uc.mem_write(self.STACK, bytes(self.STACK_SIZE))
        for name in ("RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP",
                     "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15"):
            self.uc.reg_write(getattr(X, "UC_X86_REG_" + name), 0)
        for index in range(16):
            self.uc.reg_write(getattr(X, "UC_X86_REG_XMM" + str(index)), 0)
        self.uc.reg_write(X.UC_X86_REG_EFLAGS, 2)
        self.uc.reg_write(X.UC_X86_REG_MXCSR, 0x1F80)
        rsp = self.STACK + self.STACK_SIZE - 0x208  # Entry RSP is 8 modulo 16.
        self.write(rsp, "Q", self.STOP)
        for index, (kind, value) in enumerate(zip(spec.args, args)):
            bits = self._argument(kind, value)
            if index < 4:
                register = (X.UC_X86_REG_RAX if spec.rax_argument and index == 0 else
                            getattr(X, "UC_X86_REG_XMM" + str(index)) if kind in ("f32", "f64") else
                            (X.UC_X86_REG_RCX, X.UC_X86_REG_RDX,
                             X.UC_X86_REG_R8, X.UC_X86_REG_R9)[index])
                self.uc.reg_write(register, bits)
            else:
                self.write(rsp + 0x28 + 8 * (index - 4), "Q", bits)
        self.uc.reg_write(X.UC_X86_REG_RSP, rsp)
        try:
            self.uc.emu_start(self.base + spec.rva, self.STOP,
                              timeout=self.timeout_ms * 1000, count=self.limit)
        except self.U.UcError as exc:
            rip = self.uc.reg_read(X.UC_X86_REG_RIP)
            raise OracleError(f"Emulation failed at RVA {rip - self.base:#x}: {exc}") from exc
        rip = self.uc.reg_read(X.UC_X86_REG_RIP)
        if rip != self.STOP:
            raise OracleError(f"Instruction/time limit reached at RVA {rip - self.base:#x}")
        self._guards()
        result = self.uc.reg_read(X.UC_X86_REG_RAX)
        if spec.result == "void":
            return None
        if spec.result == "i32":
            return struct.unpack("<i", struct.pack("<I", result & 0xFFFFFFFF))[0]
        if spec.result == "u8":
            return result & 255
        if spec.result in ("u32", "u64", "ptr"):
            return result & ((1 << (32 if spec.result == "u32" else 64)) - 1)
        if spec.result in ("f32", "f64"):
            bits = self.uc.reg_read(X.UC_X86_REG_XMM0)
            length = 4 if spec.result == "f32" else 8
            return struct.unpack("<f" if length == 4 else "<d",
                                 (bits & ((1 << (8 * length)) - 1)).to_bytes(length, "little"))[0]
        raise OracleError("Unsupported allowlisted return type")

    def call(self, name, *args):
        if name not in STAGES:
            raise OracleError(f"Unknown or unverified pure stage {name!r}; arbitrary addresses are forbidden")
        return self._invoke(STAGES[name], args)

    def report(self):
        return dict(versions=self.versions, crt_shims=dict(self.crt_counts),
                    helper_calls=dict(self.helper_counts), pe_import_traps=len(self.imports),
                    imports_reached=0, heap_bytes_used=self.cursor - self.HEAP,
                    heap_limit=self.HEAP_SIZE, instruction_limit=self.limit, limits_per_top_level_call=True,
                    timeout_ms=self.timeout_ms, dllmain_called=False, tls_callbacks_called=False,
                    blocked_initializers=len(self.initializers),
                    heap_model="zero-filled bounded bump allocations with guards; no reuse",
                    teb_model="synthetic GS:0x10 StackLimit only for real _alloca_probe",
                    other_teb_tls_access_is_fatal=True)


def self_test(dll):
    checks = {}
    p = dll._invoke(_CRT_CALLS["malloc"], (64,))
    if not p or bytes(dll.uc.mem_read(p, 64)) != bytes(64):
        raise OracleError("CRT malloc smoke test failed")
    q = dll._invoke(_CRT_CALLS["calloc"], (8, 8))
    if not q or p == q or bytes(dll.uc.mem_read(q, 64)) != bytes(64):
        raise OracleError("CRT calloc smoke test failed")
    if dll._invoke(_CRT_CALLS["memset"], (p, 0x5C, 64)) != p:
        raise OracleError("CRT memset return ABI failed")
    if bytes(dll.uc.mem_read(p, 64)) != bytes([0x5C]) * 64:
        raise OracleError("CRT memset payload smoke test failed")
    dll.uc.mem_write(p, bytes(range(64)))
    expected = bytearray(range(64))
    expected[7:55] = expected[:48]
    if dll._invoke(_CRT_CALLS["memmove"], (p + 7, p, 48)) != p + 7:
        raise OracleError("CRT memmove return ABI failed")
    if bytes(dll.uc.mem_read(p, 64)) != bytes(expected):
        raise OracleError("CRT overlapping memmove smoke test failed")
    checks["crt_payload_and_pointer_abi"] = True
    # Execute the actual overlap-safe copy helper, not our hook, at both sides
    # of its length branches. Python slice assignment is the independent control.
    rva = _CRT_CALLS["memmove"].rva
    dll.uc.hook_del(dll.crt_hooks.pop(rva))
    original = bytes((index * 37 + 11) & 255 for index in range(3072))
    buffer = dll.put(original)
    count = 0
    try:
        for length in (0, 1, 2, 3, 7, 8, 15, 16, 17, 31, 32, 33, 127, 128, 129, 257, 1024):
            for destination, source in ((107, 100), (100, 107), (1600, 100)):
                dll.uc.mem_write(buffer, original)
                expected = bytearray(original)
                expected[destination:destination + length] = original[source:source + length]
                returned = dll._invoke(_CRT_CALLS["memmove"],
                                       (buffer + destination, buffer + source, length))
                if returned != buffer + destination or bytes(dll.uc.mem_read(buffer, len(original))) != bytes(expected):
                    raise OracleError(f"Real DLL memmove ABI/payload mismatch: {length}/{destination}/{source}")
                count += 1
    finally:
        dll.crt_hooks[rva] = dll.uc.hook_add(dll.U.UC_HOOK_CODE, dll._crt, rva,
                                           begin=dll.base + rva, end=dll.base + rva)
    checks["real_memmove_vectors"] = count
    for amount in (0, 0x1000, 0x10000):
        if dll._invoke(_RUNTIME_CALLS["stack_probe"], (amount,)) != amount:
            raise OracleError("Real _alloca_probe did not preserve RAX")
    checks["real_stack_probe_vectors_with_synthetic_teb"] = 3
    cookie, = dll.read(dll.base + 0x3B888, "Q")
    dll._invoke(_RUNTIME_CALLS["security_cookie"], (cookie,))
    checks["real_security_cookie_checker"] = True
    old_limit, dll.limit = dll.limit, 1
    try:
        try:
            dll._invoke(_RUNTIME_CALLS["security_cookie"], (cookie,))
        except OracleError as exc:
            if "Instruction/time limit reached" not in str(exc):
                raise
            checks["instruction_budget_is_enforced"] = True
        else:
            raise OracleError("Instruction-budget negative control was accepted")
    finally:
        dll.limit = old_limit
    try:
        dll.alloc(dll.HEAP_SIZE + 1)
    except OracleError:
        checks["oversized_heap_allocation_is_fatal"] = True
    else:
        raise OracleError("Oversized-allocation negative control was accepted")
    try:
        dll._invoke(_CRT_CALLS["calloc"], ((1 << 64) - 1, 2))
    except OracleError as exc:
        if "multiplication overflow" not in str(exc):
            raise
        checks["calloc_overflow_is_fatal"] = True
    else:
        raise OracleError("Calloc-overflow negative control was accepted")
    dll._invoke(_CRT_CALLS["free"], (p,))
    dll._invoke(_CRT_CALLS["free"], (q,))
    try:
        dll._invoke(_CRT_CALLS["free"], (p,))
    except OracleError as exc:
        if "duplicate CRT free" not in str(exc):
            raise
        checks["double_free_is_fatal"] = True
    else:
        raise OracleError("Double-free negative control was accepted")
    try:
        dll.call("unverified-stage")
    except OracleError:
        checks["arbitrary_stage_is_rejected"] = True
    else:
        raise OracleError("Unverified-stage negative control was accepted")
    try:
        dll.uc.emu_start(dll.TRAPS, dll.STOP, timeout=1000, count=1)
    except OracleError as exc:
        if "Unhandled PE import reached" not in str(exc):
            raise
        checks["unhandled_import_is_fatal"] = True
    else:
        raise OracleError("Import negative control did not trap")
    for name, image, value in (
        ("otsu-noise-103x52", synthetic_image("noise", 103, 52), 0),
        ("contrast-noise-103x52-96", bytes(103 * 52), None),
    ):
        fixture = next(item for item in fixtures() if item["name"] == name)
        try:
            validate_fixture(fixture, dict(value=value), image)
        except OracleError as exc:
            if "regression" not in str(exc):
                raise
        else:
            raise OracleError(f"All-zero-output negative control was accepted: {name}")
    fixture = next(item for item in corner_stage_fixtures() if item["name"] == "corner_scores-noise-103x52")
    try:
        validate_fixture(fixture, dict(value=None, corner_scores=[0] * 4, model3_return=0), bytes(12800))
    except OracleError as exc:
        if "regression" not in str(exc):
            raise
    else:
        raise OracleError("All-zero four-score negative control was accepted")
    checks["all_zero_agreement_is_rejected"] = True
    try:
        dll._teb_access(dll.uc, dll.U.UC_MEM_READ, dll.TEB + 0x58, 8, 0, None)
    except OracleError:
        checks["unsupported_teb_tls_access_is_fatal"] = True
    else:
        raise OracleError("Unsupported-TEB-access negative control was accepted")
    return checks


def repair_self_test(dll, dll_path):
    """Host-contract negatives and actual vendor budget exclusions, not parity."""
    checks = {}

    def rejected(label, action):
        try:
            action()
        except OracleError:
            checks[label] = True
        else:
            raise OracleError(f"Repair negative control was accepted: {label}")

    logical = repair_mask("clear")
    for pad in (None, -1, 3, 256, True):
        rejected(f"invalid_explicit_pad_{pad!r}", lambda: explicit_mask_storage(logical, pad))
    for length in (REPAIR_PIXELS - 1, REPAIR_PIXELS + 1):
        rejected(f"invalid_logical_mask_length_{length}", lambda: explicit_mask_storage(bytes(length), 0))
    rejected("missing_image_byte", lambda: dll.put_repair_inputs(bytes(REPAIR_PIXELS - 1), logical, 0))
    storage = explicit_mask_storage(logical, 255)
    buffer = GuardedNativeBytes(storage)
    if buffer.read() != storage or buffer.read()[-1] != 255:
        raise OracleError("Explicit native pad was replaced by zero heap or a canary")
    buffer.storage[-1] = 0
    rejected("native_mask_canary_is_enforced", buffer.read)
    for stage in REPAIR_STAGE_NAMES:
        fixture = next(item for item in repair_fixtures() if item["stage"] == stage)
        invalid = [("width", 102), ("height", 51), ("pad", None)]
        invalid += [("rounds", -1), ("rounds", 3)] if stage == "repair_pixels" else [
            ("x", -1), ("x", 103), ("y", -1), ("y", 52)]
        invalid += [("window", 0), ("window", 15)] if stage == "repair_direction" else [
            ("bin", -1), ("bin", 8), ("bin", None)] if stage == "repair_interpolate" else []
        for field, value in invalid:
            rejected(f"{stage}_invalid_{field}_{value!r}", lambda: validate_repair_spec(dict(fixture, **{field: value})))
    raw = synthetic_image("noise", 103, 52)
    rejected("readonly_pad_write_is_rejected", lambda: assert_repair_readonly(
        "pad-negative", raw, storage, raw, storage[:-1] + b"\x00"))
    rejected("missing_comparison_pad_is_rejected", lambda: compare_repair_state(raw, storage, raw, logical))
    state = compare_repair_state(raw, storage, raw, storage[:-1] + b"\x00")
    if state["mask_storage_equal"] or state["padding_equal"] or not state["first_mask_difference"]["padding"]:
        raise OracleError("Repair comparison missed an explicit pad-only difference")
    checks["pad_only_difference_is_compared"] = True
    for stage, mask_kind in (("repair_direction", "all-one"), ("repair_interpolate", "all-one")):
        fixture = next(item for item in repair_fixtures() if item["stage"] == stage and item["mask_kind"] == mask_kind)
        record, image, mask, _ = run_dll_repair_fixture(dll, fixture, True)
        rejected(stage + "_zero_algorithm_scalar_is_rejected", lambda: validate_repair_fixture(
            fixture, dict(record, value=0), image, mask, True))
        state = compare_repair_outputs(record, image, mask, dict(return_code=0, value=0), image, mask)
        if state["equal"] or state["scalar_equal"]:
            raise OracleError("Repair comparison confused native status zero with an algorithm result")
        state = compare_repair_outputs(record, image, mask, dict(return_code=-1, value=record["value"]), image, mask)
        if state["equal"] or state["native_api_status_zero"]:
            raise OracleError("Repair API error was accepted as a matching algorithm scalar")
    checks["api_status_and_algorithm_scalar_are_independent"] = True
    state = compare_repair_state(raw, storage, bytes(REPAIR_PIXELS), bytes(REPAIR_PIXELS + 1))
    if state["image_equal"] or state["mask_storage_equal"]:
        raise OracleError("All-zero synthetic candidate was accepted as repair agreement")
    checks["all_zero_candidate_is_rejected"] = True
    pointer = (1 << 32) + 0x1234
    if dll._argument("ptr", pointer) != pointer:
        raise OracleError("Repair pointer argument was truncated to 32 bits")
    checks["pointer_argument_retains_all_64_bits"] = True
    budget_cases = []
    extreme = PreprocessDLL(dll_path)  # Always the unchanged 20M/3s/32MiB defaults.
    for rounds in (1, 2):
        fixture = dict(next(item for item in repair_fixtures() if item["stage"] == "repair_pixels" and
                            item["mask_kind"] == "all-one" and item["pad"] == 0), rounds=rounds)
        fixture["name"] = f"repair_pixels-all-one-103x52-r{rounds}-pad0"
        try:
            record, _, _, _ = run_dll_repair_fixture(extreme, fixture, True)
        except OracleError as exc:
            if "Instruction/time limit reached" not in str(exc):
                raise
            budget_cases.append(dict(name=fixture["name"], status="not-covered-budget-stop", reason=str(exc)))
        else:
            budget_cases.append(dict(name=fixture["name"], status="vendor-only-not-native-compared", value=record["value"]))
    checks["dense_repair_budget_exclusions"] = budget_cases
    checks["dense_budget_runtime"] = extreme.report()
    return checks


# Actual DLL observations on the exact generators below; populated only after
# running this pinned DLL. Integer pixel stages also have independent controls.
EXPECTED_SCALARS = {
    "gain-bands-103x52-96": 13,
    "gain-black-103x52-96": 9,
    "gain-checker-103x52-96": 11,
    "gain-cutoff-103x52-96": 9,
    "gain-levels-103x52-96": 11,
    "gain-mid-103x52-96": 9,
    "gain-noise-103x52--2147483648": 30,
    "gain-noise-103x52-0": 30,
    "gain-noise-103x52-160": 11,
    "gain-noise-103x52-2147483647": 30,
    "gain-noise-103x52-255": 0,
    "gain-noise-103x52-32": 26,
    "gain-noise-103x52-96": 18,
    "gain-noise-176x88-96": 18,
    "gain-ramp-103x52-96": 18,
    "gain-spike-103x52-96": 9,
    "gain-white-103x52-96": 9,
    "otsu-bands-103x52": 64,
    "otsu-black-103x52": 0,
    "otsu-checker-103x52": 30,
    "otsu-cutoff-103x52": 0,
    "otsu-levels-103x52": 40,
    "otsu-linear-bands-103x52": 128,
    "otsu-mid-103x52": 0,
    "otsu-noise-103x52": 119,
    "otsu-noise-176x88": 118,
    "otsu-ramp-103x52": 119,
    "otsu-spike-103x52": 0,
    "otsu-white-103x52": 0,
}
EXPECTED_CONTRAST = {
    "contrast-bands-103x52-96": "25e9011a59a27b6ceaf3629db539a1925a8da1c309211d009316e4e95f70a91b",
    "contrast-black-103x52-96": "6565711da75829e04e2874e8500b17586b22f36cd66e9afd8b01c7ccaf9f818d",
    "contrast-checker-103x52-96": "ccc403cc9055c1927a8a094e5c198d6cb88250df2382fabe33e8964011263828",
    "contrast-cutoff-103x52-96": "1c2c81672d15aa9b2bbc888dc73a45220612302bf5c87fc32426477d26d70c58",
    "contrast-levels-103x52-96": "d1f5370a53a76da9a93bab677bc5cd0806b18b55cba7f2974166db62e154d69b",
    "contrast-mid-103x52-96": "802bbabe8c743789991e8d4d0995d66dc3bf27bb1634b2fcc5749770532aaf38",
    "contrast-noise-103x52--2147483648": "4bcbdb74c4741f8585eb72061e970fce6bb01f68beffacffeda4d10f0cc74cce",
    "contrast-noise-103x52-0": "4bcbdb74c4741f8585eb72061e970fce6bb01f68beffacffeda4d10f0cc74cce",
    "contrast-noise-103x52-160": "10831d859a319c09e4b7e4d31d06a350428a51c7691395f234b924f41efda64d",
    "contrast-noise-103x52-2147483647": "4bcbdb74c4741f8585eb72061e970fce6bb01f68beffacffeda4d10f0cc74cce",
    "contrast-noise-103x52-255": "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72",
    "contrast-noise-103x52-32": "2ed7c74b91bc2847ba9eafe16b850dec68a242df7d9a42adb3038cd456a35a24",
    "contrast-noise-103x52-96": "0ac195b342c9470c044a47de23db1e59c9e4fd73bdf8d0618f5b521855d7dbbe",
    "contrast-noise-176x88-96": "acadf56764202d9b7474f9fafa8189a51eed96188a4dd2a3f3c0d8df1487ba12",
    "contrast-ramp-103x52-96": "b69e93805ad3ac5c720bc99b799fd6ec8d70f1b4478e47071a429df1cc165df0",
    "contrast-spike-103x52-96": "daab1716ea6a02b5758d8524083fa5e94c6c32fdca980163b8f15252af97fef8",
    "contrast-white-103x52-96": "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72",
}


def fixtures():
    kinds = ("black", "white", "mid", "ramp", "levels", "checker", "noise", "cutoff", "bands", "spike")
    defaults = {"add_offset": 17, "contrast_gain": 16, "otsu": None, "gain": 96, "contrast": 96}
    result = []

    def add(stage, kind, width=103, height=52, control=None):
        suffix = "" if control is None else f"-{control}"
        result.append(dict(name=f"{stage}-{kind}-{width}x{height}{suffix}", stage=stage,
                           kind=kind, width=width, height=height, control=control))

    for stage, control in defaults.items():
        for kind in kinds:
            add(stage, kind, control=control)
        add(stage, "noise", 176, 88, control)
    for control in (-129, -1, 0, 255, -(1 << 31), (1 << 31) - 1):
        add("add_offset", "noise", control=control)
    for control in (-16, 0, 1, 8, 17, 32, -(1 << 31), (1 << 31) - 1):
        add("contrast_gain", "noise", control=control)
    for stage in ("gain", "contrast"):
        for control in (0, 32, 160, 255, -(1 << 31), (1 << 31) - 1):
            add(stage, "noise", control=control)
    for stage in ("sum", "mean"):
        for kind in kinds:
            add(stage, kind, control=0)
    for kind in kinds:
        for flag in (0, 1):
            add("invert", kind, control=flag)
    for flag in (-1, -(1 << 31), (1 << 31) - 1):
        add("invert", "noise", control=flag)
    # Unlike bands (x%6, reset each row), this balances the first four bins.
    add("otsu", "linear-bands")
    return result


CORNER_KINDS = ("noise", "black", "mid", "flat244", "flat245", "white", "spike", "levels",
                "checker", "bands", "ramp", "corner-contrast")


def corner_fixtures():
    """Optional pure 7a34 coverage, deliberately limited to native 103x52."""
    return [dict(name=f"normalize_corners-{kind}-103x52-{flag}", stage="normalize_corners",
                 kind=kind, width=103, height=52, control=flag)
            for kind in CORNER_KINDS for flag in (0, 1, -1, -(1 << 31))]


def corner_stage_fixtures():
    return [dict(name=f"{stage}-{kind}-103x52", stage=stage, kind=kind,
                 width=103, height=52, control=None)
            for stage in ("area_resample", "corner_scores") for kind in CORNER_KINDS]


# Actual 5910 and 5910 -> 14e80 observations, not native-port predictions.
EXPECTED_RESAMPLE = {
    "bands": "8557fe73ccc9c80c9565c79f10387d8f94b52e1fab6eecffcf84c16320a9ec5a",
    "black": "59ec91dcb7dc65b5f928091cb0e25c26729a0a4453ebe7d8244fc1ceae7d9712",
    "checker": "edc55fd5c366dc3111e9b1d38dcb9ff855cd5e1a0c424261f7ea67e8015a740b",
    "corner-contrast": "c28648431d0e73d0171cdfba17b53747ae4041e64305e6062af5b3952b5a0506",
    "flat244": "1cc84e6f6fe5857111d3a4d1ec594fc293b33e9f6e02a136db693508aa7303bc",
    "flat245": "20b4ad35a5a9ae1ceba924b040133064754dc9d427d44e459f39d8d6a240aed5",
    "levels": "41e54353a89e9f0b83ff000d4e64c5d9e65e0002b5d2f5179fa5b0b0c9561483",
    "mid": "c7513486edf1912006b0fc766a6301e87629115daa0c9f516e12dd05ed535542",
    "noise": "48f681a9213717d5f573991e26f0ec1636b393928e712d7423896bef35fc7399",
    "ramp": "a11dd8f21570170eca450382cbf46a7093c99800b5bd6ed67c6d2659c2159413",
    "spike": "584bbbf87909459f287242538a12d8235d1804b35328a89017e3af0f41fa5bde",
    "white": "251941c68a174d6106ddc3799a65356749e7aea97645c2788b7dadff643c4f71",
}
EXPECTED_CORNER_SCORES = {
    "bands": ((255, 255, 255, 255), 256, "8a752761468c98b59275ee9b6b95cce7444997471708bc8ad64ab95b2925fa41"),
    "black": ((0, 0, 0, 0), 0, "59ec91dcb7dc65b5f928091cb0e25c26729a0a4453ebe7d8244fc1ceae7d9712"),
    "checker": ((98, 116, 94, 112), 256, "8439cf2ce3c149c44ee67153da61cf7a0ce43242ae555c0c0553bfcfecb7f7ed"),
    "corner-contrast": ((230, 218, 230, 227), 256, "798244adb7c6eba1426cbba9b555940777e7fc689a6105e022951c9002559c46"),
    "flat244": ((0, 0, 0, 0), 0, "0de94f21bfb980aaca91602d5b1dc3524e7be07a85468305fb192fa3ee94c16d"),
    "flat245": ((245, 245, 245, 245), 0, "20b4ad35a5a9ae1ceba924b040133064754dc9d427d44e459f39d8d6a240aed5"),
    "levels": ((0, 0, 0, 0), 0, "2c75bc5f287a4b09cb16b067d5f357d433673cb3dd75f3367b5178ee8105cf59"),
    "mid": ((0, 0, 0, 0), 0, "3e6b320439ca899a43d6d2a2bf1b157a112459b8181b551f8615de7f554ebdbd"),
    "noise": ((3, 31, 17, 17), 0, "00a84f17d01ec4f450e4fc05b8c53f01df10641ab7a123220a02ab4a07ce58e0"),
    "ramp": ((0, 0, 0, 0), 6, "77ed974642eb0fe972202e2d6a877846c78e235c5d802c3d7e9ccb5ebb3d6720"),
    "spike": ((255, 255, 255, 255), 0, "584bbbf87909459f287242538a12d8235d1804b35328a89017e3af0f41fa5bde"),
    "white": ((255, 255, 255, 255), 0, "251941c68a174d6106ddc3799a65356749e7aea97645c2788b7dadff643c4f71"),
}


# Actual pure 7a34 (u32 offset, image digest) observations, never inferred from C.
EXPECTED_CORNERS = {
    "bands-nonzero": (0, "35ea366013bee769319a4ae6200b2ff12e7bca62988fecf67fbcabb160e9021d"),
    "bands-zero": (0, "35ea366013bee769319a4ae6200b2ff12e7bca62988fecf67fbcabb160e9021d"),
    "black-nonzero": (0, "bd2386946403b82cd740767b15507502a27a7d5b4c86440a5af0966c71ad8a38"),
    "black-zero": (255, "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72"),
    "checker-nonzero": (0, "3042cc75f1fe03ea35bf1b8777bc6283d381d4c24a14785f822b5ad7479d40b2"),
    "checker-zero": (0, "3042cc75f1fe03ea35bf1b8777bc6283d381d4c24a14785f822b5ad7479d40b2"),
    "corner-contrast-nonzero": (0, "a306c83cd030ec252851f42d02c611a3e68772c7c127b75480d676c57356daaa"),
    "corner-contrast-zero": (0, "a306c83cd030ec252851f42d02c611a3e68772c7c127b75480d676c57356daaa"),
    "flat244-nonzero": (244, "bd2386946403b82cd740767b15507502a27a7d5b4c86440a5af0966c71ad8a38"),
    "flat244-zero": (11, "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72"),
    "flat245-nonzero": (0, "b6ca603188000ffbad5ff7fa6d29f706410242e470f06fc8a37ea6b84250c72e"),
    "flat245-zero": (0, "b6ca603188000ffbad5ff7fa6d29f706410242e470f06fc8a37ea6b84250c72e"),
    "levels-nonzero": (110, "2dc2017f2d1772053c1337a6394d4b2515cb658f2e1e21d68f362a876dde4b77"),
    "levels-zero": (145, "bf19dc02a7d155d104ee4935b496911cc859b3d86700a017ed4d7bd7ee036a0a"),
    "mid-nonzero": (128, "bd2386946403b82cd740767b15507502a27a7d5b4c86440a5af0966c71ad8a38"),
    "mid-zero": (127, "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72"),
    "noise-nonzero": (122, "e2b03c9c9798615af3ca7a2b394f653ba43dd28943e4df73709ceaded5995762"),
    "noise-zero": (133, "15611813c1dbe69bf75533fc67694d801563bf06ccac5b9ebffba0dc57b7a790"),
    "ramp-nonzero": (72, "b9d5633809ddc99329809e19a521c623ad0776e2ed605769cf8f56d2eaf45177"),
    "ramp-zero": (183, "bbb9966956e783cabc7bf6bb12996ed36abe7826c808489848191a2b245d202c"),
    "spike-nonzero": (0, "922d24e1173b9e9b242feb0c544a6c9e8d9ad91ae54ccceee8812c5f62f416f2"),
    "spike-zero": (0, "922d24e1173b9e9b242feb0c544a6c9e8d9ad91ae54ccceee8812c5f62f416f2"),
    "white-nonzero": (0, "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72"),
    "white-zero": (0, "0c8432fd4e184e6faa571feb05ad0ecd1bfccb3ae73f3cb1a43693d7a2f3fa72"),
}


# DLL-only recorded repair observations. The digest covers input image/logical
# mask, algorithm scalar, and all output image/logical-mask bytes. Padding is
# independently checked unchanged. Equal pad variants are deduplicated only
# after actually executing each 0/1/2/255 fixture; unequal variants stay keyed.
# 592 actual DLL fixtures, 148 keys; only pad-gate has unequal pad variants.
EXPECTED_REPAIR = {
    'repair_direction-all-255-noise-103x52-51x26': 'fdac8503732ef8a8fd3d0621920f2cd552339f6d1401741b1feec24e33bc363b',
    'repair_direction-all-one-noise-103x52-51x26': '0d172c37ee865a1385c3c3d657dbdffc4ac42dfdee7b065123e8112ecb42a086',
    'repair_direction-all-two-noise-103x52-51x26': 'dd602572c099b98a17d5917536c0e1a23a5af573f14abc86ef043d831f6817dc',
    'repair_direction-center-one-103x52-51x26': 'aa788323944bb84694f0143f098efe540ac588939802f1a702e558c7fe275e3a',
    'repair_direction-clear-black-103x52-51x26': '07f2cd892be1f5a725558418aa2c44d900493d9aebc6a15a3c30be945bc117e1',
    'repair_direction-clear-ramp-103x52-51x26': '5a418e70525d1de6c261720893c872c3b66f60648b82223895eab8aa991abaea',
    'repair_direction-edges-103x52-0x0': 'a63434215590b68c740a9735b27399b50ec638239e6a9deb44ffefaa47d92aeb',
    'repair_direction-nonbool-103x52-102x51': 'f424fd3a7e0e5a357914b52e166dddb7d46c7e47b7d836a439a1586309a30aa4',
    'repair_direction-nonbool-noise-103x52-51x26': 'e07dd2bc2e245543c4bbafeb0cc05c768bd1750514d2c4f5b3e44f52f452f267',
    'repair_direction-packed-nowrap-noise-103x52-51x26': '688bc40a05466ed65e1f88e9ead60de4a3b9a7675ed883f48d9e9c320ab496f8',
    'repair_direction-packed-wrap-noise-103x52-51x26': 'ad56bf2cbf0c33ea8793119d8229def3a0a54849a99461f3d5b0139770567aad',
    'repair_direction-pad-gate-noise-103x52-102x51': {
        0: 'f7dfbad27ea68fd233fe45a17f7dd764117ad0eade36e65d347b11874f96e60f',
        1: '021956729b58359b88c5b1e991bb627fd050aae4370e34821d6b2a86174ee5d5',
        2: '021956729b58359b88c5b1e991bb627fd050aae4370e34821d6b2a86174ee5d5',
        255: '021956729b58359b88c5b1e991bb627fd050aae4370e34821d6b2a86174ee5d5',
    },
    'repair_direction-row-seam-levels-103x52-0x26': 'd3ff50b4fecc229d94cd5f6d7210bd7462abe2fae747fd94c130a611f8a26fae',
    'repair_interpolate-all-255-noise-103x52-51x26-bin0': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin1': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin2': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin3': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin4': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin5': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin6': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-255-noise-103x52-51x26-bin7': '0e589ff242da5ed89d995d242f3397743556b4d22e019529f507e91bfdbffbc4',
    'repair_interpolate-all-one-noise-103x52-51x26-bin0': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin1': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin2': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin3': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin4': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin5': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin6': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-one-noise-103x52-51x26-bin7': 'fa678f68f010751bf9d74ba2787010300d4ee0e58ce82fa4af5d0409f7d733fd',
    'repair_interpolate-all-two-noise-103x52-51x26-bin0': 'e0a6bb8a32924a13a02ec80fef7f4831c34dbfe41e81bf37f66ea39f1541afd0',
    'repair_interpolate-all-two-noise-103x52-51x26-bin1': '65a89592d0214cb5678fe27d3283b2d211a6d2d196f645331d31a3c200f93501',
    'repair_interpolate-all-two-noise-103x52-51x26-bin2': '9344f295ab947ac705adf33f89cefcfdcf53aa43ae92e046988c3c65b561bce0',
    'repair_interpolate-all-two-noise-103x52-51x26-bin3': 'a9c390747520257bcb4709a119ea326953cc302aad363784922038cdf0cb072a',
    'repair_interpolate-all-two-noise-103x52-51x26-bin4': '18d620ea03273fd3218f5c2ac91518403a74789bb8f80d621e01087063adc7b7',
    'repair_interpolate-all-two-noise-103x52-51x26-bin5': 'd6ec8d35133e833e269198cc5e4edc57e30452c35d5252fdf5d02932d8de83c5',
    'repair_interpolate-all-two-noise-103x52-51x26-bin6': '465ac6ba622a2867db3b921a59a05361362c52f18130f97a26b3b61cdd21720e',
    'repair_interpolate-all-two-noise-103x52-51x26-bin7': '936e00e8b3237c476c057e84b3f25f89f5454f3f60059efd2116b5c1f4468671',
    'repair_interpolate-center-one-103x52-51x26-bin0': 'eb779c48c6ca5aa916d062cee5c85f59e89ccde198ad37beefb9c86404e586e9',
    'repair_interpolate-center-one-103x52-51x26-bin1': '108ca7af88cf52baec05d1952ab11c246d8c333ebfeaf368cc68c8779dac228c',
    'repair_interpolate-center-one-103x52-51x26-bin2': 'c3d5804ee9880b02b7bbffdd627e4313cc3fb7df22a52b9d67c81c47a62df957',
    'repair_interpolate-center-one-103x52-51x26-bin3': '89cda1031259eaf6a98c6721cfecf3e3718cd0d173cdbf9b3e93caf7477ed35e',
    'repair_interpolate-center-one-103x52-51x26-bin4': '2251947770b7c61c46391fdba4690c355bb9dd139d23173b91c8a9b36c21cd06',
    'repair_interpolate-center-one-103x52-51x26-bin5': '78d6da5694013e7e0c2d7fbd01b88021f146a51beec69d5614f3c7b43af86f99',
    'repair_interpolate-center-one-103x52-51x26-bin6': '518d6445cc9cab2b2b7ffa131f305e3cb8425b7fdb624b590d1d9f9e3ac137c2',
    'repair_interpolate-center-one-103x52-51x26-bin7': '4950638efe6b06e94e86ee55bf0fb2a2bc5332694cb25a788ff84b6f89f7ca7f',
    'repair_interpolate-center-only-noise-103x52-51x26-bin0': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin1': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin2': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin3': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin4': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin5': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin6': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-center-only-noise-103x52-51x26-bin7': '89e25f0cc194c807b3cc561e7d4169c2e6692d2a4d7e542b0496a41b7c875c37',
    'repair_interpolate-edges-103x52-0x0-bin0': '8243be115d06bb12d8a28556e7a4880dddc9e5d6cfa201b46be065f7800e6d4a',
    'repair_interpolate-edges-103x52-0x0-bin1': '8243be115d06bb12d8a28556e7a4880dddc9e5d6cfa201b46be065f7800e6d4a',
    'repair_interpolate-edges-103x52-0x0-bin2': '7dd89a8481bb00548fb70ca01b3a0e424f824c82c41b817f9e2de932c602fd20',
    'repair_interpolate-edges-103x52-0x0-bin3': 'efe66ec29e39104ea0e5809745793cf155e876c8e2c78ff852805343554be7f1',
    'repair_interpolate-edges-103x52-0x0-bin4': 'efe66ec29e39104ea0e5809745793cf155e876c8e2c78ff852805343554be7f1',
    'repair_interpolate-edges-103x52-0x0-bin5': 'efe66ec29e39104ea0e5809745793cf155e876c8e2c78ff852805343554be7f1',
    'repair_interpolate-edges-103x52-0x0-bin6': '7dd89a8481bb00548fb70ca01b3a0e424f824c82c41b817f9e2de932c602fd20',
    'repair_interpolate-edges-103x52-0x0-bin7': '8243be115d06bb12d8a28556e7a4880dddc9e5d6cfa201b46be065f7800e6d4a',
    'repair_interpolate-edges-noise-103x52-0x51-bin0': '1c212edd8381dc0a427ceee6bd0046c7dec4bffbca120092843e50a2aed59ba4',
    'repair_interpolate-edges-noise-103x52-0x51-bin1': '1c212edd8381dc0a427ceee6bd0046c7dec4bffbca120092843e50a2aed59ba4',
    'repair_interpolate-edges-noise-103x52-0x51-bin2': 'b8d542cbbbb24325691bb5aaf6557f6a18a576eb61be29be624ce79988c6802d',
    'repair_interpolate-edges-noise-103x52-0x51-bin3': '2d9792230554608dafcbc4a3517c725c1c0399e091e05e938c88d7ff56c43d57',
    'repair_interpolate-edges-noise-103x52-0x51-bin4': '2d9792230554608dafcbc4a3517c725c1c0399e091e05e938c88d7ff56c43d57',
    'repair_interpolate-edges-noise-103x52-0x51-bin5': 'eb6f2a138c25314cef24a07d0d45186fa9b369ecd40e0440bcf4e2c2e33e42c6',
    'repair_interpolate-edges-noise-103x52-0x51-bin6': '90acec10e41df04f4818f618506ce3e28756aa7ed72c08fe645cb844d3205563',
    'repair_interpolate-edges-noise-103x52-0x51-bin7': '0998fcc4f7e3bf39b7be937e78b00a2ae120d8fcf386d6a8d48aa04bfaa89919',
    'repair_interpolate-edges-noise-103x52-102x0-bin0': 'b8d542cbbbb24325691bb5aaf6557f6a18a576eb61be29be624ce79988c6802d',
    'repair_interpolate-edges-noise-103x52-102x0-bin1': '3ecf62bfdfdbb797dd194cf69e1e0b49a9f888a869b6599b33b24be3267d18c0',
    'repair_interpolate-edges-noise-103x52-102x0-bin2': '3ecf62bfdfdbb797dd194cf69e1e0b49a9f888a869b6599b33b24be3267d18c0',
    'repair_interpolate-edges-noise-103x52-102x0-bin3': '3ecf62bfdfdbb797dd194cf69e1e0b49a9f888a869b6599b33b24be3267d18c0',
    'repair_interpolate-edges-noise-103x52-102x0-bin4': 'b8d542cbbbb24325691bb5aaf6557f6a18a576eb61be29be624ce79988c6802d',
    'repair_interpolate-edges-noise-103x52-102x0-bin5': '2270e6f998c3a4e96b340c5ee19e37965fdc3530734d4dca9955a01ca2c9d37f',
    'repair_interpolate-edges-noise-103x52-102x0-bin6': '2270e6f998c3a4e96b340c5ee19e37965fdc3530734d4dca9955a01ca2c9d37f',
    'repair_interpolate-edges-noise-103x52-102x0-bin7': '2270e6f998c3a4e96b340c5ee19e37965fdc3530734d4dca9955a01ca2c9d37f',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin0': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin1': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin2': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin3': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin4': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin5': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin6': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-last-column-only-noise-103x52-101x26-bin7': 'dfd2de1fe709c8c6952f01c046d8cc080cddfbae70138b5d759202c0c20ac814',
    'repair_interpolate-nonbool-103x52-102x51-bin0': '2189d61e545a198cde2b67176febec43c64859e77f6aa976d389d7ae7d67da07',
    'repair_interpolate-nonbool-103x52-102x51-bin1': '549bf052bba13e55fb147e2eeb90053f2c965057cf0db9b284245c0e911dfd43',
    'repair_interpolate-nonbool-103x52-102x51-bin2': 'a87d1bc8c7540a7b525f5fcf9655cbf1500fbecf81077730b022f8802ab399ee',
    'repair_interpolate-nonbool-103x52-102x51-bin3': 'a87d1bc8c7540a7b525f5fcf9655cbf1500fbecf81077730b022f8802ab399ee',
    'repair_interpolate-nonbool-103x52-102x51-bin4': 'bb5ccfeffdaa90f0250ad894aa1cfbe8a785e87850b2b0c43354e3e625442436',
    'repair_interpolate-nonbool-103x52-102x51-bin5': 'bb5ccfeffdaa90f0250ad894aa1cfbe8a785e87850b2b0c43354e3e625442436',
    'repair_interpolate-nonbool-103x52-102x51-bin6': 'bb5ccfeffdaa90f0250ad894aa1cfbe8a785e87850b2b0c43354e3e625442436',
    'repair_interpolate-nonbool-103x52-102x51-bin7': '2189d61e545a198cde2b67176febec43c64859e77f6aa976d389d7ae7d67da07',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin0': '8062fa496d8f2199c1ee76834a593a31d0447612440e97f39c09dca5535bb6df',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin1': '236ed87ac92f878db324cb1166e0ec705180296e7981ae59609f28a268c6c038',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin2': '6c6e3b5f7ed576e5eea76c525b76bb6233e745e725909e073e5e9d9039143f12',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin3': 'be78e1a38778daa0dca90c16f10450b9d76c3b0e8f05aa675b95a28e7d23a3ff',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin4': '9717dc47b6a2d3a091c658728cd099639f694679d1794a455e3d690979c39c6a',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin5': '8678df4dd042d836a6a2c4c92bf0c419539b4608112571525c43192f490850a8',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin6': 'd3224e69978bb08e3af3266a8c6507d91259eded2aa452bde079622bf2c07382',
    'repair_interpolate-nonbool-noise-103x52-51x26-bin7': '5e1cd8b481591439ef3f071c9f10e4eb35fcfc8ca407ea5e75de4b5cb7036bd8',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin0': '79d1b7c2720437fea4dcfcc62f498030089810d58809cda0586a8c6d736d350e',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin1': 'e68ae29794967544f76bb2c25c830c10c3026fbe56b967edea838eeffa8a5fef',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin2': 'e68ae29794967544f76bb2c25c830c10c3026fbe56b967edea838eeffa8a5fef',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin3': '22f614949dc664cafbf682cf6ee44a1c23c72e3e00d3d5fec6e2b7a183aed2f9',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin4': '087278bb044329e10ed9be2e1e9dc681cc8d826d887ce9131e95f2db29e72285',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin5': '7083aa24b9511cde6bc117eb64c92dd805abfe3ae0a12201b7b17cbf7af4bc72',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin6': '7d84140d15bdaeff7965df15ec1755855738005ff9d9b92c541256844b0a638e',
    'repair_interpolate-row-seam-linear-bands-103x52-0x26-bin7': '7d84140d15bdaeff7965df15ec1755855738005ff9d9b92c541256844b0a638e',
    'repair_interpolate-two-source-noise-103x52-51x26-bin0': '6f67ad4860201898eeb64ee0d04a2d37da9822145d2a9b1d02aaed23eebc4f38',
    'repair_interpolate-two-source-noise-103x52-51x26-bin1': '6f67ad4860201898eeb64ee0d04a2d37da9822145d2a9b1d02aaed23eebc4f38',
    'repair_interpolate-two-source-noise-103x52-51x26-bin2': '1942d3b06b84effef5766f40007a0cd93ad6c8646f7628de3f6b4fb3795b955a',
    'repair_interpolate-two-source-noise-103x52-51x26-bin3': '1942d3b06b84effef5766f40007a0cd93ad6c8646f7628de3f6b4fb3795b955a',
    'repair_interpolate-two-source-noise-103x52-51x26-bin4': '1942d3b06b84effef5766f40007a0cd93ad6c8646f7628de3f6b4fb3795b955a',
    'repair_interpolate-two-source-noise-103x52-51x26-bin5': '1942d3b06b84effef5766f40007a0cd93ad6c8646f7628de3f6b4fb3795b955a',
    'repair_interpolate-two-source-noise-103x52-51x26-bin6': '1942d3b06b84effef5766f40007a0cd93ad6c8646f7628de3f6b4fb3795b955a',
    'repair_interpolate-two-source-noise-103x52-51x26-bin7': '6f67ad4860201898eeb64ee0d04a2d37da9822145d2a9b1d02aaed23eebc4f38',
    'repair_pixels-adjacent-103x52-r0': '980a75ab7d7c153778695e3248ec31124f525f3a6e2bc1ca38d33ea72a0b92b8',
    'repair_pixels-adjacent-103x52-r1': '8841a51e12281eab903916e7c9e692e0f0e9ad4ce2e92a21191a2824ba527251',
    'repair_pixels-adjacent-103x52-r2': '8841a51e12281eab903916e7c9e692e0f0e9ad4ce2e92a21191a2824ba527251',
    'repair_pixels-all-one-103x52-r0': '84702c82fefad244b73cd738f3c1d84b7bf532913b40d0ff6a45e939243e1e25',
    'repair_pixels-all-two-103x52-r0': '79bbabb709966941fef60ee89d2d1145a635871be1efdefa54a6587f7621e605',
    'repair_pixels-all-two-103x52-r1': '79bbabb709966941fef60ee89d2d1145a635871be1efdefa54a6587f7621e605',
    'repair_pixels-all-two-103x52-r2': '79bbabb709966941fef60ee89d2d1145a635871be1efdefa54a6587f7621e605',
    'repair_pixels-center-one-103x52-r0': '0e0112cdaae09f59e3a5988091990bb244654e1b6a6e84bc624203a2210eec7b',
    'repair_pixels-center-one-103x52-r1': '800f9c288105b25337bc1d02a90c6ac8a0b78ba03b7ac4e6410cf32bd9de7f8d',
    'repair_pixels-center-one-103x52-r2': '800f9c288105b25337bc1d02a90c6ac8a0b78ba03b7ac4e6410cf32bd9de7f8d',
    'repair_pixels-center-two-103x52-r0': '88504a48172dbc810f0dda56f69b6f4d80cbd313cb20f925c8499faa38ae3e80',
    'repair_pixels-center-two-103x52-r1': '88504a48172dbc810f0dda56f69b6f4d80cbd313cb20f925c8499faa38ae3e80',
    'repair_pixels-center-two-103x52-r2': '88504a48172dbc810f0dda56f69b6f4d80cbd313cb20f925c8499faa38ae3e80',
    'repair_pixels-clear-103x52-r0': '3ac7ab151808315e193378893061b56d0c960740dde0c1c26ee2c66a3220ca24',
    'repair_pixels-clear-103x52-r1': '3ac7ab151808315e193378893061b56d0c960740dde0c1c26ee2c66a3220ca24',
    'repair_pixels-clear-103x52-r2': '3ac7ab151808315e193378893061b56d0c960740dde0c1c26ee2c66a3220ca24',
    'repair_pixels-cluster-103x52-r0': '14d35bf7ed42a8d0685a534b0c6dd96074d3d42918d08490946ff20a149de3fb',
    'repair_pixels-cluster-103x52-r1': '63965abc08816a4aedfc86aa1c5964b6f5e8e395d01eeff76f23cdc334408fa1',
    'repair_pixels-cluster-103x52-r2': '63965abc08816a4aedfc86aa1c5964b6f5e8e395d01eeff76f23cdc334408fa1',
    'repair_pixels-edges-103x52-r0': '650fd4f2b1ad092a4476626113cb0db3c5c6f503bb9d02bd485e6470c103f66f',
    'repair_pixels-edges-103x52-r1': 'fa4ce6727792645ef833a1cc04c50aecc129412b55e87be6030a0d0afe718ad5',
    'repair_pixels-edges-103x52-r2': 'fa4ce6727792645ef833a1cc04c50aecc129412b55e87be6030a0d0afe718ad5',
    'repair_pixels-nonbool-103x52-r0': 'b4cb3e351c24f394b0041b3e4d746d7f21c035de144104e5cd52d2cfa4fd0f62',
    'repair_pixels-nonbool-103x52-r1': 'a0509b2a0f1aa3dad3a01dbc007217c1bcaad5079c9f8f7246d7434ce0619a34',
    'repair_pixels-nonbool-103x52-r2': 'a0509b2a0f1aa3dad3a01dbc007217c1bcaad5079c9f8f7246d7434ce0619a34',
    'repair_pixels-one-two-103x52-r0': '8deb430be45440122363585e8c8d5d369bbce31c9034905572c5f01b416a37c2',
    'repair_pixels-one-two-103x52-r1': '24fb0ae480df79f5c594a5c5511a24cb1cf0f6160ba7cd2a47f41c38196332a1',
    'repair_pixels-one-two-103x52-r2': '24fb0ae480df79f5c594a5c5511a24cb1cf0f6160ba7cd2a47f41c38196332a1',
    'repair_pixels-row-seam-103x52-r0': '76b1129e27b9fe84a4422e28c1a4bbbf827d05ac83cf7cb3949e65ad589ea3c2',
    'repair_pixels-row-seam-103x52-r1': 'd23352e797e0781e6b60830a26417c485e1fb618fc63425a4d1727f4df9957a5',
    'repair_pixels-row-seam-103x52-r2': 'd23352e797e0781e6b60830a26417c485e1fb618fc63425a4d1727f4df9957a5',
}


def repair_golden_key(fixture):
    return fixture["name"].replace(f"-pad{fixture['pad']}", "", 1)


def repair_golden_digest(fixture, record, image, mask):
    raw = synthetic_image(fixture["kind"], 103, 52)
    logical = repair_mask(fixture["mask_kind"])
    return canonical_digest((digest(raw), digest(logical), record["value"], digest(image), digest(mask[:-1])))


def signed32(value):
    return ((value + (1 << 31)) & 0xFFFFFFFF) - (1 << 31)


def pixel_control(stage, image, control):
    """Independent controls from the forwarded, verified integer semantics."""
    if stage == "invert":
        return bytes(value ^ 255 for value in image) if control == 0 else bytes(255 - min(255, 3 * value) for value in image)
    if stage == "add_offset":
        return bytes(min(255, max(0, signed32(value + control))) for value in image)
    if stage == "contrast_gain":
        result = bytearray()
        for value in image:
            numerator = signed32(control * (255 - value) + 8)
            quotient = abs(numerator) // 16
            if numerator < 0:
                quotient = -quotient
            result.append(min(255, max(0, 255 - quotient)))
        return bytes(result)
    return None


def validate_fixture(fixture, record, image, observe=False):
    stage, name = fixture["stage"], fixture["name"]
    raw = synthetic_image(fixture["kind"], fixture["width"], fixture["height"])
    expected = pixel_control(stage, raw, fixture["control"])
    if expected is not None and image != expected:
        raise OracleError(f"DLL {name} disagrees with independent integer pixel control")
    if stage in ("otsu", "gain", "sum", "mean") and image != raw:
        raise OracleError(f"DLL const-image stage modified its input: {name}")
    if stage in ("sum", "mean"):
        if (fixture["width"], fixture["height"], fixture["control"]) != (103, 52, 0):
            raise OracleError("Only verified fixed-dimension minimum-zero sum/mean calls are supported")
        total = sum(raw) & 0xFFFFFFFF
        expected_value = total if stage == "sum" else total // len(raw)
        if record["value"] != expected_value:
            raise OracleError(f"DLL minimum-zero {stage} differs from independent synthetic control: {name}")
        return
    if observe or expected is not None:
        return
    if stage in ("otsu", "gain"):
        if name not in EXPECTED_SCALARS:
            raise OracleError(f"No recorded scalar fixture {name}; --observe does not claim agreement")
        if record["value"] != EXPECTED_SCALARS[name]:
            raise OracleError(f"DLL scalar regression {name}: {record['value']} != {EXPECTED_SCALARS[name]}")
    elif stage == "area_resample":
        if fixture["kind"] not in EXPECTED_RESAMPLE or digest(image) != EXPECTED_RESAMPLE[fixture["kind"]]:
            raise OracleError(f"DLL fixed resample image regression or missing golden: {name}")
    elif stage == "corner_scores":
        actual = (tuple(record["corner_scores"]), record["model3_return"], digest(image))
        if fixture["kind"] not in EXPECTED_CORNER_SCORES or actual != EXPECTED_CORNER_SCORES[fixture["kind"]]:
            raise OracleError(f"DLL model3 corner-score/image regression or missing golden: {name}")
    elif stage == "normalize_corners":
        key = fixture["kind"] + ("-zero" if fixture["control"] == 0 else "-nonzero")
        if key not in EXPECTED_CORNERS:
            raise OracleError(f"No recorded pure corner fixture {name}; use explicit --observe for observations only")
        if (record["value"], digest(image)) != EXPECTED_CORNERS[key]:
            raise OracleError(f"DLL pure corner scalar/image regression {name}")
    elif stage == "contrast":
        if name not in EXPECTED_CONTRAST:
            raise OracleError(f"No recorded contrast fixture {name}; --observe does not claim agreement")
        if digest(image) != EXPECTED_CONTRAST[name]:
            raise OracleError(f"DLL image regression {name}")
    elif stage == "profile_quality":
        actual = (record["quality_result"]["quality"], record["quality_result"]["corner4"],
                  record["quality_result"]["corner8"], record["quality_result"]["mean"])
        if fixture["kind"] not in EXPECTED_QUALITY or actual != EXPECTED_QUALITY[fixture["kind"]]:
            raise OracleError(f"DLL pure AD80 quality regression or missing golden: {name}")
    elif stage == "finger_check":
        key = (fixture["kind"], fixture["control"])
        actual = (record["finger_result"]["ridge_bands"], record["finger_result"]["detect_percentage"])
        if key not in EXPECTED_FINGER_CHECK or actual != EXPECTED_FINGER_CHECK[key]:
            raise OracleError(f"DLL pure 154E8 finger_check regression or missing golden: {name}")
    else:
        raise OracleError(f"No regression control for {name}")


def validate_repair_fixture(fixture, record, image, mask, observe=False):
    validate_repair_spec(fixture)
    raw = synthetic_image(fixture["kind"], 103, 52)
    storage = explicit_mask_storage(repair_mask(fixture["mask_kind"]), fixture["pad"])
    if (len(image), len(mask)) != (REPAIR_PIXELS, REPAIR_PIXELS + 1) or mask[-1] != fixture["pad"]:
        raise OracleError("Repair did not preserve exact image/mask lengths and explicit padding")
    stage, value = fixture["stage"], record["value"]
    controls = ["exact_5356_image_and_5357_mask_storage", "explicit_padding_unchanged"]
    if stage == "repair_pixels":
        if type(value) is not int or not 0 <= value <= sum(byte & 1 for byte in storage[:-1]):
            raise OracleError("Repair remaining scalar is not the algorithm's bounded bad-pixel count")
        for index, (before, after) in enumerate(zip(storage[:-1], mask[:-1])):
            if not before & 1 or before == after:
                if before != after or raw[index] != image[index]:
                    raise OracleError("Repair changed a non-target or an unrepaired pixel/mask byte")
            elif after != 2:
                raise OracleError("Successful repair must write mask byte 2, not a boolean mask")
        if fixture["rounds"] == 0:
            if value != 0 or image != raw or mask != storage:
                raise OracleError("Zero-round repair must return 0 without changing image/mask/pad")
            controls.append("zero_round_noop_and_remaining_zero")
        elif value != sum(byte & 1 for byte in mask[:-1]):
            raise OracleError("Repair remaining scalar differs from final unrepaired mask&1 count")
        controls.append("only_mask_bit1_targets_change_and_success_mask_is_two")
    else:
        assert_repair_readonly(fixture["name"], raw, storage, image, mask)
        controls.append("readonly_image_and_entire_mask_including_pad")
        if stage == "repair_direction":
            if type(value) is not int or not (0 <= value <= 120 or value == 255):
                raise OracleError("Repair direction must be encoded 120-bin or no-direction 255")
            if fixture["mask_kind"] in ("all-one", "all-two", "all-255") and value != 255:
                raise OracleError("No eligible gradient must return algorithm code 255, not API success 0")
            if fixture["mask_kind"] == "clear" and fixture["kind"] == "black" and value != 30:
                raise OracleError("Eligible zero-gradient tensor must return encoded direction 30")
            observation = record["memory_observation"]
            if fixture["mask_kind"] == "packed-wrap":
                if not any(item["x"] == 51 and item["y"] == 26 and
                           item["masked_le32"] == [0x80000000, 0x80000000, 0]
                           for item in observation["rare_wrap_accepts"]):
                    raise OracleError("Rare nonzero ADD32 wrap acceptance was not observed at the real LFENCE")
                controls.append("readonly_lfence_nonzero_80000000_80000000_zero_wrap_accept")
            elif fixture["mask_kind"] == "packed-nowrap":
                if observation["rare_wrap_accept_count"] != 0:
                    raise OracleError("Non-wrapping packed-mask negative control reached rare wrap acceptance")
                controls.append("packed_nonwrap_has_no_nonzero_wrap_acceptance")
            controls.append("encoded_direction_not_degrees_or_api_status")
        else:
            if type(value) is not int or not -1 <= value <= 255:
                raise OracleError("Repair interpolation scalar must be byte value or no-source -1")
            if fixture["mask_kind"] in ("all-one", "all-255", "center-only", "last-column-only") and value != -1:
                raise OracleError("No eligible weighted source must return -1, not API success 0")
            controls.append("byte_value_or_no_source_minus_one_not_api_status")
    if not observe:
        expected = EXPECTED_REPAIR.get(repair_golden_key(fixture))
        if isinstance(expected, dict):
            expected = expected.get(fixture["pad"])
        if expected is None or repair_golden_digest(fixture, record, image, mask) != expected:
            raise OracleError(f"DLL repair regression or missing recorded golden: {fixture['name']}")
    return controls


def run_dll_repair_fixture(dll, fixture, observe=False):
    validate_repair_spec(fixture)
    stage = fixture["stage"]
    raw = synthetic_image(fixture["kind"], 103, 52)
    logical = repair_mask(fixture["mask_kind"])
    storage = explicit_mask_storage(logical, fixture["pad"])
    pixels, mask_pointer = dll.put_repair_inputs(raw, logical, fixture["pad"])
    if stage == "repair_pixels":
        arguments = (pixels, 103, 52, mask_pointer, fixture["rounds"])
    elif stage == "repair_direction":
        arguments = (pixels, mask_pointer, fixture["x"], fixture["y"], 103, 52, fixture["window"])
    else:
        # 5254's first two pointers are CURRENT ROW pointers, never row arrays
        # or 32-bit truncated bases. All five following arguments are i32.
        row = fixture["y"] * REPAIR_WIDTH
        arguments = (pixels + row, mask_pointer + row, 103, 52, fixture["x"], fixture["y"], fixture["bin"])
    before = dll.helper_counts.copy()
    with dll.repair_observation(stage, pixels, mask_pointer) as observation:
        value = dll.call(stage, *arguments)
        image, mask = dll.read_repair_inputs(pixels, mask_pointer)
    calls = dict(dll.helper_counts - before)
    if calls.get(stage) != 1:
        raise OracleError(f"Expected real repair pure stage was not reached once: {fixture['name']}")
    record = dict(value=value, **image_summary(image), **mask_summary(mask), input_unchanged=image == raw,
                  mask_input_unchanged=mask == storage, memory_observation=observation,
                  algorithm_scalar={"repair_pixels": "last_round_remaining",
                                    "repair_direction": "encoded_direction_code",
                                    "repair_interpolate": "interpolated_byte_or_minus_one"}[stage])
    record["control_fields"] = validate_repair_fixture(fixture, record, image, mask, observe)
    record.update(control_agreement=True, vendor_regression_validated=not observe)
    return record, image, mask, calls


def quality_fixtures():
    """18 fixed native-103x52 synthetic inputs for pure AD80 (144x80 mode 0)."""
    kinds = ("black", "white", "mid", "ramp", "levels", "checker", "noise", "cutoff",
             "bands", "spike", "linear-bands", "flat244", "flat245", "corner-contrast",
             "oblique", "hstripes", "dark-corners", "modular")
    return [dict(name=f"profile_quality-{kind}-103x52", stage="profile_quality",
                 kind=kind, width=103, height=52, control=None) for kind in kinds]


EXPECTED_QUALITY = {
    "black": (0, 0, 0, 0),
    "white": (0, 0, 0, 255),
    "mid": (0, 0, 0, 128),
    "ramp": (0, 3, 5, 127),
    "levels": (0, 2, 4, 110),
    "checker": (256, 4, 8, 125),
    "noise": (0, 1, 1, 128),
    "cutoff": (0, 0, 0, 239),
    "bands": (256, 4, 8, 152),
    "spike": (0, 0, 0, 254),
    "linear-bands": (256, 4, 8, 154),
    "flat244": (0, 0, 0, 244),
    "flat245": (0, 0, 0, 245),
    "corner-contrast": (256, 3, 7, 120),
    "oblique": (256, 4, 8, 112),
    "hstripes": (0, 4, 8, 119),
    "dark-corners": (0, 4, 4, 159),
    "modular": (109, 3, 4, 119),
}


def finger_check_fixtures():
    """36 fixed native-103x52 synthetic inputs for pure 154E8 (with and without pct)."""
    kinds = ("black", "white", "mid", "ramp", "levels", "checker", "noise", "cutoff",
             "bands", "spike", "linear-bands", "flat244", "flat245", "corner-contrast",
             "oblique", "hstripes", "dark-corners", "modular")
    return [dict(name=f"finger_check-{kind}-103x52-pct{pct}", stage="finger_check",
                 kind=kind, width=103, height=52, control=pct)
            for kind in kinds for pct in (1, 0)]


EXPECTED_FINGER_CHECK = {
    ("black", 1): (0, -2), ("black", 0): (0, 0),
    ("white", 1): (0, -2), ("white", 0): (0, 0),
    ("mid", 1): (0, -2), ("mid", 0): (0, 0),
    ("ramp", 1): (0, 77), ("ramp", 0): (0, 0),
    ("levels", 1): (0, 49), ("levels", 0): (0, 0),
    ("checker", 1): (12, 49), ("checker", 0): (12, 0),
    ("noise", 1): (12, 98), ("noise", 0): (12, 0),
    ("cutoff", 1): (0, -2), ("cutoff", 0): (0, 0),
    ("bands", 1): (6, 50), ("bands", 0): (6, 0),
    ("spike", 1): (0, -2), ("spike", 0): (0, 0),
    ("linear-bands", 1): (6, 50), ("linear-bands", 0): (6, 0),
    ("flat244", 1): (0, -2), ("flat244", 0): (0, 0),
    ("flat245", 1): (0, -2), ("flat245", 0): (0, 0),
    ("corner-contrast", 1): (0, 80), ("corner-contrast", 0): (0, 0),
    ("oblique", 1): (6, 90), ("oblique", 0): (6, 0),
    ("hstripes", 1): (6, 50), ("hstripes", 0): (6, 0),
    ("dark-corners", 1): (0, 25), ("dark-corners", 0): (0, 0),
    ("modular", 1): (8, 99), ("modular", 0): (8, 0),
}


def run_dll_fixture(dll, fixture, observe=False):
    stage = fixture["stage"]
    raw = synthetic_image(fixture["kind"], fixture["width"], fixture["height"])
    if stage == "profile_quality":
        if (fixture["width"], fixture["height"]) != (103, 52):
            raise OracleError("Fixed-size AD80 quality fixtures require native 103x52 input")
        observed = run_profile_quality(dll, raw, mean_optional=True)
        quality_result = dict(quality=observed["quality"], corner4=observed["corner4"],
                              corner8=observed["corner8"], mean=observed["mean_optional"])
        record = dict(value=observed["quality"], quality_result=quality_result,
                      **image_summary(raw), input_unchanged=True)
        validate_fixture(fixture, record, raw, observe)
        return record, raw, observed["helper_calls"]
    if stage == "finger_check":
        if (fixture["width"], fixture["height"]) != (103, 52) or fixture["control"] not in (0, 1):
            raise OracleError("Fixed-size 154E8 fixtures require native 103x52 input and pct 0/1")
        sentinel = 0x55555555
        pixels = dll.put(raw)
        pct_ptr = dll.put(struct.pack("<i", sentinel)) if fixture["control"] else 0
        before = dll.helper_counts.copy()
        bands = dll.call("finger_check", pixels, 103, 52, pct_ptr)
        dll._guards()
        pct = dll.read(pct_ptr, "i")[0] if pct_ptr else 0
        if bytes(dll.uc.mem_read(pixels, REPAIR_PIXELS)) != raw:
            raise OracleError("Pure 154E8 modified its readonly caller image")
        if not 0 <= bands <= 12 or (pct_ptr and pct == sentinel):
            raise OracleError("Pure 154E8 returned invalid bands or left pct unwritten")
        calls = dict(dll.helper_counts - before)
        if calls.get("finger_check") != 1:
            raise OracleError(f"Expected real 154E8 entry was not reached once: {fixture['name']}")
        finger_result = dict(ridge_bands=bands, detect_percentage=pct)
        record = dict(value=bands, finger_result=finger_result,
                      **image_summary(raw), input_unchanged=True)
        validate_fixture(fixture, record, raw, observe)
        return record, raw, calls
    middle = stage in ("area_resample", "corner_scores")
    if (middle or stage in ("normalize_corners", "invert")) and (fixture["width"], fixture["height"]) != (103, 52):
        raise OracleError("Fixed-size corner/invert fixtures require native 103x52 input")
    length = 160 * 80 if middle else len(raw)
    pixels = dll.put(raw + bytes(length - len(raw)))
    before = dll.helper_counts.copy()
    metadata = {}
    if middle:
        # These are two real allowlisted calls, not a replacement wrapper.
        dll.call("area_resample", pixels, 103, 52, 160, 80)
        expected_calls = {"area_resample": 1}
        metadata.update(output_width=160, output_height=80)
        if stage == "corner_scores":
            scaled = bytes(dll.uc.mem_read(pixels, length))
            model_return = dll.call("quality_model3", pixels, 160, 80, 0, 3)
            expected_calls["quality_model3"] = 1
            offsets = (0, 9, 40, 49)
            metadata.update(corner_scores=[dll.read(pixels + offset, "B")[0] for offset in offsets],
                            corner_score_offsets=list(offsets), model3_return=model_return,
                            model3_return_compared_to_native=False,
                            model3_buffer_unchanged=bytes(dll.uc.mem_read(pixels, length)) == scaled)
        value = None
    else:
        if stage == "invert":
            arguments = (pixels, fixture["control"])
        elif stage in ("sum", "mean"):
            arguments = (pixels, 103, 52, 103, 0)
        else:
            arguments = (pixels, fixture["width"], fixture["height"])
            if fixture["control"] is not None:
                arguments += (fixture["control"],)
        value = dll.call(stage, *arguments)
        expected_calls = {stage: 1}
    calls = dict(dll.helper_counts - before)
    if any(calls.get(name) != count for name, count in expected_calls.items()):
        raise OracleError(f"Expected real pure stage entries were not reached once: {fixture['name']}")
    image = bytes(dll.uc.mem_read(pixels, length))
    record = dict(value=value, **image_summary(image), input_unchanged=image == raw, **metadata)
    validate_fixture(fixture, record, image, observe)
    return record, image, calls


PROFILE_MODES = {"capture_selected": 1, "boot": 2}
PROFILE_BITS = {"minimum": 1, "mask_statistics": 2, "invert": 4, "corners": 8,
                "quality_input": 16, "contrast": 32, "repair": 64, "flip": 128}


def profile_fixtures():
    """24 core cases; rotate fill/pad instead of multiplying every host input."""
    result = []
    for mode in PROFILE_MODES:
        for background in (0, -(1 << 31)):
            for kind in ("noise", "mid", "bands"):
                for mask_kind in ("clear", "one-two"):
                    index = len(result)
                    fill, pad = (0, 128, 255)[index % 3], REPAIR_PADS[index % 4]
                    result.append(dict(name=f"profile-{mode}-{kind}-{mask_kind}-bg{background}-fill{fill}-pad{pad}",
                                       mode=mode, kind=kind, mask_kind=mask_kind, background_control=background,
                                       fill_mean=fill, repair_padding=pad))
    return result


def validate_profile_spec(fixture):
    if fixture.get("mode") not in PROFILE_MODES:
        raise OracleError("Profiles require an explicit CAPTURE_SELECTED or BOOT mode")
    for name in ("fill_mean", "repair_padding"):
        if type(fixture.get(name)) is not int or not 0 <= fixture[name] <= 255:
            raise OracleError(f"Profile requires an explicit u8 {name}")
    if type(fixture.get("background_control")) is not int or not -(1 << 31) <= fixture["background_control"] < 1 << 31:
        raise OracleError("Profile requires an explicit signed-i32 source-global gate projection")
    if fixture["repair_padding"] not in REPAIR_PADS:
        raise OracleError("Built-in profile padding must explicitly be 0/1/2/255")


def profile_minimum_reference(raw, calibration, mode, fill_mean):
    if (len(raw), len(calibration)) != (REPAIR_PIXELS, REPAIR_PIXELS):
        raise OracleError("Profile requires exact independent image[5356] and readonly cal_mask[5356]")
    statistics = dict(minimum=0, maximum=0, mean=0, valid_pixels=0)
    if mode == "capture_selected":
        good = [pixel for pixel, mask in zip(raw, calibration) if mask != 1]
        if not good:
            raise OracleError("Profile all-bad statistics are an explicit host-safe rejection; no vendor 7D04/#DE call")
        minimum = min(good)
        statistics = dict(minimum=minimum, maximum=max(good), mean=sum(good) // len(good), valid_pixels=len(good))
        filled = bytes((fill_mean + 1) & 255 if mask == 1 else pixel for pixel, mask in zip(raw, calibration))
        shifted = bytes((pixel - minimum) & 255 for pixel in filled)
    elif mode == "boot":
        minimum = min(raw)
        shifted = bytes((pixel - minimum) & 255 for pixel in raw)
    else:
        raise OracleError("Unknown explicit profile mode")
    return minimum, statistics, shifted


def profile_pair_prepass(calibration, padding):
    working = bytearray(explicit_mask_storage(calibration, padding))
    index = 0
    while index < REPAIR_PIXELS:
        if working[index] == 1:
            index += 1
            if working[index] != 1:
                working[index] = 1
        index += 1
    return bytes(working)


def run_profile_quality(dll, raw, mean_optional=False):
    """Execute only confirmed pure AD80; counters are observations, not C outputs."""
    if not isinstance(raw, bytes) or len(raw) != REPAIR_PIXELS or type(mean_optional) is not bool:
        raise OracleError("AD80 requires an explicit readonly native-103x52 image")
    sentinel = 0x55555555
    pixels = dll.put(raw)
    corner4, corner8 = (dll.put(struct.pack("<i", sentinel)) for _ in range(2))
    mean = dll.put(struct.pack("<i", sentinel)) if mean_optional else 0
    before = dll.helper_counts.copy()
    quality = dll.call("profile_quality", pixels, corner4, corner8, 0, mean)
    dll._guards()
    observed4, = dll.read(corner4, "i")
    observed8, = dll.read(corner8, "i")
    observed_mean = dll.read(mean, "i")[0] if mean else None
    if bytes(dll.uc.mem_read(pixels, REPAIR_PIXELS)) != raw:
        raise OracleError("Pure AD80 modified its readonly caller image")
    if not 0 <= quality <= 256 or observed4 == sentinel or observed8 == sentinel or observed_mean == sentinel:
        raise OracleError("AD80 returned an invalid quality or left a required i32 output unwritten")
    calls = dict(dll.helper_counts - before)
    if calls.get("profile_quality") != 1:
        raise OracleError("Expected real AD80 entry was not observed exactly once")
    return dict(quality=quality, corner4=observed4, corner8=observed8, mean_optional=observed_mean,
                input_sha256=digest(raw), input_unchanged=True, output_guards_unchanged=True,
                required_stage_result_source="pure-dll-AD80", c_quality_computed=False,
                pure_dll_top_level_calls=1, helper_calls=calls)


def run_profile_reference(dll_path, fixture, instruction_limit=20_000_000, timeout_ms=3000, quality_control=None):
    """Fresh bounded runner; hybrid static-D/pure-DLL/host-flip, never a wrapper call."""
    validate_profile_spec(fixture)
    raw = synthetic_image(fixture["kind"], 103, 52)
    calibration = repair_mask(fixture["mask_kind"])
    minimum, statistics, shifted = profile_minimum_reference(raw, calibration, fixture["mode"], fixture["fill_mean"])
    fields = dict(completed_stages=PROFILE_BITS["minimum"], minimum=minimum, statistics=statistics,
                  corner_offset=0, quality=0, quality_gate_passed=0, otsu=0, gain16=0,
                  repair_remaining=0, native_status=0)
    role = "mask-statistics" if fixture["mode"] == "capture_selected" else "unmasked-minimum"
    if role == "mask-statistics":
        fields["completed_stages"] |= PROFILE_BITS["mask_statistics"]
    steps = [dict(name="minimum", execution_kind="static-D", static_role=role, executed=True,
                  input_sha256=digest(raw), output_sha256=digest(shifted), minimum=minimum,
                  statistics=statistics, statistics_valid=role == "mask-statistics")]
    dll = PreprocessDLL(dll_path, instruction_limit, timeout_ms)
    pixels, calibration_pointer = dll.put(shifted), dll.put(calibration)

    def current():
        return bytes(dll.uc.mem_read(pixels, REPAIR_PIXELS))

    def pure(stage, arguments, name=None, diagnostic=False):
        image_before, calls_before = current(), dll.helper_counts.copy()
        value = dll.call(stage, *arguments)
        image_after = current()
        if stage in ("otsu", "gain") and image_after != image_before:
            raise OracleError("Profile diagnostic pure scalar helper modified image")
        steps.append(dict(name=name or stage, execution_kind="pure-dll", executed=True, stage=stage,
                          rva=hex(STAGES[stage].rva), value=value, diagnostic=diagnostic,
                          input_sha256=digest(image_before), output_sha256=digest(image_after),
                          helper_calls=dict(dll.helper_counts - calls_before), top_level_calls=1))
        return value

    try:
        pure("invert", (pixels, 0))
        fields["completed_stages"] |= PROFILE_BITS["invert"]
        if fixture["background_control"] == 0:
            fields["corner_offset"] = pure("normalize_corners", (pixels, 103, 52, 0), "corners")
            fields["completed_stages"] |= PROFILE_BITS["corners"]
        else:
            steps.append(dict(name="corners", execution_kind="host-gate", executed=False,
                              reason="explicit background_control != 0", background_control=fixture["background_control"]))
        quality_image = current()
        if quality_control is None:
            quality_record = run_profile_quality(dll, quality_image)
            quality = quality_record["quality"]
            required = dict(value=quality, source="pure-dll-AD80", input_sha256=digest(quality_image))
            steps.append(dict(name="quality", execution_kind="pure-dll", executed=True, stage="profile_quality",
                              top_level_calls=1, observation=quality_record, c_quality_computed=False))
        else:
            if type(quality_control) is not int or not 0 <= quality_control <= 256:
                raise OracleError("Missing or invalid explicit required profile quality result")
            quality = quality_control
            required = dict(value=quality, source="explicit-host-control", input_sha256=digest(quality_image))
            steps.append(dict(name="quality", execution_kind="host-control", executed=True,
                              required_stage_result=required, c_quality_computed=False))
        fields.update(quality=quality, quality_gate_passed=int(quality >= 60))
        fields["completed_stages"] |= PROFILE_BITS["quality_input"]
        run_repair = fixture["mode"] != "boot" or quality >= 60
        if run_repair:
            # These two real const-image observations supply C Result diagnostics.
            # They are counted explicitly, not claimed as extra wrapper sequence steps.
            fields["otsu"] = pure("otsu", (pixels, 103, 52), "otsu-observation", True)
            fields["gain16"] = pure("gain", (pixels, 103, 52, 140), "gain-observation", True)
            pure("contrast", (pixels, 103, 52, 140))
            fields["completed_stages"] |= PROFILE_BITS["contrast"]
            working_mask = profile_pair_prepass(calibration, fixture["repair_padding"])
            steps.append(dict(name="pair-prepass", execution_kind="static-D", static_role="pair-prepass", executed=True,
                              calibration_sha256=digest(calibration), padding_input=fixture["repair_padding"],
                              working_mask=mask_summary(working_mask)))
            mask_pointer = dll.put(working_mask)
            calls_before, image_before = dll.helper_counts.copy(), current()
            with dll.repair_observation("repair_pixels", pixels, mask_pointer) as observation:
                remaining = dll.call("repair_pixels", pixels, 103, 52, mask_pointer, 2)
                image_after, mask_after = dll.read_repair_inputs(pixels, mask_pointer)
            if mask_after[-1] != working_mask[-1] or remaining != sum(byte & 1 for byte in mask_after[:-1]):
                raise OracleError("Profile low-level repair changed pad or returned a non-final remaining count")
            fields["repair_remaining"] = remaining
            fields["completed_stages"] |= PROFILE_BITS["repair"]
            steps.append(dict(name="repair", execution_kind="pure-dll", stage="repair_pixels", executed=True,
                              top_level_calls=1, rounds=2, value=remaining, input_sha256=digest(image_before),
                              output_sha256=digest(image_after), working_mask=mask_summary(mask_after),
                              memory_observation=observation, helper_calls=dict(dll.helper_counts - calls_before)))
        else:
            fields["native_status"] = 14
            for name, kind in (("contrast", "pure-dll"), ("pair-prepass", "static-D"), ("repair", "pure-dll")):
                steps.append(dict(name=name, execution_kind=kind, executed=False,
                                  reason="BOOT signed quality < 60; expected algorithm rejection, not API failure"))
        before_flip = current()
        image = b"".join(before_flip[y * 103:(y + 1) * 103] for y in range(51, -1, -1))
        fields["completed_stages"] |= PROFILE_BITS["flip"]
        steps.append(dict(name="vertical-flip", execution_kind="host-flip", executed=True,
                          row_formula="out[y*103+x] = in[(51-y)*103+x]", input_sha256=digest(before_flip),
                          output_sha256=digest(image)))
        dll._guards()
        if bytes(dll.uc.mem_read(calibration_pointer, REPAIR_PIXELS)) != calibration:
            raise OracleError("Profile reference changed readonly N-byte calibration input")
        counts = collections.Counter(step["execution_kind"] for step in steps if step["executed"])
        static = collections.Counter(step.get("static_role") for step in steps
                                     if step["executed"] and step["execution_kind"] == "static-D")
        record = dict(status="hybrid-reference-observed", reference_complete=True, result_fields=fields,
                      **image_summary(image), required_stage_result=required, steps=steps,
                      pure_dll_top_level_call_count=counts["pure-dll"], static_d_statistics_count=static["mask-statistics"],
                      static_d_unmasked_minimum_count=static["unmasked-minimum"], static_d_pair_prepass_count=static["pair-prepass"],
                      host_flip_count=counts["host-flip"], conditional_skip_count=sum(not step["executed"] for step in steps),
                      calibration_sha256=digest(calibration), calibration_input_unchanged=True,
                      c_quality_computed=False, wrapper_dll_comparison_count=0, full_profile_agreement=None,
                      runtime=dll.report())
        return record, image, calibration
    except OracleError as exc:
        if "Instruction/time limit reached" not in str(exc) and "Synthetic oracle heap exhausted" not in str(exc):
            raise
        return dict(status="not-covered-budget-stop", reference_complete=False, reason=str(exc), steps=steps,
                    runtime=dll.report(), c_quality_computed=False, wrapper_dll_comparison_count=0,
                    full_profile_agreement=None), None, calibration
    finally:
        # Hook callbacks form cycles; collect the just-finished fresh runner
        # before a later fixture accumulates another bounded Unicorn heap.
        del pure, current, dll
        gc.collect()


class NativeImage(C.Structure):
    _fields_ = [("width", C.c_int), ("height", C.c_int), ("data", C.POINTER(C.c_uint8))]


class NativeStatistics(C.Structure):
    _fields_ = [("minimum", C.c_uint8), ("maximum", C.c_uint8), ("mean", C.c_uint8), ("valid_pixels", C.c_uint32)]


class NativeProfileInputs(C.Structure):
    _fields_ = [("profile", C.c_int), ("cal_mask", C.POINTER(C.c_uint8)), ("cal_length", C.c_size_t),
                ("fill_mean", C.c_uint8), ("repair_padding", C.c_uint8),
                ("background_control", C.c_int32), ("quality", C.c_int32)]


class NativeProfileResult(C.Structure):
    _fields_ = [("completed_stages", C.c_uint32), ("minimum", C.c_uint32), ("statistics", NativeStatistics),
                ("corner_offset", C.c_uint32), ("quality", C.c_int32), ("quality_gate_passed", C.c_uint32),
                ("otsu", C.c_uint32), ("gain16", C.c_int32), ("repair_remaining", C.c_uint32), ("native_status", C.c_int32)]


class NativeQualityResult(C.Structure):
    _fields_ = [("quality", C.c_int32), ("corner4", C.c_int32),
                ("corner8", C.c_int32), ("mean", C.c_uint32)]


class NativeFingerCheck(C.Structure):
    _fields_ = [("ridge_bands", C.c_int32), ("detect_percentage", C.c_int32)]


def check_profile_abi(compiler, source, work):
    """Compile actual header sizeof/alignof/offsetof; no packed ABI guesses."""
    classes = (("Egis0575EImage", NativeImage), ("Egis0575PStatistics", NativeStatistics),
               ("Egis0575PProfileInputs", NativeProfileInputs), ("Egis0575PProfileResult", NativeProfileResult),
               ("Egis0575PQualityResult", NativeQualityResult), ("Egis0575PFingerCheck", NativeFingerCheck))
    expected, expressions = {}, {}
    for c_name, structure in classes:
        expected[c_name + ".size"] = C.sizeof(structure)
        expected[c_name + ".alignment"] = C.alignment(structure)
        expressions[c_name + ".size"] = "sizeof(" + c_name + ")"
        expressions[c_name + ".alignment"] = "_Alignof(" + c_name + ")"
        for field, _ in structure._fields_:
            key = c_name + "." + field
            expected[key] = getattr(structure, field).offset
            expressions[key] = "offsetof(" + c_name + ", " + field + ")"
    lines = ['#include <stddef.h>', '#include <stdio.h>', '#include "egis0575-preprocess.h"',
             'int main(void) {', 'printf("{");']
    for index, (key, expression) in enumerate(expressions.items()):
        prefix = "," if index else ""
        lines.append(f'printf("{prefix}\\\"{key}\\\":%zu", (size_t) ({expression}));')
    lines += ['printf("}\\n");', 'return 0;', '}']
    target = Path(work) / "profile-abi"
    subprocess.run([compiler, "-std=c11", "-I", str(source.parent), "-x", "c", "-", "-o", str(target)],
                   input="\n".join(lines), cwd=work, check=True, capture_output=True, text=True, timeout=30)
    observed = json.loads(subprocess.run([str(target)], cwd=work, check=True, capture_output=True,
                                        text=True, timeout=10).stdout)
    if observed != expected:
        raise OracleError(f"Native profile header ABI differs from natural ctypes layout: {observed}")
    return observed


class NativeProfiles:
    def __init__(self, library):
        try:
            self.apply = library.egis0575_p_profile_apply
            self.apply_measured = library.egis0575_p_profile_apply_measured
        except AttributeError as exc:
            raise OracleError("Native profile source lacks the actual declared apply API") from exc
        self.apply.argtypes = [C.POINTER(NativeImage), C.POINTER(NativeProfileInputs), C.POINTER(NativeProfileResult)]
        self.apply.restype = C.c_int
        self.apply_measured.argtypes = [C.POINTER(NativeImage), C.POINTER(NativeProfileInputs),
                                        C.POINTER(NativeQualityResult), C.POINTER(NativeProfileResult)]
        self.apply_measured.restype = C.c_int

    def run_measured(self, fixture):
        validate_profile_spec(fixture)
        raw = synthetic_image(fixture["kind"], 103, 52)
        calibration = repair_mask(fixture["mask_kind"])
        pixels, mask = GuardedNativeBytes(raw), GuardedNativeBytes(calibration)
        image = NativeImage(103, 52, pixels.pointer)
        inputs = NativeProfileInputs(PROFILE_MODES[fixture["mode"]], mask.pointer, REPAIR_PIXELS,
                                     fixture["fill_mean"], fixture["repair_padding"], fixture["background_control"], 0)
        q_output = GuardedNativeBytes(bytes([0xA5]) * C.sizeof(NativeQualityResult))
        output = GuardedNativeBytes(bytes([0xA5]) * C.sizeof(NativeProfileResult))
        q_ptr = C.cast(q_output.address, C.POINTER(NativeQualityResult))
        r_ptr = C.cast(output.address, C.POINTER(NativeProfileResult))
        status = self.apply_measured(C.byref(image), C.byref(inputs), q_ptr, r_ptr)
        data, cal_after, q_bytes, r_bytes = pixels.read(), mask.read(), q_output.read(), output.read()
        if cal_after != calibration:
            raise OracleError("Native measured profile modified readonly calibration mask")
        if status != 0:
            raise OracleError(f"Native measured profile failed with status {status}")
        q_val = q_ptr.contents
        r_val = r_ptr.contents
        q_fields = {field: int(getattr(q_val, field)) for field, _ in NativeQualityResult._fields_}
        r_fields = {field: int(getattr(r_val, field)) for field, _ in NativeProfileResult._fields_ if field != "statistics"}
        r_fields["statistics"] = {field: int(getattr(r_val.statistics, field)) for field, _ in NativeStatistics._fields_}
        return dict(api_status=status, quality_fields=q_fields, result_fields=r_fields), data, cal_after

    def run(self, fixture, required):
        validate_profile_spec(fixture)
        if (not isinstance(required, dict) or required.get("source") not in ("pure-dll-AD80", "explicit-host-control") or
                type(required.get("value")) is not int or not 0 <= required["value"] <= 256 or
                not isinstance(required.get("input_sha256"), str) or len(required["input_sha256"]) != 64):
            raise OracleError("Missing explicit required-stage quality result/provenance; C does not compute AD80")
        raw = synthetic_image(fixture["kind"], 103, 52)
        calibration = repair_mask(fixture["mask_kind"])
        pixels, mask = GuardedNativeBytes(raw), GuardedNativeBytes(calibration)
        image = NativeImage(103, 52, pixels.pointer)
        inputs = NativeProfileInputs(PROFILE_MODES[fixture["mode"]], mask.pointer, REPAIR_PIXELS,
                                     fixture["fill_mean"], fixture["repair_padding"], fixture["background_control"], required["value"])
        output = GuardedNativeBytes(bytes([0xA5]) * C.sizeof(NativeProfileResult))
        result_pointer = C.cast(output.address, C.POINTER(NativeProfileResult))
        image_layout = C.string_at(C.byref(image), C.sizeof(image))
        input_layout = C.string_at(C.byref(inputs), C.sizeof(inputs))
        status = self.apply(C.byref(image), C.byref(inputs), result_pointer)
        data, cal_after, result_bytes = pixels.read(), mask.read(), output.read()
        if (C.string_at(C.byref(image), C.sizeof(image)) != image_layout or
                C.string_at(C.byref(inputs), C.sizeof(inputs)) != input_layout or cal_after != calibration):
            raise OracleError("Native profile changed readonly calibration or caller image/input layouts")
        if status not in (0, -1, -2, -3):
            raise OracleError(f"Unknown native profile API status {status}")
        fields = None
        if status == 0:
            value = result_pointer.contents
            fields = {field: int(getattr(value, field)) for field, _ in NativeProfileResult._fields_ if field != "statistics"}
            fields["statistics"] = {field: int(getattr(value.statistics, field)) for field, _ in NativeStatistics._fields_}
        elif data != raw or result_bytes != bytes([0xA5]) * C.sizeof(NativeProfileResult):
            raise OracleError("Native profile API failure violated protected-working-copy atomicity")
        return dict(api_status=status, result_fields=fields, **image_summary(data), calibration_input_unchanged=True,
                    caller_layouts_unchanged=True, guards_unchanged=True, c_quality_computed=False,
                    required_stage_result_source=required["source"], wrapper_dll_comparison_count=0,
                    full_profile_agreement=None), data, cal_after


def build_native(source, work, corners=False, repair=False, profiles=False, quality=False, select=False):
    """Compile only an explicit repository C port, never host-load the vendor PE."""
    source = source.resolve(strict=True)
    root = Path(__file__).resolve().parents[1]
    if source.name != "egis0575-preprocess.c" or not source.is_relative_to(root):
        raise OracleError("Native source must be this repository's egis0575-preprocess.c port")
    compiler = shutil.which("cc")
    if not compiler:
        raise OracleError("No local C compiler found; no compiler is installed by this tool")
    corners = corners or profiles or select
    repair = repair or profiles
    quality = quality or profiles or select
    paths = {"source": source, "header": source.with_suffix(".h"),
             "internal_header": source.parent / "egis0575-preprocess-internal.h",
             "engine_source": source.parent / "egis0575-engine.c",
             "engine_header": source.parent / "egis0575-engine.h"}
    if corners:
        paths["corners_source"] = source.parent / "egis0575-preprocess-corners.c"
    if repair:
        paths["repair_source"] = source.parent / "egis0575-preprocess-repair.c"
    if quality:
        paths["quality_source"] = source.parent / "egis0575-preprocess-quality.c"
    if select:
        paths["select_source"] = source.parent / "egis0575-preprocess-select.c"
    if profiles:
        paths["profile_source"] = source.parent / "egis0575-preprocess-profile.c"
    paths = {name: path.resolve(strict=True) for name, path in paths.items()}
    if any(not path.is_relative_to(root) for path in paths.values()):
        raise OracleError("All native build inputs must resolve inside the trusted repository")
    hashes = {name: digest(path.read_bytes()) for name, path in paths.items()}
    target = Path(work) / "preprocess.so"
    flags = ["-shared", "-fPIC", "-O2", "-std=c11"]
    dependencies = [paths["engine_source"]] + ([paths["corners_source"]] if corners else [])
    if repair:
        dependencies.append(paths["repair_source"])
    if quality:
        dependencies.append(paths["quality_source"])
    if select:
        dependencies.append(paths["select_source"])
    if profiles:
        dependencies.append(paths["profile_source"])
    subprocess.run([compiler, *flags, str(source), *(str(path) for path in dependencies), "-lm", "-o", str(target)],
                   cwd=work, check=True, capture_output=True, text=True, timeout=30)
    if any(digest(path.read_bytes()) != hashes[name] for name, path in paths.items()):
        raise OracleError("Native source/header changed during compilation; rerun on a stable revision")
    version = subprocess.run([compiler, "--version"], cwd=work, check=True,
                             capture_output=True, text=True, timeout=10).stdout.splitlines()[0]
    metadata = {name + "_sha256": value for name, value in hashes.items()}
    metadata.update(flags=flags, link_flags=["-lm"], compile_dependencies=[str(path) for path in dependencies], compiler=version,
                    compiler_driver_sha256=digest(Path(compiler).resolve().read_bytes()),
                    library_sha256=digest(target.read_bytes()))
    if profiles or quality or select:
        metadata["profile_abi"] = check_profile_abi(compiler, source, work)
        if any(digest(path.read_bytes()) != hashes[name] for name, path in paths.items()):
            raise OracleError("Native profile build input changed during ABI verification")
    return C.CDLL(str(target)), metadata


class NativePreprocess:
    """Only the confirmed C port ABI; caller-owned guarded synthetic buffers."""

    FUNCTIONS = {"add_offset": "egis0575_p_add_offset",
                 "contrast_gain": "egis0575_p_contrast_gain",
                 "otsu": "egis0575_p_otsu", "gain": "egis0575_p_gain",
                 "contrast": "egis0575_p_contrast", "invert": "egis0575_p_invert",
                 "normalize_corners": "egis0575_p_normalize_corners",
                 "area_resample": "egis0575_e_area_resample", "corner_scores": "egis0575_p_corner_scores",
                 "repair_pixels": "egis0575_p_repair_pixels",
                 "repair_direction": "egis0575_p_repair_direction",
                 "repair_interpolate": "egis0575_p_repair_interpolate",
                 "profile_quality": "egis0575_p_quality",
                 "finger_check": "egis0575_p_finger_check"}

    def __init__(self, library, stages):
        self.functions = {}
        for stage, name in self.FUNCTIONS.items():
            if stage not in stages:
                continue
            try:
                function = getattr(library, name)
            except AttributeError as exc:
                raise OracleError(f"Native source lacks verified API {name}") from exc
            types = [C.POINTER(NativeImage)]
            if stage in REPAIR_STAGE_NAMES:
                types += [C.POINTER(C.c_uint8), C.c_size_t]
                if stage == "repair_pixels":
                    types += [C.c_int32, C.POINTER(C.c_uint32)]
                elif stage == "repair_direction":
                    types += [C.c_int32, C.c_int32, C.POINTER(C.c_uint32)]
                else:
                    types += [C.c_int32, C.c_int32, C.c_uint32, C.POINTER(C.c_int32)]
            elif stage == "area_resample":
                types = [C.POINTER(C.c_uint8), C.c_int, C.c_int, C.c_int, C.c_int]
            elif stage in ("otsu", "corner_scores"):
                types.append(C.POINTER(C.c_uint8))
            elif stage == "profile_quality":
                types.append(C.POINTER(NativeQualityResult))
            elif stage == "finger_check":
                types += [C.c_int, C.POINTER(NativeFingerCheck)]
            else:
                types.append(C.c_int32)
                if stage == "gain":
                    types.append(C.POINTER(C.c_int32))
                elif stage == "normalize_corners":
                    types.append(C.POINTER(C.c_uint32))
            function.argtypes, function.restype = types, C.c_int
            self.functions[stage] = function
        if set(stages) & set(REPAIR_STAGE_NAMES):
            try:
                self.calibrated = library.egis0575_p_repair_calibrated
            except AttributeError as exc:
                raise OracleError("Native repair source lacks the declared calibrated host-control API") from exc
            self.calibrated.argtypes = [C.POINTER(NativeImage), C.POINTER(C.c_uint8), C.c_size_t,
                                        C.c_uint8, C.POINTER(C.c_uint32)]
            self.calibrated.restype = C.c_int

    def run_repair(self, fixture):
        validate_repair_spec(fixture)
        raw = synthetic_image(fixture["kind"], 103, 52)
        storage = explicit_mask_storage(repair_mask(fixture["mask_kind"]), fixture["pad"])
        return self._run_repair_arrays(fixture, raw, storage)

    def _run_repair_arrays(self, fixture, raw, storage):
        stage = fixture["stage"]
        if stage not in self.functions:
            raise OracleError(f"No verified native repair API selected: {stage}")
        if (len(raw), len(storage)) != (REPAIR_PIXELS, REPAIR_PIXELS + 1):
            raise OracleError("Native repair requires exact explicit image and mask-plus-pad storage")
        pixels, mask = GuardedNativeBytes(raw), GuardedNativeBytes(storage)
        output = GuardedNativeBytes(bytes([0xA5]) * 4)
        scalar_type = C.c_int32 if stage == "repair_interpolate" else C.c_uint32
        scalar = C.cast(output.address, C.POINTER(scalar_type))
        image = NativeImage(103, 52, pixels.pointer)
        layout = C.string_at(C.byref(image), C.sizeof(image))
        arguments = [C.byref(image), mask.pointer, len(storage)]
        if stage == "repair_pixels":
            arguments.append(fixture["rounds"])
        else:
            arguments += [fixture["x"], fixture["y"]]
            if stage == "repair_interpolate":
                arguments.append(fixture["bin"])
        arguments.append(scalar)
        code = self.functions[stage](*arguments)
        data, mask_data, scalar_data = pixels.read(), mask.read(), output.read()
        if C.string_at(C.byref(image), C.sizeof(image)) != layout:
            raise OracleError("Native repair changed the caller-owned image descriptor/layout")
        if code not in (0, -1, -3):
            raise OracleError(f"Native repair returned an unknown API status {code}")
        if code != 0 and (data != raw or mask_data != storage or scalar_data != bytes([0xA5]) * 4):
            raise OracleError("Native repair API failure changed caller input/output storage")
        if stage != "repair_pixels":
            assert_repair_readonly(fixture["name"], raw, storage, data, mask_data)
        if mask_data[-1] != storage[-1]:
            raise OracleError("Native low-level repair changed explicit padding")
        value = scalar.contents.value if code == 0 else None
        return dict(return_code=code, value=value, **image_summary(data), **mask_summary(mask_data),
                    input_unchanged=data == raw, mask_input_unchanged=mask_data == storage,
                    caller_layout_unchanged=True, output_guards_unchanged=True,
                    algorithm_scalar={"repair_pixels": "last_round_remaining",
                                      "repair_direction": "encoded_direction_code",
                                      "repair_interpolate": "interpolated_byte_or_minus_one"}[stage]), data, mask_data

    def run(self, fixture):
        stage = fixture["stage"]
        if stage not in self.functions:
            raise OracleError(f"Native ABI for {stage} is not yet verified")
        raw = synthetic_image(fixture["kind"], fixture["width"], fixture["height"])
        if stage == "profile_quality":
            pixels = GuardedNativeBytes(raw)
            output = GuardedNativeBytes(bytes([0xA5]) * C.sizeof(NativeQualityResult))
            image = NativeImage(103, 52, pixels.pointer)
            layout = C.string_at(C.byref(image), C.sizeof(image))
            q_ptr = C.cast(output.address, C.POINTER(NativeQualityResult))
            code = self.functions[stage](C.byref(image), q_ptr)
            data, _ = pixels.read(), output.read()
            if C.string_at(C.byref(image), C.sizeof(image)) != layout:
                raise OracleError(f"Native C port changed caller-owned image layout: {fixture['name']}")
            q_val = q_ptr.contents
            q_dict = ({field: int(getattr(q_val, field)) for field, _ in NativeQualityResult._fields_}
                      if code == 0 else None)
            return dict(return_code=code, value=q_dict["quality"] if q_dict else None,
                        quality_result=q_dict, **image_summary(data), input_unchanged=data == raw), data
        if stage == "finger_check":
            pixels = GuardedNativeBytes(raw)
            output = GuardedNativeBytes(bytes([0xA5]) * C.sizeof(NativeFingerCheck))
            image = NativeImage(103, 52, pixels.pointer)
            layout = C.string_at(C.byref(image), C.sizeof(image))
            f_ptr = C.cast(output.address, C.POINTER(NativeFingerCheck))
            code = self.functions[stage](C.byref(image), fixture["control"], f_ptr)
            data, _ = pixels.read(), output.read()
            if C.string_at(C.byref(image), C.sizeof(image)) != layout:
                raise OracleError(f"Native C port changed caller-owned image layout: {fixture['name']}")
            f_val = f_ptr.contents
            f_dict = ({field: int(getattr(f_val, field)) for field, _ in NativeFingerCheck._fields_}
                      if code == 0 else None)
            return dict(return_code=code, value=f_dict["ridge_bands"] if f_dict else None,
                        finger_result=f_dict, **image_summary(data), input_unchanged=data == raw), data
        length = 160 * 80 if stage == "area_resample" else len(raw)
        storage = (C.c_uint8 * (length + 32))()
        storage[:] = bytes([0xA5]) * len(storage)
        storage[16:16 + length] = bytes(length)
        storage[16:16 + len(raw)] = raw
        address = C.addressof(storage) + 16
        pixels = C.cast(address, C.POINTER(C.c_uint8))
        image = NativeImage(fixture["width"], fixture["height"], pixels)
        score_storage = (C.c_uint8 * 36)(*([0xA5] * 36))
        output = ((C.c_uint8 * 4).from_buffer(score_storage, 16) if stage == "corner_scores" else
                  C.c_uint8() if stage == "otsu" else C.c_uint32() if stage == "normalize_corners" else C.c_int32())
        arguments = [C.byref(image)]
        if stage == "area_resample":
            arguments = [pixels, 103, 52, 160, 80]
        elif stage == "corner_scores":
            arguments.append(output)
        elif stage == "otsu":
            arguments.append(C.byref(output))
        else:
            arguments.append(fixture["control"])
            if stage in ("gain", "normalize_corners"):
                arguments.append(C.byref(output))
        code = self.functions[stage](*arguments)
        if stage == "corner_scores" and (bytes(score_storage[:16]) != bytes([0xA5]) * 16 or
                                         bytes(score_storage[-16:]) != bytes([0xA5]) * 16):
            raise OracleError(f"Native C port overwrote four-score output guards: {fixture['name']}")
        if (bytes(storage[:16]) != bytes([0xA5]) * 16 or
                bytes(storage[-16:]) != bytes([0xA5]) * 16):
            raise OracleError(f"Native C port overwrote synthetic image guards: {fixture['name']}")
        if (image.width, image.height, C.cast(image.data, C.c_void_p).value) != (fixture["width"], fixture["height"], address):
            raise OracleError(f"Native C port changed caller-owned image layout: {fixture['name']}")
        data = bytes(storage[16:16 + length])
        value = output.value if code == 0 and stage in ("otsu", "gain", "normalize_corners") else None
        metadata = {}
        if stage == "corner_scores":
            metadata["corner_scores"] = list(output) if code == 0 else None
        if stage == "area_resample":
            metadata.update(output_width=160, output_height=80)
        return dict(return_code=code, value=value, **image_summary(data), input_unchanged=data == raw, **metadata), data


def native_repair_self_test(native):
    """C argument/alias and calibrated composition controls; no B848 DLL call."""
    raw = synthetic_image("noise", 103, 52)
    storage = explicit_mask_storage(repair_mask("nonbool"), 255)
    controls = 0
    for stage in set(native.functions) & set(REPAIR_STAGE_NAMES):
        malformed = [("length", 0), ("length", REPAIR_PIXELS), ("length", REPAIR_PIXELS + 2),
                     ("null_image", None), ("null_mask", None), ("null_output", None),
                     ("output_in_image", None), ("output_in_mask", None),
                     ("mask_in_image", None), ("width", 102)]
        malformed += [("rounds", -1), ("rounds", 3)] if stage == "repair_pixels" else [
            ("x", -1), ("x", 103), ("y", -1), ("y", 52)]
        if stage == "repair_interpolate":
            malformed += [("bin", 8), ("bin", (1 << 32) - 1)]
        for field, invalid in malformed:
            pixels, mask = GuardedNativeBytes(raw), GuardedNativeBytes(storage)
            output = GuardedNativeBytes(bytes([0xA5]) * 4)
            scalar_type = C.c_int32 if stage == "repair_interpolate" else C.c_uint32
            scalar = C.cast(output.address, C.POINTER(scalar_type))
            image = NativeImage(103, 52, pixels.pointer)
            arguments = [C.byref(image), mask.pointer, len(storage)]
            arguments += [1] if stage == "repair_pixels" else [51, 26] + ([0] if stage == "repair_interpolate" else [])
            arguments.append(scalar)
            if field == "length":
                arguments[2] = invalid
            elif field == "null_image":
                arguments[0] = None
            elif field == "null_mask":
                arguments[1] = None
            elif field == "null_output":
                arguments[-1] = None
            elif field == "output_in_image":
                arguments[-1] = C.cast(pixels.address, C.POINTER(scalar_type))
            elif field == "output_in_mask":
                arguments[-1] = C.cast(mask.address, C.POINTER(scalar_type))
            elif field == "mask_in_image":
                arguments[1] = pixels.pointer
            elif field == "width":
                image.width = invalid
            else:
                arguments[{"rounds": 3, "x": 3, "y": 4, "bin": 5}[field]] = invalid
            layout = C.string_at(C.byref(image), C.sizeof(image))
            code = native.functions[stage](*arguments)
            if (code != -1 or pixels.read() != raw or mask.read() != storage or
                    output.read() != bytes([0xA5]) * 4 or C.string_at(C.byref(image), C.sizeof(image)) != layout):
                raise OracleError(f"Native repair invalid/alias control changed caller storage: {stage}/{field}")
            controls += 1
    compositions = 0
    if "repair_pixels" in native.functions:
        for kind in ("clear", "all-two", "center-one", "nonbool", "edges"):
            logical = repair_mask(kind)
            for pad in REPAIR_PADS:
                work_mask = profile_pair_prepass(logical, pad)
                fixture = dict(name="calibrated-host-composition", stage="repair_pixels", rounds=2)
                expected, expected_image, _ = native._run_repair_arrays(fixture, raw, work_mask)
                pixels, calibration = GuardedNativeBytes(raw), GuardedNativeBytes(logical)
                output = GuardedNativeBytes(bytes([0xA5]) * 4)
                scalar = C.cast(output.address, C.POINTER(C.c_uint32))
                image = NativeImage(103, 52, pixels.pointer)
                layout = C.string_at(C.byref(image), C.sizeof(image))
                code = native.calibrated(C.byref(image), calibration.pointer, len(logical), pad, scalar)
                output.read()
                if (code != 0 or expected["return_code"] != 0 or scalar.contents.value != expected["value"] or
                        pixels.read() != expected_image or calibration.read() != logical or
                        C.string_at(C.byref(image), C.sizeof(image)) != layout):
                    raise OracleError(f"Calibrated C host composition control failed: {kind}/pad{pad}")
                compositions += 1
    return dict(argument_and_alias_vectors=controls, argument_failures_preserve_all_storage=True,
                calibrated_host_composition_vectors=compositions,
                calibrated_control_scope="C-only explicit pair prepass plus low-level C repair; not dynamic B848 parity",
                calibrated_dll_comparisons=0, full_profile_agreement=None)


# These are hybrid static-D/pure-DLL/host-flip records, never wrapper goldens.
EXPECTED_PROFILE_REFERENCES = {
    'profile-boot-bands-clear-bg-2147483648-fill128-pad2': 'a4cafbd0b64c31088a3de87e8b925ecdd53dc6c2b958523292cc311d5f9a5263',
    'profile-boot-bands-clear-bg0-fill128-pad0': '496199bcb97f6abaf2e6d1754fbd76bfd0ad2c4edf178b06bd321caf8865d9ac',
    'profile-boot-bands-one-two-bg-2147483648-fill255-pad255': '766e26d3ab69ea837fb62c9602dfeebb4e8ed60e51c2b01412a0a05edcd62a88',
    'profile-boot-bands-one-two-bg0-fill255-pad1': 'da2eb5bac17cda925908f12a9f2654db1b76932d4669bffa783ea89cb57dbdf8',
    'profile-boot-mid-clear-bg-2147483648-fill255-pad0': 'f96d3f4a8a595f333a867c29907fee65728e673d3d69b34228dfc93118fcb1ca',
    'profile-boot-mid-clear-bg0-fill255-pad2': '457d3aa46ac626340c83d2bff257b541bf2e43d2e059b7899251519bdac771c2',
    'profile-boot-mid-one-two-bg-2147483648-fill0-pad1': '2141dd3759862125691667d6af547762a94961b5a37eb81e7691999374025a45',
    'profile-boot-mid-one-two-bg0-fill0-pad255': 'ea519fc3e1da98ec4af0f8c539683ad519acd3f3c2e5995be1ca7a3a67015c93',
    'profile-boot-noise-clear-bg-2147483648-fill0-pad2': '4f36402173a8c3920a2acd3c0fb149d39fcb9c461175288aac06d56678547db4',
    'profile-boot-noise-clear-bg0-fill0-pad0': '53e901a69b9484d45390c7a047876ca3437cff0b3d499d38980ded48355b622e',
    'profile-boot-noise-one-two-bg-2147483648-fill128-pad255': '1268bb8a32a1499393ec61a83b54e4379adead8a648c0a04598b9abca04e08e8',
    'profile-boot-noise-one-two-bg0-fill128-pad1': '3860b16c966a016b31854136b0144699e51c4e07ecaf94819998b558641b47db',
    'profile-capture_selected-bands-clear-bg-2147483648-fill128-pad2': '7b912f450d7d313073a445e2e6f073c84da45e174fe07aa51da0db3c37ddb395',
    'profile-capture_selected-bands-clear-bg0-fill128-pad0': '2e282a42ca7195ad6995d7fd6f2646835abfa48471fba610e05112115b7fe041',
    'profile-capture_selected-bands-one-two-bg-2147483648-fill255-pad255': '59a12e85f1d6b45bd5ea72b8d08cf72923b395bd02cd9a09f1d7121a59ccccc6',
    'profile-capture_selected-bands-one-two-bg0-fill255-pad1': 'ea3daeb725f1e5caf87325212fbfc661b8e8e6e2093d8ad04a5cc87d907082d1',
    'profile-capture_selected-mid-clear-bg-2147483648-fill255-pad0': '8366448975c5bcb960ffed5d5c0d4ef1534af63050c466aa6bbca0dac09f8578',
    'profile-capture_selected-mid-clear-bg0-fill255-pad2': '26f2b223f8bc26d13ebab1d0fdcb04d846a343763a68fb79fae53867f3f21afc',
    'profile-capture_selected-mid-one-two-bg-2147483648-fill0-pad1': 'ddb850b7048924614627c14fdcc8bbe073df3f20f7cf4cd01baf21d4f42a693a',
    'profile-capture_selected-mid-one-two-bg0-fill0-pad255': '5211bb5b915f96731582b1f89823ffadd39de849c9496f9aa21749c800c1af4f',
    'profile-capture_selected-noise-clear-bg-2147483648-fill0-pad2': 'd68fd1cd634022efbc287bdb43ed5d99548fee5352404edcfea09aa6e728e9c2',
    'profile-capture_selected-noise-clear-bg0-fill0-pad0': '67df65a7f3f399bf2e624616d296719382dd291dbc6934b389b1c2b80521be04',
    'profile-capture_selected-noise-one-two-bg-2147483648-fill128-pad255': '6851a099eb71a9063a6f0345352fe77c6a846b70b6c2d5b062f39765972893f4',
    'profile-capture_selected-noise-one-two-bg0-fill128-pad1': '6e941fdff3de623aadd727c6a8a483dd1c53707aad2473026faeae96b40c81c8',
}


def profile_reference_digest(fixture, reference):
    return canonical_digest(dict(inputs=fixture, image_sha256=reference["image_sha256"],
                                 calibration_sha256=reference["calibration_sha256"],
                                 result_fields=reference["result_fields"], steps=reference["steps"],
                                 required_stage_result=reference["required_stage_result"]))


def profile_self_test(native, dll_path):
    fixture = next(item for item in profile_fixtures() if item["mode"] == "boot" and
                   item["kind"] == "noise" and item["mask_kind"] == "clear" and item["background_control"] == 0)
    quality_controls = []
    for quality in (0, 59, 60, 256):
        reference, image, calibration = run_profile_reference(dll_path, fixture, quality_control=quality)
        actual, data, cal_after = native.run(fixture, reference["required_stage_result"])
        if (image is None or actual["api_status"] != 0 or data != image or cal_after != calibration or
                actual["result_fields"] != reference["result_fields"]):
            raise OracleError(f"Explicit C-only quality boundary control failed: {quality}")
        if any(step.get("stage") == "profile_quality" for step in reference["steps"]):
            raise OracleError("Host quality control was incorrectly counted as AD80 execution")
        quality_controls.append(dict(quality=quality, api_status=0, native_status=actual["result_fields"]["native_status"]))
    missing = 0
    for required in (None, {}, dict(value=None, source="pure-dll-AD80", input_sha256="0" * 64),
                     dict(value=0, source="pure-dll-AD80", input_sha256="")):
        try:
            native.run(fixture, required)
        except OracleError:
            missing += 1
        else:
            raise OracleError("Missing explicit quality result/provenance was silently defaulted")
    raw, calibration = synthetic_image("noise", 103, 52), repair_mask("clear")
    for alias in (False, True):
        pixels, mask = GuardedNativeBytes(raw), GuardedNativeBytes(calibration)
        output = GuardedNativeBytes(bytes([0xA5]) * C.sizeof(NativeProfileResult))
        image = NativeImage(103, 52, pixels.pointer)
        inputs = NativeProfileInputs(2, mask.pointer, REPAIR_PIXELS, 128, 2, 0, 60 if alias else -1)
        layout = (C.string_at(C.byref(image), C.sizeof(image)), C.string_at(C.byref(inputs), C.sizeof(inputs)))
        result = C.cast(pixels.address if alias else output.address, C.POINTER(NativeProfileResult))
        status = native.apply(C.byref(image), C.byref(inputs), result)
        if (status != -1 or pixels.read() != raw or mask.read() != calibration or
                output.read() != bytes([0xA5]) * C.sizeof(NativeProfileResult) or
                layout != (C.string_at(C.byref(image), C.sizeof(image)), C.string_at(C.byref(inputs), C.sizeof(inputs)))):
            raise OracleError("Native invalid-quality/alias failure changed caller profile storage")
    bad = dict(fixture, mode="capture_selected", mask_kind="all-one")
    actual, data, _ = native.run(bad, dict(value=0, source="explicit-host-control", input_sha256=digest(raw)))
    if actual["api_status"] != -2 or data != raw:
        raise OracleError("All-bad host-safe statistics failure violated atomicity")
    flat, logical = bytes([128]) * REPAIR_PIXELS, b"\x01" + bytes(REPAIR_PIXELS - 1)
    _, stats, shifted = profile_minimum_reference(flat, logical, "capture_selected", 255)
    _, boot_stats, boot_shift = profile_minimum_reference(flat, logical, "boot", 255)
    if (shifted[0] != 128 or shifted[1:] != bytes(REPAIR_PIXELS - 1) or stats["mean"] != 128 or
            stats["valid_pixels"] != REPAIR_PIXELS - 1 or boot_shift != bytes(REPAIR_PIXELS) or boot_stats["valid_pixels"] != 0):
        raise OracleError("Static-D fill wrap/mask statistics or BOOT unmasked-minimum control failed")
    for padding in REPAIR_PADS:
        tail = bytes(REPAIR_PIXELS - 1) + b"\x01"
        if profile_pair_prepass(tail, padding)[-1] != 1 or tail[-1] != 1:
            raise OracleError("Pair prepass did not use its explicit owned pad")
    measured_checked = 0
    for mode, kind in (("capture_selected", "noise"), ("boot", "noise"), ("boot", "bands")):
        item = next(f for f in profile_fixtures() if f["mode"] == mode and f["kind"] == kind and
                    f["mask_kind"] == "clear" and f["background_control"] == 0)
        ref, ref_img, ref_cal = run_profile_reference(dll_path, item)
        meas, meas_img, meas_cal = native.run_measured(item)
        if (ref_img is None or meas_img != ref_img or meas_cal != ref_cal or
                meas["result_fields"] != ref["result_fields"] or
                meas["quality_fields"]["quality"] != ref["required_stage_result"]["value"]):
            raise OracleError(f"Self-contained C measured profile diverged from hybrid DLL reference: {item['name']}")
        measured_checked += 1
    return dict(explicit_quality_host_controls=quality_controls, ad80_calls_in_quality_controls=0,
                missing_required_stage_result_rejections=missing, argument_alias_atomic_vectors=2,
                all_bad_statistics_atomic_vectors=1, static_d_fill_and_boot_controls=2, explicit_pair_pad_controls=4,
                measured_profile_controls=measured_checked,
                allocation_failure_injection="not covered", c_quality_computed=False,
                wrapper_dll_comparison_count=0, full_profile_agreement=None)


def run_profiles_group(dll_path, tests, native=None, verify_repeat=False, observe=False,
                       instruction_limit=20_000_000, timeout_ms=3000):
    results, differences, exclusions = [], [], []
    executions = []
    for fixture in tests:
        reference, image, calibration = run_profile_reference(dll_path, fixture, instruction_limit, timeout_ms)
        executions.append(reference)
        result = dict(inputs=fixture, reference=reference)
        if image is None:
            exclusions.append(dict(name=fixture["name"], status=reference["status"], reason=reference["reason"]))
            results.append(result)
            continue
        if verify_repeat:
            repeat, repeat_image, repeat_calibration = run_profile_reference(dll_path, fixture, instruction_limit, timeout_ms)
            executions.append(repeat)
            if repeat_image is None:
                exclusions.append(dict(name=fixture["name"], status=repeat["status"], reason=repeat["reason"], repetition=2))
                result["repeat_failure"] = repeat
                results.append(result)
                continue
            if repeat != reference or repeat_image != image or repeat_calibration != calibration:
                raise OracleError(f"Profile fresh-runner reference was not repeatable: {fixture['name']}")
            result["repeat_equal"] = True
        if not observe:
            if EXPECTED_PROFILE_REFERENCES.get(fixture["name"]) != profile_reference_digest(fixture, reference):
                raise OracleError(f"Hybrid profile reference regression/missing golden: {fixture['name']}")
        result["hybrid_reference_regression_validated"] = not observe
        if native is not None:
            actual, actual_image, actual_calibration = native.run(fixture, reference["required_stage_result"])
            fields_equal = actual["result_fields"] == reference["result_fields"]
            image_equal, calibration_equal = actual_image == image, actual_calibration == calibration
            equal = actual["api_status"] == 0 and fields_equal and image_equal and calibration_equal
            result.update(native=actual, equal=equal, result_fields_equal=fields_equal,
                          image_equal=image_equal, calibration_equal=calibration_equal,
                          compared_fields=["api_status_zero", "all_5356_image_bytes", "all_5356_readonly_calibration_bytes",
                                           "all_declared_result_fields_and_stage_bits", "required_quality_echo_not_algorithm",
                                           "caller_layouts_and_guards"])
            if not equal:
                differences.append(fixture["name"])
                changed = [i for i, (a, b) in enumerate(zip(image, actual_image)) if a != b]
                result["different_image_bytes"] = len(changed)
                if changed:
                    i = changed[0]
                    result["first_image_difference"] = dict(index=i, x=i % 103, y=i // 103, reference=image[i], native=actual_image[i])
        results.append(result)
    compared = [item for item in results if "native" in item]
    subset = all(item["equal"] for item in compared) if compared else None
    complete = sum(item["reference"].get("reference_complete", False) and "repeat_failure" not in item
                   for item in results)
    agreement = subset if tests and len(compared) == len(tests) and not exclusions else None
    counted = [item for item in executions if item.get("reference_complete")]
    partial = [item for item in executions if not item.get("reference_complete")]
    partial_steps = collections.Counter(step["execution_kind"] for item in partial
                                       for step in item["steps"] if step.get("executed"))
    report = dict(schema=1, status="hybrid-native-compared" if compared else "hybrid-reference-observed",
                  scope="fixed supplied-frame host composition, not capture/boot wrapper or live preprocessing parity",
                  selected_fixture_count=len(tests), reference_completed_count=complete,
                  hybrid_native_compared_count=len(compared), hybrid_compared_subset_agreement=subset,
                  hybrid_profile_agreement=agreement, wrapper_dll_comparison_count=0, full_profile_agreement=None,
                  c_quality_computed=False, required_quality_result_sources=sorted({item["required_stage_result"]["source"] for item in counted}),
                  runner_instances=len(executions), fresh_runner_per_fixture_and_repeat=True,
                  counts_scope="completed reference executions including repeat; partial completed steps reported separately, attempted/nested helpers in runtime",
                  partial_runner_count=len(partial), partial_completed_step_counts=dict(partial_steps),
                  pure_dll_top_level_call_count=sum(item["pure_dll_top_level_call_count"] for item in counted),
                  static_d_statistics_count=sum(item["static_d_statistics_count"] for item in counted),
                  static_d_unmasked_minimum_count=sum(item["static_d_unmasked_minimum_count"] for item in counted),
                  static_d_pair_prepass_count=sum(item["static_d_pair_prepass_count"] for item in counted),
                  host_flip_count=sum(item["host_flip_count"] for item in counted),
                  conditional_skip_count=sum(item["conditional_skip_count"] for item in counted),
                  maximum_runner_heap_bytes=max((item["runtime"]["heap_bytes_used"] for item in executions), default=0),
                  runtime_limits=dict(instruction_limit=instruction_limit, timeout_ms=timeout_ms, heap_limit=PreprocessDLL.HEAP_SIZE,
                                      scope="instruction/time per actual pure call; heap per fresh runner"),
                  coverage_exclusions=exclusions, differences=differences, results=results,
                  results_sha256=canonical_digest(results))
    if exclusions:
        report["status"] = "not-fully-covered"
    return report


def fixture_group(stage):
    if stage == "finger_check":
        return "select"
    if stage == "profile_quality":
        return "quality"
    if stage in REPAIR_STAGE_NAMES:
        return "repair"
    if stage == "normalize_corners":
        return "corners"
    if stage in ("area_resample", "corner_scores"):
        return "corner_stages"
    return "base"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dll", required=True, type=Path, help="Pinned Windows DLL; read as PE data only")
    parser.add_argument("--preprocess-source", type=Path, help="Compile the repository C port plus its engine dependency in a fresh temporary directory")
    parser.add_argument("--corners", action="store_true", help="Also run the optional pure 7a34 native-103x52 corner fixtures")
    parser.add_argument("--corner-stages", action="store_true", help="Also compare fixed 5910 resampling and observed model3 corner-score bytes")
    parser.add_argument("--repair", action="store_true", help="Also run fixed-103x52 pure repair/direction/interpolation with explicit mask padding")
    parser.add_argument("--quality", action="store_true", help="Also run fixed-103x52 pure AD80 quality (144x80 mode 0) fixtures")
    parser.add_argument("--select", action="store_true", help="Also run fixed-103x52 pure 154E8 finger_check fixtures")
    parser.add_argument("--profiles", action="store_true", help="Add a separate fixed supplied-frame hybrid profile report, never wrapper parity")
    parser.add_argument("--profiles-only", action="store_true", help="Run only the separate profile group, without legacy fixture execution")
    parser.add_argument("--profile-fixture", action="append", help="Select a named built-in profile fixture (repeatable; add --profiles-only to skip legacy fixtures)")
    parser.add_argument("--self-test", action="store_true", help="Check loader/CRT ABI and fatal negative controls")
    parser.add_argument("--stage", action="append", choices=tuple(name for name in STAGES if name != "quality_model3") + ("corner_scores",), help="Run an allowlisted fixture stage only (repeatable)")
    parser.add_argument("--fixture", action="append", help="Run a named built-in fixture only (repeatable)")
    parser.add_argument("--verify-repeat", action="store_true", help="Require repeatable DLL results from fresh synthetic buffers")
    parser.add_argument("--observe", action="store_true", help="Report actual DLL observations without scalar/image golden validation or an agreement claim")
    parser.add_argument("--instruction-limit", type=int, default=20_000_000)
    parser.add_argument("--timeout-ms", type=int, default=3000)
    args = parser.parse_args()
    profiles_selected = args.profiles or args.profiles_only or bool(args.profile_fixture)
    if args.profiles_only and (args.stage or args.fixture or args.corners or args.corner_stages or args.repair or args.quality or args.select):
        parser.error("--profiles-only cannot silently ignore legacy group/stage/fixture selectors")
    profile_tests = profile_fixtures() if profiles_selected else []
    if args.profile_fixture:
        unknown = set(args.profile_fixture) - {item["name"] for item in profile_tests}
        if unknown:
            raise OracleError("Unknown built-in profile fixture(s): " + ", ".join(sorted(unknown)))
        profile_tests = [item for item in profile_tests if item["name"] in args.profile_fixture]
    if args.observe and args.preprocess_source:
        parser.error("--observe is DLL observations only; omit --preprocess-source")
    dll = PreprocessDLL(args.dll.resolve(), args.instruction_limit, args.timeout_ms)
    checks = self_test(dll) if args.self_test else {}
    self_test_runtime = dll.report() if args.self_test else None
    dll.crt_counts.clear()
    dll.helper_counts.clear()
    tests = fixtures()
    if (args.corners or (args.stage and "normalize_corners" in args.stage) or
            (args.fixture and any(name.startswith("normalize_corners-") for name in args.fixture))):
        tests.extend(corner_fixtures())
    if (args.corner_stages or (args.stage and set(args.stage) & {"area_resample", "corner_scores"}) or
            (args.fixture and any(name.startswith(("area_resample-", "corner_scores-")) for name in args.fixture))):
        tests.extend(corner_stage_fixtures())
    if (args.repair or (args.stage and set(args.stage) & set(REPAIR_STAGE_NAMES)) or
            (args.fixture and any(name.startswith(tuple(stage + "-" for stage in REPAIR_STAGE_NAMES)) for name in args.fixture))):
        tests.extend(repair_fixtures())
    if (args.quality or (args.stage and "profile_quality" in args.stage) or
            (args.fixture and any(name.startswith("profile_quality-") for name in args.fixture))):
        tests.extend(quality_fixtures())
    if (args.select or (args.stage and "finger_check" in args.stage) or
            (args.fixture and any(name.startswith("finger_check-") for name in args.fixture))):
        tests.extend(finger_check_fixtures())
    available = {fixture["name"] for fixture in tests}
    if args.fixture and set(args.fixture) - available:
        raise OracleError("Unknown built-in fixture(s): " + ", ".join(sorted(set(args.fixture) - available)))
    tests = [fixture for fixture in tests
             if (not args.stage or fixture["stage"] in args.stage) and
             (not args.fixture or fixture["name"] in args.fixture)]
    if args.profiles_only:
        tests = []
    if not tests and not profile_tests:
        raise OracleError("No synthetic fixtures selected; empty agreement is forbidden")
    if args.preprocess_source and tests and not any(fixture["stage"] in NativePreprocess.FUNCTIONS for fixture in tests):
        raise OracleError("No fixtures with a verified native ABI selected; empty native agreement is forbidden")
    repair_selected = any(fixture["stage"] in REPAIR_STAGE_NAMES for fixture in tests)
    repair_checks = repair_self_test(dll, args.dll.resolve()) if args.self_test and repair_selected else {}
    repair_self_test_runtime = dll.report() if repair_checks else None
    dll.crt_counts.clear()
    dll.helper_counts.clear()
    results, differences, native_build, native_checks = [], [], None, {}
    context = (tempfile.TemporaryDirectory(prefix="egis0575-preprocess-native-")
               if args.preprocess_source else nullcontext(None))
    profiles_report, profile_native, profile_checks = None, None, {}
    with context as work:
        native = None
        if args.preprocess_source:
            native_stages = {fixture["stage"] for fixture in tests} & NativePreprocess.FUNCTIONS.keys()
            library, native_build = build_native(args.preprocess_source, work,
                                                  bool(native_stages & {"normalize_corners", "corner_scores"}),
                                                  bool(native_stages & set(REPAIR_STAGE_NAMES)), bool(profile_tests),
                                                  "profile_quality" in native_stages,
                                                  "finger_check" in native_stages)
            native = NativePreprocess(library, native_stages)
            if profile_tests:
                profile_native = NativeProfiles(library)
                if args.self_test:
                    profile_checks = profile_self_test(profile_native, args.dll.resolve())
            if args.self_test and repair_selected:
                native_checks = native_repair_self_test(native)
        for fixture in tests:
            is_repair = fixture["stage"] in REPAIR_STAGE_NAMES
            if is_repair:
                record, image, mask, calls = run_dll_repair_fixture(dll, fixture, args.observe)
                result = dict(repair_fixture_identity(fixture), dll=record, helper_calls=calls)
            else:
                record, image, calls = run_dll_fixture(dll, fixture, args.observe)
                result = dict(fixture, input_sha256=digest(synthetic_image(fixture["kind"], fixture["width"], fixture["height"])),
                              dll=record, helper_calls=calls)
            if args.verify_repeat:
                if is_repair:
                    repeat, repeat_image, repeat_mask, repeat_calls = run_dll_repair_fixture(dll, fixture, args.observe)
                    if repeat_mask != mask:
                        raise OracleError(f"Non-repeatable entire DLL mask/padding: {fixture['name']}")
                else:
                    repeat, repeat_image, repeat_calls = run_dll_fixture(dll, fixture, args.observe)
                if repeat != record or repeat_image != image or repeat_calls != calls:
                    raise OracleError(f"Non-repeatable DLL stage: {fixture['name']}")
                result["repeat_equal"] = True
            if native and fixture["stage"] in native.functions:
                if is_repair:
                    actual, actual_image, actual_mask = native.run_repair(fixture)
                    state = compare_repair_outputs(record, image, mask, actual, actual_image, actual_mask)
                    equal = state.pop("equal")
                    result.update(state)
                    fields = ["native_api_status_zero", "algorithm_scalar", "all_5356_image_bytes",
                              "all_5357_mask_bytes_including_explicit_padding", "caller_layout_and_guards"]
                else:
                    actual, actual_image = native.run(fixture)
                    if fixture["stage"] == "corner_scores":
                        equal = (actual["return_code"] == 0 and actual["corner_scores"] == record["corner_scores"]
                                 and actual["input_unchanged"])
                        fields = ["native_success_code", "four_corner_scores", "native_input_unchanged"]
                    elif fixture["stage"] == "profile_quality":
                        equal = (actual["return_code"] == 0 and actual["quality_result"] == record["quality_result"]
                                 and actual["input_unchanged"])
                        fields = ["native_success_code", "quality_corner4_corner8_mean", "native_input_unchanged"]
                    elif fixture["stage"] == "finger_check":
                        equal = (actual["return_code"] == 0 and actual["finger_result"] == record["finger_result"]
                                 and actual["input_unchanged"])
                        fields = ["native_success_code", "ridge_bands_and_detect_percentage", "native_input_unchanged"]
                    else:
                        equal = actual["return_code"] == 0 and actual["value"] == record["value"] and actual_image == image
                        fields = ["native_success_code", "value", "all_pixel_bytes"]
                result.update(native=actual, equal=equal, compared_fields=fields)
                if not equal:
                    differences.append(fixture["name"])
                    if fixture["stage"] == "corner_scores":
                        candidate_scores = actual["corner_scores"] or [None] * 4
                        score_differences = [(index, reference, candidate) for index, (reference, candidate)
                                             in enumerate(zip(record["corner_scores"], candidate_scores)) if reference != candidate]
                        result["different_score_count"] = len(score_differences)
                        if score_differences:
                            index, reference, candidate = score_differences[0]
                            result["first_score_difference"] = dict(index=index, buffer_offset=(0, 9, 40, 49)[index],
                                                                    dll=reference, native=candidate)
                    elif not is_repair:
                        pixels_different = [(index, reference, candidate) for index, (reference, candidate)
                                            in enumerate(zip(image, actual_image)) if reference != candidate]
                        result["different_pixel_count"] = len(pixels_different)
                        if pixels_different:
                            index, reference, candidate = pixels_different[0]
                            width = record.get("output_width", fixture["width"])
                            result["first_pixel_difference"] = dict(index=index, x=index % width, y=index // width,
                                                                   dll=reference, native=candidate)
            else:
                result["native_comparison"] = "not requested" if not native else "no verified native API for this stage"
            results.append(result)
        if profile_tests:
            profiles_report = run_profiles_group(args.dll.resolve(), profile_tests, profile_native, args.verify_repeat,
                                                 args.observe, args.instruction_limit, args.timeout_ms)
    compared = sum("native" in result for result in results)
    native_agreement = not differences if compared else None
    full_coverage = compared == len(results)
    repair_results = [item for item in results if item["stage"] in REPAIR_STAGE_NAMES]
    repair_compared = [item for item in repair_results if "native" in item]
    repair_native_agreement = (all(item["equal"] for item in repair_compared)
                               if repair_results and len(repair_compared) == len(repair_results) else None)
    mask_read_indices = [item["dll"]["memory_observation"]["maximum_mask_read_index"]
                         for item in repair_results if item["dll"]["memory_observation"]["maximum_mask_read_index"] is not None]
    status = "vendor-synthetic-observed" if args.observe else "vendor-synthetic-validated"
    if compared:
        status = ("native-differential-" if full_coverage else "partial-native-differential-") + ("differences" if differences else "validated")
    if not results and profile_tests:
        status = "legacy-not-selected"
    elif profiles_report is not None:
        if profiles_report["coverage_exclusions"]:
            status = "combined-profiles-not-fully-covered"
        elif profiles_report["differences"]:
            status = "combined-differences"
    report = dict(schema=1, dll_sha256=EXPECTED_SHA256, status=status,
                  scope="selected pure synthetic stages only; not a full preprocessing profile or device test",
                  full_profile_agreement=None,
                  fixture_count=len(results), distinct_input_count=len({item["input_sha256"] for item in results}),
                  fixtures_by_stage=dict(collections.Counter(item["stage"] for item in results)),
                  fixtures_by_group=dict(collections.Counter(fixture_group(item["stage"]) for item in results)),
                  native_comparisons_by_group=dict(collections.Counter(fixture_group(item["stage"]) for item in results if "native" in item)),
                  compared_fixture_count=compared, native_agreement=native_agreement,
                  preprocess_agreement=native_agreement if full_coverage else None,
                  repair_fixture_count=len(repair_results), repair_compared_fixture_count=len(repair_compared),
                  repair_native_agreement=repair_native_agreement,
                  repair_control_agreement=all(item["dll"]["control_agreement"] for item in repair_results) if repair_results else None,
                  repair_vendor_regression_agreement=True if repair_results and not args.observe else None,
                  repair_distinct_storage_input_count=len({(item["input_sha256"], item["input_mask"]["mask_storage_sha256"])
                                                           for item in repair_results}),
                  repair_maximum_mask_read_index_observed=max(mask_read_indices, default=None),
                  repair_storage_model="explicit image[5356] and mask[5356]+pad; canaries/zero heap never supply padding",
                  repair_mask_values="explicit 0/1/2/255; rare packed controls also explicitly place 128/127 high bytes",
                  repair_coverage_exclusions=[dict(stages=["repair_pixels"], masks=["all-one", "all-255", "dense/large-cluster"],
                                                  rounds=[1, 2], status="not-in-differential-coverage",
                                                  reason="extreme dense work is not counted as passing under the fixed default 20M/3s budget")]
                                             if repair_results else [],
                  native_compared_stages=sorted({item["stage"] for item in results if "native" in item}),
                  native_uncompared_stages=sorted({item["stage"] for item in results if "native" not in item}),
                  native_build=native_build, differences=differences, results=results,
                  results_sha256=canonical_digest(results), self_tests=checks,
                  self_test_runtime=self_test_runtime, repair_self_tests=repair_checks,
                  repair_self_test_runtime=repair_self_test_runtime, native_repair_self_tests=native_checks,
                  runtime=dll.report())
    if profiles_report is not None:
        profiles_report["self_tests"] = profile_checks
        report["profiles"] = profiles_report
        report["profiles_native_build"] = native_build
    print(json.dumps(report, indent=2, sort_keys=True))
    if profiles_report and profiles_report["coverage_exclusions"]:
        return 2
    return 1 if differences or (profiles_report and profiles_report["differences"]) else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OracleError, OSError, ValueError, struct.error, subprocess.SubprocessError) as exc:
        print(f"oracle error: {exc}", file=sys.stderr)
        if isinstance(exc, subprocess.CalledProcessError) and exc.stderr:
            print(exc.stderr, file=sys.stderr)
        sys.exit(2)
    except Exception as exc:
        print(f"oracle error: unexpected {type(exc).__name__}: {exc}", file=sys.stderr)
        sys.exit(2)
