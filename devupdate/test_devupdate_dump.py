#!/usr/bin/env python3
"""Tests for devupdate.py `dump` (the request args, the part stream, the crc check, list, pull) with a fake dev server.
No console.

    python3 devupdate/test_devupdate_dump.py
"""
import argparse
import importlib.util
import socketserver
import struct
import tempfile
import threading
import unittest
import zlib
from pathlib import Path

spec = importlib.util.spec_from_file_location("devupdate", Path(__file__).resolve().parent / "devupdate.py")
du = importlib.util.module_from_spec(spec)
spec.loader.exec_module(du)
HDR = struct.Struct("<4sHHIIIIQ32s")
CPU = b"\x01\x02\x03\x04" * 8
BIG = bytes(range(256)) * 300  # 76800 bytes: crosses the 64 KB recv size


def crc(b):
    return zlib.crc32(b) & 0xFFFFFFFF


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        magic, _v, cmd, _f, _size, _crc, alen, _tid, _tok = HDR.unpack(self.rfile.read(HDR.size))
        args = self.rfile.read(alen).decode()
        srv = self.server
        srv.requests.append((cmd, args))
        out = srv.reply(args)
        self.wfile.write(out)


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def stream_reply(parts):
    """parts: (spec, data, crc_to_send or None, refused_text or None). The server's reply for a dump stream."""
    out = b""
    for spec_, data, sent_crc, refused in parts:
        if refused is not None:
            out += f"refused {spec_} 40 {refused}\n".encode()
            continue
        out += f"size {spec_} {len(data)}\n".encode() + data
        out += f"crc {spec_} {(crc(data) if sent_crc is None else sent_crc):08x}\n".encode()
    return out + b"done\n"


class DumpTests(unittest.TestCase):
    def setUp(self):
        self.srv = Server(("127.0.0.1", 0), Handler)
        self.srv.requests, self.srv.files = [], {}
        self.srv.reply = lambda a: b"done\n"
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.addCleanup(self.srv.server_close)
        self.addCleanup(self.srv.shutdown)
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def args(self, words, **kw):
        base = dict(ip="127.0.0.1", port=self.srv.server_address[1], token="", timeout=5, transport="dev",
                    words=words, max=None, sd=False, out=str(Path(self.tmp.name) / "out"))
        base.update(kw)
        return argparse.Namespace(**base)

    def run_cmd(self, words, **kw):
        import io
        import contextlib
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = du.cmd_dump(self.args(words, **kw))
        return rc, buf.getvalue()

    # --- the request args and the spec parser (client side) ---
    def test_argtext_now_and_parts(self):
        self.assertEqual(du.dump_argtext("now", [], 4194304, False), "max=4194304 now")
        self.assertEqual(du.dump_argtext("full", [], 0, True), "max=0 sd full")
        self.assertEqual(du.dump_argtext(None, ["cpu", "region:vmain:0:4096"], 1024, False),
                         "max=1024 cpu region:vmain:0:4096")

    def test_spec_grammar(self):
        good = ["cpu", "maps", "gpulist", "gpuregs", "gsp", "cache", "sys", "app", "mem:0x10000000:64", "mem:268435456:64",
                "phys:0x20000000:0x100", "hw:0x1EF01000:0x80", "region:vmain", "region:vmain:0:4096",
                "region:a.b+c-d_1:0x10:0x20"]
        bad = ["", "cpuu", "mem:0x10000000", "mem:zz:64", "phys:1:2:3", "hw:", "region:", "region:" + "x" * 40,
               "region:vmain:0", "mem:0x1G:64", "Cpu"]
        for g in good:
            self.assertIsNotNone(du.DUMP_SPEC_RE.match(g), g)
        for b in bad:
            self.assertIsNone(du.DUMP_SPEC_RE.match(b), b)

    def test_bad_spec_refused_before_the_socket(self):
        with self.assertRaises(SystemExit):
            self.run_cmd(["cpuu"])
        self.assertEqual(self.srv.requests, [])

    def test_full_with_max_refused(self):
        with self.assertRaises(SystemExit):
            self.run_cmd(["full"], max=10)
        self.assertEqual(self.srv.requests, [])

    def test_parts_request_default_cap(self):
        self.srv.reply = lambda a: stream_reply([("cpu", CPU, None, None)])
        rc, _out = self.run_cmd(["cpu"])
        self.assertEqual(rc, 0)
        self.assertEqual(self.srv.requests, [(10, f"max={du.DUMP_DEFAULT_MAX} cpu")])

    def test_full_sends_no_cap(self):
        self.srv.reply = lambda a: stream_reply([("maps", CPU, None, None)])
        rc, _out = self.run_cmd(["full"])
        self.assertEqual(rc, 0)
        self.assertEqual(self.srv.requests[0][1], "max=0 full")

    # --- the stream: size, bytes, crc ---
    def test_stream_saves_each_part_and_checks_crc(self):
        self.srv.reply = lambda a: stream_reply([("cpu", CPU, None, None),
                                                 ("region:vmain:0:76800", BIG, None, None)])
        rc, out = self.run_cmd(["cpu", "region:vmain:0:76800"])
        self.assertEqual(rc, 0, out)
        d = Path(self.tmp.name) / "out"
        self.assertEqual((d / "cpu.bin").read_bytes(), CPU)
        self.assertEqual((d / "region_vmain_0_76800.bin").read_bytes(), BIG)
        note = (d / "region_vmain_0_76800.txt").read_text()
        self.assertIn(f"crc {crc(BIG):08x}", note)
        self.assertIn("size 76800", note)
        self.assertIn("size region:vmain:0:76800 76800 bytes", out)

    def test_size_line_is_printed_before_the_bytes(self):
        self.srv.reply = lambda a: stream_reply([("cpu", CPU, None, None)])
        rc, out = self.run_cmd(["cpu"])
        self.assertLess(out.index("dump size cpu"), out.index("dump cpu ->"))
        self.assertEqual(rc, 0)

    def test_crc_mismatch_fails_and_saves_nothing(self):
        self.srv.reply = lambda a: stream_reply([("cpu", CPU, 0xDEADBEEF, None)])
        rc, out = self.run_cmd(["cpu"])
        self.assertEqual(rc, 1)
        self.assertIn("crc mismatch", out)
        self.assertFalse((Path(self.tmp.name) / "out" / "cpu.bin").exists())

    def test_refused_part_fails_but_the_rest_comes(self):
        self.srv.reply = lambda a: stream_reply([("mem:0x0:64", b"", None, "unmapped range"),
                                                 ("cpu", CPU, None, None)])
        rc, out = self.run_cmd(["mem:0x0:64", "cpu"])
        self.assertEqual(rc, 1)
        self.assertIn("refused: 40 unmapped range", out)
        self.assertEqual((Path(self.tmp.name) / "out" / "cpu.bin").read_bytes(), CPU)

    def test_closed_part_is_short_not_a_crash(self):
        def reply(a):
            return f"size cpu {len(BIG)}\n".encode() + BIG[:100]  # the server stops mid-part
        self.srv.reply = reply
        rc, out = self.run_cmd(["cpu"])
        self.assertEqual(rc, 1)
        self.assertIn("short", out)

    def test_error_line_ends_the_request(self):
        self.srv.reply = lambda a: b"error 40 dump is not running\n"
        rc, out = self.run_cmd(["now"])
        self.assertEqual(rc, 1)

    def test_sd_flag_sent(self):
        self.srv.reply = lambda a: b"done\n"
        rc, _out = self.run_cmd(["cpu"], sd=True)
        self.assertEqual(self.srv.requests[0][1], f"max={du.DUMP_DEFAULT_MAX} sd cpu")

    # --- list and pull ---
    def test_list_prints_the_parts_and_regions(self):
        self.srv.reply = lambda a: (b"list part cpu\nlist region vmain 0x1f000000 4096\ndone\n")
        rc, out = self.run_cmd(["list"])
        self.assertEqual(rc, 0)
        self.assertIn("dump part cpu", out)
        self.assertIn("dump region vmain 0x1f000000 4096", out)
        self.assertEqual(self.srv.requests, [(10, "list")])

    def test_pull_copies_the_sd_folder(self):
        self.srv.files = {"@sd/dump/cpu.bin": CPU}

        def fake_get(args, remote):
            return self.srv.files[remote]

        def fake_ls(args, remote=""):
            return [(False, 3, "cpu.bin")]

        old_get, old_ls = du.files_get, du.files_ls
        du.files_get, du.files_ls = fake_get, fake_ls
        try:
            dest = Path(self.tmp.name) / "pulled"
            rc = du.dump_folder(self.args(["pull", "@sd/dump"], out=str(dest)))
        finally:
            du.files_get, du.files_ls = old_get, old_ls
        self.assertEqual(rc, 0)
        self.assertEqual((dest / "cpu.bin").read_bytes(), CPU)


if __name__ == "__main__":
    unittest.main()
