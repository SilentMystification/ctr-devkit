/* ctr-devkit arm9link: the ARM11 client of the ARM9 debug coprocessor channel (docs/ARM9_COPROCESSOR_DESIGN.md
 * sections 3, 4, 5). The protocol: arm9link_proto.h. Game-agnostic. Development use only (the game allocates
 * nothing when Debug mode is off).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 *     A9lConfig cfg = A9L_CONFIG_DEFAULT;
 *     if (a9l_init(&cfg) == 0) { ... }
 *     a9l_heartbeat(A9L_ROLE_MAIN, stage);              // plain stores, any thread
 *     a9l_log(2, "loaded %d of %d", a, b);              // binary record, no formatting on the ARM11
 *     a9l_frame_end(frame, ticks, 1);                   // once per frame, on core 0: ONE cache clean
 *     if (a9l_present()) { ... }                        // an ARM9 module answers
 *     a9l_exit();                                       // first thing of the exit path
 *
 * Cache rules (the one cost): game to ARM9 writes use svcStoreProcessDataCache (clean only, SVC 0x53; the N3DS L2 is
 * write-through, so the L1 is all there is to write back; lines stay valid). It is the cheapest correct call:
 * svcFlushProcessDataCache (0x54) also invalidates, and GSPGPU_FlushDataCache is that call behind an IPC round trip
 * to the GSP. Words the ARM9 writes are read after svcInvalidateProcessDataCache (0x52) of lines the game never
 * writes, or after a flush of a line both sides write (the two ring headers, the request and ack words). Such a line
 * is cleaned whole, so a clean can write back a stale copy of the other side's word: the ARM9 must keep its own
 * private copy of the index it owns (in-ring tail, out-ring head, ack) and treat the block copy as write-only. The
 * game keeps the window to a few instructions (flush the line, then store, then clean).
 * The ExHeader needs SystemCallAccess InvalidateProcessDataCache 82, StoreProcessDataCache 83,
 * FlushProcessDataCache 84.
 *
 * Threads: every call may come from any thread. Nothing blocks: a record that finds the in-ring full, or the ring
 * lock taken, is dropped and counted (a9l_stats). Heartbeats are plain stores; the cache clean at frame end covers
 * them (MPCore keeps the cores' L1 coherent through the SCU).
 */
#ifndef CTRDK_ARM9LINK_H
#define CTRDK_ARM9LINK_H

#include <stdarg.h>
#include <stdint.h>

#include "ctrdk/arm9link_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Heartbeat roles (index into A9lBlock.heartbeat). */
enum { A9L_ROLE_MAIN = 0, A9L_ROLE_RENDER = 1, A9L_ROLE_DECODE = 2, A9L_ROLE_AUDIO = 3 };

typedef struct {
    uint32_t in_ring_bytes;  /* power of two, >= 4096 (default 64 KB) */
    uint32_t out_ring_bytes; /* power of two, >= 4096 (default 64 KB) */
    uint32_t guard_slots;    /* heap guard table entries (default 256) */
    uint32_t crash_bytes;    /* the crash area (default 4096) */
    uint32_t hang_limit_ms;  /* A9lBlock.hang_limit_ms (default 3000) */
    uint32_t flags;          /* initial A9L_F_* (default A9L_F_HANG_DRY | A9L_F_RECORDER | A9L_F_STATS) */
} A9lConfig;

#define A9L_CONFIG_DEFAULT                                                                                      \
    { 65536u, 65536u, 256u, 4096u, 3000u, A9L_F_HANG_DRY | A9L_F_RECORDER | A9L_F_STATS }

/* Allocates (linearAlloc, 4 KB aligned) and fills the block, then cleans it. 0 = ok, <0 = no memory or bad config.
 * A second call returns 0 and does nothing. */
int a9l_init(const A9lConfig* cfg);

/* The control block (NULL before a9l_init and after a9l_exit): read-only use. */
extern A9lBlock* volatile a9l_blk;

/* Liveness: plain stores, no cache work (frame_end cleans). role >= A9L_HEARTBEATS is ignored. */
static inline void a9l_heartbeat(unsigned role, uint32_t stage) {
    A9lBlock* b = a9l_blk;
    if (b != 0 && role < A9L_HEARTBEATS) {
        b->heartbeat[role] = b->heartbeat[role] + 1u; /* one writer per role */
        b->stage[role] = stage;
    }
}

/* Frame end (core 0, once per frame): writes the A9L_R_FRAME record (stage_ticks[0] = whole frame, n <= 8; NULL/0
 * allowed), stores the frame counter, publishes the in-ring head and cleans the dirty ring range plus the block
 * liveness lines (two svc calls). Also runs the once-a-second presence check. */
void a9l_frame_end(uint32_t frame, const uint32_t* stage_ticks, unsigned n);

/* Publishes and cleans everything written so far (a hang may follow). a9l_log with level <= A9L_LOG_FLUSH_LEVEL does
 * it by itself. */
void a9l_flush(void);
#define A9L_LOG_FLUSH_LEVEL 1 /* error and warning records are cleaned at once */

/* Binary log record. fmt must be a string literal (its address goes into the record; the host reads the text from
 * the ELF) with only 32-bit integer conversions (%d %i %u %x %X %o %c %p, h/l/z/t length marks) and at most 6
 * arguments: no %s, no 64-bit or floating-point conversion, no '*'. Returns 0 when recorded, -1 when the format is
 * not allowed (nothing recorded: the caller formats text instead), 1 when the record was dropped (ring full,
 * lock busy, not initialised) and when no ARM9 module is present (nothing is written until a9l_present()). */
int a9l_log(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
int a9l_vlog(int level, const char* fmt, va_list ap);
/* 1 when a9l_log would accept fmt (cached per format address). */
int a9l_fmt_ok(const char* fmt);

/* Event record {id, a, b}. 0 = recorded, 1 = dropped. */
int a9l_event(uint32_t id, uint32_t a, uint32_t b);

/* Request to the ARM9 (A9L_OP_*). Non-blocking. Returns the request number (> 0), or 0 when the previous request has
 * no answer yet. a9l_request_done: 1 and *result set once the ARM9 answered request seq. */
uint32_t a9l_request(uint32_t op, uint32_t arg0, uint32_t arg1);
int a9l_request_done(uint32_t seq, uint32_t* result);

/* Out-ring reader: calls cb for every record the ARM9 wrote since the last call (type = A9L_R_*, payload without the
 * header). Returns the number of records. Call from one thread only (the sender thread on core 1). */
typedef void (*A9lOutCb)(uint16_t type, uint32_t tick, const void* payload, uint32_t payload_bytes, void* user);
int a9l_poll_out(A9lOutCb cb, void* user);

/* True when a module wrote module[].id and a9_alive advanced between two checks. The check runs at most once per
 * second (driven by a9l_frame_end); the call itself reads a cached flag. */
int a9l_present(void);
/* Test hook: this client plays the ARM9 (a9l_present is true, the in-ring is drained by setting its own tail). For a run
 * without an ARM9 (Azahar) that exercises every record path and measures the full per-frame cost. */
void a9l_sim_arm9(int on);
/* The module slot for id (A9L_MOD_*), or NULL. Valid after a9l_present() is true. */
const A9lModule* a9l_module(uint32_t id);

/* A9L_F_PAUSED on or off (HOME, sleep, a held watchdog): the ARM9 does not check heartbeats. Cleaned at once. */
void a9l_pause(int on);
void a9l_set_flags(uint32_t set, uint32_t clear);

/* Exit path (E8, before the log quiesce): zeroes the magic first, cleans it, and ends the client (later calls do
 * nothing). Bounded: one svc, no I/O, no lock wait. */
void a9l_exit(void);

/* Heap guard table: the game stores the guard word value 'expected' at *word (a pointer into linear memory).
 * Returns 0 or -1 (table full / not linear memory). a9l_guard_remove returns 0 or -1 (not found). */
int a9l_guard_add(const volatile uint32_t* word, uint32_t expected);
int a9l_guard_remove(const volatile uint32_t* word);

/* The game's last-words area (A9lBlock.crash_phys). Returns the virtual address; *bytes the size. The game writes
 * into it and calls a9l_crash_flush(len) to clean it. */
void* a9l_crash_area(uint32_t* bytes);
void a9l_crash_flush(uint32_t len);

typedef struct {
    uint32_t records, dropped, bytes; /* records written, dropped (full, busy, uninitialised), ring bytes written */
    uint32_t frames;                  /* a9l_frame_end calls */
    uint64_t frame_ticks_sum;         /* ticks spent inside a9l_frame_end (268 MHz) */
    uint32_t frame_ticks_max;
    uint32_t log_calls;               /* a9l_log records written (the log hot path) */
    uint64_t log_ticks_sum;
    uint32_t present;
} A9lStatsClient;
void a9l_stats(A9lStatsClient* out);

#ifdef __cplusplus
}
#endif
#endif
