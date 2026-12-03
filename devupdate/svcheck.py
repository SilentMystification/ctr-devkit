#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""Check a system-module CXI or CIA the way Luma3DS's loader will load it, on the PC.

    svcheck.py build/3ds/supervisor/ctrdk-supervisor.cia [--title 0004013000FD8A02]

Every failure in loader's LoadProcess ends in its panic(): the console stops (2026-11-30: the
owner's New 3DS, loader undefined instruction at its panic, docs/CTR_DEVKIT_PLAN.md "Supervisor:
boot safety"). These checks mirror loader.c (LoadProcessImpl, loadCode, lzss_decompress) and
patcher.c (readSysmoduleCxiCode), plus PM's title-ID rule (F4):
  - NCCH magic, program ID = ExHeader ID = --title, low byte 02;
  - NoCrypto set (the SD route reads the file raw; the app's preflight requires it too);
  - an ExeFS with .code inside the file;
  - a memory-region kernel descriptor (LoadProcessImpl returns an error without one);
  - the .code decompressed with loader's own LZSS algorithm (ported here) fits the code set's
    pages, and the decompressed text starts with an ARM instruction;
  - no dependencies (PM would load them first; a missing one fails the start).
Exit 0 when every check passes. `devupdate.py supervisor self-update` and `supervisor push` of
the module run this first.
"""
import argparse
import struct
import sys
from pathlib import Path


class CheckError(Exception):
    pass


def ncch_from(data):
    """The NCCH bytes of a CXI, or of a CIA's first content."""
    if data[0x100:0x104] == b"NCCH":
        return data
    hs, _typ, _ver, cs, ts, tmd, _meta, csize = struct.unpack_from("<IHHIIIIQ", data, 0)
    a = lambda x: (x + 63) & ~63  # noqa: E731
    off = a(hs) + a(cs) + a(ts) + a(tmd)
    n = data[off:off + csize]
    if n[0x100:0x104] != b"NCCH":
        raise CheckError("neither a CXI nor a CIA whose first content is an NCCH")
    return n


def lzss_decompress(comp):
    """Luma3DS loader.c lzss_decompress on a bytearray holding the compressed .code: returns the
    decompressed bytes (len(comp) + the footer's extra size)."""
    top_bottom, extra = struct.unpack_from("<II", comp, len(comp) - 8)
    buf = bytearray(comp) + bytearray(extra)
    end = len(comp)
    out = end + extra
    src = end - (top_bottom >> 24)
    stop = end - (top_bottom & 0xFFFFFF)
    if stop < 0 or src > end:
        raise CheckError(f"bad LZSS footer {top_bottom:08x}")
    while src > stop:
        src -= 1
        ctrl = buf[src]
        for _ in range(8):
            if ctrl & 0x80:
                hi, lo = buf[src - 1], buf[src - 2]
                src -= 2
                disp = ((lo | hi << 8) & 0x0FFF) + 2
                for _k in range((hi >> 4) + 3):
                    if out + disp >= len(buf) or out - 1 < 0:
                        raise CheckError("LZSS reference outside the buffer")
                    v = buf[out + disp]
                    out -= 1
                    buf[out] = v
            else:
                src -= 1
                out -= 1
                buf[out] = buf[src]
            ctrl = (ctrl << 1) & 0xFF
            if src <= stop:
                break
    return bytes(buf)


def check(data, title=None):
    """A list of (ok, text) results; raises CheckError when the file cannot be read as an NCCH."""
    n = ncch_from(data)
    res = []
    pid = struct.unpack_from("<Q", n, 0x118)[0]
    flags = n[0x188:0x190]
    exh = n[0x200:0x600]
    exh_pid = struct.unpack_from("<Q", exh, 0x200)[0]
    want = title if title is not None else exh_pid
    res.append((pid == exh_pid == want, f"program ID {pid:016x}, ExHeader {exh_pid:016x}, wanted {want:016x}"))
    if (pid >> 32) == 0x00040130:
        res.append(((pid & 0xFF) == 0x02, f"system-module title low byte {pid & 0xFF:02x} (PM panics unless 02, F4)"))
    res.append((bool(flags[7] & 4), f"NCCH flags {flags.hex()}: NoCrypto {'set' if flags[7] & 4 else 'NOT set'}"))
    # ARM11 local caps at ExHeader 0x200: byte 0xF is the main thread's priority. makerom adds 32 to the rsf value;
    # above 63 the main thread never runs while PM reports the process as running (2026-12-03, port 5051).
    prio = exh[0x20F]
    res.append((prio <= 63, f"main thread priority {prio} (must be 0-63; rsf value + 32)"))
    unit = 0x200 << flags[6]
    exefs, exefs_size = struct.unpack_from("<II", n, 0x1A0)
    exefs *= unit
    exefs_size *= unit
    ok_exefs = exefs >= 0x600 and exefs + 0x200 <= len(n)
    res.append((ok_exefs, f"ExeFS at {exefs:#x} size {exefs_size:#x} (file {len(n):#x})"))
    if not ok_exefs:
        return res
    code = None
    for i in range(8):
        name, off, size = struct.unpack_from("<8sII", n, exefs + 16 * i)
        if name.rstrip(b"\0") == b".code":
            start = exefs + 0x200 + off
            code = n[start:start + size]
            res.append((size > 0 and start + size <= len(n), f".code {size:#x} bytes at {start:#x}"))
    if code is None:
        res.append((False, "no .code in the ExeFS"))
        return res
    region = 0
    for i in range(28):
        d = struct.unpack_from("<I", exh, 0x370 + 4 * i)[0]
        if d >> 23 == 0x1FE:
            region = d & 0xF00
    res.append((region != 0, f"memory region descriptor {region >> 8} ({ {1: 'application', 2: 'system', 3: 'base'}.get(region >> 8, 'missing') })"))
    sizes = [struct.unpack_from("<III", exh, o) for o in (0x10, 0x20, 0x30)]  # (address, pages, size)
    pages = sum((s[2] + 0xFFF) >> 12 for s in sizes)
    compressed = bool(exh[0xD] & 1)
    full = code
    if compressed:
        try:
            full = lzss_decompress(bytearray(code))
            res.append((True, f"LZSS: {len(code):#x} -> {len(full):#x} bytes"))
        except (CheckError, struct.error, IndexError) as e:
            res.append((False, f"LZSS: {e}"))
            return res
    res.append((len(full) <= pages << 12 and len(code) <= pages << 12,
                f"code {len(full):#x} bytes into {pages} pages ({pages << 12:#x}); text {sizes[0][2]:#x} ro {sizes[1][2]:#x} data {sizes[2][2]:#x}"))
    first = struct.unpack_from("<I", full, 0)[0] if len(full) >= 4 else 0
    res.append((first >> 28 in (0xE, 0xF) or first >> 24 == 0xEA, f"first text word {first:08x} (an ARM instruction)"))
    deps = [struct.unpack_from("<Q", exh, 0x40 + 8 * i)[0] for i in range(48)]
    deps = [d for d in deps if d]
    res.append((not deps, f"dependencies: {', '.join(f'{d:016x}' for d in deps) or 'none'}"))
    return res


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file", type=Path)
    ap.add_argument("--title", type=lambda s: int(s, 16), default=0x0004013000FD8A02)
    a = ap.parse_args(argv)
    try:
        res = check(a.file.read_bytes(), a.title)
    except (OSError, CheckError, struct.error) as e:
        print(f"svcheck: {a.file}: {e}")
        return 1
    bad = 0
    for ok, text in res:
        print(f"  {'ok  ' if ok else 'FAIL'} {text}")
        bad += not ok
    print(f"svcheck: {a.file}: {'loads' if not bad else f'{bad} check(s) failed: do not install'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
