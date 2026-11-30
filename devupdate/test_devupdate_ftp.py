#!/usr/bin/env python3
"""Tests for devupdate.py's FTP fallback against a tiny in-process FTP server (no pyftpdlib, no console).

    python3 libs/ctr-devkit/devupdate/test_devupdate_ftp.py
"""
import argparse
import importlib.util
import socket
import socketserver
import sys
import tempfile
import threading
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("devupdate", Path(__file__).resolve().parent / "devupdate.py")
du = importlib.util.module_from_spec(spec)
spec.loader.exec_module(du)
du.FTP_RETRY_GAP_S = 0
du.FTP_CONNECT_S = 2


class Handler(socketserver.StreamRequestHandler):
    def reply(self, text):
        self.wfile.write(text.encode() + b"\r\n")
        self.wfile.flush()

    def handle(self):
        srv = self.server
        srv.connections += 1
        if srv.connections <= srv.drop_first:  # a console whose network is not awake yet
            return
        self.reply("220 fake ftpd")
        pasv = None
        while True:
            line = self.rfile.readline().decode().strip()
            if not line:
                return
            cmd, _, arg = line.partition(" ")
            cmd = cmd.upper()
            if cmd == "USER":
                self.reply("331 ok")
            elif cmd == "PASS":
                self.reply("230 in")
            elif cmd in ("TYPE", "MODE", "STRU"):
                self.reply("200 ok")
            elif cmd == "PASV":
                pasv = socket.socket()
                pasv.bind(("127.0.0.1", 0))
                pasv.listen(1)
                p = pasv.getsockname()[1]
                self.reply(f"227 Entering Passive Mode (127,0,0,1,{p >> 8},{p & 255})")
            elif cmd == "MKD":
                srv.dirs.add(arg)
                self.reply("257 made")
            elif cmd == "SIZE":
                self.reply(f"213 {len(srv.files[arg])}" if arg in srv.files else "550 no such file")
            elif cmd == "DELE":
                self.reply("250 gone" if srv.files.pop(arg, None) is not None else "550 no such file")
            elif cmd == "MLSD":
                self.reply("502 not implemented")
            elif cmd == "STOR":
                self.reply("150 go")
                c, _ = pasv.accept()
                data = b""
                while True:
                    b = c.recv(65536)
                    if not b:
                        break
                    data += b
                c.close()
                if srv.truncate:
                    data = data[:-1]
                srv.files[arg] = data
                self.reply("226 done")
            elif cmd == "RETR":
                if arg not in srv.files:
                    self.reply("550 no such file")
                    continue
                self.reply("150 go")
                c, _ = pasv.accept()
                c.sendall(srv.files[arg])
                c.close()
                self.reply("226 done")
            elif cmd == "LIST":
                self.reply("150 go")
                c, _ = pasv.accept()
                for n, d in srv.files.items():
                    if n.rsplit("/", 1)[0] == arg:
                        c.sendall(f"-rw-r--r-- 1 u g {len(d)} Jan  1 00:00 {n.rsplit('/', 1)[1]}\r\n".encode())
                c.close()
                self.reply("226 done")
            elif cmd == "QUIT":
                self.reply("221 bye")
                return
            else:
                self.reply("502 no")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def start(drop_first=0, truncate=False):
    s = Server(("127.0.0.1", 0), Handler)
    s.files, s.dirs, s.connections, s.drop_first, s.truncate = {}, set(), 0, drop_first, truncate
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return s


def dead_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def ns(ftp_port, transport="auto", port=None, **kw):
    return argparse.Namespace(ip="127.0.0.1", port=port or dead_port(), ftp_port=ftp_port, transport=transport,
                              ftp_user="anonymous", ftp_pass="", ftp_dir="/3ds/ttyd/queue", ftp_game_dir="/3ds/ttyd",
                              token="", timeout=2.0, **kw)


class FtpFallback(unittest.TestCase):
    def setUp(self):
        self.srv = start()
        self.addCleanup(self.srv.shutdown)
        self.tmp = Path(tempfile.mkdtemp())
        self.cia = self.tmp / "ttyd.cia"
        self.cia.write_bytes(bytes(range(256)) * 700)

    def args(self, **kw):
        return ns(self.srv.server_address[1], **kw)

    def test_auto_falls_back_when_dev_port_dead(self):
        a = self.args(cia=str(self.cia))
        self.assertEqual(du.cmd_push(a), 3)  # uploaded and verified, not installed
        self.assertEqual(self.srv.files["/3ds/ttyd/queue/ttyd.cia"], self.cia.read_bytes())
        self.assertIn("/3ds", self.srv.dirs)

    def test_auto_uses_dev_server_when_it_answers(self):
        dev = socket.socket()
        dev.bind(("127.0.0.1", 0))
        dev.listen(5)
        a = self.args(port=dev.getsockname()[1])
        self.assertFalse(du.use_ftp(a))
        dev.close()

    def test_transport_dev_never_ftp(self):
        self.assertFalse(du.use_ftp(self.args(transport="dev")))

    def test_size_mismatch_fails(self):
        self.srv.truncate = True
        self.assertEqual(du.cmd_push(self.args(transport="ftp", cia=str(self.cia))), 1)

    def test_retry_on_connection_error(self):
        self.srv.drop_first = 2  # the first two connections die, the third works
        self.assertEqual(du.ftp_put(self.args(), self.cia, "ttyd.cia"), self.cia.stat().st_size)
        self.assertEqual(self.srv.connections, 3)

    def test_gives_up_after_three(self):
        self.srv.drop_first = 99
        with self.assertRaises(ConnectionError):
            du.ftp_put(self.args(), self.cia, "ttyd.cia")
        self.assertEqual(self.srv.connections, 3)

    def test_files_roundtrip_and_prefixes(self):
        a = self.args(transport="ftp")
        self.srv.files["/3ds/ttyd/latest.log"] = b"log line\n"
        self.srv.files["/luma/dumps/arm11/x.dmp"] = b"dump"
        self.assertEqual(du.files_get(a, "@/latest.log"), b"log line\n")
        self.assertEqual(du.files_get(a, "@luma/arm11/x.dmp"), b"dump")
        self.assertEqual(du.files_put(a, self.cia, "sub/ttyd.cia")[0], "done")
        self.assertEqual(du.files_ls(a, "sub"), [(False, self.cia.stat().st_size, "ttyd.cia")])
        a.action, a.paths = "rm", ["sub/ttyd.cia"]
        self.assertEqual(du.cmd_files(a), 0)
        self.assertNotIn("/3ds/ttyd/queue/sub/ttyd.cia", self.srv.files)

    def test_get_missing_raises(self):
        with self.assertRaises(RuntimeError):
            du.files_get(self.args(transport="ftp"), "@/nope.log")

    def test_bad_path(self):
        with self.assertRaises(RuntimeError):
            du.ftp_path(self.args(), "@/../etc")


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
