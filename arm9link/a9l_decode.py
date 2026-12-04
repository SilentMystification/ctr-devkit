#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""arm9link host decoder: binary log records, frame records and the ARM9 hang dump.

    a9l_decode.py --elf game.elf --records ring.bin        # raw A9lRecHdr records (in-ring copy, history bytes)
    a9l_decode.py --elf game.elf --dump crash_dump_0000001.dmp   # a Luma ARM9 dump with an A9lDumpHdr inside
    devupdate.py luma-dumps --parse crash_dump_0000001.dmp --elf game.elf   # the same, through lumadump.py

Layout: libs/ctr-devkit/include/ctrdk/arm9link_proto.h (version 1). A log record holds the address of its format
string in the game ELF and up to six 32-bit arguments; the text is formatted here with C printf rules. The string is
read from the ELF's loadable segments (pure Python, no pyelftools). A format with %s cannot be decoded (the game
refuses to record one); it is shown as the format text with "<%s>" for the argument.
"""
import argparse
import re
import struct
import sys
from pathlib import Path

TICKS_PER_SEC = 268111856  # ARM11 system tick (SYSCLOCK_ARM11)

R_PAD, R_LOG, R_FRAME, R_EVENT, R_STATS, R_HISTORY = 0, 1, 2, 3, 16, 17
RTYPE = {R_PAD: "PAD", R_LOG: "LOG", R_FRAME: "FRAME", R_EVENT: "EVENT", R_STATS: "STATS", R_HISTORY: "HISTORY"}
LEVELS = {0: "E", 1: "W", 2: "I", 3: "D"}
ACT = {0: "none", 1: "hang seen (dry)", 2: "dumped", 3: "heap guard bad"}
FLAGS = [(1, "HANG_DRY"), (2, "HANG_DUMP"), (4, "RECORDER"), (8, "STATS"), (16, "HEAPAUDIT"), (32, "PAUSED")]
MAGIC = (0x6B643943, 0x9E3779B9, 0x7F4A7C15, 0x2545F491)
DUMP_MAGIC = (0x50444B44, 0x31474C39)
BLOCK_BYTES = 0x200
DUMP_HDR = struct.Struct("<8I")


class A9lError(ValueError):
    pass


# ---- ELF strings ----

class Elf:
    """Reads bytes at virtual addresses from an ELF32 little-endian file (program headers, PT_LOAD)."""

    def __init__(self, path):
        self.data = Path(path).read_bytes()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
            raise A9lError(f"{path}: not an ELF32 little-endian file")
        phoff, = struct.unpack_from("<I", d, 0x1C)
        phentsize, phnum = struct.unpack_from("<HH", d, 0x2A)
        self.segs = []
        for i in range(phnum):
            p_type, p_off, p_va, _pa, p_fsz, _msz = struct.unpack_from("<6I", d, phoff + i * phentsize)
            if p_type == 1 and p_fsz:
                self.segs.append((p_va, p_off, p_fsz))

    def cstr(self, va, limit=512):
        for base, off, size in self.segs:
            if base <= va < base + size:
                start = off + (va - base)
                end = min(off + size, start + limit)
                nul = self.data.find(b"\0", start, end)
                return self.data[start:end if nul < 0 else nul].decode("utf-8", "replace")
        return None


# ---- C printf ----

_SPEC = re.compile(r"%([-+ #0]*)(\d+)?(?:\.(\d*))?(hh|h|ll|l|z|t|j)?([diuxXocps%])")


def c_format(fmt, args):
    """printf for 32-bit integer arguments (d i u x X o c p); %s is shown as <%s>. Missing arguments show as <?>."""
    it = iter(args)

    def one(m):
        flags, width, prec, length, conv = m.groups()
        if conv == "%":
            return "%"
        try:
            v = next(it)
        except StopIteration:
            return "<?>"
        if conv == "s":
            return f"<%s 0x{v:08x}>"
        if conv == "c":
            body = chr(v & 0xFF)
        elif conv == "p":
            body = f"0x{v:x}"
        else:
            bits = 8 if length == "hh" else 16 if length == "h" else 32
            v &= (1 << bits) - 1
            if conv in "di" and v >> (bits - 1):
                v -= 1 << bits
            sign = ""
            if conv in "di":
                if v < 0:
                    sign, v = "-", -v
                elif "+" in flags:
                    sign = "+"
                elif " " in flags:
                    sign = " "
            digits = {"d": "%d", "i": "%d", "u": "%d", "x": "%x", "X": "%X", "o": "%o"}[conv] % v
            if prec is not None:
                digits = digits.rjust(int(prec or 0), "0")
                if int(prec or 0) == 0 and v == 0:
                    digits = ""
            pre = ""
            if "#" in flags and v != 0:
                pre = {"x": "0x", "X": "0X"}.get(conv, "")
                if conv == "o" and not digits.startswith("0"):
                    digits = "0" + digits
            body = sign + pre + digits
            if width and len(body) < int(width) and "-" not in flags and "0" in flags and prec is None:
                pad = int(width) - len(body)
                body = sign + pre + "0" * pad + digits
        if width and len(body) < int(width):
            body = body.ljust(int(width)) if "-" in flags else body.rjust(int(width))
        return body

    return _SPEC.sub(one, fmt)


def arg_count(fmt):
    return sum(1 for m in _SPEC.finditer(fmt) if m.group(5) != "%")


# ---- records ----

def iter_records(data, resync=True):
    """Yields (type, tick, payload bytes) for A9lRecHdr records. A PAD record is skipped. Data that does not start at a
    record boundary (the newest history bytes) is resynchronised: the first offset whose next 8 records chain."""
    def valid_at(o, depth=8):
        for _ in range(depth):
            if o == len(data):
                return True
            if o + 8 > len(data):
                return False
            t, sz, _tk = struct.unpack_from("<HHI", data, o)
            if sz < 8 or sz % 4 or o + sz > len(data) or t > 32:
                return False
            o += sz
        return True

    o = 0
    if resync and not valid_at(0):
        for k in range(4, len(data), 4):
            if valid_at(k):
                o = k
                break
        else:
            return
    while o + 8 <= len(data):
        t, sz, tick = struct.unpack_from("<HHI", data, o)
        if sz < 8 or sz % 4 or o + sz > len(data):
            return
        if t != R_PAD:
            yield t, tick, data[o + 8:o + sz]
        o += sz


class Clock:
    """Unwraps the low 32 bits of the system tick into seconds since the first record."""

    def __init__(self):
        self.base = None
        self.last = None
        self.wraps = 0

    def sec(self, tick):
        if self.last is not None and tick < self.last and self.last - tick > 1 << 31:
            self.wraps += 1
        self.last = tick
        full = tick + (self.wraps << 32)
        if self.base is None:
            self.base = full
        return (full - self.base) / TICKS_PER_SEC


def decode_log(payload, elf):
    fmt_va, level = struct.unpack_from("<II", payload, 0)
    text = elf.cstr(fmt_va) if elf is not None else None
    n = (len(payload) - 8) // 4
    args = list(struct.unpack_from(f"<{n}I", payload, 8))
    if text is None:
        return level, f"<fmt@{fmt_va:08x}> " + " ".join(f"{a:#x}" for a in args)
    return level, c_format(text, args[:arg_count(text)]).rstrip("\n")


def decode_frame(payload):
    frame, n = struct.unpack_from("<II", payload, 0)
    n = min(n, (len(payload) - 8) // 4)
    return frame, list(struct.unpack_from(f"<{n}I", payload, 8))


def format_records(data, elf=None, resync=True):
    """Text lines for a record stream: logs as "[sec] L text", frames as a table row, events and unknown types raw."""
    clk = Clock()
    out = []
    frames = []
    for t, tick, payload in iter_records(data, resync):
        s = clk.sec(tick)
        if t == R_LOG and len(payload) >= 8:
            lv, text = decode_log(payload, elf)
            out.append(f"[{s:9.3f}] {LEVELS.get(lv, str(lv))} {text}")
        elif t == R_FRAME and len(payload) >= 8:
            frames.append((s, *decode_frame(payload)))
        elif t == R_EVENT and len(payload) >= 12:
            i, a, b = struct.unpack_from("<III", payload, 0)
            out.append(f"[{s:9.3f}] EVENT id={i} a={a:#x} b={b:#x}")
        else:
            out.append(f"[{s:9.3f}] {RTYPE.get(t, 'type %d' % t)} {len(payload)} bytes")
    if frames:
        out.append("frames: time(s)  frame   total(ms)  stages(ms)")
        for s, fr, st in frames:
            ms = [x * 1000.0 / TICKS_PER_SEC for x in st]
            out.append(f"  {s:9.3f}  {fr:6d}  {ms[0] if ms else 0:9.3f}  " + " ".join(f"{x:.3f}" for x in ms[1:]))
    return out


# ---- block and dump ----

def parse_block(b):
    """The A9lBlock fields (see arm9link_proto.h) from 0x200 bytes."""
    if len(b) < BLOCK_BYTES:
        raise A9lError(f"block shorter than {BLOCK_BYTES} bytes")
    u = struct.unpack_from("<128I", b, 0)
    magic_ok = tuple(u[0:4]) == MAGIC and tuple(u[4:8]) == tuple(~x & 0xFFFFFFFF for x in MAGIC)
    d = {"magic_ok": magic_ok, "version": f"{u[8] >> 16}.{u[8] & 0xFFFF}", "block_size": u[9], "self_phys": u[10],
         "generation": u[11], "flags": u[12], "hang_limit_ms": u[13],
         "heartbeat": list(u[16:20]), "stage": list(u[20:24]), "frame": u[24],
         "a9_alive": u[32], "a9_version": u[33], "a9_ticks_per_ms": u[34], "a9_idle_us": u[35], "a9_action": u[36],
         "a9_history_fill": u[37], "heap_bad_index": u[38], "heap_bad_value": u[39],
         "modules": [dict(id=u[48 + 4 * i], version=u[49 + 4 * i], alive=u[50 + 4 * i], status=u[51 + 4 * i]) for i in range(4)],
         "in_ring": dict(phys=u[64], size=u[65], head=u[66], tail=u[67], dropped=u[68]),
         "out_ring": dict(phys=u[72], size=u[73], head=u[74], tail=u[75], dropped=u[76]),
         "req": dict(seq=u[80], op=u[81], arg=[u[82], u[83]], ack_seq=u[84], ack_result=u[85]),
         "guard": dict(phys=u[88], count=u[89], seq=u[90]), "crash_phys": u[96], "crash_size": u[97]}
    return d


def parse_dump(add):
    """The additional-data section of a Luma ARM9 dump that starts with A9lDumpHdr:
    {reason, block (parse_block), crash (bytes), history (bytes)}."""
    if len(add) < DUMP_HDR.size:
        raise A9lError("additional data shorter than A9lDumpHdr")
    m0, m1, ver, reason, bb, cb, hb, _pad = DUMP_HDR.unpack_from(add, 0)
    if (m0, m1) != DUMP_MAGIC:
        raise A9lError("not an arm9link dump (magic)")
    o = DUMP_HDR.size
    if o + bb + cb + hb > len(add):
        raise A9lError(f"sizes {bb}+{cb}+{hb} past the additional data ({len(add) - o} bytes)")
    block = parse_block(add[o:o + bb])
    o += bb
    crash = add[o:o + cb]
    o += cb
    return {"version": ver, "reason": reason, "block": block, "crash": crash, "history": add[o:o + hb]}


def is_a9l_dump(add):
    return len(add) >= 8 and struct.unpack_from("<2I", add, 0) == DUMP_MAGIC


def format_block(b):
    flags = ",".join(n for bit, n in FLAGS if b["flags"] & bit) or "-"
    beats = " ".join(f"{h}" for h in b["heartbeat"])
    lines = [f"  block v{b['version']} gen {b['generation']:08x} self_phys {b['self_phys']:08x} magic {'ok' if b['magic_ok'] else 'ZEROED/BAD'}"
             f" flags {flags} hang_limit {b['hang_limit_ms']} ms",
             f"  game: frame {b['frame']} heartbeat [{beats}] stage {b['stage']}",
             f"  arm9: alive {b['a9_alive']} v{b['a9_version']} idle {b['a9_idle_us']} us history {b['a9_history_fill']} bytes"
             f" action {ACT.get(b['a9_action'], b['a9_action'])}"]
    if b["a9_action"] == 3:
        lines.append(f"  heap guard {b['heap_bad_index']} bad, value {b['heap_bad_value']:08x}")
    for m in b["modules"]:
        if m["id"]:
            lines.append(f"  module {m['id']} v{m['version']} alive {m['alive']} status {m['status']:#x}")
    r = b["in_ring"]
    lines.append(f"  in-ring phys {r['phys']:08x} size {r['size']} head {r['head']} tail {r['tail']} dropped {r['dropped']}")
    g = b["guard"]
    lines.append(f"  guards {g['count']} (seq {g['seq']}), crash area phys {b['crash_phys']:08x} size {b['crash_size']}")
    return lines


def format_dump(a9, elf_path=None, history_lines=40):
    elf = Elf(elf_path) if elf_path else None
    out = [f"  arm9link dump v{a9['version']}: reason {ACT.get(a9['reason'], a9['reason'])}"]
    out += format_block(a9["block"])
    if a9["crash"].strip(b"\0"):
        txt = a9["crash"].split(b"\0")[0].decode("utf-8", "replace")
        out.append(f"  game crash area ({len(a9['crash'])} bytes): {txt[:400]!r}")
    lines = format_records(a9["history"], elf)
    out.append(f"  history: {len(a9['history'])} bytes, {len(lines)} lines" + (f", the last {history_lines}:" if len(lines) > history_lines else ":"))
    out += ["    " + ln for ln in lines[-history_lines:]]
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--elf", type=Path, help="the game ELF (format strings)")
    ap.add_argument("--records", type=Path, help="raw record bytes")
    ap.add_argument("--dump", type=Path, help="a Luma ARM9 dump file with an arm9link section")
    a = ap.parse_args(argv)
    if a.records:
        elf = Elf(a.elf) if a.elf else None
        print("\n".join(format_records(a.records.read_bytes(), elf)))
    if a.dump:
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "devupdate"))
        import lumadump
        d = lumadump.parse(a.dump.read_bytes())
        if not d.get("a9l"):
            print(f"{a.dump}: no arm9link section")
            return 1
        print("\n".join(format_dump(d["a9l"], a.elf)))
    if not (a.records or a.dump):
        ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
