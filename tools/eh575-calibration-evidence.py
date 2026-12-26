#!/usr/bin/env python3
"""Synthetic EH575 scalar and padding checks. Run with python -I -B; no device input.

Only pinned arithmetic slices, repair code, tables, the stack probe, cookie check
and the observed B848 copy path are mapped into Unicorn. Never host-load a DLL.
The existing preprocessing oracle's DLL pin, allowlist and goldens stay intact.
"""

import argparse
import ctypes as C
import hashlib
import json
from pathlib import Path
import runpy
import struct
import sys
import tempfile
from types import SimpleNamespace


ROOT = Path(__file__).resolve().parents[1]
ORACLE = ROOT / 'tools' / 'egis0575-preprocess-oracle.py'
SOURCE = ROOT / 'libfprint/libfprint/drivers/egis0575/egis0575-preprocess.c'
ACER_SHA = '25704878eb4b15b41bf9389d2af0c6e44e830ad9c890f4fef2e710110c7b2631'
TARGET_SHA = '1df4903d618a7813d0072ef8ac2aa3f7657071aab2e835740bda63f0398ebf2b'
TARGET = SimpleNamespace(
    name='b848', sha=TARGET_SHA, length=554112, version_ls=0x20001,
    entry=0xB848, frame=0x1548, probe_read=0x20F1C, pair_read=0xB89F,
    pair_write=0xB8A6, gradient=0x4F61, repair=0x4CB0, returned=0xB8D0,
    code=((0xB848, 0xB8EB), (0x4CB0, 0x5123), (0x5254, 0x5358),
          (0x20F00, 0x20F51), (0x20970, 0x20988), (0x21950, 0x21990), (0x21AE0, 0x21BDC)),
    data=((0x238B0, 64), (0x238F0, 129), (0x3B888, 8), (0x3B8B0, 8), (0x3C794, 1)))
ACER = SimpleNamespace(
    name='acer', sha=ACER_SHA, length=625888, version_ls=0x10001,
    entry=0xC0F8, frame=0x1538, probe_read=0x20C4C, pair_read=0xC1D7,
    pair_write=0xC1DF, gradient=0x5466, repair=0x51C0, returned=0xC205,
    code=((0xC0F8, 0xC21D), (0x51C0, 0x535E), (0x5360, 0x565E),
          (0x57A4, 0x58AF), (0x20C30, 0x20C7E), (0x1FE50, 0x1FE66)),
    data=((0x2D5B0, 129), (0x2D640, 64), (0x4A880, 8)))
N = 103 * 52
PADS = (0, 1, 2, 252, 253, 254, 255)
# Pair starts, rotate noise left by one, exceptional pad, index, ordinary and
# exceptional pixel values, remaining. Pairs are clipped at the last pixel.
CASES = (
    ((4835,), 0, 0, 4836, 112, 79, 0),
    ((4528, 5150), 0, 255, 4529, 105, 139, 0),
    ((4528, 5150, 5253), 0, 254, 4529, 105, 139, 0),
    ((5249, 5150, 5253), 0, 253, 5249, 84, 128, 0),
    ((5351, 5150, 5253), 1, 252, 5352, 165, 117, 0),
    ((5355,), 0, None, None, None, None, 1),
    ((5354,), 0, None, None, None, None, 2),
    ((5353, 5355), 0, None, None, None, None, 2),
)


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def pinned_image(path, spec):
    with path.open('rb') as f:
        data = f.read(spec.length + 1)
    check(len(data) == spec.length and hashlib.sha256(data).hexdigest() == spec.sha,
          f'{spec.name}: DLL size/SHA-256 mismatch')
    import pefile
    pe = pefile.PE(data=data)
    version = pe.VS_FIXEDFILEINFO[0]
    check(pe.FILE_HEADER.Machine == 0x8664 and pe.OPTIONAL_HEADER.Magic == 0x20B
          and pe.OPTIONAL_HEADER.ImageBase == 0x180000000 and version.FileVersionMS == 0x30007
          and version.FileVersionLS == spec.version_ls, 'Unexpected PE layout or version')
    return pe.get_memory_mapped_image()


def check_target_scalars(pe):
    """Only run the arithmetic slices between calls, using invented register data.

    No TLS, logging, USB or cache calls are mapped or stubbed. In particular,
    0D values and the successive mode-1 readings are test inputs, not outputs.
    """
    import unicorn as U
    from unicorn import x86_const as X

    base, stack, cal, tls = 0x180000000, 0x70000000, 0x40000000, 0x41000000
    check((pe[0x3B7B0], pe[0x3B7AC], pe[0x33920:0x33924]) == (5, 80, bytes(4)),
          'Unexpected sensor gain, margin or sensor branch selector')
    slices = ((0x8CAE, 0x8CC8), (0x8D07, 0x8D12), (0x82BE, 0x82C6),
              (0x82D0, 0x82E2), (0x8311, 0x8326), (0x838F, 0x8395))
    cases = ((32, [127], 32), (32, [128, 127], 31), (2, [129, 255], 0),
             (1, [176], 0), (0, [128, 1], 255), (255, [0], 255))
    for level, measurements, expected_level in cases:
        uc = U.Uc(U.UC_ARCH_X86, U.UC_MODE_64)
        uc.mem_map(base + 0x8000, 4096, U.UC_PROT_READ | U.UC_PROT_EXEC)
        uc.mem_write(base + 0x8000, b'\xcc' * 4096)
        for lo, hi in slices:
            uc.mem_write(base + lo, pe[lo:hi])
        for page in (0x33000, 0x3B000):
            uc.mem_map(base + page, 4096, U.UC_PROT_READ)
        uc.mem_write(base + 0x33920, pe[0x33920:0x33924])
        uc.mem_write(base + 0x3B7AC, pe[0x3B7AC:0x3B7B1])
        for page in (stack, cal, tls):
            uc.mem_map(page, 4096, U.UC_PROT_READ | U.UC_PROT_WRITE)
        uc.mem_write(tls, struct.pack('<Q', cal))
        uc.mem_write(cal, b'\xa5' * 16)
        uc.reg_write(X.UC_X86_REG_RAX, tls)
        uc.reg_write(X.UC_X86_REG_RSP, stack)

        def run(lo, stop):
            uc.emu_start(base + lo, base + stop, timeout=100_000, count=32)
            check(uc.reg_read(X.UC_X86_REG_RIP) == base + stop, 'Scalar slice did not reach expected exit')

        run(0x8CAE, 0x8D12)
        check(uc.reg_read(X.UC_X86_REG_RDI) == cal, 'Wrong scalar base')
        uc.mem_write(cal + 6, bytes([7, 9, level]))  # invented 62 0D 03 data
        uc.mem_write(cal + 9, b'\xab\xcd')  # sentinels for cached or unknown keys
        run(0x82BE, 0x82C6)
        for i, value in enumerate(measurements):
            uc.mem_write(stack + 0x60, bytes([value]))
            run(0x82D0, 0x8311 if i == len(measurements) - 1 else 0x82E2)
        run(0x8311, 0x8326)
        run(0x838F, 0x8395)
        expected = bytes([0xA5, 5, 15, 8, 32, 10, 7, 9, expected_level, 0xAB, 0xCD,
                          (measurements[-1] + 80) & 255, 0, 255, 0xA5, 0xA5])
        check(uc.mem_read(cal, 16) == expected, 'Unexpected scalar writes')
    return len(cases)


def dll_repair(spec, pe, raw, mask, pad, odd_tail, repeat):
    import unicorn as U
    from unicorn import x86_const as X

    base, stop = 0x180000000, 0x60010000
    stack, teb = 0x70000000, 0x61000000
    image, cal = 0x40002000 - N, 0x41002000 - N
    rsp = stack + 0x10000 - 0x208
    scratch = rsp - spec.frame + 0x30
    tail = scratch + N
    uc = U.Uc(U.UC_ARCH_X86, U.UC_MODE_64)
    rx, rw = U.UC_PROT_READ | U.UC_PROT_EXEC, U.UC_PROT_READ | U.UC_PROT_WRITE
    code = spec.code
    for page in sorted({p for lo, hi in code for p in range(lo & ~4095, hi, 4096)}):
        uc.mem_map(base + page, 4096, rx)
        uc.mem_write(base + page, b'\xcc' * 4096)
    for lo, hi in code:
        uc.mem_write(base + lo, pe[lo:hi])
    for page in sorted({start & ~4095 for start, _ in spec.data}):
        uc.mem_map(base + page, 4096, U.UC_PROT_READ)
    for start, size in spec.data:
        uc.mem_write(base + start, pe[start:start + size])
    uc.mem_map(stack, 0x10000, rw)
    uc.mem_write(stack, b'\xcc' * 0x10000)
    # B848's real probe saves R10 at S-0x30, overlapping W[N] at S-0x2c.
    # Different stack poison on repeat; neither poison equals the selected pad.
    poison = 0x5A if repeat else 0xA5
    check(poison != pad, 'Initial stack must differ from the selected byte')
    r10 = 0xC3D4E50012345678 | ((pad if spec is TARGET else 0x37) << 32)
    uc.mem_write(tail, bytes([poison if spec is TARGET else pad]))
    uc.reg_write(X.UC_X86_REG_R10, r10)
    uc.mem_map(teb, 4096, U.UC_PROT_READ)
    uc.mem_write(teb + 16, struct.pack('<Q', stack))
    uc.reg_write(X.UC_X86_REG_GS_BASE, teb)
    uc.mem_map(0x40000000, 8192, rw)
    uc.mem_map(0x41000000, 8192, U.UC_PROT_READ)
    uc.mem_write(image, raw)
    uc.mem_write(cal, mask)
    uc.mem_write(rsp, struct.pack('<Q', stop))
    uc.mem_write(rsp + 0x28, struct.pack('<Q', 2))
    for reg, value in ((X.UC_X86_REG_RSP, rsp), (X.UC_X86_REG_RCX, image),
                       (X.UC_X86_REG_RDX, 103), (X.UC_X86_REG_R8, 52),
                       (X.UC_X86_REG_R9, cal)):
        uc.reg_write(reg, value)

    events, before, results, copy_checks = [], [], [], []

    def observe(mem, access, addr, size, value, _):
        pc = mem.reg_read(X.UC_X86_REG_RIP) - base
        if addr >= teb and addr < teb + 4096:
            check((pc, addr, size) == (spec.probe_read, teb + 16, 8), 'Unexpected TEB access')
        elif spec is TARGET and pc in (0x20F04, 0x20F42):
            check((addr, size) == (tail - 4, 8), 'Incorrect R10 spill address')
            if pc == 0x20F04:
                check(access == U.UC_MEM_WRITE and value & ((1 << 64) - 1) == r10
                      and mem.mem_read(tail, 1)[0] == poison, 'R10 spill mismatch')
            else:
                check(access == U.UC_MEM_READ and mem.mem_read(addr, 8) == struct.pack('<Q', r10),
                      'R10 restore mismatch')
            events.append(pc)
        elif addr + size > tail:
            check(addr + size == tail + 1, 'Access beyond scratch[N]')
            check((pc, access, size) in ((spec.pair_read, U.UC_MEM_READ, 1),
                  (spec.pair_write, U.UC_MEM_WRITE, 1), (spec.gradient, U.UC_MEM_READ, 4)),
                  'Unexpected scratch[N] access')
            if spec is TARGET and pc == spec.gradient:
                check((mem.reg_read(X.UC_X86_REG_EBX), mem.reg_read(X.UC_X86_REG_EDI)) == (101, 50),
                      'Wrong B848 gradient coordinates')
            events.append(pc)

    def block(mem, addr, size, _):
        pc = addr - base
        check(any(lo <= pc and pc + size <= hi for lo, hi in code), 'Unexpected basic block')
        if spec is TARGET and pc in (0x21950, 0xB886):
            if pc == 0x21950:
                check((mem.reg_read(X.UC_X86_REG_RCX), mem.reg_read(X.UC_X86_REG_RDX),
                       mem.reg_read(X.UC_X86_REG_R8)) == (scratch, cal, N), 'Wrong copy arguments')
            else:
                check(mem.mem_read(scratch, N) == mask, 'Copy mismatch')
            check(mem.mem_read(tail, 1)[0] == pad, 'Unexpected padding before pair scan')
            copy_checks.append(pc)
        if pc == spec.repair:
            check(mem.reg_read(X.UC_X86_REG_R9) == scratch, 'Wrong scratch base')
            before.append(bytes(mem.mem_read(scratch, N + 1)))
        if pc == spec.returned:
            results.append(mem.reg_read(X.UC_X86_REG_EAX))  # Low-level result before cookie check.

    uc.hook_add(U.UC_HOOK_BLOCK, block)
    uc.hook_add(U.UC_HOOK_MEM_READ, observe, begin=teb, end=teb + 4095)
    uc.hook_add(U.UC_HOOK_MEM_READ | U.UC_HOOK_MEM_WRITE, observe, begin=tail - 4, end=tail + 3)
    uc.emu_start(base + spec.entry, stop, timeout=3_000_000, count=20_000_000)
    check(uc.reg_read(X.UC_X86_REG_RIP) == stop and len(results) == len(before) == 1,
          'Repair did not return exactly once within budget')
    if spec is TARGET:
        check(events[:2] == [0x20F04, 0x20F42] and events.count(0x20F04) == events.count(0x20F42) == 1
              and copy_checks == [0x21950, 0xB886],
              'Missing stack-probe or copy evidence')
    check(events.count(spec.pair_read) == int(odd_tail) and events.count(spec.pair_write) == int(odd_tail and pad != 1)
          and spec.gradient in events, 'Unexpected pair scan or gradient access')
    suffix = struct.pack('<Q', r10)[5:] if spec is TARGET else b'\xcc' * 3
    check(bytes(uc.mem_read(cal, N)) == mask and bytes(uc.mem_read(tail + 1, 3)) == suffix,
          'Calibration or scratch suffix changed')
    return before[0], bytes(uc.mem_read(image, N)), bytes(uc.mem_read(scratch, N + 1)), results[0]


def calibrated(o, native, raw, mask, pad):
    pixels, cal = o.GuardedNativeBytes(raw), o.GuardedNativeBytes(mask)
    image = o.NativeImage(103, 52, pixels.pointer)
    count = C.c_uint32(0xFFFFFFFF)
    status = native.calibrated(C.byref(image), cal.pointer, N, pad, C.byref(count))
    check(status == 0 and cal.read() == mask, 'C calibrated API failed or changed its input')
    return pixels.read(), count.value


def main():
    check(sys.flags.isolated, 'Use python -I -B')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dll', type=Path, help='Optional pinned target UMDF 3.7.2.1 (B848)')
    parser.add_argument('--acer-dll', type=Path, help='Optional pinned Acer UMDF 3.7.1.1 only')
    args = parser.parse_args()
    images = [(spec, pinned_image(path, spec)) for spec, path in ((TARGET, args.dll), (ACER, args.acer_dll)) if path]
    o = SimpleNamespace(**runpy.run_path(str(ORACLE)))
    check(o.EXPECTED_SHA256 == TARGET_SHA, 'Preprocessing oracle version changed')
    report = dict(oracle_sha256=o.digest(ORACLE.read_bytes()), stored_golden_dll_sha256=o.EXPECTED_SHA256,
                  b848_dll_sha256=TARGET_SHA if args.dll else None, b848_cases=0, b848_calls=0,
                  acer_dll_sha256=ACER_SHA if args.acer_dll else None, acer_cases=0,
                  acer_calls=0, c_cases=0, recorded_directions={}, full_profile_agreement=None,
                  b848_padding_source='entry_r10_bits_32_39' if args.dll else None)
    report['target_scalar_slice_cases'] = sum(check_target_scalars(pe) for spec, pe in images if spec is TARGET)
    with tempfile.TemporaryDirectory(prefix='eh575-padding-') as tmp:
        lib, metadata = o.build_native(SOURCE, tmp, repair=True)
        report['repair_source_sha256'] = metadata['repair_source_sha256']
        native = o.NativePreprocess(lib, o.REPAIR_STAGE_NAMES)
        report['host_controls'] = o.native_repair_self_test(native)
        for f in o.repair_fixtures():
            if f['mask_kind'] != 'pad-gate':
                continue
            result, image, storage = native.run_repair(f)
            expected = o.EXPECTED_REPAIR[o.repair_golden_key(f)][f['pad']]
            check(result['return_code'] == 0 and o.repair_golden_digest(f, result, image, storage) == expected,
                  'Mismatch against recorded direction golden')
            report['recorded_directions'][f['pad']] = result['value']
        check(report['recorded_directions'] == {0: 112, 1: 255, 2: 255, 255: 255}, 'Missing pad-gate coverage')
        noise = o.synthetic_image('noise', 103, 52)
        records = []
        comparisons = {spec.name: [] for spec, _ in images}
        for starts, rotate, special, index, usual, changed, remaining in CASES:
            raw = noise[rotate:] + noise[:rotate]
            mask = bytes(int(i in starts or i - 1 in starts) for i in range(N))
            odd_tail = (N - len(mask.rstrip(b'\1'))) % 2 == 1
            baseline, _ = calibrated(o, native, raw, mask, 1)
            for pad in range(256):
                out, count = calibrated(o, native, raw, mask, pad)
                diff = [(i, a, b) for i, (a, b) in enumerate(zip(baseline, out)) if a != b]
                check(count == remaining and diff == ([(index, usual, changed)] if pad == special else []),
                      f'Unexpected sensitivity: {starts}, pad {pad}')
                records.append((starts, pad, o.digest(out), count))
                report['c_cases'] += 1
                if pad not in PADS:
                    continue
                work = mask + bytes([1 if odd_tail else pad])
                if pad in o.REPAIR_PADS:
                    check(o.profile_pair_prepass(mask, pad) == work, 'Oracle pair scan differs')
                low, pixels, after = native._run_repair_arrays(dict(stage='repair_pixels', rounds=2), raw, work)
                check(low['return_code'] == 0 and (pixels, low['value']) == (out, count), 'C composition differs')
                for spec, pe in images:
                    for repeat in range(2):
                        observed = dll_repair(spec, pe, raw, mask, pad, odd_tail, repeat)
                        check(observed == (work, out, after, count),
                              f'{spec.name} repair differs: {starts}, pad {pad}')
                        report[spec.name + '_calls'] += 1
                    comparisons[spec.name].append((starts, pad, *(o.digest(b) for b in observed[:3]), observed[3]))
                    report[spec.name + '_cases'] += 1
        check(report['c_cases'] == 2048 and report['acer_cases'] == (56 if args.acer_dll else 0)
              and report['b848_cases'] == (56 if args.dll else 0), 'Incomplete run')
        report['c_results_sha256'] = o.canonical_digest(records)
        for name, rows in comparisons.items():
            report[name + '_results_sha256'] = o.canonical_digest(rows)
    print(json.dumps(report, sort_keys=True, indent=2))


if __name__ == '__main__':
    main()
