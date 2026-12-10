#!/usr/bin/env python3
"""Host tool for a ctr-devkit dump directory (include/ctrdk/dump.h, dump/dump.c, dump/parts.c).

Usage:
  ctrdk_dump.py report <dir> [--elf <app.elf>]      one report: CPU, GPU lists, cache view check, registers, system
  ctrdk_dump.py <dir> [--elf <app.elf>]             the same report (the older form)
  ctrdk_dump.py grab <ip> <part> [<part> ...] [--out DIR] [--max N] [--sd]
                                                     run a targeted request through devlink.py (devupdate dump) and
                                                     write a note (grab.txt) with the time, the result and the parts

The last line of a report is the summary: the first BAD line, or "no address or bound fault in the list".

CPU part (cpu.txt, stack.bin, code_pc.bin, code_lr.bin, ptr_*.bin, memmap.txt, threads.txt): the registers, the pc and lr
symbolised with arm-none-eabi-addr2line when --elf is given, the code-like stack words symbolised the same way.

GPU part (list_<tag>.bin, regions.txt, region_<name>.bin): a PICA command stream (little-endian word pairs: the parameter
word, then the header word: bits 0-15 register id, bits 16-19 byte mask, bits 20-30 count of extra parameter words, bit 31
consecutive, the register id grows by one per parameter). Each address register is checked against regions.txt; the
index and attribute buffers of the draw are checked against their region sizes.

Cache part (cachecheck.txt): View A (the CPU view) against View B (the GSP DMA RAM view). A diff run is data the CPU wrote
and did not flush. The flush line names the last GSPGPU_FlushDataCache call over the region.

Hardware part (hwregs.bin, hwregs.txt): the GSPGPU_ReadHWRegs chunks of 0x80 bytes, in call order. The chunk order is the
gpuregs part: 0x1EF00000 0x2000 (64 chunks), 0x1EB00000 0x100 (2), 0x1ED02000 0x100 (2). A failed chunk has a line in
hwregs.txt with its address and result code (its bytes are zeros).

Verified against the kit's dump/dump.c and dump/parts.c formats. GUESS (not verified on a console): the attribute stride is
bits 16-27 of ATTRIBBUFFERn_CONFIG2; the index type is bit 31 of INDEXBUFFER_CONFIG (set = 8 bit). The address shifts (3 for
the LOC and ADDR registers) follow citro3d. OPEN: the names of the GPU busy and command processor registers in hwregs
(HW_NAMES is empty until a console read names them).
"""
import datetime
import os
import re
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ctrdk_pica_regs import REG_NAMES  # noqa: E402

# registers whose value is a physical address >> 3 (citro3d)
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

# The gpuregs part order (dump/parts.c): each entry is (base, bytes); each hwregs chunk is 0x80 bytes.
HW_ORDER = [(0x1EF00000, 0x2000, "PICA"), (0x1EB00000, 0x100, "LCD"), (0x1ED02000, 0x100, "DMA")]
HW_CHUNK = 0x80
# Known register names for hwregs, offset from the range base. Empty: no name is known from a console read yet (OPEN).
HW_NAMES = {}

PARTS_NAMES = ["cpu", "maps", "gpulist", "gpuregs", "gsp", "cache", "sys", "app"]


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
    """regions.txt: 'name virt phys size [bytes]' lines (hex); '#' lines are notes."""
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
            attr_base = val << 3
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


def gpu_part(dirname, out):
    """Every list_<tag>.bin against regions.txt. Returns the first BAD line or None."""
    regions = load_regions(os.path.join(dirname, "regions.txt"))
    first_bad = None
    lists = sorted(n for n in os.listdir(dirname) if n.startswith("list_") and n.endswith(".bin"))
    if not lists:
        out.append("gpu: no list_<tag>.bin in the dump")
    for name in lists:
        with open(os.path.join(dirname, name), "rb") as f:
            data = f.read()
        bad = check_list(name[5:-4], data, regions, dirname, out)
        first_bad = first_bad or bad
    queue = os.path.join(dirname, "queue.bin")
    if os.path.exists(queue):
        with open(queue, "rb") as f:
            head = f.read(16)
        if len(head) == 16:
            num, cur, last, frame = struct.unpack("<4I", head)
            out.append("gpu queue: numEntries %d curEntry %d lastEntry %d frame %d" % (num, cur, last, frame))
    return first_bad


def cache_part(dirname, out):
    """cachecheck.txt: the diff runs of each region and the flush state. Returns the first BAD line or None."""
    path = os.path.join(dirname, "cachecheck.txt")
    if not os.path.exists(path):
        out.append("cache: no cachecheck.txt")
        return None
    first_bad = None
    region = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\n")
            if line.startswith("region "):
                region = line.split()[1]
                out.append("cache " + line)
            elif line.startswith("flush "):
                out.append("cache " + line)
            elif line.startswith("diff "):
                m = re.match(r"diff ([0-9a-f]+) (\d+)", line)
                if m:
                    out.append("cache %s diff offset %s length %s" % (region, m.group(1), m.group(2)))
            elif line.startswith("cachecheck:"):
                out.append("cache " + line)
                if " diff runs " in line and not line.endswith("diff runs 0"):
                    first_bad = first_bad or "cache %s: CPU wrote and did not flush (View A != View B)" % region
                if "no RAM view" in line or "queue stuck" in line:
                    out.append("cache: View B not read: %s" % line)
    return first_bad


def hw_part(dirname, out):
    """hwregs.bin in the gpuregs order, failed chunks from hwregs.txt, the nonzero words by name when known."""
    path = os.path.join(dirname, "hwregs.bin")
    if not os.path.exists(path):
        out.append("hw: no hwregs.bin")
        return
    with open(path, "rb") as f:
        blob = f.read()
    failed = {}
    tpath = os.path.join(dirname, "hwregs.txt")
    if os.path.exists(tpath):
        with open(tpath, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = re.match(r"([0-9a-fA-F]+) failed ([0-9a-fA-F]+)", line.strip())
                if m:
                    failed[int(m.group(1), 16)] = int(m.group(2), 16)
    chunk = 0
    for base, span, name in HW_ORDER:
        for off in range(0, span, HW_CHUNK):
            addr = base + off
            pos = chunk * HW_CHUNK
            chunk += 1
            if pos + HW_CHUNK > len(blob):
                out.append("hw %s chunk %08x not in hwregs.bin" % (name, addr))
                return
            if addr in failed:
                out.append("hw %s chunk %08x failed result %08x" % (name, addr, failed[addr]))
                continue
            for w in range(0, HW_CHUNK, 4):
                val = struct.unpack_from("<I", blob, pos + w)[0]
                if not val:
                    continue
                rel = off + w
                label = HW_NAMES.get(addr + w - base, "")
                out.append("hw %s+%04x = %08x%s" % (name, rel, val, "  " + label if label else ""))
    if chunk * HW_CHUNK < len(blob):
        out.append("hw: %d bytes past the known ranges (a parts order other than gpuregs)" % (len(blob) - chunk * HW_CHUNK))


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


def cpu_part(dirname, elf, out):
    """cpu.txt, the symbolised pc, lr and stack words, the pointer dumps, the thread list. Returns None (a CPU state is
    not a fault by itself)."""
    path = os.path.join(dirname, "cpu.txt")
    if not os.path.exists(path):
        out.append("cpu: no cpu.txt (a live or a GPU-only dump)")
    else:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for line in text.splitlines():
            out.append("cpu " + line)
        pcm = re.search(r"pc ([0-9a-f]+) lr ([0-9a-f]+)", text)
        if pcm:
            pc, lr = int(pcm.group(1), 16), int(pcm.group(2), 16)
            sym = symbolise(elf, [pc, lr])
            for label, a in (("pc", pc), ("lr", lr)):
                out.append("cpu %s %08x %s" % (label, a, sym.get(a, "" if elf else "(no --elf)")))
    stack = os.path.join(dirname, "stack.bin")
    if os.path.exists(stack) and elf:
        with open(stack, "rb") as f:
            blob = f.read()
        words = struct.unpack("<%dI" % (len(blob) // 4), blob[: len(blob) // 4 * 4])
        cands = sorted({w for w in words if 0x00100000 <= w < 0x10000000})[:24]
        for a, s in symbolise(elf, cands).items():
            out.append("cpu stack %08x %s" % (a, s))
    ptrs = sorted(n for n in os.listdir(dirname) if n.startswith("ptr_") and n.endswith(".bin"))
    if ptrs:
        out.append("cpu pointer dumps: " + " ".join(ptrs))
    threads = os.path.join(dirname, "threads.txt")
    if os.path.exists(threads):
        with open(threads, encoding="utf-8", errors="replace") as f:
            for line in f:
                out.append("cpu thread " + line.rstrip("\n"))
    return None


def plain_part(dirname, name, label, out):
    path = os.path.join(dirname, name)
    if not os.path.exists(path):
        return
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            out.append("%s %s" % (label, line.rstrip("\n")))


def report(dirname, elf=None):
    """The one report. Returns (lines, rc): rc 1 when a BAD line is found."""
    out = []
    bads = []
    cpu_part(dirname, elf, out)
    plain_part(dirname, "parts.txt", "parts", out)
    plain_part(dirname, "sys.txt", "sys", out)
    bad = gpu_part(dirname, out)
    if bad:
        bads.append(bad)
    bad = cache_part(dirname, out)
    if bad:
        bads.append(bad)
    hw_part(dirname, out)
    if not bads:
        out.append("no address or bound fault in the list")
        summary = "no address or bound fault in the list"
    else:
        summary = "BAD " + bads[0]
    out.append(summary)
    return out, (1 if bads else 0)


def grab(argv):
    """ctrdk_dump.py grab <ip> <part> ... : runs devlink.py with devupdate's dump command and writes grab.txt."""
    if len(argv) < 2:
        print("usage: ctrdk_dump.py grab <ip> <part> [<part> ...] [--out DIR] [--max N] [--sd]")
        return 2
    ip = argv[0]
    out_dir = "grab_out"
    extra = []
    parts = []
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "--out":
            out_dir = argv[i + 1]
            i += 2
            continue
        if a == "--max":
            extra += ["--max", argv[i + 1]]
            i += 2
            continue
        if a == "--sd":
            extra.append("--sd")
            i += 1
            continue
        parts.append(a)
        i += 1
    if not parts:
        print("grab: no part named")
        return 2
    os.makedirs(out_dir, exist_ok=True)
    devlink = os.environ.get("CTRDK_DEVLINK") or os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "3ds", "tools", "devlink.py")
    cmd = [sys.executable, devlink, ip, "dump"] + parts + ["--out", out_dir] + extra
    t0 = time.time()
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
        rc, text = res.returncode, res.stdout + res.stderr
    except OSError as e:
        rc, text = -1, "grab: cannot run devlink.py (%s)" % e
    took = time.time() - t0
    note = ["grab %s" % datetime.datetime.now().isoformat(timespec="seconds"), "ip %s" % ip, "parts %s" % " ".join(parts),
            "rc %d" % rc, "time %.2f s" % took, "devlink.py %s" % devlink]
    for name in sorted(os.listdir(out_dir)):
        p = os.path.join(out_dir, name)
        if os.path.isfile(p) and name != "grab.txt":
            note.append("file %s %d bytes" % (name, os.path.getsize(p)))
    with open(os.path.join(out_dir, "grab.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(note) + "\n")
    print(text.rstrip("\n"))
    print("grab: %s rc %d, note in %s" % (" ".join(parts), rc, os.path.join(out_dir, "grab.txt")))
    return 0 if rc == 0 else 1


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    if argv[0] == "grab":
        return grab(argv[1:])
    if argv[0] == "report":
        argv = argv[1:]
    if not argv:
        print(__doc__)
        return 2
    dirname = argv[0]
    elf = None
    if "--elf" in argv:
        elf = argv[argv.index("--elf") + 1]
    lines, rc = report(dirname, elf)
    for line in lines:
        print(line)
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
