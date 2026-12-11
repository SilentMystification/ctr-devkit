/* ctr-devkit dump: a dump directory on the SD card, written at a crash, a fatal, a hang or on request.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * Writer rules: safe in a watchdog or fault context. No malloc, a 4 KB stack buffer at most, POSIX open and write
 * (no stdio, which allocates). Every file is replaced at each dump.
 *
 * Files of a dump (the dir is created):
 *   regions.txt       one line per region a GPU list or a CPU can reach: "name virt phys size", "# " lines are notes
 *   region_<n>.bin    the bytes of a region given with ctrdk_dump_region
 *   list_<tag>.bin    the bytes of a GPU command list (ctrdk_dump_gpu_list)
 *   hwregs.bin        GSPGPU_ReadHWRegs chunks, appended in call order; hwregs.txt notes each chunk's result code
 *   cpu.txt           the CPU registers of a crash or a hang (ctrdk_dump_cpu)
 *   stack.bin         4 KB of raw stack around sp
 *   code_pc.bin, code_lr.bin   256 bytes of code around pc and lr (from pc-128, lr-128)
 *   memmap.txt        the memory map from a svcQueryMemory walk: "base size perm state"
 *   threads.txt       written by the crash handler: each registered thread's name and stack range
 *   <app files>       whatever a provider writes with ctrdk_dump_file
 *
 * Providers: an app registers a function with ctrdk_dump_add_provider. A dump calls every provider after the kit's own
 * files. The app writes its own regions, lists and state from there.
 *
 * Usage (the app, from its watchdog or a hook):
 *     ctrdk_dump_add_provider(my_provider, NULL);   // once, at start
 *     ctrdk_dump_run("sdmc:/3ds/myapp/hang");       // at the hang, the process stays up
 */
#ifndef CTRDK_DUMP_H
#define CTRDK_DUMP_H

#include <stdint.h>

#include "ctrdk/dump_parts.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The CPU state of a crash or a hang, as the crash handler has it. regs points at r0..r12. */
typedef struct {
    const char* kind;   /* "data abort", "hang", ... */
    const char* thread; /* the thread name, or "other" */
    uint32_t pc, lr, sp, far, fsr, cpsr;
    const uint32_t* regs; /* r0..r12 (13 words), NULL = not written */
    uint32_t linear_free; /* the largest free linear block in bytes, 0 = not known */
} CtrdkDumpCpu;

typedef void (*ctrdk_dump_provider_fn)(void* user);
/* A step line for the app log (the crash log ring on PM64): "hangdump: step ...", "hangdump: file X ...". */
typedef void (*ctrdk_dump_log_fn)(const char* text, void* user);
/* Sets the log sink (NULL = none). Call once at start. */
void ctrdk_dump_set_log(ctrdk_dump_log_fn fn, void* user);

/* Adds a provider (up to 4). Call before the first dump. A full table ignores the call. */
void ctrdk_dump_add_provider(ctrdk_dump_provider_fn fn, void* user);

/* A whole dump: begin, the kit's CPU part when cpu is not NULL, every provider, end. The caller is the watchdog or a
 * fault handler: it must not hold a lock the providers need. Returns 0 if the directory could not be made. */
int ctrdk_dump_run(const char* dir, const CtrdkDumpCpu* cpu);

/* The pieces, for a caller that writes its own order. begin / end bracket a dump. */
int ctrdk_dump_begin(const char* dir);
void ctrdk_dump_end(void);
/* The CPU files (cpu.txt, stack.bin, code_pc.bin, code_lr.bin, memmap.txt). Between begin and end. */
void ctrdk_dump_cpu(const CtrdkDumpCpu* cpu);
/* Calls every provider. Between begin and end. */
void ctrdk_dump_providers(void);

/* A raw file of the dump (name is a file name in the dump dir). */
void ctrdk_dump_file(const char* name, const void* data, uint32_t size);

/* A region with its bytes: region_<name>.bin and a regions.txt line (virt, phys, size). phys is osConvertVirtToPhys, or
 * the VRAM mapping (virt 0x1F000000.. to phys 0x18000000..) when that gives 0. A NULL virt is skipped. */
void ctrdk_dump_region(const char* name, const void* virt, uint32_t size);
/* A region without bytes (the regions.txt line only). */
void ctrdk_dump_note(const char* name, const void* virt, uint32_t size);
/* A GPU command list: list_<tag>.bin with the bytes read through the cached mapping (no invalidate). Sizes over 1 MB
 * are cut to 1 MB and the cut is noted in regions.txt. */
void ctrdk_dump_gpu_list(const char* tag, const void* list, uint32_t size);
/* The GPU hardware registers from addr for len bytes (len a multiple of 0x80), appended to hwregs.bin. */
void ctrdk_dump_hwregs(uint32_t addr, uint32_t len);

/* The GPU part of a dump: the lists and the queue (hang order). Only with a GPU queue set. The registers are ctrdk_dump_gpu_regs, the last step. */
void ctrdk_dump_gpu_part(void);
/* The PICA and LCD registers (hwregs.bin, hwregs.txt). The last step of a dump: the GSP read can block. */
void ctrdk_dump_gpu_regs(void);

/* ---- parts and the GPU and cache checks (targeted grabs; see dump_parts.h for the spec) ---- */
/* The app's GX queue (a gxCmdQueue_s*, as void*) and a linear scratch buffer of scratch_size bytes. With them the kit
 * runs the RAM view of every region (a GSP DMA copy, no cache flush) and the gpulist part. Call once at start. */
void ctrdk_dump_set_gpu(void* queue, void* scratch, uint32_t scratch_size);
/* Marks the GPU stuck (1) or not (0). A stuck GPU gets no RAM view and no DMA request: the cache check notes "queue stuck". */
void ctrdk_dump_set_gpu_stuck(int on);
/* Records a GSPGPU_FlushDataCache call (the last 64 are kept). The app calls it at each flush site. */
void ctrdk_dump_note_flush(const void* ptr, uint32_t size);
/* A region the app names for region:<name>, and for the cache check. Up to 24. */
void ctrdk_dump_register(const char* name, const void* virt, uint32_t size);
/* The GX queue in flight (queue.bin, list_e<i>.bin), the memory map (memmap.txt), the system info (sys.txt), the GSP
 * shared memory (gspshared.bin). Between begin and end. */
void ctrdk_dump_gpu_queue(void);
void ctrdk_dump_maps(void);
void ctrdk_dump_sys(void);
void ctrdk_dump_gsp(void);
/* The CPU state of the caller (sp and the return address), for a live dump. */
CtrdkDumpCpu ctrdk_dump_here(void);
/* Runs the named parts into dir (cpu, maps, gpulist, gpuregs, gsp, cache, sys, app, mem:<addr>:<len>, phys:<addr>:<len>,
 * region:<name>[:<off>:<len>], hw:<addr>:<len>). Each part writes its files; parts.txt has one line per part. max caps every
 * length (the default is 4 MB). cpu is the fault state, or NULL for a live dump. Returns 0 if the directory failed. */
int ctrdk_dump_parts(const char* dir, const char* const* specs, int count, uint32_t max, const CtrdkDumpCpu* cpu);
/* Streaming (one part as bytes or, for the text parts, rendered text; text parts are rendered on dump_part_size and
 * kept for the reads until the next text part or dump_part_release, for the devupdate dump command). part_size: refused = 0 with a reason; byte parts only
 * (mem, region, hw). part_read: the bytes read at off (at most n), or -1 when refused. Parse the spec with ctrdk_part_parse. */
int ctrdk_dump_part_size(const CtrdkPart* part, uint32_t max, uint32_t* size, const char** reason);
int ctrdk_dump_part_read(const CtrdkPart* part, uint32_t off, void* buf, uint32_t n);
/* Frees the rendered text of the last text part (dump_part_size renders it). */
void ctrdk_dump_part_release(void);
/* The registered regions as "name size" lines into out. Returns the length (for dump list). */
int ctrdk_dump_region_list(char* out, uint32_t n);
/* The full dump: every part, every registered region, the whole map, the register ranges; no length cap. */
int ctrdk_dump_full(const char* dir, const CtrdkDumpCpu* cpu);

#ifdef __cplusplus
}
#endif

#endif
