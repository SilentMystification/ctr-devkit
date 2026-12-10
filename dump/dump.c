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

    /* the memory map: a walk of svcQueryMemory from 0 up (the first region of each query is the one at addr) */
    static char map[DUMP_MAP_MAX * 48];
    int mn = 0;
    uint32_t addr = 0;
    for (int i = 0; i < DUMP_MAP_MAX; i++) {
        MemInfo mi;
        PageInfo pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr)) || mi.size == 0) break;
        mn += snprintf(map + mn, sizeof map - mn, "%08lx %08lx perm %02lx state %02lx\n", (unsigned long)mi.base_addr,
                       (unsigned long)mi.size, (unsigned long)mi.perm, (unsigned long)mi.state);
        if (mi.base_addr + mi.size <= addr) break;
        addr = mi.base_addr + mi.size;
        if (!addr) break;
    }
    put_path("memmap.txt", map, (uint32_t)mn);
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
