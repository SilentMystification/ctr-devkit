#!/usr/bin/env python3
"""Host tests for tools/ctrdk_dump.py. No console, no ELF: a synthetic dump directory per case.

Run: python3 tools/test_ctrdk_dump.py
"""
import io
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ctrdk_dump as cd  # noqa: E402
from ctrdk_pica_regs import REG_NAMES  # noqa: E402

ID = {name: rid for rid, name in REG_NAMES.items()}


def enc(name, values, consec=False):
    """One PICA command: the first parameter, the header, then the extra parameters (pad to even)."""
    rid = ID[name]
    extra = len(values) - 1
    hdr = rid | (extra << 20) | ((1 if consec else 0) << 31)
    words = [values[0], hdr] + list(values[1:])
    if extra & 1:
        words.append(0)
    return b"".join(struct.pack("<I", w) for w in words)


def write_dump(dirname, lists, regions, idx_bytes=None, files=None):
    with open(os.path.join(dirname, "regions.txt"), "w") as f:
        f.write("# name virt phys size\n")
        for r in regions:
            f.write(r)
    for tag, data in lists.items():
        with open(os.path.join(dirname, "list_%s.bin" % tag), "wb") as f:
            f.write(data)
    if idx_bytes is not None:
        with open(os.path.join(dirname, "region_idx.bin"), "wb") as f:
            f.write(idx_bytes)
    for name, data in (files or {}).items():
        mode = "wb" if isinstance(data, bytes) else "w"
        with open(os.path.join(dirname, name), mode) as f:
            f.write(data)


BASE = 0x20000000
REGIONS = [
    "color 1F010000 20010000 1000\n",
    "vbuf 1F000000 20000000 1000\n",
    "idx 1F000800 20000800 20 bytes\n",
]


def good_draw(index_cfg=0x800, count=4):
    return (enc("GPUREG_COLORBUFFER_LOC", [0x20010000 >> 3])
            + enc("GPUREG_ATTRIBBUFFERS_LOC", [BASE >> 3])
            + enc("GPUREG_ATTRIBBUFFER0_OFFSET", [0x100])
            + enc("GPUREG_ATTRIBBUFFER0_CONFIG2", [8 << 16])
            + enc("GPUREG_INDEXBUFFER_CONFIG", [index_cfg])
            + enc("GPUREG_NUMVERTICES", [count]))


def run_main(dirname, extra=()):
    buf = io.StringIO()
    with redirect_stdout(buf):
        rc = cd.main([dirname] + list(extra))
    return buf.getvalue().splitlines(), rc


class DecodeTests(unittest.TestCase):
    def test_single_and_extra(self):
        data = enc("GPUREG_NUMVERTICES", [4]) + enc("GPUREG_VSH_FLOATUNIFORM_DATA", [1, 2, 3], consec=True)
        got = cd.decode_list(data)
        self.assertEqual(got[0][1:], (ID["GPUREG_NUMVERTICES"], 4))
        ids = [rid for _, rid, _ in got[1:]]
        vals = [v for _, _, v in got[1:]]
        self.assertEqual(ids, [ID["GPUREG_VSH_FLOATUNIFORM_DATA"] + k for k in range(3)])
        self.assertEqual(vals, [1, 2, 3])

    def test_even_extra_has_no_pad(self):
        data = enc("GPUREG_VSH_FLOATUNIFORM_DATA", [7, 8, 9], consec=False)
        self.assertEqual(len(data), 16)
        got = cd.decode_list(data)
        self.assertEqual([v for _, _, v in got], [7, 8, 9])

    def test_names_resolve(self):
        for n in cd.ADDR_SHIFT3_NAMES:
            self.assertIn(n, ID)


class CheckTests(unittest.TestCase):
    def run_case(self, data, idx_bytes=struct.pack("<4H", 0, 1, 2, 3)):
        with tempfile.TemporaryDirectory() as d:
            write_dump(d, {"e4": data}, REGIONS, idx_bytes)
            return run_main(d)

    def test_good_draw_has_no_fault(self):
        out, rc = self.run_case(good_draw())
        self.assertEqual(rc, 0, out)
        self.assertEqual(out[-1], "no address or bound fault in the list")
        self.assertTrue(any("index max 3" in line for line in out), out)

    def test_bad_address_is_named(self):
        data = good_draw() + enc("GPUREG_TEXUNIT0_ADDR1", [0x30000000 >> 3])
        out, rc = self.run_case(data)
        self.assertEqual(rc, 1)
        self.assertIn("GPUREG_TEXUNIT0_ADDR1", out[-1])
        self.assertIn("30000000", out[-1])
        self.assertTrue(any("GPUREG_TEXUNIT0_ADDR1" in l and "BAD no region" in l for l in out), out)

    def test_index_past_region_is_named(self):
        out, rc = self.run_case(good_draw(index_cfg=0x800 + 0x10, count=16),
                                idx_bytes=struct.pack("<16H", *range(16)))
        self.assertEqual(rc, 1)
        self.assertIn("index buffer past idx", out[-1])


class CacheTests(unittest.TestCase):
    def test_diff_is_bad(self):
        with tempfile.TemporaryDirectory() as d:
            write_dump(d, {"e4": good_draw()}, REGIONS, struct.pack("<4H", 0, 1, 2, 3), files={
                "cachecheck.txt": "region vbuf size 4096\nflush vbuf seq 7 size 64\ndiff 00000010 8\n"
                                  "cachecheck: vbuf diff runs 1\n"})
            out, rc = run_main(d)
            self.assertEqual(rc, 1)
            self.assertTrue(any("diff offset 00000010 length 8" in l for l in out), out)
            self.assertIn("cache vbuf: CPU wrote and did not flush", out[-1])

    def test_no_diff_and_stuck_queue(self):
        with tempfile.TemporaryDirectory() as d:
            write_dump(d, {"e4": good_draw()}, REGIONS, struct.pack("<4H", 0, 1, 2, 3), files={
                "cachecheck.txt": "region vbuf size 4096\nflush vbuf none in the last 64\n"
                                  "cachecheck: queue stuck, no RAM view\n"})
            out, rc = run_main(d)
            self.assertEqual(rc, 0, out)
            self.assertTrue(any("View B not read" in l for l in out), out)


class HwTests(unittest.TestCase):
    def test_failed_chunk_and_word(self):
        blob = bytearray(0x80 * 66)
        struct.pack_into("<I", blob, 0x80 * 1 + 0x10, 0xDEADBEEF)  # chunk 1 = PICA 0x1EF00080, word 4
        with tempfile.TemporaryDirectory() as d:
            write_dump(d, {}, REGIONS, files={"hwregs.bin": bytes(blob),
                                              "hwregs.txt": "1ef00100 failed 0xc8a05001\n"})
            out, rc = run_main(d)
            self.assertTrue(any("hw PICA+0090 = deadbeef" in l for l in out), out)
            self.assertTrue(any("1ef00100" in l and "failed" in l for l in out), out)


class CpuTests(unittest.TestCase):
    def test_cpu_and_ptr_listing(self):
        cpu = ("kind data abort\nthread main\npc 00101234 lr 00105678 sp 08000000 far 0 fsr 0 cpsr 1f\n"
               "r0 00000001 r1 00000002 r2 00000003 r3 00000004\n")
        with tempfile.TemporaryDirectory() as d:
            write_dump(d, {}, REGIONS, files={"cpu.txt": cpu, "ptr_r0.bin": b"\0" * 8,
                                              "threads.txt": "main 08000000..08004000\n"})
            out, rc = run_main(d)
            self.assertTrue(any(l.startswith("cpu pc 00101234") for l in out), out)
            self.assertTrue(any("ptr_r0.bin" in l for l in out), out)
            self.assertTrue(any("cpu thread main" in l for l in out), out)
            self.assertEqual(out[-1], "no address or bound fault in the list")


class GrabTests(unittest.TestCase):
    def test_grab_writes_note_with_fake_devlink(self):
        with tempfile.TemporaryDirectory() as d:
            fake = os.path.join(d, "fake_devlink.py")
            with open(fake, "w") as f:
                f.write("import sys\nprint('argv ' + ' '.join(sys.argv[1:]))\n")
            out_dir = os.path.join(d, "g")
            old = os.environ.get("CTRDK_DEVLINK")
            os.environ["CTRDK_DEVLINK"] = fake
            try:
                buf = io.StringIO()
                with redirect_stdout(buf):
                    rc = cd.main(["grab", "192.0.2.1", "cpu", "region:vmain:0:256", "--out", out_dir])
            finally:
                if old is None:
                    del os.environ["CTRDK_DEVLINK"]
                else:
                    os.environ["CTRDK_DEVLINK"] = old
            self.assertEqual(rc, 0)
            self.assertIn("argv 192.0.2.1 dump cpu region:vmain:0:256 --out", buf.getvalue())
            with open(os.path.join(out_dir, "grab.txt")) as f:
                note = f.read()
            self.assertIn("parts cpu region:vmain:0:256", note)
            self.assertIn("rc 0", note)

    def test_grab_needs_a_part(self):
        self.assertEqual(cd.main(["grab", "192.0.2.1"]), 2)


if __name__ == "__main__":
    unittest.main(verbosity=1)
