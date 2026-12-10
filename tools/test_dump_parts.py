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


if __name__ == "__main__":
    unittest.main(verbosity=1)
