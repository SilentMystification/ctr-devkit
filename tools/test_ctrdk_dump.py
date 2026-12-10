#!/usr/bin/env python3
"""Host tests for tools/ctrdk_dump.py. No console, no ELF: a synthetic dump directory per case.

Run: python3 tools/test_ctrdk_dump.py
"""
import os
import struct
import sys
import tempfile
import unittest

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


def write_dump(dirname, lists, regions, idx_bytes=None):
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


class CheckTests(unittest.TestCase):
    def run_case(self, data, idx_bytes=struct.pack("<4H", 0, 1, 2, 3)):
        with tempfile.TemporaryDirectory() as d:
            write_dump(d, {"e4": data}, REGIONS, idx_bytes)
            out = subprocess_free_main(d)
        return out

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


def subprocess_free_main(dirname):
    """Runs the tool's check on dirname and returns (output lines, return code) without a subprocess."""
    import io
    buf = io.StringIO()
    old = sys.stdout
    sys.stdout = buf
    try:
        rc = cd.main([dirname])
    finally:
        sys.stdout = old
    return buf.getvalue().splitlines(), rc


if __name__ == "__main__":
    unittest.main(verbosity=1)
