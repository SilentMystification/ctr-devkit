/* ctr-devkit dump: the dump directory writer (include/ctrdk/dump.h). Linked into ctrdk_dump, which ctrdk_crash uses.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>

#include "ctrdk/dump.h"
#include "ctrdk/dump_parts.h"

#define DUMP_PATH_MAX 200
#define DUMP_PROVIDERS 4
#define DUMP_LIST_MAX (1024u * 1024u)
#define DUMP_STACK_HALF 2048u
#define DUMP_CODE_HALF 128u
#define DUMP_MAP_MAX 512
#define HW_CHUNK 0x80u

static char s_dir[DUMP_PATH_MAX];
static int s_reg_fd = -1;
static int s_active;
static ctrdk_dump_provider_fn s_prov_fn[DUMP_PROVIDERS];
static void* s_prov_user[DUMP_PROVIDERS];
static int s_nprov;

void ctrdk_dump_add_provider(ctrdk_dump_provider_fn fn, void* user) {
    if (!fn || s_nprov >= DUMP_PROVIDERS) return;
    s_prov_fn[s_nprov] = fn;
    s_prov_user[s_nprov] = user;
    s_nprov++;
}

/* dir/name, replaced. open and write only: no stdio buffer, no malloc. */
static void put_path(const char* name, const void* data, uint32_t size) {
    char path[DUMP_PATH_MAX + 64];
    if (!s_active) return;
    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    const char* p = (const char*)data;
    uint32_t left = size;
    while (left) {
        ssize_t w = write(fd, p, left);
        if (w <= 0) break;
        p += w;
        left -= (uint32_t)w;
    }
    close(fd);
}

/* dir/name, appended (created when missing). */
static void append_path(const char* name, const void* data, uint32_t size) {
    char path[DUMP_PATH_MAX + 64];
    if (!s_active) return;
    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    write(fd, data, size);
    close(fd);
}

static void reg_line(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void reg_line(const char* fmt, ...) {
    char line[200];
    if (s_reg_fd < 0) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    write(s_reg_fd, line, (size_t)n);
}

/* The physical address of a virtual one: osConvertVirtToPhys, or the VRAM map when that gives 0. */
static uint32_t phys_of(const void* virt) {
    uint32_t p = osConvertVirtToPhys(virt);
    uint32_t v = (uint32_t)(uintptr_t)virt;
    if (!p && v >= 0x1F000000u && v < 0x1F600000u) p = v - 0x1F000000u + 0x18000000u;
    return p;
}

/* 1 when the bytes at addr can be read (mapped and readable). */
static int readable(uint32_t addr) {
    MemInfo mi;
    PageInfo pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return 0;
    return (mi.perm & MEMPERM_READ) != 0 && mi.state != MEMSTATE_FREE;
}

/* ---- cache view check, flush ring, GPU queue state (see the functions below) ---- */
static void cache_check(const char* name, const void* virt, uint32_t size);
static gxCmdQueue_s* s_gpu_q;
static uint8_t* s_scratch;
static uint32_t s_scratch_n;
static int s_gpu_stuck;
static void ptr_dumps(const CtrdkDumpCpu* cpu);
void ctrdk_dump_maps(void);

int ctrdk_dump_begin(const char* dir) {
    if (!dir || strlen(dir) >= DUMP_PATH_MAX) return 0;
    strcpy(s_dir, dir);
    mkdir(s_dir, 0777);
    s_active = 1;
    char path[DUMP_PATH_MAX + 16];
    snprintf(path, sizeof path, "%s/regions.txt", s_dir);
    s_reg_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    reg_line("# name virt phys size (GPU lists are read through the cached mapping, no invalidate)\n");
    put_path("hwregs.bin", "", 0);
    put_path("hwregs.txt", "", 0);
    return 1;
}

void ctrdk_dump_end(void) {
    if (s_reg_fd >= 0) close(s_reg_fd);
    s_reg_fd = -1;
    s_active = 0;
}

void ctrdk_dump_file(const char* name, const void* data, uint32_t size) { put_path(name, data, size); }

void ctrdk_dump_region(const char* name, const void* virt, uint32_t size) {
    char file[64];
    if (!virt || !size) return;
    snprintf(file, sizeof file, "region_%s.bin", name);
    put_path(file, virt, size);
    reg_line("%s %08lx %08lx %08lx bytes\n", name, (unsigned long)(uintptr_t)virt, (unsigned long)phys_of(virt), (unsigned long)size);
    cache_check(name, virt, size);
}

void ctrdk_dump_note(const char* name, const void* virt, uint32_t size) {
    if (!virt || !size) return;
    reg_line("%s %08lx %08lx %08lx\n", name, (unsigned long)(uintptr_t)virt, (unsigned long)phys_of(virt), (unsigned long)size);
}

void ctrdk_dump_gpu_list(const char* tag, const void* list, uint32_t size) {
    char file[64];
    if (!list || !size) return;
    if (size > DUMP_LIST_MAX) {
        reg_line("# list %s cut from %lu to %lu bytes\n", tag, (unsigned long)size, (unsigned long)DUMP_LIST_MAX);
        size = DUMP_LIST_MAX;
    }
    snprintf(file, sizeof file, "list_%s.bin", tag);
    put_path(file, list, size);
}

void ctrdk_dump_hwregs(uint32_t addr, uint32_t len) {
    u32 buf[HW_CHUNK / 4];
    char line[80];
    for (uint32_t off = 0; off < len; off += HW_CHUNK) {
        Result res = GSPGPU_ReadHWRegs(addr + off, buf, (u8)HW_CHUNK);
        if (R_FAILED(res)) {
            memset(buf, 0, sizeof buf);
            int n = snprintf(line, sizeof line, "%08lx failed %08lx\n", (unsigned long)(addr + off), (unsigned long)res);
            append_path("hwregs.txt", line, (uint32_t)n);
        }
        append_path("hwregs.bin", buf, HW_CHUNK);
    }
}

/* The CPU part: registers, the stack and the code around pc and lr, the memory map, the heap usage. */
void ctrdk_dump_cpu(const CtrdkDumpCpu* cpu) {
    char text[1024];
    int n = 0;
    if (!cpu || !s_active) return;
    n += snprintf(text + n, sizeof text - n, "kind %s\nthread %s\npc %08lx lr %08lx sp %08lx far %08lx fsr %08lx cpsr %08lx\n",
                  cpu->kind ? cpu->kind : "-", cpu->thread ? cpu->thread : "-", (unsigned long)cpu->pc, (unsigned long)cpu->lr,
                  (unsigned long)cpu->sp, (unsigned long)cpu->far, (unsigned long)cpu->fsr, (unsigned long)cpu->cpsr);
    if (cpu->regs) {
        for (int i = 0; i < 13; i++) n += snprintf(text + n, sizeof text - n, "r%d %08lx%c", i, (unsigned long)cpu->regs[i], i % 4 == 3 ? '\n' : ' ');
        n += snprintf(text + n, sizeof text - n, "\n");
    }
    n += snprintf(text + n, sizeof text - n, "heap app %lu sys %lu base %lu linear free %lu\n",
                  (unsigned long)osGetMemRegionUsed(MEMREGION_APPLICATION), (unsigned long)osGetMemRegionUsed(MEMREGION_SYSTEM),
                  (unsigned long)osGetMemRegionUsed(MEMREGION_BASE), (unsigned long)cpu->linear_free);
    put_path("cpu.txt", text, (uint32_t)n);

    /* 4 KB of stack around sp: each end must be readable (the region between is not checked page by page) */
    uint32_t lo = cpu->sp - DUMP_STACK_HALF, hi = cpu->sp + DUMP_STACK_HALF;
    if (cpu->sp > DUMP_STACK_HALF && readable(lo) && readable(hi - 4u)) put_path("stack.bin", (const void*)(uintptr_t)lo, hi - lo);
    if (cpu->pc > DUMP_CODE_HALF && readable(cpu->pc - DUMP_CODE_HALF) && readable(cpu->pc + DUMP_CODE_HALF - 4u))
        put_path("code_pc.bin", (const void*)(uintptr_t)(cpu->pc - DUMP_CODE_HALF), 2 * DUMP_CODE_HALF);
    if (cpu->lr > DUMP_CODE_HALF && readable(cpu->lr - DUMP_CODE_HALF) && readable(cpu->lr + DUMP_CODE_HALF - 4u))
        put_path("code_lr.bin", (const void*)(uintptr_t)(cpu->lr - DUMP_CODE_HALF), 2 * DUMP_CODE_HALF);

    ctrdk_dump_maps();
    ptr_dumps(cpu);
}

void ctrdk_dump_maps(void) {
    /* the memory map: a walk of svcQueryMemory from 0 up, one line written per region (no table: the walk is the list) */
    if (!s_active) return;
    char path[DUMP_PATH_MAX + 16];
    snprintf(path, sizeof path, "%s/memmap.txt", s_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    uint32_t addr = 0;
    for (int i = 0; i < DUMP_MAP_MAX; i++) {
        MemInfo mi;
        PageInfo pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || mi.size == 0) break;
        char line[64];
        int n = snprintf(line, sizeof line, "%08lx %08lx perm %02lx state %02lx\n", (unsigned long)mi.base_addr,
                         (unsigned long)mi.size, (unsigned long)mi.perm, (unsigned long)mi.state);
        write(fd, line, (size_t)n);
        if (mi.base_addr + mi.size <= addr) break;
        addr = mi.base_addr + mi.size;
        if (!addr) break;
    }
    close(fd);
}

void ctrdk_dump_providers(void) {
    for (int i = 0; i < s_nprov; i++) s_prov_fn[i](s_prov_user[i]);
}

int ctrdk_dump_run(const char* dir, const CtrdkDumpCpu* cpu) {
    if (!ctrdk_dump_begin(dir)) return 0;
    if (cpu) ctrdk_dump_cpu(cpu);
    ctrdk_dump_providers();
    ctrdk_dump_end();
    return 1;
}

/* ---- flush ring: the last GSPGPU_FlushDataCache calls the app made (ctrdk_dump_note_flush) ---- */
#define FLUSH_RING 64
typedef struct {
    uintptr_t addr;
    uint32_t size;
    uint32_t seq;
} FlushRec;
static FlushRec s_flush[FLUSH_RING];
static uint32_t s_flush_seq;

void ctrdk_dump_note_flush(const void* ptr, uint32_t size) {
    if (!size) return;
    FlushRec* r = &s_flush[s_flush_seq % FLUSH_RING];
    r->addr = (uintptr_t)ptr;
    r->size = size;
    r->seq = s_flush_seq++;
}

/* The newest flush that overlaps addr..addr+size, or NULL. */
static const FlushRec* last_flush(uintptr_t addr, uint32_t size) {
    const FlushRec* best = NULL;
    for (int i = 0; i < FLUSH_RING; i++) {
        const FlushRec* r = &s_flush[i];
        if (!r->size) continue;
        if (r->addr < addr + size && addr < r->addr + r->size && (!best || r->seq > best->seq)) best = r;
    }
    return best;
}

/* ---- GPU: the queue and the scratch the RAM view DMA writes ---- */
void ctrdk_dump_set_gpu(void* queue, void* scratch, uint32_t scratch_size) {
    s_gpu_q = (gxCmdQueue_s*)queue;
    s_scratch = (uint8_t*)scratch;
    s_scratch_n = scratch_size;
    s_gpu_stuck = 0;
}

/* The RAM view of virt..+n: a GSP DMA copy into dst, no cache flush before it. 1 = done in 200 ms, 0 = the queue did not
 * finish (stuck), -1 = no room in the queue, -2 = the request failed. */
static int dma_read(const void* virt, void* dst, uint32_t n) {
    gxCmdQueue_s* q = s_gpu_q;
    if (!q) return -2;
    if ((unsigned)q->numEntries + 4u >= (unsigned)q->maxEntries) return -1;
    if (R_FAILED(GX_RequestDma((u32*)virt, (u32*)dst, n))) return -2;
    gxCmdQueueRun(q);
    return gxCmdQueueWait(q, 200000000LL) ? 1 : 0;
}

/* The cache view check of one region: View A is the CPU view (the bytes read now), View B the RAM view (DMA). The diff
 * runs (offset, length) are the bytes the CPU wrote and did not flush. Lines go to cachecheck.txt. */
static void cache_check(const char* name, const void* virt, uint32_t size) {
    char line[160];
    int n = snprintf(line, sizeof line, "region %s size %lu\n", name, (unsigned long)size);
    append_path("cachecheck.txt", line, (uint32_t)n);
    const FlushRec* f = last_flush((uintptr_t)virt, size);
    n = f ? snprintf(line, sizeof line, "flush %s seq %lu size %lu\n", name, (unsigned long)f->seq, (unsigned long)f->size)
          : snprintf(line, sizeof line, "flush %s none in the last %d\n", name, FLUSH_RING);
    append_path("cachecheck.txt", line, (uint32_t)n);
    if (!s_gpu_q || !s_scratch || size > s_scratch_n) return;
    if (s_gpu_stuck) {
        append_path("cachecheck.txt", "cachecheck: queue stuck, no RAM view\n", 39);
        return;
    }
    int rc = dma_read(virt, s_scratch, size);
    if (rc == 0) {
        s_gpu_stuck = 1;
        append_path("cachecheck.txt", "cachecheck: queue stuck, no RAM view\n", 39);
        return;
    }
    if (rc < 0) {
        n = snprintf(line, sizeof line, "cachecheck: %s no RAM view (%s)\n", name, rc == -1 ? "queue full" : "request failed");
        append_path("cachecheck.txt", line, (uint32_t)n);
        return;
    }
    const uint8_t* a = (const uint8_t*)virt;
    uint32_t runs = 0;
    for (uint32_t i = 0; i < size;) {
        if (a[i] == s_scratch[i]) {
            i++;
            continue;
        }
        uint32_t j = i;
        while (j < size && a[j] != s_scratch[j]) j++;
        runs++;
        if (runs <= 64) {
            n = snprintf(line, sizeof line, "diff %08lx %lu\n", (unsigned long)i, (unsigned long)(j - i));
            append_path("cachecheck.txt", line, (uint32_t)n);
        }
        i = j;
    }
    n = snprintf(line, sizeof line, "cachecheck: %s diff runs %lu\n", name, (unsigned long)runs);
    append_path("cachecheck.txt", line, (uint32_t)n);
}

/* ---- the registered regions (region:<name> and the cache check of every region) ---- */
#define REG_MAX 24
typedef struct {
    char name[32];
    const void* virt;
    uint32_t size;
} RegionRec;
static RegionRec s_regs[REG_MAX];
static int s_nregs;

void ctrdk_dump_register(const char* name, const void* virt, uint32_t size) {
    if (!name || !virt || !size || s_nregs >= REG_MAX) return;
    RegionRec* r = &s_regs[s_nregs++];
    snprintf(r->name, sizeof r->name, "%s", name);
    r->virt = virt;
    r->size = size;
}

/* ---- pointer dumps: 4 KB around each register that holds a pointer (a fault only: regs is set) ---- */
static void ptr_dumps(const CtrdkDumpCpu* cpu) {
    if (!cpu || !cpu->regs) return;
    for (int i = 0; i <= 13; i++) {
        uint32_t v = i < 13 ? cpu->regs[i] : cpu->lr;
        if (v < DUMP_STACK_HALF || !readable(v - DUMP_STACK_HALF) || !readable(v + DUMP_STACK_HALF - 4u)) continue;
        char name[24];
        snprintf(name, sizeof name, i < 13 ? "ptr_r%d.bin" : "ptr_lr.bin", i);
        put_path(name, (const void*)(uintptr_t)(v - DUMP_STACK_HALF), 2 * DUMP_STACK_HALF);
    }
}

/* ---- the GX queue in flight: queue.bin and list_e<i>.bin for each command list (id 01) ---- */
void ctrdk_dump_gpu_queue(void) {
    gxCmdQueue_s* q = s_gpu_q;
    if (!q || !q->entries) return;
    unsigned cur = q->curEntry, last = q->lastEntry, mx = q->maxEntries;
    if (cur > mx) cur = mx;
    if (last > cur) last = cur;
    if (cur - last > 127u) last = cur - 127u;
    const u32 head[4] = {q->numEntries, cur, last, 0}; /* the header, then the entries straight from the queue (no copy) */
    put_path("queue.bin", head, 16);
    append_path("queue.bin", &q->entries[last], (cur - last) * (uint32_t)sizeof(gxCmdEntry_s));
    for (unsigned i = last; i < cur; i++) {
        const gxCmdEntry_s* e = &q->entries[i];
        if ((e->data[0] & 0xFFu) != 0x01u) continue;
        char tag[16];
        snprintf(tag, sizeof tag, "e%u", i);
        ctrdk_dump_gpu_list(tag, (const void*)(uintptr_t)e->data[1], e->data[2]);
    }
}

/* ---- sys.txt: the tick, process and system info (svc results are written as they are, with the result code) ---- */
void ctrdk_dump_sys(void) {
    char t[1024];
    int n = 0;
    n += snprintf(t + n, sizeof t - (size_t)n, "tick %llu\n", (unsigned long long)svcGetSystemTick());
    for (u32 type = 0; type <= 4; type++) {
        s64 v = 0;
        Result r = svcGetProcessInfo(&v, CUR_PROCESS_HANDLE, type);
        n += snprintf(t + n, sizeof t - (size_t)n, "process %lu rc %08lx value %lld\n", (unsigned long)type, (unsigned long)r, (long long)v);
    }
    for (u32 type = 0; type <= 2; type++)
        for (s32 param = 0; param <= 3; param++) {
            s64 v = 0;
            Result r = svcGetSystemInfo(&v, type, param);
            n += snprintf(t + n, sizeof t - (size_t)n, "system %lu %ld rc %08lx value %lld\n", (unsigned long)type, (long)param, (unsigned long)r, (long long)v);
        }
    n += snprintf(t + n, sizeof t - (size_t)n, "memory app used %lu size %lu system used %lu base used %lu linear free %lu\n",
                  (unsigned long)osGetMemRegionUsed(MEMREGION_APPLICATION), (unsigned long)osGetMemRegionSize(MEMREGION_APPLICATION),
                  (unsigned long)osGetMemRegionUsed(MEMREGION_SYSTEM), (unsigned long)osGetMemRegionUsed(MEMREGION_BASE),
                  (unsigned long)linearSpaceFree());
    if (n >= (int)sizeof t) n = (int)sizeof t - 1;
    put_path("sys.txt", t, (uint32_t)n);
}

/* ---- gsp.txt: the GSP shared memory is not dumped. libctru.a has gspSharedMem as a local symbol (nm: b), so the kit
 * cannot name it. gspInit maps it with svcMapMemoryBlock from a mappableAlloc block of 4096 bytes (checked in the libctru
 * disassembly); the command area is at block + 0x800 + thread * 0x200 (OPEN: the offsets from the disassembly, not run). */
void ctrdk_dump_gsp(void) {
    static const char note[] = "gsp: not dumped. libctru gspSharedMem is a local symbol; the block is a mappableAlloc 4096 bytes\n"
                               "mapped by gspInit (svcMapMemoryBlock). The address is not known to the kit (OPEN).\n";
    put_path("gsp.txt", note, (uint32_t)sizeof(note) - 1u);
}

/* ---- a part by name: a range of memory or a register range, safe before the read ---- */
static int mem_readable_range(uint32_t addr, uint32_t len) {
    uint32_t end = addr + len;
    uint32_t at = addr;
    while (at < end) {
        MemInfo mi;
        PageInfo pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, at)) || mi.size == 0) return 0;
        if (!(mi.perm & MEMPERM_READ) || mi.state == MEMSTATE_FREE) return 0;
        uint32_t next = mi.base_addr + mi.size;
        if (next <= at) return 0;
        at = next;
    }
    return 1;
}

/* Runs the named parts into dir. Each part writes its own file; parts.txt gets one line per part with its result. Caps
 * every length at max (the caller's --max). cpu is the fault state, or NULL for a live dump (the caller's sp and lr). */
int ctrdk_dump_parts(const char* dir, const char* const* specs, int count, uint32_t max, const CtrdkDumpCpu* cpu) {
    if (!ctrdk_dump_begin(dir)) return 0;
    for (int i = 0; i < count; i++) {
        CtrdkPart p;
        char line[200];
        int n;
        if (!ctrdk_part_parse(specs[i], &p)) {
            n = snprintf(line, sizeof line, "part %s bad spec\n", specs[i]);
            append_path("parts.txt", line, (uint32_t)n);
            continue;
        }
        switch (p.kind) {
        case CTRDK_PART_CPU: {
            CtrdkDumpCpu live = ctrdk_dump_here();
            ctrdk_dump_cpu(cpu ? cpu : &live);
            break;
        }
        case CTRDK_PART_MAPS:
            ctrdk_dump_maps();
            break;
        case CTRDK_PART_GPULIST:
            ctrdk_dump_gpu_queue();
            break;
        case CTRDK_PART_GPUREGS:
            ctrdk_dump_hwregs(0x1EF00000u, 0x2000u);
            ctrdk_dump_hwregs(0x1EB00000u, 0x100u);
            break;
        case CTRDK_PART_GSP:
            ctrdk_dump_gsp();
            break;
        case CTRDK_PART_CACHE:
            for (int r = 0; r < s_nregs; r++) ctrdk_dump_region(s_regs[r].name, s_regs[r].virt, s_regs[r].size > max ? max : s_regs[r].size);
            break;
        case CTRDK_PART_SYS:
            ctrdk_dump_sys();
            break;
        case CTRDK_PART_APP:
            ctrdk_dump_providers();
            break;
        case CTRDK_PART_MEM: {
            if (!ctrdk_part_range_ok(p.addr, p.len, max) || !mem_readable_range(p.addr, p.len)) {
                n = snprintf(line, sizeof line, "part %s refused: not a readable mapped range of at most %lu bytes\n", specs[i], (unsigned long)max);
                append_path("parts.txt", line, (uint32_t)n);
                break;
            }
            char file[64];
            snprintf(file, sizeof file, "mem_%08lx_%lu.bin", (unsigned long)p.addr, (unsigned long)p.len);
            put_path(file, (const void*)(uintptr_t)p.addr, p.len);
            break;
        }
        case CTRDK_PART_PHYS: {
            /* FCRAM is the linear mapping (0x14000000 = 0x20000000), VRAM is 0x1F000000 = 0x18000000 */
            uint32_t virt = 0;
            if (!ctrdk_part_range_ok(p.addr, p.len, max) || !ctrdk_phys_range_known(p.addr, p.len) || !s_scratch || p.len > s_scratch_n) {
                n = snprintf(line, sizeof line, "part %s refused: not a known physical range, or no GPU scratch\n", specs[i]);
                append_path("parts.txt", line, (uint32_t)n);
                break;
            }
            virt = p.addr >= 0x20000000u ? p.addr - 0x20000000u + 0x14000000u : p.addr - 0x18000000u + 0x1F000000u;
            int rc = dma_read((const void*)(uintptr_t)virt, s_scratch, p.len);
            if (rc != 1) {
                n = snprintf(line, sizeof line, "part %s no DMA result (%d)\n", specs[i], rc);
                append_path("parts.txt", line, (uint32_t)n);
                break;
            }
            char file[64];
            snprintf(file, sizeof file, "phys_%08lx_%lu.bin", (unsigned long)p.addr, (unsigned long)p.len);
            put_path(file, s_scratch, p.len);
            break;
        }
        case CTRDK_PART_REGION: {
            const RegionRec* r = NULL;
            for (int k = 0; k < s_nregs && !r; k++)
                if (!strcmp(s_regs[k].name, p.name)) r = &s_regs[k];
            if (!r) {
                n = snprintf(line, sizeof line, "part %s refused: no such region\n", specs[i]);
                append_path("parts.txt", line, (uint32_t)n);
                break;
            }
            uint32_t off = p.has_range ? p.addr : 0, len = p.has_range ? p.len : r->size;
            if (off > r->size || len > r->size - off || len > max) {
                n = snprintf(line, sizeof line, "part %s refused: outside the region (size %lu)\n", specs[i], (unsigned long)r->size);
                append_path("parts.txt", line, (uint32_t)n);
                break;
            }
            char file[64];
            snprintf(file, sizeof file, "part_%s_%lu_%lu.bin", p.name, (unsigned long)off, (unsigned long)len);
            put_path(file, (const uint8_t*)r->virt + off, len);
            break;
        }
        case CTRDK_PART_HW:
            if (!ctrdk_hw_range_known(p.addr, p.len) || !ctrdk_part_range_ok(p.addr, p.len, max)) {
                n = snprintf(line, sizeof line, "part %s refused: not a known register range\n", specs[i]);
                append_path("parts.txt", line, (uint32_t)n);
                break;
            }
            ctrdk_dump_hwregs(p.addr, (p.len + 0x7Fu) & ~0x7Fu);
            break;
        default:
            break;
        }
        n = snprintf(line, sizeof line, "part %s done\n", specs[i]);
        append_path("parts.txt", line, (uint32_t)n);
    }
    ctrdk_dump_end();
    return 1;
}

/* The full dump (CHANGE 4): every part of the list, every registered region with bytes, the whole memory map, the register
 * ranges. The same path as the targeted parts (ctrdk_dump_parts), with the length cap lifted. The thread stacks are the
 * crash handler's table (crash.c), not here. */
int ctrdk_dump_full(const char* dir, const CtrdkDumpCpu* cpu) {
    static const char* const all[] = {"cpu", "maps", "gpulist", "gpuregs", "gsp", "cache", "sys", "app",
                                      "hw:0x1EF00000:0x2000", "hw:0x1EB00000:0x100", "hw:0x1ED02000:0x100"};
    return ctrdk_dump_parts(dir, all, (int)(sizeof all / sizeof all[0]), 0xFFFFFFFFu, cpu);
}

/* A live dump's CPU state: the caller's sp and the return address (no fault registers). */
CtrdkDumpCpu ctrdk_dump_here(void) {
    CtrdkDumpCpu c;
    memset(&c, 0, sizeof c);
    c.kind = "live";
    c.thread = "caller";
    uint32_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    c.sp = sp;
    c.pc = (uint32_t)(uintptr_t)__builtin_return_address(0);
    return c;
}

/* ---- streaming: one part as bytes (the devupdate dump command sends it in chunks) ----
 * part_size: the byte size of a part (refused = 0, reason in reason[]). Byte parts only: mem, region, hw. The text parts
 * (cpu, maps, sys, ...) are OPEN for streaming and are refused. part_read: n bytes at off of the part into buf; returns the
 * bytes read, or -1 when refused. Each call checks the range again (the region size, the mapping, the register range). */
static int stream_ok(const CtrdkPart* p, const char** reason) {
    if (p->kind == CTRDK_PART_MEM || p->kind == CTRDK_PART_HW || p->kind == CTRDK_PART_REGION) return 1;
    *reason = "not a byte part (streaming: mem, region, hw)";
    return 0;
}

static const RegionRec* find_reg(const char* name) {
    for (int k = 0; k < s_nregs; k++)
        if (!strcmp(s_regs[k].name, name)) return &s_regs[k];
    return NULL;
}

int ctrdk_dump_part_size(const CtrdkPart* part, uint32_t max, uint32_t* size, const char** reason) {
    const char* why = "";
    *size = 0;
    if (!stream_ok(part, &why)) {
        if (reason) *reason = why;
        return 0;
    }
    if (part->kind == CTRDK_PART_REGION) {
        const RegionRec* r = find_reg(part->name);
        if (!r) {
            if (reason) *reason = "no such region";
            return 0;
        }
        uint32_t off = part->has_range ? part->addr : 0, len = part->has_range ? part->len : r->size;
        if (off > r->size || len > r->size - off || len > max) {
            if (reason) *reason = "outside the region or over the cap";
            return 0;
        }
        *size = len;
        return 1;
    }
    if (!ctrdk_part_range_ok(part->addr, part->len, max)) {
        if (reason) *reason = "length 0 or over the cap";
        return 0;
    }
    if (part->kind == CTRDK_PART_MEM && !mem_readable_range(part->addr, part->len)) {
        if (reason) *reason = "not a readable mapped range";
        return 0;
    }
    if (part->kind == CTRDK_PART_HW && !ctrdk_hw_range_known(part->addr, part->len)) {
        if (reason) *reason = "not a known register range";
        return 0;
    }
    *size = part->len;
    return 1;
}

int ctrdk_dump_part_read(const CtrdkPart* part, uint32_t off, void* buf, uint32_t n) {
    uint32_t total = 0;
    const char* why = "";
    if (!stream_ok(part, &why)) return -1;
    if (part->kind == CTRDK_PART_REGION) {
        const RegionRec* r = find_reg(part->name);
        if (!r || off > r->size) return -1;
        uint32_t left = r->size - off;
        total = n < left ? n : left;
        memcpy(buf, (const uint8_t*)r->virt + off, total);
        return (int)total;
    }
    if (off > part->len) return -1;
    uint32_t left = part->len - off;
    total = n < left ? n : left;
    if (part->kind == CTRDK_PART_MEM) {
        if (!mem_readable_range(part->addr + off, total)) return -1;
        memcpy(buf, (const void*)(uintptr_t)(part->addr + off), total);
        return (int)total;
    }
    /* HW: whole 0x80 chunks, each read by GSPGPU_ReadHWRegs into a stack copy; a failed chunk gives zeros */
    if (!ctrdk_hw_range_known(part->addr + off, total)) return -1;
    uint32_t done = 0;
    while (done < total) {
        u32 chunk[HW_CHUNK / 4];
        uint32_t at = part->addr + off + done;
        uint32_t base = at & ~0x7Fu;
        if (R_FAILED(GSPGPU_ReadHWRegs(base, chunk, (u8)HW_CHUNK))) memset(chunk, 0, sizeof chunk);
        uint32_t skip = at - base;
        uint32_t take = HW_CHUNK - skip;
        if (take > total - done) take = total - done;
        memcpy((uint8_t*)buf + done, (const uint8_t*)chunk + skip, take);
        done += take;
    }
    return (int)done;
}
