#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""PC side of the ctr-devkit debugger (docs/CTR_DEVKIT_PLAN.md "Debugger"). Used by devupdate.py
`debug ...`; game-agnostic: the ELF and the console address are arguments.

  - snapshot files (the supervisor's `snap` command, sdmc:/3ds/ctrdk/snap/snap_NNN.txt): parse,
    symbolize pc/lr, and scan each stack for return addresses (a word into the code whose previous
    instruction is a BL/BLX, read from the ELF);
  - the GDB link: the supervisor's `gdb` command turns its socket into the GDB remote protocol;
    relay() joins that socket to gdb's stdio (`target remote | devupdate.py debug pipe`) or to a
    local TCP port (`debug serve`) for any RSP client;
  - batch sessions: gdb command files for a hang (every thread's backtrace and registers), a
    crash at boot (run to the fault, report, detach so the app's own handler runs), memory reads
    of named symbols and conditional breakpoints, run without a person.
"""
import os
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import lumadump  # noqa: E402

GDB_DIR = HERE / "gdb"
DEVKITARM = Path(os.environ.get("DEVKITARM", "/opt/devkitpro/devkitARM")) / "bin"


def find_tool(name):
    return shutil.which(name) or (str(DEVKITARM / name) if (DEVKITARM / name).exists() else None)


# ---- the ELF ----

class Elf:
    """The loadable bytes of an ARM ELF32 (to read instructions at addresses) and its symbols."""

    def __init__(self, path):
        self.path = str(path)
        data = Path(path).read_bytes()
        if data[:4] != b"\x7fELF" or data[4] != 1:
            raise ValueError(f"{path}: not an ELF32")
        phoff, = struct.unpack_from("<I", data, 0x1C)
        phentsize, phnum = struct.unpack_from("<HH", data, 0x2A)
        self.segs = []
        for i in range(phnum):
            p_type, off, vaddr, _pa, filesz, _memsz, flags, _al = struct.unpack_from("<8I", data, phoff + i * phentsize)
            if p_type == 1 and filesz:
                self.segs.append((vaddr, data[off:off + filesz], bool(flags & 1)))
        self.syms = lumadump.Symbols(path)

    def read32(self, addr):
        for base, blob, _x in self.segs:
            if base <= addr and addr + 4 <= base + len(blob):
                return struct.unpack_from("<I", blob, addr - base)[0]
        return None

    def in_code(self, addr):
        return any(x and base <= addr < base + len(b) for base, b, x in self.segs)

    def is_return_address(self, addr):
        """addr follows a call: the ARM word before it is BL/BLX (imm or reg), or (Thumb) the
        halfwords before it are a BL/BLX pair or a BLX reg."""
        if addr & 1:
            a = addr & ~1
            w = self.read32(a - 4)
            if w is None:
                return False
            h1, h2 = w & 0xFFFF, w >> 16
            return ((h1 & 0xF800) == 0xF000 and (h2 & 0xC000) == 0xC000) or (h2 & 0xFF87) == 0x4780
        if not self.in_code(addr):
            return False
        w = self.read32(addr - 4)
        if w is None:
            return False
        return (w & 0x0F000000) == 0x0B000000 or (w & 0xFE000000) == 0xFA000000 or (w & 0x0FFFFFF0) == 0x012FFF30


# ---- snapshots ----

KV = re.compile(r"(\w+)=([^\s]+)")


def parse_snap(text):
    """{"head": {...}, "threads": [{"tid", "prio", "core", "pc", "lr", "sp", "cpsr", "regs": {},
    "stack": [(addr, [words])]}], "end": {...}, "errors": [lines]}"""
    out = {"head": {}, "threads": [], "end": {}, "errors": []}
    by_tid = {}
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("supervisor: "):
            line = line[len("supervisor: "):]
        kind, _, rest = line.partition(" ")
        kv = dict(KV.findall(rest))
        if kind == "snap" and rest.startswith("v1"):
            out["head"] = kv
            if "error" in kv:
                out["errors"].append(line)
        elif kind == "snap" and rest.startswith("end"):
            out["end"] = kv
        elif kind == "thread":
            t = {"tid": int(kv.get("tid", 0)), "prio": kv.get("prio"), "core": kv.get("core"), "regs": {}, "stack": []}
            for k in ("pc", "lr", "sp", "cpsr", "fpscr"):
                if k in kv:
                    t[k] = int(kv[k], 16)
            if "error" in kv:
                t["error"] = kv["error"]
            out["threads"].append(t)
            by_tid[t["tid"]] = t
        elif kind == "regs":
            t = by_tid.get(int(kv.get("tid", -1)))
            if t is not None:
                t["regs"] = {k: int(v, 16) for k, v in kv.items() if k.startswith("r") and k != "regs"}
        elif kind == "stack":
            p = rest.split()
            t = by_tid.get(int(kv.get("tid", -1)))
            if t is not None and "addr" in kv:
                words = [int(w, 16) for w in p if re.fullmatch(r"[0-9a-f]{8}", w)]
                t["stack"].append((int(kv["addr"], 16), words))
    return out


def stack_candidates(thread, elf, limit=24):
    """[(stack address, word)] that look like return addresses."""
    out = []
    for addr, words in thread["stack"]:
        for i, w in enumerate(words):
            if elf.is_return_address(w):
                out.append((addr + 4 * i, w))
                if len(out) >= limit:
                    return out
    return out


def format_snap(snap, elf=None):
    lines = []
    h = snap["head"]
    lines.append(f"snapshot pid={h.get('pid', '?')} title={h.get('title', '?')} why={h.get('why', '?')} "
                 f"threads={len(snap['threads'])} stopped_ms={snap['end'].get('stopped_ms', '?')}")
    lines += [f"  {e}" for e in snap["errors"]]
    for t in snap["threads"]:
        if "error" in t:
            lines.append(f"thread {t['tid']} prio={t['prio']} core={t['core']}: context error {t['error']}")
            continue
        addrs = [t["pc"], t["lr"]]
        cands = stack_candidates(t, elf) if elf else []
        names = elf.syms.lines(sorted({a & ~1 for a in addrs + [w for _, w in cands]})) if elf else {}
        lines.append(f"thread {t['tid']} prio={t['prio']} core={t['core']} sp={t['sp']:08x} cpsr={t['cpsr']:08x}")
        lines.append(f"  pc {t['pc']:08x} {names.get(t['pc'] & ~1, '')}".rstrip())
        lines.append(f"  lr {t['lr']:08x} {names.get(t['lr'] & ~1, '')}".rstrip())
        for a, w in cands:
            lines.append(f"  [{a:08x}] {w:08x} {names.get(w & ~1, '')}".rstrip())
    return "\n".join(lines)


# ---- the ELF of a build ----

BUILD_RE = re.compile(r"#?(\d+)[ _]([0-9a-f]{7,40})")


def find_elf(elf_dir, build=None):
    """build/elfs/<build>_<commit>.elf: the one matching build ("747", "747_a5373b9a", a version text
    with "#747 a5373b9a"), else the newest. None when the folder has none."""
    d = Path(elf_dir)
    cands = sorted(d.glob("*.elf"), key=lambda p: p.stat().st_mtime, reverse=True)
    if not cands:
        return None
    if build:
        m = BUILD_RE.search(build)
        if m:
            for p in cands:
                if p.stem.startswith(f"{m.group(1)}_") and m.group(2)[:7] in p.stem:
                    return p
        for p in cands:
            if build in p.stem:
                return p
        return None
    return cands[0]


# ---- the GDB link ----

def relay(sock, rd, wr, on_close=None):
    """Copies bytes both ways between sock and the file descriptors rd (in) / wr (out) until
    either side closes. rd/wr may be a socket's fileno."""
    stop = threading.Event()

    def up():
        try:
            while not stop.is_set():
                r, _, _ = select.select([rd], [], [], 0.5)
                if not r:
                    continue
                data = os.read(rd, 65536)
                if not data:
                    break
                sock.sendall(data)
        except OSError:
            pass
        stop.set()

    t = threading.Thread(target=up, daemon=True)
    t.start()
    try:
        while not stop.is_set():
            r, _, _ = select.select([sock], [], [], 0.5)
            if not r:
                continue
            data = sock.recv(65536)
            if not data:
                break
            os.write(wr, data)
    except OSError:
        pass
    stop.set()
    t.join(1)
    if on_close:
        on_close()


def open_gdb(connect, header, timeout=60.0, log=None):
    """Sends the supervisor's gdb request (header bytes) on a new connection; reads its lines until
    "gdb rsp"; returns the socket, now speaking RSP. Raises RuntimeError with the console's error."""
    s = connect()
    s.settimeout(timeout)
    s.sendall(header)
    buf = b""
    while True:
        chunk = s.recv(4096)
        if not chunk:
            s.close()
            raise RuntimeError("the supervisor closed the connection")
        buf += chunk
        while b"\n" in buf:
            raw, buf = buf.split(b"\n", 1)
            line = raw.decode(errors="replace")
            if log:
                log(line)
            if line == "gdb rsp":
                s.settimeout(None)
                if buf:
                    # RSP bytes already here (unusual: the stub speaks only after gdb's first packet)
                    s = _Prefixed(s, buf)
                return s
            if line.startswith("error ") or line == "done":
                s.close()
                raise RuntimeError(line)


class _Prefixed:
    """A socket with some bytes already received."""

    def __init__(self, s, data):
        self._s, self._d = s, data

    def recv(self, n):
        if self._d:
            d, self._d = self._d[:n], self._d[n:]
            return d
        return self._s.recv(n)

    def __getattr__(self, k):
        return getattr(self._s, k)


def listen_once(port, host="127.0.0.1"):
    """A listening socket for one RSP client on host:port."""
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind((host, port))
    ls.listen(1)
    return ls


# ---- batch sessions ----

def gdb_commands(mode="hang", reads=(), breaks=(), script=None, hits=1):
    """The gdb commands (a list of lines) for an unattended session. mode: "hang" (stopped where it
    is: every thread's backtrace and registers, then detach), "crash" (continue to the next stop:
    the fault, a breakpoint or the end; report it, then every thread, then detach: the app's own
    handler runs after the detach), "none" (reads, breaks, script only). breaks: gdb locations,
    with " if COND" for a condition gdb checks at each hit; each hit prints a backtrace and the
    registers and goes on; after `hits` hits in all the session detaches (outside the breakpoint
    commands: gdb 14 crashes on a detach inside them)."""
    c = ["set pagination off", "set confirm off", "set width 0"]
    for r in reads:
        sym, _, n = r.partition(":")
        where = sym if sym.startswith(("0x", "*", "$", "&")) else f"&{sym}"
        c += [f"echo == read {sym}\\n", f"x/{int(n or 4)}wx {where}"]
    if breaks:
        c.append("set $ctrdk_hits = 0")
    for i, b in enumerate(breaks):
        c += [f"break {b}", "commands", "silent", f"echo == break {i + 1} hit: {b}\\n", "bt 12",
              "info registers pc lr sp", "set $ctrdk_hits = $ctrdk_hits + 1",
              f"if $ctrdk_hits < {max(1, hits)}", "continue", "end", "end"]
    if script:
        c += Path(script).read_text().splitlines()
    if mode == "hang":
        c += (GDB_DIR / "hang.gdb").read_text().splitlines()
    elif mode == "crash":
        c += (GDB_DIR / "crash.gdb").read_text().splitlines()
    elif breaks:
        c += ["continue", "detach"]  # the commands above stop going on after the last hit
    return [x for x in c if x.strip() and not x.lstrip().startswith("#")]


def run_gdb_batch(elf, remote_cmd, commands, timeout=120, out=sys.stdout, gdb=None):
    """Runs gdb in batch mode on elf with `target remote | remote_cmd`, then the commands. Returns
    (exit status, text). A gdb still running at timeout is ended; the link then closes and the
    supervisor detaches the game (it never stays stopped)."""
    gdb = gdb or find_tool("arm-none-eabi-gdb") or "gdb-multiarch"
    args = [gdb, "-nx", "-batch", "-q"]
    if elf:
        args.append(str(elf))
    args += ["-ex", "set pagination off", "-ex", "set remotetimeout 30", "-ex", f"target remote | {remote_cmd}"]
    # A command file, not -ex: breakpoint "commands" blocks read their lines from the same source.
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".gdb", prefix="ctrdk_", delete=False) as f:
        f.write("\n".join(commands) + "\n")
        cmdfile = f.name
    args += ["-x", cmdfile]
    try:
        p = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        text, code = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired as e:
        text = (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        text += f"\n(gdb ended after {timeout} s; the supervisor detaches the game)\n"
        code = 124
    finally:
        os.unlink(cmdfile)
    if out:
        out.write(text)
    return code, text
