#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""Host tests of the ctr-devkit debugger and boot-safety tools (no console):

    python3 devupdate/test_ctrdk_dbg.py [-v]

  - lumadump: a Luma3DS exception dump made here, parsed and annotated;
  - svcheck: the built supervisor module passes loader's checks, its LZSS (loader's algorithm,
    ported) gives back the ELF's .text byte for byte, and broken copies fail;
  - snapshots: parse, symbolize, return-address scan against a test ELF;
  - the GDB stub (supervisor/gdbstub.c built with gcc): next-pc decoding for 's', and
    arm-none-eabi-gdb through devupdate.py `debug gdb` -> a mock supervisor -> the stub with a
    mock target (threads, backtraces through CFI, registers, a symbol read, a breakpoint hit,
    detach).
Tests that need devkitARM (arm-none-eabi-gcc/gdb) or a built module are skipped without them.
"""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2] if HERE.parents[1].name == "libs" else HERE.parent
SV = HERE.parent / "supervisor"
sys.path.insert(0, str(HERE))
import ctrdk_dbg  # noqa: E402
import lumadump  # noqa: E402
import svcheck  # noqa: E402

GCC = ctrdk_dbg.find_tool("arm-none-eabi-gcc")
OBJCOPY = ctrdk_dbg.find_tool("arm-none-eabi-objcopy")
GDB = ctrdk_dbg.find_tool("arm-none-eabi-gdb")
HOSTCC = ctrdk_dbg.find_tool("gcc") or ctrdk_dbg.find_tool("cc")
SVDIR = next((d for d in (ROOT / "build/3ds/supervisor", ROOT / "build/supervisor") if d.is_dir()), ROOT / "build/supervisor")
MODULE = SVDIR / "ctrdk-supervisor.cxi"
MODULE_ELF = SVDIR / "ctrdk_supervisor.elf"

_tmp = tempfile.TemporaryDirectory(prefix="ctrdk_dbg_test_")
TMP = Path(_tmp.name)


def build_test_elf():
    """The test program (supervisor/testdata/gdbtest.s) at 0x00100000; (elf, code.bin, symbols)."""
    elf, code = TMP / "t.elf", TMP / "code.bin"
    if not elf.exists():
        subprocess.run([GCC, "-nostdlib", "-Wl,-Ttext=0x100000", "-Wl,-Tdata=0x101000", "-g", "-o", str(elf),
                        str(SV / "testdata/gdbtest.s")], check=True)
        subprocess.run([OBJCOPY, "-O", "binary", "-j", ".text", str(elf), str(code)], check=True)
    syms = {}
    nm = ctrdk_dbg.find_tool("arm-none-eabi-nm")
    for line in subprocess.run([nm, str(elf)], capture_output=True, text=True).stdout.splitlines():
        a, _, n = line.split()
        syms[n] = int(a, 16)
    return elf, code, syms


def build_stub_host():
    exe = TMP / "gdbstub_host"
    if not exe.exists():
        subprocess.run([HOSTCC, "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-o", str(exe), str(SV / "gdbstub_host.c"),
                        str(SV / "gdbstub.c")], check=True)
    return exe


def make_dump(regs, code_words, stack_words, process=b"loader", title=0, typ=1, core=1):
    rb = struct.pack(f"<{len(regs)}I", *regs)
    cb = struct.pack(f"<{len(code_words)}I", *code_words)
    sb = struct.pack(f"<{len(stack_words)}I", *stack_words)
    ab = process.ljust(8, b"\0")[:8] + struct.pack("<Q", title)
    total = 40 + len(rb) + len(cb) + len(sb) + len(ab)
    hdr = struct.pack("<2I4H6I", 0xDEADC0DE, 0xDEADCAFE, 3, 1, 11, core, typ, total, len(rb), len(cb), len(sb), len(ab))
    return hdr + rb + cb + sb + ab


class LumaDumpTest(unittest.TestCase):
    def test_loader_panic(self):
        regs = [0xE0C046F8, 0, 0, 0, 0, 0, 0x00040130, 0x21000, 0x00FD8A02, 1, 0x100000, 0x1DBB7, 0,
                0x0FFFFE08, 0x14001E94, 0x14001900, 0xA0000010, 0x18F8, 0x1008, 0xFFFFFAFE, 0, 0, 0]
        d = lumadump.parse(make_dump(regs, [0xE8BD80F0, 0xE7F000F0], [0x140087B0, 2]))
        self.assertEqual(d["processor"], 11)
        self.assertEqual(d["type"], "undefined instruction")
        self.assertEqual(d["process"], "loader")
        self.assertEqual(d["regs"]["pc"], 0x14001900)
        self.assertTrue(any("__builtin_trap" in n for n in d["notes"]))
        text = lumadump.format_dump(d, "x.dmp")
        self.assertIn("lr=14001e94", text)

    def test_data_abort_fault_status(self):
        regs = [0] * 13 + [0x1000, 0x2000, 0x3000, 0x10, 0x805, 0, 4, 0, 0, 0]
        d = lumadump.parse(make_dump(regs, [0], [0], process=b"game", title=0x000400000FD88600, typ=3))
        self.assertIn("fault status: Translation - Section", d["notes"])
        self.assertIn("far 00000004 (write)", d["notes"])

    def test_bad_magic(self):
        with self.assertRaises(lumadump.DumpError):
            lumadump.parse(b"\0" * 64)


@unittest.skipUnless(MODULE.exists(), "the supervisor module is not built (build the kit's supervisor/ project)")
class SvCheckTest(unittest.TestCase):
    def test_module_loads(self):
        res = svcheck.check(MODULE.read_bytes(), 0x0004013000FD8A02)
        bad = [t for ok, t in res if not ok]
        self.assertEqual(bad, [])

    @unittest.skipUnless(OBJCOPY and MODULE_ELF.exists(), "needs arm-none-eabi-objcopy and the module ELF")
    def test_lzss_port_matches_elf_text(self):
        n = svcheck.ncch_from(MODULE.read_bytes())
        exefs = struct.unpack_from("<I", n, 0x1A0)[0] * 0x200
        _name, off, size = struct.unpack_from("<8sII", n, exefs)
        code = svcheck.lzss_decompress(bytearray(n[exefs + 0x200 + off:exefs + 0x200 + off + size]))
        out = TMP / "sv_text.bin"
        subprocess.run([OBJCOPY, "-O", "binary", "-j", ".text", str(MODULE_ELF), str(out)], check=True)
        text = out.read_bytes()
        self.assertGreater(len(text), 0x1000)
        self.assertEqual(code[:len(text)], text)

    def test_broken_copies_fail(self):
        good = bytearray(MODULE.read_bytes())
        nocrypto = bytearray(good)
        nocrypto[0x18F] &= ~4 & 0xFF
        self.assertTrue(any(not ok and "NoCrypto" in t for ok, t in svcheck.check(bytes(nocrypto))))
        noregion = bytearray(good)
        for i in range(28):
            o = 0x200 + 0x370 + 4 * i
            if struct.unpack_from("<I", noregion, o)[0] >> 23 == 0x1FE:
                struct.pack_into("<I", noregion, o, 0xFFFFFFFF)
        self.assertTrue(any(not ok and "region" in t for ok, t in svcheck.check(bytes(noregion))))
        lowbyte = bytearray(good)
        lowbyte[0x118] = 0x01
        self.assertTrue(any(not ok for ok, _ in svcheck.check(bytes(lowbyte))))


@unittest.skipUnless(GCC and OBJCOPY, "needs devkitARM")
class SnapTest(unittest.TestCase):
    def test_parse_and_symbolize(self):
        elf_path, _, sym = build_test_elf()
        text = "\n".join([
            "snap v1 pid=42 title=000400000fd88600 why=pc threads=2 tick=1",
            f"thread tid=33 prio=48 core=0 pc={sym['leaf_bp']:08x} lr={sym['middle_ret']:08x} sp=08000800 cpsr=60000010 fpscr=03000000",
            "regs tid=33 r0=00000001 r1=00000000 r2=00000000 r3=00000000 r4=00000044 r5=0 r6=0 r7=0 r8=0 r9=0 r10=0 r11=0 r12=0",
            f"stack tid=33 addr=08000800 00000044 {sym['top_ret']:08x} 00100010 00000000 {sym['leaf']:08x}",
            "thread tid=34 prio=24 core=1 error=d8e007f6",
            "snap end threads=2 stopped_ms=12",
        ])
        snap = ctrdk_dbg.parse_snap(text)
        self.assertEqual(len(snap["threads"]), 2)
        t = snap["threads"][0]
        self.assertEqual(t["pc"], sym["leaf_bp"])
        self.assertEqual(t["regs"]["r4"], 0x44)
        elf = ctrdk_dbg.Elf(elf_path)
        cands = ctrdk_dbg.stack_candidates(t, elf)
        # top_ret follows "bl middle"; 0x00100010 (middle+4) follows a push, leaf is a function start
        self.assertEqual([w for _, w in cands], [sym["top_ret"]])
        out = ctrdk_dbg.format_snap(snap, elf)
        self.assertIn("leaf+0x4", out)
        self.assertIn("middle+0x8", out)
        self.assertIn("top+0x8", out)
        self.assertIn("context error d8e007f6", out)

    def test_find_elf(self):
        d = TMP / "elfs"
        d.mkdir(exist_ok=True)
        for n in ("745_457015be.elf", "747_a5373b9a.elf"):
            (d / n).write_bytes(b"x")
        self.assertEqual(ctrdk_dbg.find_elf(d, "myapp build #745 457015be").name, "745_457015be.elf")
        self.assertEqual(ctrdk_dbg.find_elf(d, "747").name, "747_a5373b9a.elf")
        self.assertIsNone(ctrdk_dbg.find_elf(d, "999_deadbeef"))


@unittest.skipUnless(HOSTCC, "needs a host C compiler")
class NextPcTest(unittest.TestCase):
    CASES = [  # (cpsr, pc, insn, sp, word, expected)
        (0x10, 0x100000, 0xE2800001, 0, 0, "1 00100004"),                # add: next
        (0x10, 0x100000, 0xEBFFFFFE, 0, 0, "1 00100000"),                # bl . (offset -8)
        (0x10, 0x100000, 0x0A000002, 0, 0, "2 00100010 00100004"),       # beq +8 (conditional: both)
        (0x10, 0x100000, 0xE12FFF1E, 0, 0, "1 0000f001"),                # bx lr (r14 = 0xF001: Thumb)
        (0x10, 0x100000, 0xE8BD8010, 0x8000, 0x00123456, "1 00123456"),  # pop {r4, pc}
        (0x10, 0x100000, 0xE49DF004, 0x8000, 0x00200000, "1 00200000"),  # ldr pc, [sp], #4
        (0x10, 0x100000, 0xE1A0F00E, 0, 0, "1 0000f001"),                # mov pc, lr
        (0x10, 0x100000, 0xE08FF000, 0, 0, "0"),                         # add pc, pc, r0: not decoded
        (0x30, 0x100000, 0x00001C40, 0, 0, "1 00100003"),                # Thumb adds: next (| Thumb bit)
        (0x30, 0x100000, 0x0000BD10, 0x8000, 0x00123457, "1 00123457"),  # Thumb pop {r4, pc}
        (0x30, 0x100000, 0x0000D001, 0, 0, "2 00100007 00100003"),       # Thumb beq +2
        (0x30, 0x100000, 0xF802F000, 0, 0, "1 00100009"),                # Thumb bl +4
    ]

    def test_cases(self):
        exe = build_stub_host()
        for cpsr, pc, insn, sp, word, want in self.CASES:
            args = [str(exe), "nextpc", hex(cpsr), hex(pc), hex(insn)]
            if sp:
                args += [hex(sp), hex(word)]
            got = subprocess.run(args, capture_output=True, text=True, check=True).stdout.strip()
            self.assertEqual(got, want, f"insn {insn:08x} cpsr {cpsr:x}")


class MockSupervisor:
    """Answers one CDU1 gdb request (cmd 0x109) like the supervisor, then joins the socket to
    gdbstub_host serve's stdin/stdout."""

    def __init__(self, stub_args):
        self.ls = socket.socket()
        self.ls.bind(("127.0.0.1", 0))
        self.ls.listen(4)
        self.port = self.ls.getsockname()[1]
        self.stub_args = stub_args
        self.requests = []
        self.t = threading.Thread(target=self.serve, daemon=True)
        self.t.start()

    def serve(self):
        while True:
            try:
                c, _ = self.ls.accept()
            except OSError:
                return
            hdr = b""
            while len(hdr) < 64:
                hdr += c.recv(64 - len(hdr))
            magic, _v, cmd, _f, _sz, _crc, alen = struct.unpack_from("<4sHHIIII", hdr, 0)
            args = c.recv(alen).decode() if alen else ""
            self.requests.append((cmd, args))
            if cmd != 0x109:
                c.sendall(b"error 4 unknown\n")
                c.close()
                continue
            c.sendall(b"gdb attach pid=7 rc=00000000\ngdb rsp\n")
            p = subprocess.Popen(self.stub_args, stdin=c.fileno(), stdout=c.fileno(), stderr=subprocess.PIPE)
            self.stderr = p.communicate(timeout=60)[1].decode()
            c.close()

    def close(self):
        self.ls.close()


@unittest.skipUnless(GCC and OBJCOPY and GDB and HOSTCC, "needs devkitARM's gcc/objcopy/gdb and a host C compiler")
class GdbEndToEndTest(unittest.TestCase):
    def run_debug(self, *extra):
        elf, code, sym = build_test_elf()
        stub = [str(build_stub_host()), "serve", str(code), "0x100000", hex(sym["leaf_bp"]), hex(sym["middle_ret"]),
                hex(sym["top_ret"]), hex(sym["counter"])]
        sv = MockSupervisor(stub)
        try:
            out = TMP / "session.txt"
            r = subprocess.run([sys.executable, str(HERE / "devupdate.py"), "--ip", "127.0.0.1", "--timeout", "20",
                                "debug", "gdb", "--sv-port", str(sv.port), "--elf", str(elf), "-o", str(out),
                                "--gdb-timeout", "60", *extra], capture_output=True, text=True, timeout=90)
            sv.t.join(10)
            return r, out.read_text() if out.exists() else "", sv
        finally:
            sv.close()

    def test_hang_session(self):
        r, text, sv = self.run_debug("--hang", "--read", "counter:1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(sv.requests, [(0x109, "")])
        self.assertIn("0x12345678", text)                    # the read, before anything ran
        self.assertIn("Thread 33 (prio 0x30 core 0)", text)   # qThreadExtraInfo
        self.assertRegex(text, r"#2\s+0x00100008 in top")     # CFI unwinding over the stub's memory
        self.assertRegex(text, r"#1\s+0x00100008 in top")     # thread 34
        self.assertIn("pc             0x10001c", text)
        self.assertIn("detached", text.lower() + sv.stderr)

    def test_breakpoint_session(self):
        r, text, sv = self.run_debug("--break", "*0x100020", "--read", "counter")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("== break 1 hit: *0x100020", text)
        self.assertIn("mock: running", text)                 # an OutputDebugString, forwarded as an O packet
        self.assertRegex(text, r"pc\s+0x100020")
        self.assertIn("mock: detached", sv.stderr)

    def test_launch_request_text(self):
        _r, _text, sv = self.run_debug("--hang", "--launch", "--switches", "map=gor_01 wdog=9")
        self.assertEqual(sv.requests, [(0x109, "launch map=gor_01 wdog=9")])


if __name__ == "__main__":
    unittest.main()
