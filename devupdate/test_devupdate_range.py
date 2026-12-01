#!/usr/bin/env python3
"""Tests for devupdate.py `files get PATH OFFSET [LENGTH]`, LogTail and follow_file (a fake dev server, no console).

    python3 libs/ctr-devkit/devupdate/test_devupdate_range.py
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


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        _m, _v, _cmd, _f, _size, _crc, alen, _tid, _tok = HDR.unpack(self.rfile.read(HDR.size))
        args = self.rfile.read(alen).decode()
        srv = self.server
        srv.requests.append(args)
        _op, _, rest = args.partition(" ")
        parts = rest.split(" ")
        data = srv.files.get(parts[0].removeprefix("@/"))
        if data is None:
            self.wfile.write(b"error 21 no such file\n")
        elif len(parts) == 1:
            self.wfile.write(f"file {len(data)} {zlib.crc32(data):08x}\n".encode() + data + b"\ndone\n")
        elif not srv.old_console:
            total, off = len(data), int(parts[1])
            d = data[off:off + int(parts[2])] if len(parts) > 2 else data[off:]
            self.wfile.write(f"file {len(d)} {zlib.crc32(d):08x} {total}\n".encode() + d + b"\ndone\n")
        else:
            self.wfile.write(b"error 20 bad path\n")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class RangeTests(unittest.TestCase):
    def setUp(self):
        self.srv = Server(("127.0.0.1", 0), Handler)
        self.srv.files, self.srv.requests, self.srv.old_console = {"latest.log": b""}, [], False
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.addCleanup(self.srv.server_close)
        self.addCleanup(self.srv.shutdown)
        self.args = argparse.Namespace(ip="127.0.0.1", port=self.srv.server_address[1], token="", timeout=5,
                                       transport="dev")
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def log(self, data):
        self.srv.files["latest.log"] = data

    def test_range_returns_the_part_and_the_size(self):
        self.log(b"0123456789")
        self.assertEqual(du.files_get_range(self.args, "@/latest.log", 4), (b"456789", 10))
        self.assertEqual(du.files_get_range(self.args, "@/latest.log", 4, 3), (b"456", 10))
        self.assertEqual(du.files_get_range(self.args, "@/latest.log", 10), (b"", 10))
        self.assertEqual(du.files_get_range(self.args, "@/latest.log", 99), (b"", 10))

    def test_append_moves_only_new_bytes(self):
        local = Path(self.tmp.name) / "l.log"
        self.log(b"a\nb\n")
        self.assertEqual(du.follow_file(self.args, "@/latest.log", local), (b"a\nb\n", False))
        self.log(b"a\nb\nc\nd\n")
        self.assertEqual(du.follow_file(self.args, "@/latest.log", local), (b"c\nd\n", False))
        self.assertEqual(local.read_bytes(), b"a\nb\nc\nd\n")
        self.assertEqual(self.srv.requests[-1], "get @/latest.log 4")
        self.assertEqual(du.follow_file(self.args, "@/latest.log", local), (b"", False))  # nothing new: nothing moved
        self.assertEqual(local.read_bytes(), b"a\nb\nc\nd\n")

    def test_partial_last_line_waits_for_its_newline(self):
        local = Path(self.tmp.name) / "l.log"
        self.log(b"one\ntwo")
        self.assertEqual(du.follow_file(self.args, "@/latest.log", local)[0], b"one\n")
        self.assertEqual(local.read_bytes(), b"one\n")
        self.log(b"one\ntwo and more\nthr")
        self.assertEqual(du.follow_file(self.args, "@/latest.log", local)[0], b"two and more\n")
        self.assertEqual(self.srv.requests[-1], "get @/latest.log 4")  # the partial "two" was fetched again whole
        self.assertEqual(local.read_bytes(), b"one\ntwo and more\n")
        # the last fetch of a run keeps the unfinished line
        self.assertEqual(du.follow_file(self.args, "@/latest.log", local, partial=True)[0], b"thr")
        self.assertEqual(local.read_bytes(), b"one\ntwo and more\nthr")

    def test_smaller_file_means_a_new_run_and_starts_again(self):
        local = Path(self.tmp.name) / "l.log"
        self.log(b"old run line 1\nold run line 2\n")
        du.follow_file(self.args, "@/latest.log", local)
        self.log(b"new\n")
        new, reset = du.follow_file(self.args, "@/latest.log", local)
        self.assertEqual((new, reset), (b"new\n", True))
        self.assertEqual(local.read_bytes(), b"new\n")

    def test_logtail_in_memory(self):
        t = du.LogTail()
        self.log(b"x\ny")
        t.poll(self.args)
        self.assertEqual(t.data, b"x\n")
        self.log(b"x\ny\nz\n")
        t.poll(self.args)
        self.assertEqual(t.data, b"x\ny\nz\n")
        self.log(b"q\n")
        t.poll(self.args)
        self.assertEqual((t.data, t.reset), (b"q\n", True))

    def test_old_console_without_ranges_still_works(self):
        self.srv.old_console = True
        self.log(b"a\nb\nc\n")
        self.assertEqual(du.files_get_range(self.args, "@/latest.log", 2), (b"b\nc\n", 6))
        local = Path(self.tmp.name) / "l.log"
        du.follow_file(self.args, "@/latest.log", local)
        self.assertEqual(local.read_bytes(), b"a\nb\nc\n")

    def test_plain_get_is_unchanged(self):
        self.log(b"whole\n")
        self.assertEqual(du.files_get(self.args, "@/latest.log"), b"whole\n")
        self.assertEqual(self.srv.requests[-1], "get @/latest.log")


if __name__ == "__main__":
    unittest.main()
