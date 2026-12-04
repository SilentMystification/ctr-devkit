#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""Luma3DS exception dumps (sdmc:/luma/dumps/arm11|arm9/crash_dump_*.dmp): parse and symbolize.

    lumadump.py crash_dump_00000023.dmp [...] [--elf app.elf --process NAME | --title TID]

The format is Luma3DS's (arm9/source/exceptions.c, detectAndProcessExceptionDumps): a 40-byte
header (magic DEADC0DE DEADCAFE, version minor/major, processor 9 or 11, core, exception type,
total size, then the sizes of the register, code, stack and additional parts), the registers
(ARM11: r0-r12 sp lr pc cpsr dfsr ifsr far fpexc fpinst fpinst2), the code before and at pc, the
stack from sp, and for ARM11 the process name (8 bytes) and title ID (8 bytes).

pc, lr and the stack words that point into an ELF's code are symbolized when an ELF is given and
the dump's process is that ELF's (--process NAME or --title TID; with neither, every ARM11 dump).
`devupdate.py luma-dumps` pulls the files from the console and runs this. Development use only.
"""
import argparse
import bisect
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "arm9link"))
import a9l_decode  # noqa: E402  (the arm9link hang dump inside an ARM9 dump's additional data)

MAGIC = (0xDEADC0DE, 0xDEADCAFE)
TYPES = ["FIQ", "undefined instruction", "prefetch abort", "data abort"]
REGS11 = "r0 r1 r2 r3 r4 r5 r6 r7 r8 r9 r10 r11 r12 sp lr pc cpsr dfsr ifsr far fpexc fpinst fpinst2".split()
REGS9 = "r0 r1 r2 r3 r4 r5 r6 r7 r8 r9 r10 r11 r12 sp lr pc cpsr".split()
# (value of FSR bits 0-3, with bit 10 as bit 4) -> name, as Luma3DS prints them
FSR_NAMES = {0b1: "Alignment", 0b100: "Instr.cache maintenance op.", 0b1100: "Ext.Abort on translation - Lv1",
             0b1110: "Ext.Abort on translation - Lv2", 0b101: "Translation - Section", 0b111: "Translation - Page",
             0b11: "Access bit - Section", 0b110: "Access bit - Page", 0b1001: "Domain - Section",
             0b1011: "Domain - Page", 0b1101: "Permission - Section", 0b1111: "Permission - Page",
             0b1000: "Precise External Abort", 0b10110: "Imprecise External Abort", 0b10: "Debug event"}


class DumpError(ValueError):
    pass


def parse(data):
    """A dict: processor, core, version, type (text), regs (name -> value), code (bytes), stack
    (list of words from sp), process, title_id, notes (list of text)."""
    if len(data) < 40:
        raise DumpError("shorter than the 40-byte header")
    m0, m1, vmin, vmaj, proc, core, typ, total, rsz, csz, ssz, asz = struct.unpack_from("<2I4H6I", data, 0)
    if (m0, m1) != MAGIC:
        raise DumpError(f"bad magic {m0:08x} {m1:08x}")
    if 40 + rsz + csz + ssz + asz > len(data):
        raise DumpError(f"sizes {rsz}+{csz}+{ssz}+{asz} past the file ({len(data)} bytes)")
    o = 40
    words = struct.unpack_from(f"<{rsz // 4}I", data, o)
    names = REGS11 if proc == 11 else REGS9
    regs = {names[i] if i < len(names) else f"x{i}": v for i, v in enumerate(words)}
    o += rsz
    code = data[o:o + csz]
    o += csz
    stack = list(struct.unpack_from(f"<{ssz // 4}I", data, o))
    o += ssz
    add = data[o:o + asz]
    d = {"processor": proc, "core": core, "version": f"{vmaj}.{vmin}", "type_id": typ,
         "type": TYPES[typ] if typ < len(TYPES) else f"type {typ}", "regs": regs, "code": code, "stack": stack,
         "process": None, "title_id": None, "notes": []}
    if proc == 9 and a9l_decode.is_a9l_dump(add):
        try:
            d["a9l"] = a9l_decode.parse_dump(add)
        except a9l_decode.A9lError as e:
            d["notes"].append(f"arm9link dump: {e}")
    if proc == 11 and len(add) >= 16:
        d["process"] = add[:8].split(b"\0")[0].decode(errors="replace")
        d["title_id"] = struct.unpack_from("<Q", add, 8)[0]
    pc_instr = struct.unpack_from("<I", code, len(code) - 4)[0] if len(code) >= 4 else None
    thumb = bool(regs.get("cpsr", 0) & 0x20)
    if typ == 1 and pc_instr is not None and not thumb:
        if pc_instr == 0xE12FFF7F:
            d["notes"].append("kernel panic (bkpt)")
        elif pc_instr == 0xEF00003C:
            d["notes"].append("svcBreak")
        elif pc_instr == 0xE7F000F0:
            d["notes"].append("udf #0: __builtin_trap() (Luma3DS sysmodules' panic())")
    if proc == 11 and typ >= 2:
        fsr = regs.get("ifsr" if typ == 2 else "dfsr", 0)
        key = (fsr & 0xF) | ((fsr >> 6) & 0x10)
        d["notes"].append(f"fault status: {FSR_NAMES.get(key, f'{fsr:#x}')}")
        if typ == 3:
            d["notes"].append(f"far {regs.get('far', 0):08x} ({'write' if regs.get('dfsr', 0) & (1 << 11) else 'read'})")
    return d


class Symbols:
    """Function names from an ELF: addr2line when found, else the symbol table (nm)."""

    def __init__(self, elf):
        self.elf = str(elf)
        tools = Path("/opt/devkitpro/devkitARM/bin")
        self.a2l = shutil.which("arm-none-eabi-addr2line") or (str(tools / "arm-none-eabi-addr2line")
                                                               if (tools / "arm-none-eabi-addr2line").exists() else None)
        nm = shutil.which("arm-none-eabi-nm") or (str(tools / "arm-none-eabi-nm") if (tools / "arm-none-eabi-nm").exists() else "nm")
        out = subprocess.run([nm, "-n", "-S", "--defined-only", self.elf], capture_output=True, text=True).stdout
        self.syms = []
        for line in out.splitlines():
            p = line.split()
            if len(p) == 4 and p[2] in "tTwW":
                self.syms.append((int(p[0], 16), int(p[1], 16), p[3]))
            elif len(p) == 3 and p[1] in "tTwW":
                self.syms.append((int(p[0], 16), 0, p[2]))
        self.addrs = [s[0] for s in self.syms]
        self.lo = self.syms[0][0] if self.syms else 0
        self.hi = max((a + max(s, 4) for a, s, _ in self.syms), default=0)

    def in_code(self, addr):
        return self.lo <= addr < self.hi

    def name(self, addr):
        """func+off: the sized symbol (a function) that covers addr; else the nearest one below
        (a label, a size-less stub) when no sized symbol covers it."""
        i = bisect.bisect_right(self.addrs, addr) - 1
        if i < 0:
            return None
        for k in range(i, max(-1, i - 256), -1):
            a, s, n = self.syms[k]
            if s and a <= addr < a + s:
                return f"{n}+0x{addr - a:x}"
        a, s, n = self.syms[i]
        if s and addr >= a + s:
            return None
        return f"{n}+0x{addr - a:x}"

    def lines(self, addrs):
        """addr -> "func+off (file:line)"."""
        out = {a: self.name(a) or "?" for a in addrs}
        if self.a2l and addrs:
            r = subprocess.run([self.a2l, "-f", "-C", "-e", self.elf] + [f"{a:x}" for a in addrs],
                               capture_output=True, text=True)
            parts = r.stdout.splitlines()
            for i, a in enumerate(addrs):
                if 2 * i + 1 < len(parts) and not parts[2 * i + 1].startswith("??"):
                    out[a] = f"{out[a]} ({parts[2 * i + 1].split('/')[-1]})"
        return out


def matches(d, process=None, title=None):
    if d["processor"] != 11:
        return False
    if title is not None:
        return d["title_id"] == title
    if process is not None:
        return d["process"] == process
    return True


def format_dump(d, name="", syms=None, process=None, title=None):
    r = d["regs"]
    lines = [f"{name}: ARM{d['processor']} core {d['core']} {d['type']} (dump v{d['version']})"]
    if d["process"] is not None:
        lines.append(f"  process {d['process']} title {d['title_id']:016x}")
    for n in d["notes"]:
        lines.append(f"  {n}")
    regline = " ".join(f"{k}={v:08x}" for k, v in r.items())
    lines.append(f"  {regline}")
    if syms is not None and matches(d, process, title):
        want = [r[k] for k in ("pc", "lr") if k in r]
        stack_code = [(i, w) for i, w in enumerate(d["stack"]) if syms.in_code(w & ~1)]
        names = syms.lines(sorted(set([w & ~1 for w in want] + [w & ~1 for _, w in stack_code])))
        for k in ("pc", "lr"):
            if k in r:
                lines.append(f"  {k} {r[k]:08x} {names.get(r[k] & ~1, '?')}")
        for i, w in stack_code:
            lines.append(f"  [sp+{4 * i:03x}] {w:08x} {names.get(w & ~1, '?')}")
    elif syms is not None and d["processor"] == 11:
        lines.append("  (not the ELF's process: not symbolized; --process/--title choose it)")
    if d.get("a9l"):  # the arm9link hang dump: block, game crash area, history (format strings from the ELF)
        lines += a9l_decode.format_dump(d["a9l"], syms.elf if syms is not None else None)
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dumps", nargs="+", type=Path)
    ap.add_argument("--elf", type=Path, help="symbolize the dumps of this ELF's process")
    ap.add_argument("--process", help="the ELF's process name (ExHeader name, e.g. from the RSF Title)")
    ap.add_argument("--title", type=lambda s: int(s, 16), help="the ELF's title ID (hex)")
    a = ap.parse_args(argv)
    syms = Symbols(a.elf) if a.elf else None
    rc = 0
    for p in a.dumps:
        try:
            print(format_dump(parse(p.read_bytes()), p.name, syms, a.process, a.title))
        except (OSError, DumpError) as e:
            print(f"{p}: {e}")
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
