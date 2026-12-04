#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""Tests for a9l_decode.py with synthetic data: python3 -I -m pytest libs/ctr-devkit/arm9link  (or run this file)."""
import struct
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "devupdate"))
import a9l_decode as a9  # noqa: E402
import lumadump  # noqa: E402

RODATA_VA = 0x00300000
STRINGS = [b"loaded %d of %d\n", b"addr %08x flag %#x u %u c %c", b"neg %d short %hd byte %hhu pad [%5d][%-5d][%05d]", b"name %s ok"]


def make_elf():
    """A minimal ELF32 LE with one PT_LOAD that holds the strings, back to back, NUL terminated."""
    blob = b"".join(s + b"\0" for s in STRINGS)
    addrs, o = [], RODATA_VA
    for s in STRINGS:
        addrs.append(o)
        o += len(s) + 1
    ehdr = b"\x7fELF" + bytes([1, 1, 1, 0]) + bytes(8) + struct.pack("<HHIIIIIHHHHHH", 2, 40, 1, 0, 52, 0, 0, 52, 32, 1, 0, 0, 0)
    phdr = struct.pack("<8I", 1, 84, RODATA_VA, RODATA_VA, len(blob), len(blob), 4, 4)
    return ehdr + phdr + blob, addrs


def rec(t, tick, words):
    size = (8 + 4 * len(words) + 7) & ~7
    body = struct.pack(f"<{len(words)}I", *words)
    return struct.pack("<HHI", t, size, tick) + body + bytes(size - 8 - len(body))


def test_printf():
    assert a9.c_format("loaded %d of %d\n", [3, 0xFFFFFFFF]) == "loaded 3 of -1\n"
    assert a9.c_format("%08x %#x %u %c", [0xBEEF, 255, 0xFFFFFFFF, 65]) == "0000beef 0xff 4294967295 A"
    assert a9.c_format("%hd %hhu", [0x18000, 0x1FF]) == "-32768 255"
    assert a9.c_format("[%5d][%-5d][%05d][%+d][%.3d]", [42, 42, -42, 7, 5]) == "[   42][42   ][-0042][+7][005]"
    assert a9.c_format("100%% %o %#o", [8, 8]) == "100% 10 010"
    assert a9.c_format("%d %d", [1]) == "1 <?>"
    assert "<%s" in a9.c_format("%s", [0x1234])
    assert a9.arg_count("a %d %% %5.2x %s") == 3


def test_elf_and_records():
    elf_bytes, addrs = make_elf()
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "g.elf"
        p.write_bytes(elf_bytes)
        elf = a9.Elf(p)
        assert elf.cstr(addrs[0]) == "loaded %d of %d\n"
        assert elf.cstr(0x12345) is None
    stream = (rec(a9.R_LOG, 1000, [addrs[0], 2, 7, 9]) + rec(a9.R_FRAME, 2000, [5, 3, 268111, 100000, 50000]) +
              rec(a9.R_PAD, 0, [0]) + rec(a9.R_EVENT, 3000, [1, 2, 3]) + rec(a9.R_LOG, 4000, [addrs[1], 1, 0xBEEF, 255, 4, 66]))
    lines = a9.format_records(stream, a9.Elf(_tmp(elf_bytes)))
    assert any(ln.endswith("I loaded 7 of 9") for ln in lines), lines
    assert any(ln.endswith("W addr 0000beef flag 0xff u 4 c B") for ln in lines), lines
    assert any("EVENT id=1 a=0x2 b=0x3" in ln for ln in lines), lines
    assert any(ln.lstrip().startswith("0.") and "5" in ln for ln in lines if "frames" not in ln), lines
    fr = [ln for ln in lines if ln.strip().split()[:2] and ln.strip().split()[1:2] == ["5"]]
    assert fr and "1.000" in fr[0], lines  # 268111 ticks = ~1 ms
    # no ELF: the address is shown
    assert "<fmt@" in a9.format_records(rec(a9.R_LOG, 1, [0x1234, 2]), None)[0]


def _tmp(b):
    f = tempfile.NamedTemporaryFile(delete=False, suffix=".elf")
    f.write(b)
    f.close()
    return f.name


def test_resync_and_clock():
    r = [rec(a9.R_EVENT, 100 + i, [i, 0, 0]) for i in range(20)]
    data = b"".join(r)
    cut = data[12:]  # starts in the middle of a record: resync to the next boundary
    got = list(a9.iter_records(cut))
    assert got and got[0][2][:4] == struct.pack("<I", 1) or got[0][2][:4] == struct.pack("<I", 2)
    assert len(got) >= 17
    assert not list(a9.iter_records(b"\xff" * 64))
    clk = a9.Clock()
    assert clk.sec(0xFFFFFF00) == 0.0
    assert clk.sec(0x100) > 0.0  # wrapped, still increasing


def make_block(frame=777, action=2, flags=0b100010):
    u = [0] * 128
    u[0:4] = a9.MAGIC
    u[4:8] = [~x & 0xFFFFFFFF for x in a9.MAGIC]
    u[8] = (1 << 16) | 0
    u[9], u[10], u[11], u[12], u[13] = 0x200, 0x27001000, 0xCAFE0001, flags, 3000
    u[16:20] = [100, 90, 0, 80]
    u[20:24] = [1, 2, 0, 3]
    u[24] = frame
    u[32:38] = [5000, 1, 134000, 120, action, 4096]
    u[48:52] = [1, 1, 5000, 0]
    u[64:69] = [0x27002000, 65536, 4096, 3000, 2]
    u[88:91] = [0x27010000, 12, 4]
    u[96:98] = [0x27020000, 4096]
    return struct.pack("<128I", *u)


def make_dump(history, crash=b"last words\0"):
    block = make_block()
    hdr = a9.DUMP_HDR.pack(a9.DUMP_MAGIC[0], a9.DUMP_MAGIC[1], 1, 2, len(block), len(crash), len(history), 0)
    add = hdr + block + crash + history
    # Luma v13.5 header: magic, version minor/major, processor 9, core 0, type 3, total, sizes (regs, code, stack, additional)
    regs = struct.pack("<17I", *range(17))
    total = 40 + len(regs) + len(add)
    head = struct.pack("<2I4H6I", 0xDEADC0DE, 0xDEADCAFE, 0, 1, 9, 0, 3, total, len(regs), 0, 0, len(add))
    return head + regs + add


def test_dump():
    elf_bytes, addrs = make_elf()
    hist = rec(a9.R_LOG, 10, [addrs[0], 2, 1, 2]) + rec(a9.R_LOG, 20, [addrs[0], 0, 3, 4])
    raw = make_dump(hist)
    d = lumadump.parse(raw)
    assert d["processor"] == 9 and d["a9l"]["reason"] == 2
    b = d["a9l"]["block"]
    assert b["magic_ok"] and b["frame"] == 777 and b["generation"] == 0xCAFE0001 and b["in_ring"]["head"] == 4096
    assert b["heartbeat"] == [100, 90, 0, 80] and b["guard"]["count"] == 12 and b["modules"][0]["id"] == 1
    assert d["a9l"]["crash"].startswith(b"last words")
    assert "history" in lumadump.format_dump(d, "crash_dump_1.dmp")  # no ELF: addresses shown
    p = Path(_tmp(elf_bytes))
    s = lumadump.Symbols.__new__(lumadump.Symbols)
    s.elf = str(p)
    s.syms, s.addrs, s.lo, s.hi = [], [], 0, 0
    text = lumadump.format_dump(d, "crash_dump_1.dmp", s)
    assert "loaded 1 of 2" in text and "loaded 3 of 4" in text, text
    assert "reason dumped" in text and "frame 777" in text and "heartbeat [100 90 0 80]" in text, text
    assert "PAUSED" in text and "last words" in text, text
    # a plain Luma ARM9 dump (no arm9link section) still parses
    plain = struct.pack("<2I4H6I", 0xDEADC0DE, 0xDEADCAFE, 0, 1, 9, 0, 3, 40 + 68, 68, 0, 0, 0) + bytes(68)
    assert "a9l" not in lumadump.parse(plain)
    # bad: sizes past the end
    try:
        a9.parse_dump(a9.DUMP_HDR.pack(a9.DUMP_MAGIC[0], a9.DUMP_MAGIC[1], 1, 2, 0x200, 0, 99999, 0) + bytes(0x200))
        raise AssertionError("expected A9lError")
    except a9.A9lError:
        pass


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_"):
            fn()
            print("ok", name)
