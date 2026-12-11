#!/usr/bin/env python3
"""Tests for devupdate.py `reboot`: a closed link after "ok rebooting" is the expected end (exit 0), with a fake dev server
that answers the way the console does (no console).

    python3 devupdate/test_devupdate_reboot.py
"""
import argparse
import importlib.util
import socketserver
import struct
import threading
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("devupdate", Path(__file__).resolve().parent / "devupdate.py")
du = importlib.util.module_from_spec(spec)
spec.loader.exec_module(du)
HDR = struct.Struct("<4sHHIIIIQ32s")


class FakeSock:
    """recv returns the given chunks, then the end of the stream (b"" = the console closed the link)."""

    def __init__(self, chunks):
        self.chunks = list(chunks)

    def recv(self, _n):
        return self.chunks.pop(0) if self.chunks else b""


class RebootResult(unittest.TestCase):
    def test_closed_after_ok_rebooting_is_expected(self):
        self.assertEqual(du.reboot_result("error connection closed by the console", ["ok rebooting"]), 0)

    def test_closed_without_ok_rebooting_is_a_failure(self):
        self.assertEqual(du.reboot_result("error connection closed by the console", []), 1)

    def test_other_errors_stay_failures(self):
        self.assertEqual(du.reboot_result("error timeout waiting for the console", ["ok rebooting"]), 1)
        self.assertEqual(du.reboot_result("error busy", ["ok rebooting"]), 1)

    def test_done_is_zero(self):
        self.assertEqual(du.reboot_result("done", []), 0)

    def test_lines_reports_the_close_after_the_answer(self):
        seen = []
        last = du.Link.lines(None, FakeSock([b"ok rebooting\n"]), lambda line, s, buf: seen.append(line))
        self.assertEqual(seen, ["ok rebooting"])
        self.assertEqual(last, "error connection closed by the console")
        self.assertEqual(du.reboot_result(last, seen), 0)


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        self.rfile.read(HDR.size)
        self.wfile.write(b"ok rebooting\n")
        self.wfile.flush()  # then the handler returns: the link closes, as the console's server does with the reboot


class CmdReboot(unittest.TestCase):
    def setUp(self):
        self.srv = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self):
        self.srv.shutdown()
        self.srv.server_close()

    def test_reboot_exit_status_is_zero_after_the_close(self):
        args = argparse.Namespace(ip="127.0.0.1", port=self.srv.server_address[1], token="", timeout=5, wait=0)
        self.assertEqual(du.cmd_reboot(args), 0)


if __name__ == "__main__":
    unittest.main(verbosity=1)
