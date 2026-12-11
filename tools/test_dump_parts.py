#!/usr/bin/env python3
"""Host tests for the dump part parser and range arithmetic (dump/parts.c, include/ctrdk/dump_parts.h).

The C file is built as a shared library with the host cc and called through ctypes. No console.
Run: python3 tools/test_dump_parts.py
"""
import ctypes
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
KIT = os.path.dirname(HERE)
KINDS = {"BAD": 0, "cpu": 1, "maps": 2, "gpulist": 3, "gpuregs": 4, "gsp": 5, "cache": 6, "sys": 7, "app": 8,
         "mem": 9, "phys": 10, "region": 11, "hw": 12}


class Part(ctypes.Structure):
    _fields_ = [("kind", ctypes.c_int), ("name", ctypes.c_char * 40), ("addr", ctypes.c_uint32),
                ("len", ctypes.c_uint32), ("has_range", ctypes.c_int)]


def build_lib(out_dir):
    lib = os.path.join(out_dir, "parts.so")
    subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror", "-I", os.path.join(KIT, "include"),
                    os.path.join(KIT, "dump", "parts.c"), "-o", lib], check=True)
    cdll = ctypes.CDLL(lib)
    cdll.ctrdk_part_parse.argtypes = [ctypes.c_char_p, ctypes.POINTER(Part)]
    cdll.ctrdk_part_parse.restype = ctypes.c_int
    cdll.ctrdk_part_range_ok.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]
    cdll.ctrdk_part_range_ok.restype = ctypes.c_int
    cdll.ctrdk_phys_range_known.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
    cdll.ctrdk_phys_range_known.restype = ctypes.c_int
    cdll.ctrdk_hw_range_known.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
    cdll.ctrdk_hw_range_known.restype = ctypes.c_int
    cdll.ctrdk_dump_rc_line.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_int]
    cdll.ctrdk_dump_rc_line.restype = ctypes.c_int
    return cdll


class PartTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.lib = build_lib(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def parse(self, spec):
        p = Part()
        ok = self.lib.ctrdk_part_parse(spec.encode(), ctypes.byref(p))
        return ok, p

    def test_words(self):
        for word in ("cpu", "maps", "gpulist", "gpuregs", "gsp", "cache", "sys", "app"):
            ok, p = self.parse(word)
            self.assertEqual(ok, 1, word)
            self.assertEqual(p.kind, KINDS[word], word)
            self.assertEqual(p.has_range, 0)

    def test_mem_phys_hw(self):
        ok, p = self.parse("mem:0x10002000:64")
        self.assertEqual((ok, p.kind, p.addr, p.len, p.has_range), (1, KINDS["mem"], 0x10002000, 64, 1))
        ok, p = self.parse("phys:0x20000000:4096")
        self.assertEqual((ok, p.kind, p.addr, p.len), (1, KINDS["phys"], 0x20000000, 4096))
        ok, p = self.parse("hw:0x1EF00000:0x80")
        self.assertEqual((ok, p.kind, p.addr, p.len), (1, KINDS["hw"], 0x1EF00000, 0x80))

    def test_region_whole_and_range(self):
        ok, p = self.parse("region:vmain")
        self.assertEqual((ok, p.kind, p.name, p.has_range), (1, KINDS["region"], b"vmain", 0))
        ok, p = self.parse("region:vmain:0:256")
        self.assertEqual((ok, p.kind, p.name, p.addr, p.len, p.has_range),
                         (1, KINDS["region"], b"vmain", 0, 256, 1))

    def test_bad_specs(self):
        for spec in ("", "cpus", "mem", "mem:0x10:", "mem:zz:4", "mem:0:0", "mem:0:4:5", "phys:0x1:-4",
                     "mem:0x100000000:4", "region:", "region:a:b", "hw:0x1EF00000", "region:vmain:0"):
            ok, p = self.parse(spec)
            self.assertEqual(ok, 0, spec)
            self.assertEqual(p.kind, KINDS["BAD"], spec)

    def test_range_arithmetic(self):
        ok = self.lib.ctrdk_part_range_ok
        self.assertEqual(ok(0x10000000, 4096, 4 << 20), 1)
        self.assertEqual(ok(0x10000000, 0, 4 << 20), 0)          # empty
        self.assertEqual(ok(0x10000000, (4 << 20) + 1, 4 << 20), 0)  # over the cap
        self.assertEqual(ok(0xFFFFFFF0, 0x20, 0xFFFFFFFF), 0)    # wraps the space

    def test_known_physical_and_hw_ranges(self):
        self.assertEqual(self.lib.ctrdk_phys_range_known(0x20000000, 0x1000), 1)
        self.assertEqual(self.lib.ctrdk_phys_range_known(0x18000000, 0x600000), 1)
        self.assertEqual(self.lib.ctrdk_phys_range_known(0x28000000 - 4, 8), 0)  # crosses the end
        self.assertEqual(self.lib.ctrdk_phys_range_known(0x00100000, 4), 0)
        self.assertEqual(self.lib.ctrdk_hw_range_known(0x1EF00000, 0x2000), 1)
        self.assertEqual(self.lib.ctrdk_hw_range_known(0x1EF01000, 0x2000), 0)
        self.assertEqual(self.lib.ctrdk_hw_range_known(0x1ED02000, 0x100), 1)


class WriterOrder(unittest.TestCase):
    """The writer order and the rc line (CHANGE: a stop in the middle of a dump leaves a line per failed file).

    dump.c needs the 3DS headers, so the order is checked on its source: the call sequence in ctrdk_dump_run and
    ctrdk_dump_full must match the order the coder specified (lists, queue, registers, cpu, then the rest)."""

    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as d:
            cls.lib = build_lib(d)
        with open(os.path.join(KIT, "dump", "dump.c"), encoding="utf-8", errors="replace") as f:
            cls.src = f.read()

    def rc(self, name, rc):
        buf = ctypes.create_string_buffer(200)
        n = self.lib.ctrdk_dump_rc_line(buf, 200, name.encode(), rc)
        return buf.value.decode(), n

    def test_rc_line_format(self):
        self.assertEqual(self.rc("cpu.txt", -5), ("file cpu.txt: rc -5\n", len("file cpu.txt: rc -5\n")))
        self.assertEqual(self.rc("hwregs.bin", 0)[0], "file hwregs.bin: rc 0\n")

    def test_rc_line_truncates_and_handles_small_buffers(self):
        buf = ctypes.create_string_buffer(8)
        n = self.lib.ctrdk_dump_rc_line(buf, 8, b"list_e4.bin", 3)
        self.assertEqual(n, 7)
        self.assertEqual(buf.value, b"file li")
        self.assertEqual(self.lib.ctrdk_dump_rc_line(None, 8, b"x", 1), 0)

    def body(self, func):
        i = self.src.index(func + "(")
        j = self.src.index("\n}\n", i)
        return self.src[i:j]

    def calls(self, text, names):
        pos = []
        for nm in names:
            k = text.find(nm)
            self.assertGreaterEqual(k, 0, nm)
            pos.append(k)
        self.assertEqual(pos, sorted(pos), names)

    def test_run_order(self):
        body = self.body("int ctrdk_dump_run")
        self.calls(body, ["ctrdk_dump_gpu_part();", "ctrdk_dump_providers()", "ctrdk_dump_sys()", "ctrdk_dump_cpu(cpu)",
                          "ctrdk_dump_gpu_regs();"])

    def test_full_order(self):
        body = self.body("int ctrdk_dump_full")
        self.calls(body, ['"gpulist"', '"cpu"', '"maps"', '"gsp"', '"cache"', '"sys"', '"app"', '"gpuregs"',
                          '"hw:0x1EF00000:0x2000"'])

    def test_gpu_part_lists_only(self):
        body = self.body("void ctrdk_dump_gpu_part")
        self.calls(body, ["ctrdk_dump_gpu_queue();"])
        self.assertNotIn("ctrdk_dump_hwregs", body)

    def test_gsp_offset(self):
        off = ctypes.c_uint32(0)
        ok = self.lib.ctrdk_gsp_offset
        ok.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32)]
        ok.restype = ctypes.c_int
        self.assertEqual(ok(0x1EF00000, 0x80, ctypes.byref(off)), 1)
        self.assertEqual(off.value, 0x400000)                      # PICA: offset from 0x1EB00000
        self.assertEqual(ok(0x1ED02A04, 4, ctypes.byref(off)), 1)
        self.assertEqual(off.value, 0x202A04)                      # the LCD fill of the old ctrulib call
        self.assertEqual(ok(0x1EB00000, 0x80, ctypes.byref(off)), 1)
        self.assertEqual(off.value, 0)
        self.assertEqual(ok(0x1EB00000, 0x100, ctypes.byref(off)), 0)  # over one read (0x80)
        self.assertEqual(ok(0x1EF1FF80, 0x80, ctypes.byref(off)), 1)  # last 0x80 bytes of the range
        self.assertEqual(ok(0x1EF20000, 4, ctypes.byref(off)), 0)     # past the range
        self.assertEqual(ok(0x1EB00000 - 4, 4, ctypes.byref(off)), 0)  # before the range
        self.assertEqual(ok(0x1EB00002, 4, ctypes.byref(off)), 0)     # not 4-aligned
        self.assertEqual(ok(0x1EF00000, 0x84, ctypes.byref(off)), 0)  # longer than 0x80
        self.assertEqual(ok(0x1EF00000, 0, ctypes.byref(off)), 0)     # empty
        self.assertEqual(ok(0x1EF00000, 4, None), 0)                  # no output

    def test_writes_go_through_the_bounce_buffer(self):
        # put_path and append_path_raw write from a copy (the source may be IO memory the FS cannot read)
        put = self.body("static int put_path")
        self.assertIn("write_bounced(fd, data, size, s_bounce)", put)
        i = self.src.index("static void append_path_raw(const char* name, const void* data, uint32_t size) {")
        app = self.src[i:self.src.index("\n}\n", i)]
        self.assertIn("write_bounced(fd, data, size, bounce)", app)
        wb = self.body("static int write_bounced")
        self.assertIn("memcpy(bounce, p, n)", wb)
        self.assertIn("write(fd, bounce + done", wb)
        self.assertIn("DUMP_BOUNCE", self.src)

    def test_dma_read_refuses_a_stuck_or_busy_queue(self):
        # the RAM view never requests a DMA or waits on a queue that is stuck or has entries GX has not completed
        body = self.body("static int dma_read")
        guard = body.index("s_gpu_stuck")
        self.assertIn("q->lastEntry < q->curEntry", body[:guard + 80])
        self.assertLess(guard, body.index("GX_RequestDma("))
        self.assertLess(body.index("q->lastEntry < q->curEntry"), body.index("GX_RequestDma("))
        self.assertIn("void ctrdk_dump_set_gpu_stuck(int on)", self.src)

    def test_sys_text_cannot_run_past_its_buffer(self):
        # every sys line goes through sys_add (clamped to SYS_TEXT - 1); no raw snprintf with a computed size
        body = self.body("void ctrdk_dump_sys")
        self.assertNotIn("snprintf", body)
        self.assertIn("sys_add(t, n,", body)
        helper = self.body("static int sys_add")
        self.assertIn("return (int)SYS_TEXT - 1;", helper)

    def test_gsp_reads_only_through_the_helper(self):
        # every GSP read takes an absolute address and goes through gsp_read (the one call to GSPGPU_ReadHWRegs)
        self.assertEqual(self.src.count("GSPGPU_ReadHWRegs("), 1)
        helper = self.body("static Result gsp_read")
        self.assertIn("ctrdk_gsp_offset(abs, n, &off)", helper)
        self.assertIn("GSPGPU_ReadHWRegs(off, buf, n)", helper)


class WriterStuck(unittest.TestCase):
    """The hang writer with a stuck GPU, run on the host (tools/dump_host). dump.c, parts.c and a stub of the libctru calls
    are built into one program; the GPU queue calls abort if the writer touches the busy queue, and the register read blocks
    (the 3 s timeout is what the writer sees). The test passes when every expected file is written, the register step is
    the last step, and no line of cachecheck.txt is cut."""

    EXPECT = {"list_e4.bin": 64, "queue.bin": 64, "region_vmain.bin": 1024, "region_idx.bin": 512,
              "region_mask_lin.bin": 256, "state.txt": 22}

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = os.path.join(cls.tmp.name, "writer_stuck")
        dump_host = os.path.join(KIT, "tools", "dump_host")
        subprocess.run(["cc", "-std=gnu11", "-no-pie", "-Wall", "-Wextra", "-Werror", "-Wno-format-truncation",
                        "-I", dump_host, "-I", os.path.join(KIT, "include"),
                        "-o", cls.exe, os.path.join(KIT, "dump", "dump.c"), os.path.join(KIT, "dump", "parts.c"),
                        os.path.join(dump_host, "stub.c"), os.path.join(dump_host, "writer_stuck.c"), "-lpthread"],
                       check=True)
        cls.out_dir = os.path.join(cls.tmp.name, "hang")
        cls.proc = subprocess.run([cls.exe, cls.out_dir], capture_output=True, text=True, timeout=60)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def path(self, name):
        return os.path.join(self.out_dir, name)

    def read(self, name):
        with open(self.path(name), encoding="utf-8", errors="replace") as f:
            return f.read()

    def test_writer_finishes_with_a_stuck_gpu(self):
        # an abort (a touch of the busy queue) or a hang would show here as a bad return code or a timeout
        self.assertEqual(self.proc.returncode, 0, self.proc.stderr)
        # the last register read is the LCD mirror at 0x1EF00400 (offset 0x400400), the one that never returns
        self.assertIn("run 1 gsp 00400400", self.proc.stdout)

    def test_expected_files_have_their_sizes(self):
        for name, size in self.EXPECT.items():
            self.assertTrue(os.path.isfile(self.path(name)), name)
            self.assertEqual(os.path.getsize(self.path(name)), size, name)
        for name in ("sys.txt", "regions.txt", "hwregs.bin", "hwregs.txt", "cachecheck.txt"):
            self.assertTrue(os.path.isfile(self.path(name)), name)
        self.assertGreater(os.path.getsize(self.path("sys.txt")), 0)
        self.assertGreater(os.path.getsize(self.path("regions.txt")), 0)
        # the stuck windows: 0x1EF00000..0x1EF000FF (256 bytes) were read; 0x1EF00400 never returned, nothing more was appended
        self.assertEqual(os.path.getsize(self.path("hwregs.bin")), 256)

    def test_cachecheck_notes_the_stuck_queue_without_cut_lines(self):
        lines = self.read("cachecheck.txt").split("\n")
        self.assertEqual(lines.count("cachecheck: queue stuck, no RAM view"), 3)
        for line in lines[:-1]:
            self.assertTrue(line.startswith(("region ", "flush ", "cachecheck: queue stuck, no RAM view")), repr(line))

    def test_register_step_is_reached_and_times_out(self):
        txt = self.read("hwregs.txt")
        self.assertIn("1ef00400 no answer in 3 s", txt)
        # every part of the request outside the stuck windows is a note, not a read (the stub aborts on such a read)
        self.assertIn("1ef00100..1ef00400 skipped", txt)
        self.assertIn("1ef00600..1ef02000 skipped", txt)
        self.assertIn("1eb00000..1eb00100 skipped", txt)

    def test_no_parts_refusal_when_every_file_is_written(self):
        # parts.txt holds the rc lines of failed files only: with every file written it is not made
        self.assertFalse(os.path.exists(self.path("parts.txt")))

    def test_step_order(self):
        out = self.proc.stdout
        marks = ["hangdump: step gpulist start", "hangdump: file list_e4.bin start", "hangdump: file queue.bin start",
                 "hangdump: step app start", "hangdump: file state.txt start", "hangdump: step sys start",
                 "hangdump: step hwregs 1ef00000 256 start"]
        pos = [out.index(m) for m in marks]
        self.assertEqual(pos, sorted(pos), marks)
        # the register step is the last step of the dump: its timeout line is the last step line
        self.assertEqual(out.rfind("hangdump: step "), out.index("hangdump: step hwregs 1ef00400 no answer in 3 s"))


if __name__ == "__main__":
    unittest.main(verbosity=1)
