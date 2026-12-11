/* ctr-devkit dump: the dump directory writer (include/ctrdk/dump.h). Linked into ctrdk_dump, which ctrdk_crash uses.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>

static void append_path_raw(const char* name, const void* data, uint32_t size);

#include "ctrdk/dump.h"
#include "ctrdk/dump_parts.h"

/* ---- the log callback (the app's log: the crash log ring on PM64) and the step lines ---- */
static ctrdk_dump_log_fn s_log;
static void* s_log_user;
static int mem_readable_range(uint32_t addr, uint32_t len);

#define DUMP_PATH_MAX 200
#define DUMP_PROVIDERS 4
#define DUMP_LIST_MAX (1024u * 1024u)
#define DUMP_STACK_HALF 2048u
#define DUMP_CODE_HALF 128u
#define DUMP_MAP_MAX 512
#define HW_CHUNK 0x80u
#define DUMP_BOUNCE 4096u /* the copy size of every file write: the source may be IO memory (QTM, VRAM) the FS cannot read */
#define GSP_BAD_RANGE ((Result)0xE0000001u) /* a register read refused before the call (no offset, or out of range) */
#define GSP_STUCK_SKIP ((Result)0xE0000002u) /* a register read refused while the GPU is stuck (outside the stuck windows) */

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
void ctrdk_dump_set_log(ctrdk_dump_log_fn fn, void* user) {
    s_log = fn;
    s_log_user = user;
}

/* One step line to the app log (when set). */
static void logf_(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char* fmt, ...) {
    char line[160];
    if (!s_log) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    line[n] = 0;
    s_log(line, s_log_user);
}

/* dir/name, replaced. One open, the write loop, fsync, close, in that order. A file that fails leaves "file X: rc N" in
 * parts.txt, so a stop in the middle never leaves an empty file without a line. Returns 0, or the negative errno. */
static uint8_t s_bounce[DUMP_BOUNCE]; /* put_path only (the main thread); append_path_raw has its own on the stack */

/* Writes size bytes from data to fd through bounce: each chunk is copied first (the source may be IO memory), then written.
 * Returns 0, or the negative errno (or -1 for a short write of 0). */
static int write_bounced(int fd, const void* data, uint32_t size, uint8_t* bounce) {
    const uint8_t* p = (const uint8_t*)data;
    while (size) {
        uint32_t n = size < DUMP_BOUNCE ? size : DUMP_BOUNCE;
        memcpy(bounce, p, n);
        uint32_t done = 0;
        while (done < n) {
            ssize_t w = write(fd, bounce + done, n - done);
            if (w <= 0) return w < 0 ? -errno : -1;
            done += (uint32_t)w;
        }
        p += n;
        size -= n;
    }
    return 0;
}

static int put_path(const char* name, const void* data, uint32_t size) {
    char path[DUMP_PATH_MAX + 64];
    char line[96];
    int rc = 0;
    if (!s_active) return -1;
    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    logf_("hangdump: file %s start (%lu bytes)", name, (unsigned long)size);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        rc = -errno;
    } else {
        rc = write_bounced(fd, data, size, s_bounce);
        if (rc == 0 && fsync(fd) != 0) rc = -errno;
        if (close(fd) != 0 && rc == 0) rc = -errno;
    }
    if (rc) {
        int n = ctrdk_dump_rc_line(line, sizeof line, name, rc);
        append_path_raw("parts.txt", line, (uint32_t)n);
    }
    logf_("hangdump: file %s done rc %d", name, rc);
    return rc;
}

/* dir/name, appended (created when missing). */
static void append_path(const char* name, const void* data, uint32_t size) { append_path_raw(name, data, size); }

static void append_path_raw(const char* name, const void* data, uint32_t size) {
    char path[DUMP_PATH_MAX + 64];
    if (!s_active) return;
    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    uint8_t bounce[DUMP_BOUNCE]; /* the stack: the hw worker and the main thread both append */
    write_bounced(fd, data, size, bounce);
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

/* The register windows a stuck GPU may read: 0x1EF00000..0x1EF000FF (the GPU external block) and 0x1EF00400..0x1EF005FF (the LCD
 * mirror). A read at 0x1EF00600 and up stopped the system core on the console (build 8185), so a stuck GPU reads these only. */
static const struct {
    uint32_t lo, hi;
} s_stuck_ok[] = {{0x1EF00000u, 0x1EF00100u}, {0x1EF00400u, 0x1EF00600u}};

static int stuck_ok(uint32_t abs, uint32_t n) {
    if (abs + n < abs) return 0;
    for (unsigned i = 0; i < sizeof s_stuck_ok / sizeof s_stuck_ok[0]; i++)
        if (abs >= s_stuck_ok[i].lo && abs + n <= s_stuck_ok[i].hi) return 1;
    return 0;
}

/* GSPGPU_ReadHWRegs takes an offset from 0x1EB00000. The kit keeps absolute addresses: the check and the offset are in
 * ctrdk_gsp_offset (parts.c). A refused address makes no call and returns GSP_BAD_RANGE; with the GPU stuck, an address
 * outside the stuck windows returns GSP_STUCK_SKIP and makes no call. */
static Result gsp_read(uint32_t abs, u32* buf, u8 n) {
    uint32_t off = 0;
    if (!ctrdk_gsp_offset(abs, n, &off)) return GSP_BAD_RANGE;
    if (s_gpu_stuck && !stuck_ok(abs, n)) return GSP_STUCK_SKIP;
    return GSPGPU_ReadHWRegs(off, buf, n);
}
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
    char line[120];
    if (!list || !size) return;
    if (size > DUMP_LIST_MAX) {
        reg_line("# list %s cut from %lu to %lu bytes\n", tag, (unsigned long)size, (unsigned long)DUMP_LIST_MAX);
        size = DUMP_LIST_MAX;
    }
    if (!mem_readable_range((uint32_t)(uintptr_t)list, size)) { /* the list address is not mapped: a note, no read (a read would fault) */
        int n = snprintf(line, sizeof line, "list_%s: not readable (%08lx +%lu)\n", tag, (unsigned long)(uintptr_t)list, (unsigned long)size);
        append_path_raw("parts.txt", line, (uint32_t)n);
        return;
    }
    snprintf(file, sizeof file, "list_%s.bin", tag);
    put_path(file, list, size);
}

/* The GSP register read runs on a thread of its own: GSPGPU_ReadHWRegs can block when the GPU is stuck. The caller waits
 * 3 s; past that the read goes on in the thread (it writes hwregs.bin itself) and the caller notes the state and goes on.
 * A second read waits for the first (noted and skipped). */
typedef struct {
    uint32_t addr, len, done;
} HwJob;
static HwJob s_hw;
static LightEvent s_hw_ev;
static volatile int s_hw_busy;

static void hw_worker(void* arg) {
    HwJob* j = (HwJob*)arg;
    for (uint32_t off = 0; off < j->len; off += HW_CHUNK) {
        u32 buf[HW_CHUNK / 4];
        Result res = gsp_read(j->addr + off, buf, (u8)HW_CHUNK);
        if (R_FAILED(res)) {
            memset(buf, 0, sizeof buf);
            char line[80];
            int n = res == GSP_BAD_RANGE
                        ? snprintf(line, sizeof line, "%08lx out of the GSP register range, no read\n", (unsigned long)(j->addr + off))
                        : res == GSP_STUCK_SKIP
                              ? snprintf(line, sizeof line, "%08lx skipped: stuck GPU, not read\n", (unsigned long)(j->addr + off))
                              : snprintf(line, sizeof line, "%08lx failed %08lx\n", (unsigned long)(j->addr + off), (unsigned long)res);
            append_path_raw("hwregs.txt", line, (uint32_t)n);
        }
        append_path_raw("hwregs.bin", buf, HW_CHUNK);
        j->done = off + HW_CHUNK;
    }
    s_hw_busy = 0;
    LightEvent_Signal(&s_hw_ev);
}

/* One read job: a worker thread for len bytes from addr (the caller waits 3 s). Called by ctrdk_dump_hwregs only. */
static void hw_read_job(uint32_t addr, uint32_t len) {
    char line[120];
    if (!s_active || !len) return;
    if (s_hw_busy) {
        int n = snprintf(line, sizeof line, "%08lx skipped: an earlier GSP read is still running\n", (unsigned long)addr);
        append_path_raw("hwregs.txt", line, (uint32_t)n);
        logf_("hangdump: hwregs %08lx skipped, an earlier GSP read is still running", (unsigned long)addr);
        return;
    }
    s_hw.addr = addr;
    s_hw.len = len;
    s_hw.done = 0;
    LightEvent_Init(&s_hw_ev, RESET_ONESHOT);
    s_hw_busy = 1;
    Thread th = threadCreate(hw_worker, &s_hw, 0x4000, 0x30, -2, true);
    if (!th) {
        s_hw_busy = 0;
        int n = snprintf(line, sizeof line, "%08lx no thread for the GSP read\n", (unsigned long)addr);
        append_path_raw("hwregs.txt", line, (uint32_t)n);
        logf_("hangdump: hwregs %08lx no thread", (unsigned long)addr);
        return;
    }
    logf_("hangdump: step hwregs %08lx %lu start", (unsigned long)addr, (unsigned long)len);
    if (LightEvent_WaitTimeout(&s_hw_ev, 3000000000LL) != 0) {
        int n = snprintf(line, sizeof line, "%08lx no answer in 3 s, %lu bytes so far (the read goes on)\n", (unsigned long)addr,
                         (unsigned long)s_hw.done);
        append_path_raw("hwregs.txt", line, (uint32_t)n);
        logf_("hangdump: step hwregs %08lx no answer in 3 s, %lu bytes so far", (unsigned long)addr, (unsigned long)s_hw.done);
        return;
    }
    logf_("hangdump: step hwregs %08lx done", (unsigned long)addr);
}

/* A gap of the request that a stuck GPU does not read: a note in hwregs.txt (the bytes are not in hwregs.bin). */
static void note_skip(uint32_t from, uint32_t to) {
    char line[160];
    int n = snprintf(line, sizeof line,
                     "%08lx..%08lx skipped: stuck GPU, only 1EF00000..1EF000FF and 1EF00400..1EF005FF are read\n",
                     (unsigned long)from, (unsigned long)to);
    append_path_raw("hwregs.txt", line, (uint32_t)n);
    logf_("hangdump: hwregs %08lx..%08lx skipped (stuck GPU)", (unsigned long)from, (unsigned long)to);
}

/* The registers addr..addr+len. With the GPU stuck only the stuck windows are read (one job each); the rest is noted. A
 * live dump reads the whole request. */
void ctrdk_dump_hwregs(uint32_t addr, uint32_t len) {
    if (!s_active || !len) return;
    if (!s_gpu_stuck) {
        hw_read_job(addr, len);
        return;
    }
    uint32_t at = addr;
    uint32_t end = addr + len;
    if (end < addr) end = 0xFFFFFFFFu;
    for (unsigned i = 0; i < sizeof s_stuck_ok / sizeof s_stuck_ok[0] && at < end; i++) {
        uint32_t lo = s_stuck_ok[i].lo, hi = s_stuck_ok[i].hi;
        if (hi <= at || lo >= end) continue;
        if (lo < at) lo = at;
        if (hi > end) hi = end;
        if (at < lo) note_skip(at, lo);
        hw_read_job(lo, hi - lo);
        at = hi;
    }
    if (at < end) note_skip(at, end);
}

/* The GPU part of a dump: the lists and the queue, then the hardware registers (PICA and LCD). Only with a GPU queue set. */
void ctrdk_dump_gpu_part(void) {
    if (!s_gpu_q) return;
    logf_("hangdump: step gpulist start");
    ctrdk_dump_gpu_queue();
    logf_("hangdump: step gpulist done");
}

/* The PICA and LCD registers: the last step of a dump (the GSP read can block while the GPU is stuck). */
void ctrdk_dump_gpu_regs(void) {
    ctrdk_dump_hwregs(0x1EF00000u, 0x2000u);
    ctrdk_dump_hwregs(0x1EB00000u, 0x100u);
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
    /* order: the lists and the queue, the app (state), the sys and CPU text, then the registers (the GSP read may block) */
    ctrdk_dump_gpu_part();
    logf_("hangdump: step app start");
    ctrdk_dump_providers();
    logf_("hangdump: step app done");
    logf_("hangdump: step sys start");
    ctrdk_dump_sys();
    logf_("hangdump: step sys done");
    if (cpu) {
        logf_("hangdump: step cpu start");
        ctrdk_dump_cpu(cpu);
        logf_("hangdump: step cpu done");
    }
    ctrdk_dump_gpu_regs();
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

/* The caller's word that the GPU is stuck (the hang path): every RAM view is then refused with "queue stuck" and no DMA
 * request is made (dma_read). */
void ctrdk_dump_set_gpu_stuck(int on) { s_gpu_stuck = on ? 1 : 0; }

/* The RAM view of virt..+n: a GSP DMA copy into dst, no cache flush before it. 1 = done in 200 ms, 0 = the queue did not
 * finish (stuck), -1 = no room in the queue, -2 = the request failed. A queue that is stuck (the caller's flag) or has
 * entries GX has not completed (lastEntry < curEntry) is not touched: a request and a wait on it would block the dump. */
static int dma_read(const void* virt, void* dst, uint32_t n) {
    gxCmdQueue_s* q = s_gpu_q;
    if (!q) return -2;
    if (s_gpu_stuck || q->lastEntry < q->curEntry) return 0;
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
        append_path("cachecheck.txt", "cachecheck: queue stuck, no RAM view\n", sizeof "cachecheck: queue stuck, no RAM view\n" - 1);
        return;
    }
    int rc = dma_read(virt, s_scratch, size);
    if (rc == 0) {
        s_gpu_stuck = 1;
        append_path("cachecheck.txt", "cachecheck: queue stuck, no RAM view\n", sizeof "cachecheck: queue stuck, no RAM view\n" - 1);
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
    if (!q || !q->entries) {
        logf_("hangdump: gpulist: no GPU queue set");
        return;
    }
    unsigned cur = q->curEntry, last = q->lastEntry, mx = q->maxEntries;
    if (cur > mx) cur = mx;
    if (last > cur) last = cur;
    if (cur - last > 127u) last = cur - 127u;
    /* the lists first (each one a file, checked for a readable address), then the queue file */
    for (unsigned i = last; i < cur; i++) {
        const gxCmdEntry_s* e = &q->entries[i];
        if ((e->data[0] & 0xFFu) != 0x01u) continue;
        char tag[16];
        snprintf(tag, sizeof tag, "e%u", i);
        ctrdk_dump_gpu_list(tag, (const void*)(uintptr_t)e->data[1], e->data[2]);
    }
    const u32 head[4] = {q->numEntries, cur, last, 0}; /* the header, then the entries straight from the queue (no copy) */
    put_path("queue.bin", head, 16);
    append_path_raw("queue.bin", &q->entries[last], (cur - last) * (uint32_t)sizeof(gxCmdEntry_s));
}

/* ---- sys.txt: the tick, process and system info (svc results are written as they are, with the result code) ---- */
#define SYS_TEXT 1024u
/* Appends one formatted line to t (n bytes used). A line that does not fit is cut at the end of t: n never passes SYS_TEXT - 1. */
static int sys_add(char* t, int n, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
static int sys_add(char* t, int n, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(t + n, SYS_TEXT - (uint32_t)n, fmt, ap);
    va_end(ap);
    if (w < 0) return n;
    if ((uint32_t)w >= SYS_TEXT - (uint32_t)n) return (int)SYS_TEXT - 1;
    return n + w;
}

void ctrdk_dump_sys(void) {
    char t[SYS_TEXT];
    int n = 0;
    n = sys_add(t, n, "tick %llu\n", (unsigned long long)svcGetSystemTick());
    for (u32 type = 0; type <= 4; type++) {
        s64 v = 0;
        Result r = svcGetProcessInfo(&v, CUR_PROCESS_HANDLE, type);
        n = sys_add(t, n, "process %lu rc %08lx value %lld\n", (unsigned long)type, (unsigned long)r, (long long)v);
    }
    for (u32 type = 0; type <= 2; type++)
        for (s32 param = 0; param <= 3; param++) {
            s64 v = 0;
            Result r = svcGetSystemInfo(&v, type, param);
            n = sys_add(t, n, "system %lu %ld rc %08lx value %lld\n", (unsigned long)type, (long)param, (unsigned long)r, (long long)v);
        }
    n = sys_add(t, n, "memory app used %lu size %lu system used %lu base used %lu linear free %lu\n",
                (unsigned long)osGetMemRegionUsed(MEMREGION_APPLICATION), (unsigned long)osGetMemRegionSize(MEMREGION_APPLICATION),
                (unsigned long)osGetMemRegionUsed(MEMREGION_SYSTEM), (unsigned long)osGetMemRegionUsed(MEMREGION_BASE),
                (unsigned long)linearSpaceFree());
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
    /* the order: the lists and the queue, the CPU, the maps and the rest, the registers last (the GSP read can block) */
    static const char* const all[] = {"gpulist", "cpu", "maps", "gsp", "cache", "sys", "app",
                                      "gpuregs", "hw:0x1EF00000:0x2000", "hw:0x1EB00000:0x100", "hw:0x1ED02000:0x100"};
    return ctrdk_dump_parts(dir, all, (int)(sizeof all / sizeof all[0]), 0xFFFFFFFFu, cpu);
}

/* A live dump's CPU state: the caller's sp and the return address (no fault registers). */
CtrdkDumpCpu ctrdk_dump_here(void) {
    CtrdkDumpCpu c;
    memset(&c, 0, sizeof c);
    c.kind = "live";
    c.thread = "caller";
    uint32_t sp;
#if defined(__arm__)
    __asm__ volatile("mov %0, sp" : "=r"(sp));
#else /* the host test (tools/dump_host): no ARM stack pointer */
    sp = (uint32_t)(uintptr_t)__builtin_frame_address(0);
#endif
    c.sp = sp;
    c.pc = (uint32_t)(uintptr_t)__builtin_return_address(0);
    c.linear_free = linearSpaceFree();
    return c;
}

/* ---- streaming: one part as bytes (the devupdate dump command sends it in chunks) ----
 * Byte parts (mem, region, hw) are read where they are. Text parts (cpu, maps, gpulist, gpuregs, gsp, cache, sys) are
 * rendered once into a heap buffer by ctrdk_dump_part_size, kept for the reads of the same kind, and freed by
 * ctrdk_dump_part_release (or by the next text part). The heap is used here only: the file writers above do not
 * allocate. app is refused: the providers write files, they cannot be streamed. */
typedef struct {
    char* b;
    uint32_t n, cap;
    int oom;
} TBuf;

static void tb_put(TBuf* t, const char* s, uint32_t len) {
    if (t->oom || !len) return;
    if (t->n + len + 1u > t->cap) {
        uint32_t nc = (t->n + len + 1u) * 2u + 256u;
        char* nb = (char*)realloc(t->b, nc);
        if (!nb) {
            t->oom = 1;
            return;
        }
        t->b = nb;
        t->cap = nc;
    }
    memcpy(t->b + t->n, s, len);
    t->n += len;
    t->b[t->n] = 0;
}

static void tb_fmt(TBuf* t, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void tb_fmt(TBuf* t, const char* fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    tb_put(t, line, (uint32_t)n);
}

static CtrdkPartKind s_tx_kind;
static char* s_tx;
static uint32_t s_tx_n;

void ctrdk_dump_part_release(void) {
    free(s_tx);
    s_tx = NULL;
    s_tx_n = 0;
    s_tx_kind = CTRDK_PART_BAD;
}

static void render_cpu_live(TBuf* t) {
    CtrdkDumpCpu live = ctrdk_dump_here();
    tb_fmt(t, "kind %s\nthread %s\npc %08lx lr %08lx sp %08lx\n", live.kind, live.thread, (unsigned long)live.pc,
           (unsigned long)live.lr, (unsigned long)live.sp);
    tb_fmt(t, "heap app %lu sys %lu base %lu linear free %lu\n", (unsigned long)osGetMemRegionUsed(MEMREGION_APPLICATION),
           (unsigned long)osGetMemRegionUsed(MEMREGION_SYSTEM), (unsigned long)osGetMemRegionUsed(MEMREGION_BASE),
           (unsigned long)linearSpaceFree());
}

static void render_maps(TBuf* t) {
    uint32_t addr = 0;
    for (int i = 0; i < DUMP_MAP_MAX; i++) {
        MemInfo mi;
        PageInfo pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || mi.size == 0) break;
        tb_fmt(t, "%08lx %08lx perm %02lx state %02lx\n", (unsigned long)mi.base_addr, (unsigned long)mi.size,
               (unsigned long)mi.perm, (unsigned long)mi.state);
        if (mi.base_addr + mi.size <= addr) break;
        addr = mi.base_addr + mi.size;
        if (!addr) break;
    }
}

static void render_gpulist(TBuf* t) {
    gxCmdQueue_s* q = s_gpu_q;
    if (!q || !q->entries) {
        tb_fmt(t, "gpulist: no GPU queue set (ctrdk_dump_set_gpu)\n");
        return;
    }
    unsigned cur = q->curEntry, last = q->lastEntry, mx = q->maxEntries;
    if (cur > mx) cur = mx;
    if (last > cur) last = cur;
    tb_fmt(t, "num %u cur %u last %u\n", (unsigned)q->numEntries, cur, last);
    for (unsigned i = last; i < cur; i++) {
        const gxCmdEntry_s* e = &q->entries[i];
        tb_fmt(t, "e%u id %02lx %08lx %08lx %08lx\n", i, (unsigned long)(e->data[0] & 0xFFu), (unsigned long)e->data[1],
               (unsigned long)e->data[2], (unsigned long)e->data[3]);
    }
}

static void render_gpuregs(TBuf* t) {
    /* the PICA registers, 16 bytes a line, read in 0x80 chunks; a failed chunk is noted and reads as zeros */
    for (uint32_t off = 0; off < 0x2000u; off += 0x80u) {
        u32 chunk[0x80 / 4];
        Result res = gsp_read(0x1EF00000u + off, chunk, (u8)0x80);
        if (R_FAILED(res)) {
            memset(chunk, 0, sizeof chunk);
            tb_fmt(t, "chunk %08lx failed %08lx\n", (unsigned long)(0x1EF00000u + off), (unsigned long)res);
        }
        for (uint32_t k = 0; k < 0x80u; k += 16u)
            tb_fmt(t, "%08lx %08lx %08lx %08lx %08lx\n", (unsigned long)(0x1EF00000u + off + k), (unsigned long)chunk[k / 4],
                   (unsigned long)chunk[k / 4 + 1], (unsigned long)chunk[k / 4 + 2], (unsigned long)chunk[k / 4 + 3]);
    }
}

static void render_sys(TBuf* t) {
    tb_fmt(t, "tick %llu\n", (unsigned long long)svcGetSystemTick());
    for (u32 type = 0; type <= 4; type++) {
        s64 v = 0;
        Result r = svcGetProcessInfo(&v, CUR_PROCESS_HANDLE, type);
        tb_fmt(t, "process %lu rc %08lx value %lld\n", (unsigned long)type, (unsigned long)r, (long long)v);
    }
    for (u32 type = 0; type <= 2; type++)
        for (s32 param = 0; param <= 3; param++) {
            s64 v = 0;
            Result r = svcGetSystemInfo(&v, type, param);
            tb_fmt(t, "system %lu %ld rc %08lx value %lld\n", (unsigned long)type, (long)param, (unsigned long)r, (long long)v);
        }
    tb_fmt(t, "memory app used %lu size %lu system used %lu base used %lu linear free %lu\n",
           (unsigned long)osGetMemRegionUsed(MEMREGION_APPLICATION), (unsigned long)osGetMemRegionSize(MEMREGION_APPLICATION),
           (unsigned long)osGetMemRegionUsed(MEMREGION_SYSTEM), (unsigned long)osGetMemRegionUsed(MEMREGION_BASE),
           (unsigned long)linearSpaceFree());
}

static void render_cache(TBuf* t) {
    for (int r = 0; r < s_nregs; r++) {
        const RegionRec* g = &s_regs[r];
        if (!s_gpu_q || !s_scratch || g->size > s_scratch_n) {
            tb_fmt(t, "%s size %lu no RAM view (no GPU queue or scratch too small)\n", g->name, (unsigned long)g->size);
            continue;
        }
        int rc = dma_read(g->virt, s_scratch, g->size);
        if (rc != 1) {
            tb_fmt(t, "%s size %lu no RAM view (dma %d)\n", g->name, (unsigned long)g->size, rc);
            continue;
        }
        const uint8_t* a = (const uint8_t*)g->virt;
        uint32_t runs = 0;
        for (uint32_t k = 0; k < g->size;) {
            if (a[k] == s_scratch[k]) {
                k++;
                continue;
            }
            uint32_t j = k;
            while (j < g->size && a[j] != s_scratch[j]) j++;
            runs++;
            if (runs <= 64) tb_fmt(t, "%s diff %08lx %lu\n", g->name, (unsigned long)k, (unsigned long)(j - k));
            k = j;
        }
        tb_fmt(t, "%s size %lu diff runs %lu\n", g->name, (unsigned long)g->size, (unsigned long)runs);
    }
}

/* Renders a text part into s_tx (the previous text part is freed). 1 = rendered, 0 = refused (reason set). */
static int render_text(CtrdkPartKind kind, const char** reason) {
    TBuf t;
    memset(&t, 0, sizeof t);
    if (kind == CTRDK_PART_CPU) render_cpu_live(&t);
    else if (kind == CTRDK_PART_MAPS) render_maps(&t);
    else if (kind == CTRDK_PART_GPULIST) render_gpulist(&t);
    else if (kind == CTRDK_PART_GPUREGS) render_gpuregs(&t);
    else if (kind == CTRDK_PART_GSP) tb_fmt(&t, "gsp: not dumped (libctru gspSharedMem is a local symbol; OPEN)\n");
    else if (kind == CTRDK_PART_CACHE) render_cache(&t);
    else if (kind == CTRDK_PART_SYS) render_sys(&t);
    else {
        if (reason) *reason = "app: the providers write files and cannot be streamed (OPEN)";
        free(t.b);
        return 0;
    }
    if (t.oom || !t.b) {
        free(t.b);
        if (reason) *reason = "out of heap for the text part";
        return 0;
    }
    ctrdk_dump_part_release();
    s_tx = t.b;
    s_tx_n = t.n;
    s_tx_kind = kind;
    return 1;
}

static int stream_region(const CtrdkPart* part, uint32_t max, uint32_t* size, const char** reason) {
    const RegionRec* r = NULL;
    for (int k = 0; k < s_nregs && !r; k++)
        if (!strcmp(s_regs[k].name, part->name)) r = &s_regs[k];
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

static int mem_or_hw_ok(const CtrdkPart* part, uint32_t max, uint32_t* size, const char** reason) {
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

int ctrdk_dump_part_size(const CtrdkPart* part, uint32_t max, uint32_t* size, const char** reason) {
    *size = 0;
    switch (part->kind) {
    case CTRDK_PART_REGION:
        return stream_region(part, max, size, reason);
    case CTRDK_PART_MEM:
    case CTRDK_PART_HW:
        return mem_or_hw_ok(part, max, size, reason);
    case CTRDK_PART_CPU:
    case CTRDK_PART_MAPS:
    case CTRDK_PART_GPULIST:
    case CTRDK_PART_GPUREGS:
    case CTRDK_PART_GSP:
    case CTRDK_PART_CACHE:
    case CTRDK_PART_SYS:
    case CTRDK_PART_APP:
        if (!render_text(part->kind, reason)) return 0;
        if (s_tx_n > max) {
            if (reason) *reason = "text part over the cap";
            return 0;
        }
        *size = s_tx_n;
        return 1;
    default:
        if (reason) *reason = "bad part";
        return 0;
    }
}

int ctrdk_dump_part_read(const CtrdkPart* part, uint32_t off, void* buf, uint32_t n) {
    switch (part->kind) {
    case CTRDK_PART_REGION: {
        const RegionRec* r = NULL;
        for (int k = 0; k < s_nregs && !r; k++)
            if (!strcmp(s_regs[k].name, part->name)) r = &s_regs[k];
        if (!r) return -1;
        uint32_t base = part->has_range ? part->addr : 0;
        uint32_t len = part->has_range ? part->len : r->size;
        if (base > r->size || off > len) return -1;
        uint32_t left = len - off;
        uint32_t total = n < left ? n : left;
        memcpy(buf, (const uint8_t*)r->virt + base + off, total);
        return (int)total;
    }
    case CTRDK_PART_MEM: {
        if (off > part->len) return -1;
        uint32_t left = part->len - off;
        uint32_t total = n < left ? n : left;
        if (!mem_readable_range(part->addr + off, total)) return -1;
        memcpy(buf, (const void*)(uintptr_t)(part->addr + off), total);
        return (int)total;
    }
    case CTRDK_PART_HW: {
        if (off > part->len) return -1;
        uint32_t left = part->len - off;
        uint32_t total = n < left ? n : left;
        if (!ctrdk_hw_range_known(part->addr + off, total)) return -1;
        uint32_t done = 0;
        while (done < total) {
            u32 chunk[HW_CHUNK / 4];
            uint32_t at = part->addr + off + done;
            uint32_t base = at & ~0x7Fu;
            if (R_FAILED(gsp_read(base, chunk, (u8)HW_CHUNK))) memset(chunk, 0, sizeof chunk);
            uint32_t skip = at - base;
            uint32_t take = HW_CHUNK - skip;
            if (take > total - done) take = total - done;
            memcpy((uint8_t*)buf + done, (const uint8_t*)chunk + skip, take);
            done += take;
        }
        return (int)done;
    }
    default: {
        if (!s_tx || s_tx_kind != part->kind || off > s_tx_n) return -1;
        uint32_t left = s_tx_n - off;
        uint32_t total = n < left ? n : left;
        memcpy(buf, s_tx + off, total);
        return (int)total;
    }
    }
}

/* The registered regions as "name size" lines into out (n bytes, NUL-ended). Returns the length written. For dump list. */
int ctrdk_dump_region_list(char* out, uint32_t n) {
    uint32_t used = 0;
    if (!out || !n) return 0;
    for (int k = 0; k < s_nregs; k++) {
        int w = snprintf(out + used, n - used, "%s %lu\n", s_regs[k].name, (unsigned long)s_regs[k].size);
        if (w <= 0 || (uint32_t)w >= n - used) break;
        used += (uint32_t)w;
    }
    out[used] = 0;
    return (int)used;
}
