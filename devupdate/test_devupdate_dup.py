#!/usr/bin/env python3
"""Tests for devupdate.py push when the console already runs the pushed build (a fake dev server, no console).

    python3 libs/ctr-devkit/devupdate/test_devupdate_dup.py
"""
import argparse
import importlib.util
import socketserver
import struct
import tempfile
import threading
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("devupdate", Path(__file__).resolve().parent / "devupdate.py")
du = importlib.util.module_from_spec(spec)
spec.loader.exec_module(du)
HDR = struct.Struct("<4sHHIIIIQ32s")
CMDS = {v: k for k, v in du.CMD.items()}
TID = 0x000400000FD88600


def fake_cia():
    data = bytearray(0x1000)
    struct.pack_into("<IHHIII", data, 0, 0x20, 0, 0, 0, 0, 0x400)
    struct.pack_into(">I", data, 0x40, 0x10004)
    struct.pack_into(">Q", data, 0x40 + 4 + 0x100 + 0x3C + 0x4C, TID)
    return bytes(data)


class Handler(socketserver.StreamRequestHandler):
    def reply(self, text):
        self.wfile.write(text.encode() + b"\n")
        self.wfile.flush()

    def handle(self):
        _m, _v, cmd, flags, size, _crc, alen, _tid, _tok = HDR.unpack(self.rfile.read(HDR.size))
        name = CMDS[cmd]
        srv = self.server
        srv.seen.append(name)
        args = self.rfile.read(alen)
        if name == "ping":
            self.reply(f"pong title={TID:016x} version={srv.version} kind=cia free=1 recovery=0 pending=0 am=ok")
            self.reply("done")
        elif name == "restart":
            srv.restart_args = args
            self.reply("done")
        elif name == "push":
            self.reply(f"ok receiving {size}")
            self.rfile.read(size)
            self.reply(srv.push_reply)
            if srv.push_reply.startswith("installed"):
                self.reply("done")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class DupInstall(unittest.TestCase):
    def setUp(self):
        self.srv = Server(("127.0.0.1", 0), Handler)
        self.srv.seen, self.srv.version, self.srv.restart_args = [], "#12 abc1234", None
        self.srv.push_reply = "installed 000400000fd88600"
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.addCleanup(self.srv.shutdown)
        self.tmp = Path(tempfile.mkdtemp())
        self.cia = self.tmp / "ttyd.cia"
        self.cia.write_bytes(fake_cia())
        self.cia.with_suffix(".version").write_text("#12 abc1234\n")

    def args(self, **kw):
        d = dict(ip="127.0.0.1", port=self.srv.server_address[1], ftp_port=1, transport="dev", token="", timeout=3.0,
                 cia=str(self.cia), switches="devupdate fastboot", no_relaunch=False, launch=False, wait=0,
                 version_text=None, stage=False, break_after=0, no_stage_fallback=False, bad_crc=False,
                 no_report=True, force_install=False)
        d.update(kw)
        return argparse.Namespace(**d)

    def test_pong_version_with_spaces(self):
        self.assertEqual(du.pong_version("pong title=1 version=#12 abc kind=cia free=1"), "#12 abc")
        self.assertEqual(du.pong_version(None), "")

    def test_same_build_skips_install_and_relaunches(self):
        self.assertEqual(du.cmd_push(self.args()), 0)
        self.assertNotIn("push", self.srv.seen)
        self.assertEqual(self.srv.restart_args, b"devupdate fastboot")

    def test_same_build_no_relaunch_does_nothing(self):
        self.assertEqual(du.cmd_push(self.args(no_relaunch=True)), 0)
        self.assertNotIn("push", self.srv.seen)
        self.assertNotIn("restart", self.srv.seen)

    def test_different_build_installs(self):
        self.srv.version = "#11 0000000"
        self.assertEqual(du.cmd_push(self.args()), 0)
        self.assertIn("push", self.srv.seen)
        self.assertNotIn("restart", self.srv.seen)

    def test_force_install_pushes_anyway(self):
        self.assertEqual(du.cmd_push(self.args(force_install=True)), 0)
        self.assertIn("push", self.srv.seen)

    def test_no_sidecar_means_unknown_so_install(self):
        self.cia.with_suffix(".version").unlink()
        self.assertEqual(du.cmd_push(self.args()), 0)
        self.assertIn("push", self.srv.seen)

    def test_console_error_26_is_already_installed(self):
        self.srv.version = "#11 0000000"  # the PC check cannot tell, the console does
        self.srv.push_reply = ("error 26 already installed: stage=am-write at=0 rc=c8e083fc "
                               "(install cancelled, old install kept)")
        self.assertEqual(du.cmd_push(self.args()), 0)
        self.assertEqual(self.srv.seen.count("push"), 1)  # no --stage retry
        self.assertEqual(self.srv.restart_args, b"devupdate fastboot")

    def test_force_install_reports_error_26_as_failure(self):
        self.srv.push_reply = "error 26 already installed: stage=am-write at=0 rc=c8e083fc"
        self.assertEqual(du.cmd_push(self.args(force_install=True)), 1)

    def test_other_errors_still_fail(self):
        self.srv.version = "#11 0000000"
        self.srv.push_reply = "error 18 AM_FinishCiaInstall failed: stage=am-commit"
        self.assertEqual(du.cmd_push(self.args(no_stage_fallback=True)), 1)


if __name__ == "__main__":
    unittest.main()
