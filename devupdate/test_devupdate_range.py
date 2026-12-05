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
import time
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

    def test_lost_run_is_skipped_not_copied(self):
        """The console answers bytes its RAM log no longer holds as "[log: N bytes lost]" + spaces. A chunk of that
        (also one with no newline: an older game) must not stall the reader, and N bytes are not copied."""
        n = 5000
        note = b"[log: %d bytes lost]" % n
        lost = note + b" " * (n - len(note))
        self.log(lost + b"#9 after\n#10 more\n")
        t = du.LogTail()
        t.poll(self.args)
        self.assertEqual(t.data, b"[log: 5000 bytes lost]\n#9 after\n#10 more\n")
        self.assertEqual(t.off, n + len(b"#9 after\n#10 more\n"))
        self.log(lost + b"#9 after\n#10 more\n#11 x\n")
        t.poll(self.args)
        self.assertTrue(t.data.endswith(b"#10 more\n#11 x\n"))

    def test_lost_run_longer_than_one_read(self):
        n = 100000
        note = b"[log: %d bytes lost]" % n
        self.log(note + b" " * (n - len(note)) + b"#1 x\n")
        t = du.LogTail()
        orig = du.files_get_range
        du.files_get_range = lambda a, r, off, length=None: (lambda d: (d[0][:4096], d[1]))(orig(a, r, off, length))
        self.addCleanup(lambda: setattr(du, "files_get_range", orig))
        t.poll(self.args)  # the first read holds only the start of the lost run: the whole run is skipped
        self.assertEqual(t.off, n)
        t.poll(self.args)
        self.assertEqual(t.data, b"[log: 100000 bytes lost]\n#1 x\n")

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


class LiveFeedTests(RangeTests):
    """LogFeed: the live log socket pushes lines (first line "@@ livelog offset N"), range reads fill what it misses."""

    def setUp(self):
        super().setUp()
        self.conns = []
        outer = self

        class H(socketserver.BaseRequestHandler):
            def handle(self):
                outer.conns.append(self.request)
                outer.ready.set()
                outer.closed.wait(10)

        self.live = socketserver.ThreadingTCPServer(("127.0.0.1", 0), H)
        self.live.daemon_threads = True
        self.ready, self.closed = threading.Event(), threading.Event()
        threading.Thread(target=self.live.serve_forever, daemon=True).start()
        self.addCleanup(self.live.server_close)
        self.addCleanup(self.live.shutdown)
        self.addCleanup(self.closed.set)
        self.port = self.live.server_address[1]

    def push(self, data):
        self.conns[-1].sendall(data)
        time.sleep(0.05)

    def test_stream_joins_the_copy(self):
        self.log(b"a\nb\n")
        f = du.LogFeed(live_port=self.port)
        self.addCleanup(f.close)
        f.poll(self.args)  # connects, syncs by range read
        self.assertEqual(f.data, b"a\nb\n")
        self.assertTrue(self.ready.wait(2))
        self.push(b"@@ livelog offset 2\nb\nc\nd")  # replay overlaps the copy, then new lines (last one partial)
        n = len(self.srv.requests)
        self.assertEqual(f.poll(self.args), b"c\n")
        self.assertEqual(f.data, b"a\nb\nc\n")
        self.assertEqual(len(self.srv.requests), n)  # no range read while the socket is up
        self.push(b"\ne\n")
        self.assertEqual(f.poll(self.args), b"d\ne\n")
        self.assertEqual(f.data, b"a\nb\nc\nd\ne\n")

    def test_stream_with_missing_bytes_is_dropped_for_the_ram_log(self):
        self.log(b"#1 a\n#2 b\n#3 c\n#4 d\n#5 e\n#6 f\n#7 g\n#8 h\n#9 i\n#10 j\n")
        f = du.LogFeed(live_port=self.port)
        self.addCleanup(f.close)
        f.poll(self.args)
        self.assertEqual(f.data, self.srv.files["latest.log"][:len(f.data)])
        self.assertTrue(self.ready.wait(2))
        have = len(f.data)
        # the game's send lost the lines #11 to #19: the stream goes on with #20 at the same offset
        self.push(b"@@ livelog offset %d\n#20 skipped ahead\n" % have)
        self.log(self.srv.files["latest.log"] + b"#11 k\n#12 l\n#13 m\n#14 n\n#15 o\n#16 p\n#17 q\n#18 r\n#19 s\n#20 t\n")
        f.poll(self.args)
        self.assertEqual(f.data, self.srv.files["latest.log"])
        self.assertIn(b"#15 o\n", f.data)

    def test_hole_is_read_over_devupdate(self):
        self.log(b"1\n2\n3\n4\n")
        f = du.LogFeed(live_port=self.port)
        self.addCleanup(f.close)
        f.data = b"1\n"  # the copy is behind where the stream starts
        f.poll(self.args)
        self.assertEqual(f.data, b"1\n2\n3\n4\n")

    def test_old_game_without_hello_falls_back(self):
        self.log(b"x\n")
        f = du.LogFeed(live_port=self.port)
        self.addCleanup(f.close)
        f.poll(self.args)
        self.assertTrue(self.ready.wait(2))
        self.push(b"#1 no hello line\n")
        self.log(b"x\ny\n")
        f.poll(self.args)
        self.assertEqual(f.data, b"x\ny\n")
        self.assertFalse(f.live_ok)

    def test_no_socket_means_range_reads(self):
        self.log(b"p\nq\n")
        f = du.LogFeed(live_port=1)  # nothing listens
        f.poll(self.args)
        self.assertEqual(f.data, b"p\nq\n")
        self.log(b"p\nq\nr\n")
        self.assertEqual(f.poll(self.args), b"r\n")


if __name__ == "__main__":
    unittest.main()
