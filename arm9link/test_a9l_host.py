#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
"""Host test of the C client: builds arm9link.c with a libctru shim (hosttest/3ds.h), lets hosttest/host_main.c play the
ARM9, then decodes the published ring with a9l_decode.py and compares every line with what printf gives.
Run: python3 -I libs/ctr-devkit/arm9link/test_a9l_host.py   (skipped when gcc is missing)"""
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import a9l_decode as a9  # noqa: E402


def elf_from_map(strings):
    """One PT_LOAD per string: {va: text}."""
    items = sorted(strings.items())
    phdrs, blob, off = [], b"", 52 + 32 * len(items)
    for va, text in items:
        b = text.encode() + b"\0"
        phdrs.append(struct.pack("<8I", 1, off + len(blob), va, va, len(b), len(b), 4, 4))
        blob += b
    ehdr = b"\x7fELF" + bytes([1, 1, 1, 0]) + bytes(8) + struct.pack("<HHIIIIIHHHHHH", 2, 40, 1, 0, 52, 0, 0, 52, 32, len(items), 0, 0, 0)
    return ehdr + b"".join(phdrs) + blob


def test_host_client():
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        print("skip: no C compiler")
        return
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        exe = td / "a9lhost"
        r = subprocess.run([cc, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Wno-pointer-to-int-cast", "-Wno-int-to-pointer-cast",
                            "-Wno-unused-parameter", f"-I{HERE / 'hosttest'}", f"-I{HERE.parent / 'include'}",
                            str(HERE / "arm9link.c"), str(HERE / "hosttest/host_main.c"), "-o", str(exe)],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([str(exe), str(td)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        strings = {}
        for ln in (td / "strings.txt").read_text().splitlines():
            va, _, text = ln.partition("\t")
            strings[int(va, 16)] = text
        elf_path = td / "g.elf"
        elf_path.write_bytes(elf_from_map(strings))
        elf = a9.Elf(elf_path)
        ring = (td / "ring.bin").read_bytes()
        got, frames, events = [], [], 0
        for t, _tick, payload in a9.iter_records(ring, resync=False):
            if t == a9.R_LOG:
                lv, text = a9.decode_log(payload, elf)
                got.append(f"{lv} {text}")
            elif t == a9.R_FRAME:
                frames.append(a9.decode_frame(payload))
            elif t == a9.R_EVENT:
                events += 1
        exp = (td / "expected.txt").read_text().splitlines()
        # expected.txt holds the host printf text; compare line by line (decoded text must equal printf's)
        assert len(got) == len(exp) and len(got) > 500, (len(got), len(exp))
        for g, e in zip(got, exp):
            assert g == e, (g, e)
        assert frames[-1][0] == 399 and frames[-1][1] == [268111 + 399, 1000, 2399], frames[-1]
        assert events > 300
        print(f"ok: {len(got)} log lines, {len(frames)} frames, {events} events, ring {len(ring)} bytes")


if __name__ == "__main__":
    test_host_client()
