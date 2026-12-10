#!/usr/bin/env python3
"""Host decoder for a ctr-devkit dump directory (include/ctrdk/dump.h).

Usage: ctrdk_dump.py <dir> [--elf <app.elf>]

GPU part: decodes each list_<tag>.bin as a PICA command stream, checks every address register against regions.txt,
checks the index and attribute buffers of the draw against their region sizes, and prints the GPU registers of
hwregs.bin. CPU part (cpu.txt, code_pc.bin, code_lr.bin, stack.bin): prints the registers and, with --elf, symbolises
pc, lr and the code-like stack words with arm-none-eabi-addr2line.

The last line is the summary: the first BAD line, or "no address or bound fault in the list".

Command stream (PICA, as citro3d writes it): a parameter word, then a header word (bits 0-15 register id, bits 16-19 byte
mask, bits 20-30 count of extra parameter words, bit 31 consecutive: the register id grows by one per parameter). The extra
parameter words follow the header; an odd count has one pad word after them.

GUESS (not verified on a console): the attribute stride is bits 16-27 of ATTRIBBUFFERn_CONFIG2; the index type is bit 31 of
INDEXBUFFER_CONFIG (set = 8 bit). The address shifts (3 for the LOC and ADDR registers) follow citro3d.
"""
import os
import re
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ctrdk_pica_regs import REG_NAMES  # noqa: E402

# registers whose value is a physical address >> 3
ADDR_SHIFT3_NAMES = [
    "GPUREG_COLORBUFFER_LOC", "GPUREG_DEPTHBUFFER_LOC",
    "GPUREG_TEXUNIT0_ADDR1", "GPUREG_TEXUNIT0_ADDR2", "GPUREG_TEXUNIT0_ADDR3",
    "GPUREG_TEXUNIT0_ADDR4", "GPUREG_TEXUNIT0_ADDR5", "GPUREG_TEXUNIT0_ADDR6",
    "GPUREG_TEXUNIT1_ADDR", "GPUREG_TEXUNIT2_ADDR", "GPUREG_ATTRIBBUFFERS_LOC",
    "GPUREG_CMDBUF_ADDR0", "GPUREG_CMDBUF_ADDR1",
]
NAME_TO_ID = {name: rid for rid, name in REG_NAMES.items()}
SHIFT3_IDS = {NAME_TO_ID[n] for n in ADDR_SHIFT3_NAMES}
ATTR_LOC = NAME_TO_ID["GPUREG_ATTRIBBUFFERS_LOC"]
INDEX_CFG = NAME_TO_ID["GPUREG_INDEXBUFFER_CONFIG"]
NUMVERT = NAME_TO_ID["GPUREG_NUMVERTICES"]
ATTR_OFF_IDS = {0x203 + 3 * n: n for n in range(12)}  # ATTRIBBUFFERn_OFFSET (n = 0..11)
ATTR_CFG2_IDS = {0x205 + 3 * n: n for n in range(12)}  # ATTRIBBUFFERn_CONFIG2
HW_BASES = [(0x1EF00000, "PICA"), (0x1EB00000, "LCD")]


def name_of(rid):
    return REG_NAMES.get(rid, "reg%04x" % rid)


def decode_list(data):
    """Returns [(offset, reg_id, value)] for every parameter of a PICA command stream (bytes)."""
    words = struct.unpack("<%dI" % (len(data) // 4), data[: len(data) // 4 * 4])
    out = []
    i = 0
    while i + 1 < len(words):
        param, hdr = words[i], words[i + 1]
        if param == 0 and hdr == 0:  # padding
            i += 2
            continue
        rid = hdr & 0xFFFF
        extra = (hdr >> 20) & 0x7FF
        consec = hdr >> 31
        out.append((i * 4, rid, param))
        for k in range(extra):
            if i + 2 + k >= len(words):
                break
            out.append(((i + 2 + k) * 4, rid + (k + 1 if consec else 0), words[i + 2 + k]))
        i += 2 + extra + (extra & 1)
    return out


def load_regions(path):
    """regions.txt: 'name virt phys size [bytes]' lines; '#' lines are notes."""
    regions = []
    if not os.path.exists(path):
        return regions
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            p = line.split()
            if not p or p[0].startswith("#") or len(p) < 4:
                continue
            regions.append({"name": p[0], "virt": int(p[1], 16), "phys": int(p[2], 16), "size": int(p[3], 16),
                            "bytes": len(p) > 4})
    return regions


def find_region(regions, phys):
    """The smallest region that holds phys (a buffer inside a bigger region is named by its own region)."""
    best = None
    for r in regions:
        if r["phys"] and r["phys"] <= phys < r["phys"] + r["size"]:
            if best is None or r["size"] < best["size"]:
                best = r
    return best


def read_region_bytes(dirname, region):
    path = os.path.join(dirname, "region_%s.bin" % region["name"])
    if not region["bytes"] or not os.path.exists(path):
        return None
    with open(path, "rb") as f:
        return f.read()


def check_list(tag, data, regions, dirname, out):
    """Prints the decoded list and the address checks. Returns the first BAD line or None."""
    first_bad = None
    params = decode_list(data)
    attr_base = None
    attr_off = {}
    attr_cfg2 = {}
    index_cfg = None
    numvert = None
    for _, rid, val in params:
        if rid == ATTR_LOC:
            attr_base = (val << 3)
        elif rid == INDEX_CFG:
            index_cfg = val
        elif rid == NUMVERT:
            numvert = val
        elif rid in ATTR_OFF_IDS:
            attr_off[ATTR_OFF_IDS[rid]] = val
        elif rid in ATTR_CFG2_IDS:
            attr_cfg2[ATTR_CFG2_IDS[rid]] = val
    for off, rid, val in params:
        line = "%s %06x %s = %08x" % (tag, off, name_of(rid), val)
        if rid in SHIFT3_IDS:
            phys = val << 3
            reg = find_region(regions, phys)
            if reg:
                line += "  OK %s+%x" % (reg["name"], phys - reg["phys"])
            else:
                line += "  BAD no region for phys %08x" % phys
                if first_bad is None:
                    first_bad = "%s %s phys %08x" % (tag, name_of(rid), phys)
        out.append(line)
    # draw: index buffer and attribute buffers
    if index_cfg is not None and attr_base is not None:
        idx_fmt = 1 if index_cfg >> 31 else 2  # GUESS: bit 31 set = 8 bit index, else 16 bit
        idx_phys = attr_base + (index_cfg & 0x7FFFFFFF)
        count = numvert or 0
        reg = find_region(regions, idx_phys)
        if reg is None:
            out.append("%s draw: index buffer phys %08x BAD no region" % (tag, idx_phys))
            first_bad = first_bad or "%s index buffer phys %08x no region" % (tag, idx_phys)
        else:
            blob = read_region_bytes(dirname, reg)
            used = count * idx_fmt
            start = idx_phys - reg["phys"]
            margin = reg["size"] - (start + used)
            imax = None
            if blob is not None and count:
                sub = blob[start:start + used]
                if idx_fmt == 2 and len(sub) >= 2:
                    vals = struct.unpack("<%dH" % (len(sub) // 2), sub[: len(sub) // 2 * 2])
                    imax = max(vals) if vals else 0
                elif idx_fmt == 1 and sub:
                    imax = max(sub)
            out.append("%s draw: %d indices, index max %s, index margin %d bytes in %s" % (
                tag, count, "?" if imax is None else str(imax), margin, reg["name"]))
            if margin < 0:
                out.append("%s draw: index buffer runs %d bytes past %s BAD" % (tag, -margin, reg["name"]))
                first_bad = first_bad or "%s index buffer past %s" % (tag, reg["name"])
            if imax is not None:
                for n in sorted(attr_off):
                    if n not in attr_cfg2:
                        continue
                    stride = (attr_cfg2[n] >> 16) & 0xFFF  # GUESS: stride bits 16-27
                    base = attr_base + attr_off[n]
                    areg = find_region(regions, base)
                    if areg is None:
                        out.append("%s attr%d: base %08x BAD no region" % (tag, n, base))
                        first_bad = first_bad or "%s attr%d no region" % (tag, n)
                        continue
                    need = imax * stride + stride
                    amargin = areg["size"] - ((base - areg["phys"]) + need)
                    out.append("%s attr%d: stride %d, reads up to %d bytes, margin %d in %s" % (
                        tag, n, stride, need, amargin, areg["name"]))
                    if amargin < 0:
                        out.append("%s attr%d: reads %d bytes past %s BAD" % (tag, n, -amargin, areg["name"]))
                        first_bad = first_bad or "%s attr%d past %s" % (tag, n, areg["name"])
    return first_bad


def hw_lines(dirname, out):
    path = os.path.join(dirname, "hwregs.bin")
    if not os.path.exists(path):
        return
    with open(path, "rb") as f:
        blob = f.read()
    off = 0
    for base, name in ((0x1EF00000, "PICA"), (0x1EB00000, "LCD")):
        span = 0x2000 if name == "PICA" else 0x100
        for word_off in range(0, min(span, len(blob) - off), 4):
            addr = base + word_off
            val = struct.unpack_from("<I", blob, off + word_off)[0]
            if val:
                out.append("hw %s+%04x = %08x" % (name, word_off, val))
        off += span


def symbolise(elf, addrs):
    if not elf or not addrs:
        return {}
    args = ["arm-none-eabi-addr2line", "-e", elf, "-f", "-C"] + ["0x%08x" % a for a in addrs]
    try:
        res = subprocess.run(args, capture_output=True, text=True, timeout=30)
    except OSError:
        return {}
    lines = res.stdout.splitlines()
    result = {}
    for k, a in enumerate(addrs):
        if 2 * k + 1 < len(lines):
            result[a] = "%s %s" % (lines[2 * k], lines[2 * k + 1])
    return result


def cpu_lines(dirname, elf, out):
    path = os.path.join(dirname, "cpu.txt")
    if not os.path.exists(path):
        return
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    out.append("cpu: " + text.replace("\n", " | "))
    pcm = re.search(r"pc ([0-9a-f]+) lr ([0-9a-f]+)", text)
    if pcm:
        pc, lr = int(pcm.group(1), 16), int(pcm.group(2), 16)
        sym = symbolise(elf, [pc, lr])
        for label, a in (("pc", pc), ("lr", lr)):
            out.append("cpu %s %08x %s" % (label, a, sym.get(a, "")))
    stack = os.path.join(dirname, "stack.bin")
    if os.path.exists(stack) and elf:
        with open(stack, "rb") as f:
            blob = f.read()
        words = struct.unpack("<%dI" % (len(blob) // 4), blob[: len(blob) // 4 * 4])
        cands = sorted({w for w in words if 0x00100000 <= w < 0x10000000})[:24]
        for a, s in symbolise(elf, cands).items():
            out.append("cpu stack %08x %s" % (a, s))


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    dirname = argv[0]
    elf = None
    if "--elf" in argv:
        elf = argv[argv.index("--elf") + 1]
    out = []
    regions = load_regions(os.path.join(dirname, "regions.txt"))
    first_bad = None
    for name in sorted(os.listdir(dirname)):
        if name.startswith("list_") and name.endswith(".bin"):
            with open(os.path.join(dirname, name), "rb") as f:
                data = f.read()
            tag = name[5:-4]
            bad = check_list(tag, data, regions, dirname, out)
            first_bad = first_bad or bad
    hw_lines(dirname, out)
    cpu_lines(dirname, elf, out)
    for line in out:
        print(line)
    print(first_bad and ("BAD " + first_bad) or "no address or bound fault in the list")
    return 1 if first_bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
