/* ctr-devkit crash: exception handler, fatal stops, svcBreak capture, hang
 * watchdog and the crash exit. See include/ctrdk/crash.h.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 *   - Every thread installs the handler (threadOnException) on one shared
 *     16 KiB handler stack.
 *   - One report path (crash_report) serves exceptions, crash_fatal, the
 *     watchdog and svcBreak. First it hands the process to the recovery
 *     service (on_recovery: the updater's server, a thread of its own), then
 *     it writes the [CRASH] lines, then shows a crash screen on both screens
 *     (what happened on top, the call chain on the bottom; written by the CPU
 *     into the frame buffers with fbtext, never through the GPU or stdio)
 *     until START or the timeout, runs the shutdown hooks and ends
 *     the process with svcExitProcess (svcBreak leaves a console frozen).
 *   - Without recovery the watchdog thread ends the process if a report takes
 *     over 5 s before the screen is up (or the exit takes over 4.5 s), and a
 *     second fault in the report ends it at once. With recovery a missed
 *     deadline leaves the crashed thread where it is (the watchdog polls
 *     START), the guard is off, and a second fault only parks its thread,
 *     unless it is the recovery thread (crash_thread_essential). Another
 *     thread's fault while a report runs always just parks that thread.
 *   - A closed lid (APT sleep) is not a hang.
 *   - Azahar never calls the guest handler on a real fault, so the "self"
 *     test runs the handler directly with made-up registers.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <3ds.h>

#include "ctrdk/threadname.h"
#include "ctrdk/crash.h"
#include "ctrdk/fbtext.h"
#include "ctrdk/dump.h"

#define HANDLER_STACK_BYTES 0x4000
#define WD_STACK_BYTES 0x4000
#define STACK_PATTERN 0xA5A5A5A5u
#define MAX_THREADS 24
#define CHAIN_MAX 64
#define MAX_HOOKS 8
#define REPORT_COPY_BYTES 16384
#define TICKS_PER_MS (SYSCLOCK_ARM11 / 1000u)
#define HANG_REPORT_PRIO 0x2C /* above the app's workers (0x30 .. 0x3F), below the guard (0x1A) */

static u8 s_handler_stack[HANDLER_STACK_BYTES] __attribute__((aligned(8)));
static CrashConfig s_cfg;
static u64 s_boot_tick;
static volatile u32 s_crash_ms; /* uptime in ms when a handler started, 0 if none */
static volatile u32 s_wd_hold;
static volatile u32 s_deadline_ms; /* uptime at which the watchdog ends the process, 0 = none (tentative: defined again below) */
static volatile int s_in_crash;
static Thread s_wd_thread;
static volatile int s_wd_quit; /* set by crash_wd_quiesce: the monitor returns */
static volatile u32 s_wd_counter;

/* Every thread registers itself at its entry: name, a duplicate of its
 * handle (for svcGetThreadContext from the watchdog) and its stack bounds. */
typedef struct {
    u32 lo, hi;
    Handle handle;
    u32 tid;
    volatile u32 essential; /* crash_thread_essential: a fault here while recovery runs ends the process */
    char name[12];
} StackRec;
static StackRec s_stacks[MAX_THREADS];
static volatile int s_nstacks;
static volatile int s_frame_thread = -1; /* the thread that calls crash_wd_progress */

typedef struct {
    void (*fn)(void*);
    void* user;
    int order;
} Hook;
static Hook s_hooks[CRASH_STAGE_COUNT][MAX_HOOKS];
static int s_nhooks[CRASH_STAGE_COUNT];

static int s_report_fd = -1;
static bool s_report_ok;
static char s_report_copy[REPORT_COPY_BYTES];
static u32 s_report_len;
static volatile int s_recovery_exit; /* 1 exit, 2 exit through aptExit (chainload) */
static volatile int s_recovery_on;   /* on_recovery took the process: a crash path must not end it */
static volatile int s_waiting;       /* the crashed thread is in the crash screen's wait */
static volatile int s_deadline_exit; /* the running deadline belongs to an exit (it ends the process) */
static volatile int s_wd_takeover;   /* recovery: the crashed thread missed its deadline, the watchdog polls START */
static volatile int s_apt_sleep;     /* the console sleeps (lid closed): no frames is not a hang */
static volatile int s_hang_kind;     /* the hang report that runs: 1 no frame, 2 too few frames, 3 no frame since start, 4 the app's health check */
static CrashHealth s_hang_health;    /* kind 4: what the app reported */
static volatile int s_report_noio;   /* the card is suspected (kind 4 with no_io): no report file, no sync */
static int s_slow_frames, s_slow_secs; /* kind 2: the numbers for the report text */

static u32 uptime_ms(void) { return (u32)((svcGetSystemTick() - s_boot_tick) / TICKS_PER_MS); }
/* The clock of every deadline here (guard, report, exit): the app's owned clock when it gave one (CrashConfig.owned_ms:
 * time in HOME, an applet or sleep does not count), else the uptime. Reports and the "uptime" text use uptime_ms. */
static u32 dl_ms(void) { return s_cfg.owned_ms != NULL ? s_cfg.owned_ms(s_cfg.user) : uptime_ms(); }
static volatile int s_exit_mode; /* crash_exit_mode: the app's exit controller owns the exit; the watchdog only reports */
static volatile int s_exit_why;  /* the reason code the next exit request carries (CrashExitWhy) */

static void log_msg(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_msg(int level, const char* fmt, ...) {
    if (s_cfg.log == NULL) {
        return;
    }
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    s_cfg.log(level, buf, s_cfg.user);
}

static void crashtest_frame(void);

/* Where the crash path is, for the line that says it did not finish (the debugger and the report show it). */
static const char* volatile s_stage = "-";
#define STAGE(name) (s_stage = (name))

/* The guard thread (see crash_guard_arm). No I/O and no locks in it: it must work when everything else hangs. */
static volatile u32 s_guard_ms;             /* uptime at which the process ends, 0 = disarmed */
static const char* volatile s_guard_what = "-";
static Thread s_guard_thread;

void crash_guard_arm(const char* what, unsigned ms) {
    s_guard_what = what != NULL ? what : "?";
    s_guard_ms = (dl_ms() + ms) | 1u;
}
void crash_guard_disarm(void) { s_guard_ms = 0; }

static volatile int s_guard_quit; /* crash_stop_threads */

static void guard_main(void* arg) {
    (void)arg;
    ctrdk_thread_name_self_opt("guard");
    for (;;) {
        svcSleepThread(250000000LL);
        if (s_guard_quit) {
            return;
        }
        u32 dl = s_guard_ms;
        if (dl != 0 && (s32)(dl_ms() - dl) >= 0) {
            static const char m[] = "[CRASH] guard: a checkpoint was not reached, ending the process\n";
            svcOutputDebugString(m, (int)sizeof(m) - 1);
            svcOutputDebugString(s_guard_what, (int)strlen(s_guard_what));
            s_guard_ms = 0;
            if (s_cfg.on_guard_expired != NULL) {
                s_cfg.on_guard_expired(s_guard_what, s_cfg.user); /* the app's terminal exit: never a bare svcExitProcess */
            }
            ctrdk_crash_end_process(false);
        }
    }
}

void crash_wd_progress(void) {
    s_wd_counter++;
    if (s_frame_thread < 0) {
        u32 here = (u32)&here;
        for (int i = 0; i < s_nstacks && i < MAX_THREADS; i++) {
            if (s_stacks[i].hi && here >= s_stacks[i].lo && here <= s_stacks[i].hi) {
                s_frame_thread = i;
            }
        }
    }
    crashtest_frame();
}

/* The app is away: the HOME Menu or an applet has the screen (libctru's live APT status, set by its own event thread,
 * so true at once, before the game thread's hook runs), the lid is closed, or a test pretends. Every timer that could
 * end a run while the user is away (hang checks, the crash screen's and recovery's timeouts) stands still then. */
static volatile int s_test_away;
void crash_test_away(bool on) { s_test_away = on ? 1 : 0; }
int crash_away(void) { return !aptIsActive() || s_apt_sleep || s_test_away; }

void crash_wd_hold(bool on) {
    if (on) {
        __atomic_fetch_add(&s_wd_hold, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_sub(&s_wd_hold, 1, __ATOMIC_RELAXED);
    }
}

/* A thread that keeps running while the game thread makes no progress (the vblank thread) calls
 * this every tick. The watchdog uses it to tell a hang of the game from a suspension of the whole
 * process (Luma3DS Rosalina menu): a suspended process shows no liveness either. */
static volatile u32 s_wd_alive;
void crash_wd_alive(void) { s_wd_alive++; }

int crash_wd_held(void) { return (int)__atomic_load_n(&s_wd_hold, __ATOMIC_RELAXED); }
uint32_t crash_frame_count(void) { return s_wd_counter; }
bool crash_report_file_ok(void) { return s_report_ok; }

void crash_add_shutdown_hook(CrashStage stage, void (*fn)(void* user), void* user, int order) {
    if ((unsigned)stage >= CRASH_STAGE_COUNT || fn == NULL || s_nhooks[stage] >= MAX_HOOKS) {
        return;
    }
    Hook* list = s_hooks[stage];
    int i = s_nhooks[stage]++;
    while (i > 0 && list[i - 1].order > order) { /* insertion: ascending order, stable */
        list[i] = list[i - 1];
        i--;
    }
    list[i].fn = fn;
    list[i].user = user;
    list[i].order = order;
}

static void run_hooks(CrashStage stage) {
    for (int i = 0; i < s_nhooks[stage]; i++) {
        void (*fn)(void*) = s_hooks[stage][i].fn;
        s_hooks[stage][i].fn = NULL; /* each hook runs once, even if a later exit path runs again */
        if (fn != NULL) {
            fn(s_hooks[stage][i].user);
        }
    }
}

/* The thread records its stack bounds at its entry and fills the unused part
 * with a pattern for the high-water mark. A full table just leaves the
 * thread out of the dumps. */
void crash_thread_register(const char* name, unsigned size) {
    crash_install_handler();
    int slot = __atomic_fetch_add(&s_nstacks, 1, __ATOMIC_RELAXED);
    if (slot >= MAX_THREADS) {
        return;
    }
    volatile u32 here;
    u32 top = (u32)&here;
    StackRec* r = &s_stacks[slot];
    strncpy(r->name, name, sizeof(r->name) - 1);
    r->handle = 0;
    svcDuplicateHandle(&r->handle, CUR_THREAD_HANDLE);
    r->tid = 0;
    svcGetThreadId(&r->tid, CUR_THREAD_HANDLE);
    r->lo = (top + 512 - size) & ~3u;
    MemInfo mi;
    PageInfo pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, top))) {
        r->lo = 0;
        r->hi = 0; /* no known bounds: left out of the dumps, nothing written */
        return;
    }
    u32 base = (mi.base_addr + 3u) & ~3u;
    u32 mem_end = mi.base_addr + mi.size;
    if (r->lo < base) {
        r->lo = base; /* never below the mapped region */
    }
    u32 hi = top + 512;
    if (hi > mem_end) {
        hi = mem_end;
    }
    for (volatile u32* p = (volatile u32*)r->lo; (u32)p < top - 256; p++) {
        *p = STACK_PATTERN;
    }
    r->hi = hi; /* the real top is a little above this frame; set last: it marks the slot valid */
}

void crash_thread_essential(void) {
    u32 tid = 0;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);
    for (int i = 0; i < s_nstacks && i < MAX_THREADS; i++) {
        if (s_stacks[i].tid == tid) {
            s_stacks[i].essential = 1;
        }
    }
}

static bool thread_essential(u32 tid) {
    for (int i = 0; i < s_nstacks && i < MAX_THREADS; i++) {
        if (s_stacks[i].tid == tid && s_stacks[i].essential) {
            return true;
        }
    }
    return false;
}

static const StackRec* stack_of(u32 sp) {
    const StackRec* st = NULL;
    for (int i = 0; i < s_nstacks && i < MAX_THREADS; i++) {
        if (s_stacks[i].hi && sp >= s_stacks[i].lo && sp <= s_stacks[i].hi) {
            st = &s_stacks[i];
        }
    }
    return st;
}

/* The copy handed to a recovery service (its "report" command sends it). */
static void report_copy_add(const char* s, int n) {
    if (s_report_len + (u32)n < sizeof(s_report_copy)) {
        memcpy(s_report_copy + s_report_len, s, (size_t)n);
        s_report_len += (u32)n;
        s_report_copy[s_report_len] = '\0';
    }
}

/* One report line to every output: the debugger, the app's sink, the
 * report file, and the copy handed to a recovery service. */
static void emit_line(const char* s, int n) {
    svcOutputDebugString(s, n);
    if (s_cfg.line_sink != NULL) {
        s_cfg.line_sink(s, n, s_cfg.user);
    }
    if (s_cfg.report_path != NULL && !s_report_noio) {
        if (s_report_fd < 0) {
            s_report_fd = open(s_cfg.report_path, O_WRONLY | O_CREAT | O_APPEND, 0666);
        }
        if (s_report_fd >= 0) {
            /* No fsync per line: one sync per SD write cost tens of ms each and a long report took over the
             * 5 s deadline (report_sync runs at the checkpoints). */
            s_report_ok = write(s_report_fd, s, (size_t)n) == n;
        }
    }
    report_copy_add(s, n);
}

static void report_sync(void) {
    if (s_report_fd >= 0 && !s_report_noio) {
        fsync(s_report_fd);
    }
}

static void crash_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void crash_printf(const char* fmt, ...) {
    char buf[240];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n >= (int)sizeof(buf) - 1) {
        n = (int)sizeof(buf) - 2;
    }
    buf[n++] = '\n';
    emit_line(buf, n);
}

/* Crash, watchdog and recovery exits. svcExitProcess skips exit(), so the atexit handlers never run; the
 * EXIT hooks do what must not be skipped. Nothing here waits for the GPU or another thread without a bound:
 * the chainload (aptExit) gets 4.5 s, then the watchdog thread (or a second caller) ends the process
 * without it. */
static void park_forever(void) __attribute__((noreturn));

void crash_exit_mode(void) { s_exit_mode = 1; }

void crash_exit_process(void) {
    static volatile int s_exit_started;
    if (s_cfg.on_exit_request != NULL) {
        /* The app has one exit controller (docs/PORT_3DS_EXIT_ROOTCAUSE.md): the exit is a request to it, never
         * a second sequence on this thread. This thread waits; the controller ends the process. */
        if (!__atomic_exchange_n(&s_exit_started, 1, __ATOMIC_ACQ_REL)) {
            STAGE("exit request");
            s_deadline_ms = 0;
            s_cfg.on_exit_request(s_exit_why, s_cfg.user);
        }
        park_forever();
    }
    if (!__atomic_exchange_n(&s_exit_started, 1, __ATOMIC_ACQ_REL)) {
        STAGE("exit");
        crash_guard_arm("exit", 12000); /* the hold wait, the EXIT hooks and aptExit together */
        for (int i = 0; i < 100 && s_wd_hold; i++) {
            svcSleepThread(10000000LL); /* a running save gets up to 1 s */
        }
        /* The EXIT hooks hand system services back before aptExit (an app's GPU hook: reset a hung GPU, gfxExit),
         * so the HOME Menu gets them in a usable state. Each hook bounds its own waits; the watchdog deadline
         * (6 s from here) and the guard cover a hook that does not return. */
        STAGE("exit hooks");
        s_deadline_exit = 1;
        if (s_crash_ms == 0) {
            s_crash_ms = dl_ms() | 1u; /* an exit with no crash (the updater's deadline): the watchdog times it too */
        }
        s_deadline_ms = (dl_ms() + 6000u) | 1u;
        run_hooks(CRASH_STAGE_EXIT);
        STAGE("aptExit");
        if (s_report_fd >= 0) {
            close(s_report_fd);
            s_report_fd = -1;
        }
        /* aptExit in every exit, not only for a chainload: it tells APT the application closes (the HOME Menu
         * then takes the screen back) and runs the chainloader when the recovery service set one. svcExitProcess
         * alone ends the process without that, and the console stayed on the crash screen until a restart. The
         * watchdog ends the process if aptExit hangs (4.5 s; the guard at 8 s). */
        s_deadline_exit = 1;
        s_crash_ms = dl_ms() | 1u;
        s_deadline_ms = (s_crash_ms + 4500u) | 1u;
        ctrdk_crash_end_process(true);
    }
    ctrdk_crash_end_process(false);
}

/* Who ends the process after a crash in recovery mode: the crash screen's wait (START, or the recovery's
 * request), crash_recovery_exit when the crashed thread never got to that wait, or the watchdog's START
 * poll. The first claim wins; the others park, so a chainload in progress is not cut short. */
static volatile int s_exit_claim;
static bool claim_exit(void) { return !__atomic_exchange_n(&s_exit_claim, 1, __ATOMIC_ACQ_REL); }

static void park_forever(void) {
    for (;;) {
        svcSleepThread(1000000000LL);
    }
}

/* Before a normal exit: waits for a running save (the hold, as above), then
 * stops the monitor so it cannot end the process while exit() runs. */
void crash_wd_quiesce(void) {
    for (int i = 0; i < 100 && s_wd_hold; i++) {
        svcSleepThread(10000000LL);
    }
    s_wd_quit = 1;
}

int crash_stop_threads(unsigned timeout_ms) {
    int left = 0;
    s_wd_quit = 1;
    u64 ns = (u64)timeout_ms * 1000000ULL;
    if (s_wd_thread != NULL && threadGetCurrent() != s_wd_thread) {
        if (threadJoin(s_wd_thread, ns) == 0) {
            threadFree(s_wd_thread);
            s_wd_thread = NULL;
        } else {
            left++;
        }
    }
    s_guard_quit = 1;
    if (s_guard_thread != NULL && threadGetCurrent() != s_guard_thread) {
        if (threadJoin(s_guard_thread, ns) == 0) {
            threadFree(s_guard_thread);
            s_guard_thread = NULL;
        } else {
            left++;
        }
    }
    return left;
}

/* Ends the crash screen's wait. With no crash in progress (the updater's relaunch deadline: the app's own exit
 * path did not end the process, e.g. its game thread is stuck behind a hung GPU) there is no wait to end, so
 * this ends the process itself; the same when the crashed thread has not reached the wait (it is stuck in a
 * hook, a file write or the screen): recovery must not depend on it. */
void crash_recovery_exit(bool chainload) {
    s_recovery_exit = chainload ? 2 : 1;
    s_exit_why = chainload ? CRASH_EXIT_RECOVERY_CHAINLOAD : CRASH_EXIT_RECOVERY;
    if (s_in_crash && s_waiting) {
        for (int i = 0; i < 100 && !s_exit_claim; i++) {
            svcSleepThread(10000000LL); /* the wait polls every 16 ms; it may be stuck in aptMainLoop: 1 s */
        }
    }
    if (claim_exit()) {
        crash_exit_process();
    }
}

/* Hands the process to the recovery service (CrashConfig.on_recovery) once; true if it runs. From the crash
 * report, or from the watchdog when the report never got there. Afterwards no crash path ends the process
 * by itself (the guard is disarmed); only START, the recovery's own exit, or a fault of an essential thread. */
static volatile int s_recovery_tried;
static bool try_recovery(void) {
    if (s_cfg.on_recovery != NULL && !__atomic_exchange_n(&s_recovery_tried, 1, __ATOMIC_ACQ_REL)) {
        if (s_cfg.on_recovery(s_report_copy, s_cfg.user)) {
            s_recovery_on = 1;
            crash_guard_disarm();
        }
    }
    return s_recovery_on != 0;
}

static CrashAppInfo s_info;

static const char* or_dash(const char* s) { return s != NULL ? s : "-"; }

static void report_common(void) {
    crash_printf("[CRASH] phase %s, %s %s, frames %lu, uptime %lu ms, build %s", or_dash(s_info.phase),
                 s_info.scene_label != NULL ? s_info.scene_label : "scene", or_dash(s_info.scene),
                 (unsigned long)s_wd_counter, (unsigned long)uptime_ms(), s_info.build != NULL ? s_info.build : "?");
    s64 used = 0;
    svcGetSystemInfo(&used, 0, 1);
    char big[32] = "";
    if (s_info.linear_largest != NULL) {
        snprintf(big, sizeof(big), " (largest block %lu KiB)", (unsigned long)(s_info.linear_largest() / 1024));
    }
    crash_printf("[CRASH] memory: APPLICATION used %lld KiB, linear free %lu KiB%s, VRAM free %lu KiB%s%s", used / 1024,
                 (unsigned long)(linearSpaceFree() / 1024), big, (unsigned long)(vramSpaceFree() / 1024),
                 s_info.memory_note != NULL ? ", " : "", s_info.memory_note != NULL ? s_info.memory_note : "");
    for (int i = 0; i < 4; i++) {
        if (s_info.lines[i] != NULL) {
            crash_printf("[CRASH] %s", s_info.lines[i]);
        }
    }
}

/* ---- The one report path ---- */

typedef struct {
    const char* kind;   /* "data abort", "fatal", "svcBreak", "watchdog", ... */
    char detail[200];   /* the fatal message, the break reason, the watchdog text */
    const char* thread; /* name of the thread that failed, or "other" */
    u32 pc, lr, sp, far, fsr, cpsr;
    int is_exception;
    const u32* regs;    /* r0-r12 for an exception, else NULL */
} CrashInfo;

static volatile int s_in_crash;
static volatile s32 s_crash_tid = -1; /* the thread running the report */
static volatile u32 s_deadline_ms;    /* uptime at which the watchdog ends the process, 0 = none */
static u32 s_chain[CHAIN_MAX];
static int s_nchain;

static int mem_readable(u32 addr) {
    MemInfo mi;
    PageInfo pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) {
        return 0;
    }
    return (mi.perm & MEMPERM_READ) != 0 && mi.state != MEMSTATE_FREE;
}

/* The code-like words on a stack from sp up to its recorded top: candidate
 * return addresses, resolved offline (crash_report.py). Prints them and
 * keeps them for the crash screen. */
static void stack_scan(const StackRec* st, u32 sp) {
    s_nchain = 0;
    if (st == NULL || sp < st->lo || sp >= st->hi) {
        crash_printf("[CRASH] sp %08lx is outside the known stacks, no stack scan", (unsigned long)sp);
        return;
    }
    crash_printf("[CRASH] stack %s: %lu bytes in use", st->name, (unsigned long)(st->hi - sp));
    const u32* p = (const u32*)(sp & ~3u);
    const u32* end = (const u32*)st->hi;
    char line[200];
    int n = snprintf(line, sizeof(line), "[CRASH] stack");
    int found = 0;
    for (int i = 0; p + i < end && i < 4096 && found < 48; i++) {
        if (((u32)(p + i) & 0xFFF) == 0 && !mem_readable((u32)(p + i))) {
            break;
        }
        u32 v = p[i];
        if (v < 0x00100000u || v >= 0x02000000u) {
            continue;
        }
        if (s_nchain < CHAIN_MAX) {
            s_chain[s_nchain++] = v;
        }
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %08lx", (unsigned long)v);
        if (++found % 12 == 0) {
            crash_printf("%s", line);
            n = snprintf(line, sizeof(line), "[CRASH] stack");
        }
    }
    if (found % 12 != 0) {
        crash_printf("%s", line);
    }
}

/* SVC 0x3B, not declared by libctru: (ThreadContext* out, Handle thread).
 * The context is r0-r12, sp, lr, pc, cpsr, then the VFP registers. */
static Result get_thread_context(u32* ctx, Handle thread) {
    register u32 r0 __asm__("r0") = (u32)ctx;
    register u32 r1 __asm__("r1") = thread;
    register u32 r2 __asm__("r2") = 0;
    __asm__ volatile("svc 0x3B" : "+r"(r0), "+r"(r1), "+r"(r2) : : "r3", "r12", "memory", "cc");
    return (Result)r0;
}

/* Registers and the top of the stack of every other registered thread, for
 * a hang. The result of SVC 0x3B is logged; Azahar may refuse it. The stuck
 * thread's context is returned in ctx_out (when got). */
static int dump_threads(int stuck, u32* ctx_out) {
    u32 me = (u32)&me;
    int got_stuck = 0;
    for (int i = 0; i < s_nstacks && i < MAX_THREADS; i++) {
        const StackRec* r = &s_stacks[i];
        if (r->hi == 0 || r->handle == 0 || (me >= r->lo && me <= r->hi)) {
            continue; /* not valid yet, or the thread running this dump */
        }
        if (dl_ms() - s_crash_ms > 2000u) {
            crash_printf("[CRASH] thread dump stopped after 2 s (the report has a deadline)");
            break;
        }
        u32 ctx[64];
        memset(ctx, 0, sizeof(ctx));
        Result res = get_thread_context(ctx, r->handle);
        if (R_FAILED(res)) {
            /* The console's kernel refuses it to a normal process (f8c007f4 for every thread on a New 3DS, 2026-11-30):
             * one line, not one per thread (each line is a card write). */
            crash_printf("[CRASH] thread %s%s: svcGetThreadContext failed (%08lx): no register dump of the threads",
                         r->name, i == stuck ? " (stuck)" : "", (unsigned long)res);
            break;
        }
        if (ctx[15] == 0 && ctx[13] == 0) {
            crash_printf("[CRASH] thread %s%s: svcGetThreadContext returned success but an empty context (not "
                         "implemented here?)", r->name, i == stuck ? " (stuck)" : "");
            continue;
        }
        crash_printf("[CRASH] thread %s%s: pc=%08lx lr=%08lx sp=%08lx cpsr=%08lx", r->name, i == stuck ? " (stuck)" : "",
                     (unsigned long)ctx[15], (unsigned long)ctx[14], (unsigned long)ctx[13], (unsigned long)ctx[16]);
        u32 sp = ctx[13] & ~3u;
        for (int row = 0; row < 4; row++) {
            u32 w[4];
            int ok = 1;
            for (int k = 0; k < 4; k++) {
                u32 a = sp + (u32)(row * 16 + k * 4);
                if (!mem_readable(a)) {
                    ok = 0;
                    break;
                }
                w[k] = *(const u32*)a;
            }
            if (!ok) {
                crash_printf("[CRASH]   %08lx: unreadable", (unsigned long)(sp + (u32)row * 16));
                break;
            }
            crash_printf("[CRASH]   %08lx: %08lx %08lx %08lx %08lx", (unsigned long)(sp + (u32)row * 16),
                         (unsigned long)w[0], (unsigned long)w[1], (unsigned long)w[2], (unsigned long)w[3]);
        }
        if (i == stuck) {
            memcpy(ctx_out, ctx, 17 * sizeof(u32));
            got_stuck = 1;
        }
    }
    return got_stuck;
}

/* The threads' registers from a debugger outside the process (CrashConfig.remote_threads), named by
 * the registered threads' IDs. The stuck thread's pc, lr and sp go to ctx_out (r13-r15). */
static int remote_dump(int stuck, u32* ctx_out) {
    static CrashRemoteThread t[16];
    uint32_t snap = 0;
    STAGE("remote threads");
    int n = s_cfg.remote_threads(t, 16, &snap, s_cfg.user);
    if (n < 0) {
        crash_printf("[CRASH] remote threads: failed (%08lx)", (unsigned long)n);
        return 0;
    }
    crash_printf("[CRASH] remote threads: %d (debugger snapshot snap_%03lu)", n, (unsigned long)snap);
    u32 stuck_id = 0;
    if (stuck >= 0 && stuck < MAX_THREADS && s_stacks[stuck].handle != 0) {
        svcGetThreadId(&stuck_id, s_stacks[stuck].handle);
    }
    int got = 0;
    for (int i = 0; i < n && i < 16; i++) {
        const char* name = "?";
        for (int k = 0; k < s_nstacks && k < MAX_THREADS; k++) {
            u32 id = 0;
            if (s_stacks[k].handle != 0 && R_SUCCEEDED(svcGetThreadId(&id, s_stacks[k].handle)) && id == t[i].tid) {
                name = s_stacks[k].name;
            }
        }
        bool is_stuck = stuck_id != 0 && t[i].tid == stuck_id;
        crash_printf("[CRASH] thread %s%s: tid=%lu pc=%08lx lr=%08lx sp=%08lx (remote)", name, is_stuck ? " (stuck)" : "",
                     (unsigned long)t[i].tid, (unsigned long)t[i].pc, (unsigned long)t[i].lr, (unsigned long)t[i].sp);
        if (is_stuck) {
            ctx_out[13] = t[i].sp;
            ctx_out[14] = t[i].lr;
            ctx_out[15] = t[i].pc;
            got = 1;
        }
    }
    return got;
}

static PrintConsole s_top_con, s_bot_con;

static const char* base_name(const char* path) {
    const char* b = path;
    for (const char* p = path; *p != '\0'; p++) {
        if (*p == '/' || *p == ':') {
            b = p + 1;
        }
    }
    return b;
}

/* The call chain on the bottom screen, written by the CPU (fbtext): no stdio (a crashed thread may hold the
 * stdout lock), no GSP request (a hung GPU can stall GSP). Needs the bottom screen in RGB565, as a libctru
 * console leaves it; false otherwise (crash_screen_draw then uses a console in its bounded thread). */
static volatile int s_bottom_cpu;
static bool bottom_draw_cpu(void) {
    FbText t;
    if (!fbtext_begin(CTRDK_FB_BOTTOM, &t)) {
        return false;
    }
    char line[48];
    fbtext_clear(&t);
    fbtext_line(&t, 0, "call chain (stack scan)", FBTEXT_TITLE);
    int row = 1;
    for (int i = 0; i < s_nchain && row < 29; i += 2, row++) {
        if (i + 1 < s_nchain) {
            snprintf(line, sizeof(line), "%08lx %08lx", (unsigned long)s_chain[i], (unsigned long)s_chain[i + 1]);
        } else {
            snprintf(line, sizeof(line), "%08lx", (unsigned long)s_chain[i]);
        }
        fbtext_line(&t, row, line, FBTEXT_NORMAL);
    }
    if (s_nchain == 0) {
        fbtext_line(&t, row, "(none)", FBTEXT_DIM);
    }
    if (s_info.uptime_text != NULL && t.cols > 0 && t.cols < (int)sizeof(line) && t.rows > 1) {
        /* the last row, right-aligned (the call chain stops at row 28) */
        char up[32];
        up[0] = '\0';
        s_info.uptime_text(up, (int)sizeof(up));
        int n = (int)strlen(up);
        if (n > t.cols) {
            n = t.cols;
        }
        memset(line, ' ', (size_t)t.cols);
        memcpy(line + (t.cols - n), up, (size_t)n);
        line[t.cols] = '\0';
        fbtext_line(&t, t.rows - 1, line, FBTEXT_DIM);
    }
    fbtext_flush(&t);
    return true;
}

/* The top screen: what happened. consoleInit makes it a CPU frame buffer (RGB565, single-buffered; GSP
 * requests, hence the bounded thread), then the text is written by the CPU as on the bottom.
 * gfxInitDefault is a no-op while the app's gfx is up (the app's GPU stack is left as it is: C3D_Fini and
 * gfxExit wait for the GX queue and would hang on a hung GPU). */
static void crash_screen_draw(const CrashInfo* ci, bool recovery) {
    gfxInitDefault();
    gfxSet3D(false);
    consoleInit(GFX_TOP, &s_top_con);
    if (!s_bottom_cpu) {
        consoleInit(GFX_BOTTOM, &s_bot_con); /* the bottom was not a CPU frame buffer: make it one */
        s_bottom_cpu = bottom_draw_cpu();
    }
    FbText t;
    if (fbtext_begin(CTRDK_FB_TOP, &t)) {
        char line[224]; /* the detail can be 199 characters: two rows are shown */
        int r = 0;
        fbtext_clear(&t);
        snprintf(line, sizeof(line), "%s crashed", s_cfg.app_name != NULL ? s_cfg.app_name : "app");
        fbtext_line(&t, r++, line, FBTEXT_ERROR);
        snprintf(line, sizeof(line), "build %s", s_info.build != NULL ? s_info.build : "?");
        fbtext_line(&t, r++, line, FBTEXT_NORMAL);
        r++;
        snprintf(line, sizeof(line), "%s%s%s", ci->kind, ci->detail[0] ? ": " : "", ci->detail);
        fbtext_line(&t, r++, line, FBTEXT_TITLE);
        if (strlen(line) > (size_t)t.cols) {
            fbtext_line(&t, r++, line + t.cols, FBTEXT_TITLE);
        }
        snprintf(line, sizeof(line), "thread %s", ci->thread);
        fbtext_line(&t, r++, line, FBTEXT_NORMAL);
        snprintf(line, sizeof(line), "pc %08lx  lr %08lx", (unsigned long)ci->pc, (unsigned long)ci->lr);
        fbtext_line(&t, r++, line, FBTEXT_NORMAL);
        if (ci->is_exception) {
            snprintf(line, sizeof(line), "far %08lx  fsr %08lx", (unsigned long)ci->far, (unsigned long)ci->fsr);
            fbtext_line(&t, r++, line, FBTEXT_NORMAL);
        }
        if (s_info.scene != NULL) {
            snprintf(line, sizeof(line), "%s %s  frame %lu", s_info.scene_label != NULL ? s_info.scene_label : "scene",
                     s_info.scene, (unsigned long)s_wd_counter);
        } else {
            snprintf(line, sizeof(line), "frame %lu", (unsigned long)s_wd_counter);
        }
        fbtext_line(&t, r++, line, FBTEXT_NORMAL);
        if (s_cfg.report_path != NULL) {
            snprintf(line, sizeof(line), "%s written: %s", base_name(s_cfg.report_path), s_report_ok ? "yes" : "no");
            fbtext_line(&t, r++, line, FBTEXT_NORMAL);
        }
        r++;
        if (recovery) {
            fbtext_line(&t, r++, "recovery: the updater waits for the PC", FBTEXT_ACTIVE);
        }
        fbtext_line(&t, r++, "START: exit", FBTEXT_NORMAL);
        fbtext_flush(&t);
    }
    gfxSwapBuffers(); /* no vblank wait: the system applies the swap at the next vblank */
}

/* The screen is drawn on a thread of its own and waited for at most 2.5 s: the flush and the swap are
 * requests to the GSP service, and a GSP that is stuck behind a hung GPU must not stop the recovery service
 * or the exit. A draw that does not finish is left behind (the process ends later anyway). */
static const CrashInfo* s_draw_ci;
static bool s_draw_recovery;
static volatile int s_draw_done;

static void draw_main(void* arg) {
    (void)arg;
    crash_install_handler();
    crash_screen_draw(s_draw_ci, s_draw_recovery);
    s_draw_done = 1;
}

static bool crash_screen_draw_bounded(const CrashInfo* ci, bool recovery) {
    s_draw_ci = ci;
    s_draw_recovery = recovery;
    s_draw_done = 0;
    Thread t = threadCreate(draw_main, NULL, 16 * 1024, 0x30, 1, false);
    if (t == NULL) {
        t = threadCreate(draw_main, NULL, 16 * 1024, 0x30, 0, false);
    }
    if (t == NULL) {
        crash_screen_draw(ci, recovery);
        return true;
    }
    for (int i = 0; i < 250 && !s_draw_done; i++) {
        svcSleepThread(10000000LL);
    }
    return s_draw_done != 0;
}

/* The recovery wait is bounded: after rec_s seconds with no running request (CrashConfig.recovery_busy) it is over.
 * A busy request restarts the clock. start is a tick, advanced here. */
static bool recovery_wait_over(u64 start_tick, int rec_s) {
    static u64 s_rec_base;
    if (s_rec_base < start_tick) {
        s_rec_base = start_tick;
    }
    if ((s_cfg.recovery_busy != NULL && s_cfg.recovery_busy(s_cfg.user)) || crash_away()) {
        s_rec_base = svcGetSystemTick(); /* a running request, or the HOME Menu or sleep: the clock restarts */
        return false;
    }
    return svcGetSystemTick() - s_rec_base > (u64)rec_s * SYSCLOCK_ARM11;
}

/* Until START, the timeout (recovery: recovery_wait_seconds) or crash_recovery_exit(). A fixed 16 ms sleep, not
 * gspWaitForVBlank (one waiter per vblank event, shared with the app) and, after a hang, not aptMainLoop
 * (citro3d's suspend hook would wait for the GX queue: HOME is ignored then). */
static void crash_screen_wait(bool recovery, bool apt, bool hang) {
    int wait_s = s_cfg.screen_wait_seconds == 0 ? 300 : s_cfg.screen_wait_seconds;
    if (hang) {
        wait_s = s_cfg.hang_wait_seconds == 0 ? 30 : s_cfg.hang_wait_seconds;
    }
    int rec_s = s_cfg.recovery_wait_seconds > 0 ? s_cfg.recovery_wait_seconds : 600;
    u64 start = svcGetSystemTick();
    s_waiting = 1;
    for (;;) {
        if (wait_s < 0 && !recovery) {
            break; /* no wait asked for: the exit follows at once */
        }
        if (apt && !aptMainLoop()) {
            break;
        }
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }
        if (recovery) {
            if (s_recovery_exit != 0) {
                break;
            }
            if (recovery_wait_over(start, rec_s)) {
                s_exit_why = CRASH_EXIT_RECOVERY_TIMEOUT;
                break;
            }
        } else if (crash_away()) {
            start = svcGetSystemTick(); /* HOME Menu or sleep: the wait for START does not run down */
        } else if (svcGetSystemTick() - start > (u64)wait_s * SYSCLOCK_ARM11) {
            break;
        }
        svcSleepThread(16666667LL);
    }
    if (!claim_exit()) {
        park_forever(); /* another thread (recovery, the watchdog) is ending the process */
    }
    s_deadline_exit = 1;
    s_deadline_ms = (dl_ms() + 4500u) | 1u; /* the exit below must not hang the console */
}

/* Test aid (CrashConfig.screen_dump): what is in the frame buffers, as PPM files. */
static void dump_screen(const char* prefix, gfxScreen_t scr, const char* name) {
    u16 w, h;
    const u16* fb = (const u16*)gfxGetFramebuffer(scr, GFX_LEFT, &w, &h); /* w = 240 (screen height), h = screen width */
    char path[160];
    snprintf(path, sizeof(path), "%s_%s.ppm", prefix, name);
    FILE* f = fb != NULL ? fopen(path, "wb") : NULL;
    if (f == NULL) {
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", (unsigned)h, (unsigned)w);
    for (unsigned y = 0; y < w; y++) {
        for (unsigned x = 0; x < h; x++) {
            u16 px = fb[(size_t)x * w + (w - 1 - y)];
            fputc((px >> 11) << 3, f);
            fputc(((px >> 5) & 63) << 2, f);
            fputc((px & 31) << 3, f);
        }
    }
    fclose(f);
}

/* The exit reason of the hang report that runs (0 = a crash). */
static int hang_why(void) {
    switch (s_hang_kind) {
    case 1: return CRASH_EXIT_HANG;
    case 2: return CRASH_EXIT_HANG_SLOW;
    case 3: return CRASH_EXIT_HANG_BOOT;
    case 4: return CRASH_EXIT_APP_HANG + s_hang_health.code;
    default: return CRASH_EXIT_HANG;
    }
}

static void crash_report(CrashInfo* ci, int thread_dump_stuck) {
    s32 tid = -1;
    svcGetThreadId((u32*)&tid, CUR_THREAD_HANDLE);
    if (__atomic_exchange_n(&s_in_crash, 1, __ATOMIC_ACQ_REL)) {
        if (s_recovery_on && thread_essential((u32)tid)) {
            /* the recovery service itself died: nobody serves the PC any more; end the process so the HOME
             * Menu (or a supervisor) can start it again */
            static const char m[] = "[CRASH] the recovery thread faulted, ending the process\n";
            svcOutputDebugString(m, (int)sizeof(m) - 1);
            crash_exit_process();
        }
        if (tid == s_crash_tid && !s_recovery_on) {
            crash_exit_process(); /* the report itself faulted */
        }
        /* Another thread's fault, or the report's own while recovery runs: park it, the recovery server and
         * the crash screen stay. */
        park_forever();
    }
    s_crash_tid = tid;
    s_crash_ms = dl_ms() | 1u;
    s_deadline_exit = 0;
    s_deadline_ms = (s_crash_ms + 5000u) | 1u;
    crash_guard_arm("crash report", 15000);
    STAGE("report");
    s_report_len = 0;
    s_report_copy[0] = '\0';
    /* Recovery first: the updater server is a thread of its own, and nothing it needs is in the slow steps
     * below (card writes, the thread dump, the hooks, the screen). It gets the report buffer, which fills as
     * the report goes on. From here a missed deadline or a stuck step no longer ends the process. */
    STAGE("recovery");
    try_recovery();
    STAGE("report");
    memset(&s_info, 0, sizeof(s_info));
    if (s_cfg.app_info != NULL) {
        s_cfg.app_info(&s_info, s_cfg.user);
    }
    if (ci->is_exception) {
        crash_printf("\n[CRASH] v%d %s thread=%s pc=%08lx lr=%08lx sp=%08lx far=%08lx fsr=%08lx cpsr=%08lx",
                     CRASH_REPORT_VERSION, ci->kind, ci->thread, (unsigned long)ci->pc, (unsigned long)ci->lr,
                     (unsigned long)ci->sp, (unsigned long)ci->far, (unsigned long)ci->fsr, (unsigned long)ci->cpsr);
        for (int i = 0; i < 13; i += 4) {
            char line[160];
            int n = snprintf(line, sizeof(line), "[CRASH]");
            for (int j = i; j < i + 4 && j < 13; j++) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " r%d=%08lx", j, (unsigned long)ci->regs[j]);
            }
            crash_printf("%s", line);
        }
    } else {
        crash_printf("\n[CRASH] v%d %s: %s (thread=%s pc=%08lx lr=%08lx sp=%08lx)", CRASH_REPORT_VERSION, ci->kind,
                     ci->detail, ci->thread, (unsigned long)ci->pc, (unsigned long)ci->lr, (unsigned long)ci->sp);
    }
    report_common();
    if (ci->sp != 0) { /* the watchdog has no registers of its own to scan */
        stack_scan(stack_of(ci->sp), ci->sp);
    }
    if (thread_dump_stuck) {
        STAGE("thread dump");
        u32 ctx[17];
        int stuck = s_frame_thread;
        if (stuck >= 0 && stuck < MAX_THREADS) {
            crash_printf("[CRASH] the watchdog thinks %s is stuck (it makes the frame progress calls)",
                         s_stacks[stuck].name);
        } else {
            crash_printf("[CRASH] the watchdog does not know which thread is stuck");
        }
        int got = dump_threads(stuck, ctx);
        if (!got && s_cfg.remote_threads != NULL) {
            got = remote_dump(stuck, ctx);
        }
        if (got) {
            ci->pc = ctx[15];
            ci->lr = ctx[14];
            ci->sp = ctx[13];
            ci->thread = s_stacks[stuck].name;
            stack_scan(stack_of(ci->sp), ci->sp);
        }
    }
    /* One sync of the report file, then the hooks (the GPU and the console let go), then the screen: the
     * bottom by the CPU at once, the top on a thread of its own, waited for at most 2.5 s. Without recovery
     * the 5 s deadline covers everything up to the screen and the guard thread ends the process at 15 s if
     * even that did not do it; with recovery a missed deadline only hands START to the watchdog thread. */
    /* DUMP: the dump directory (CrashConfig.dump_dir): the CPU files, the thread table and the app's providers. Before the
     * screen, so a missed deadline still leaves the files. */
    if (s_cfg.dump_dir != NULL && s_cfg.dump_full_on_fault) {
        CtrdkDumpCpu fc;
        memset(&fc, 0, sizeof(fc));
        fc.kind = ci->kind;
        fc.thread = ci->thread;
        fc.pc = ci->pc;
        fc.lr = ci->lr;
        fc.sp = ci->sp;
        fc.far = ci->far;
        fc.fsr = ci->fsr;
        fc.cpsr = ci->cpsr;
        fc.regs = ci->regs;
        fc.linear_free = s_info.linear_largest != NULL ? s_info.linear_largest() : 0;
        ctrdk_dump_full(s_cfg.dump_dir, &fc);
        crash_printf("[CRASH] full dump written: %s", s_cfg.dump_dir);
    } else if (s_cfg.dump_dir != NULL && ctrdk_dump_begin(s_cfg.dump_dir)) {
        CtrdkDumpCpu dc;
        memset(&dc, 0, sizeof(dc));
        dc.kind = ci->kind;
        dc.thread = ci->thread;
        dc.pc = ci->pc;
        dc.lr = ci->lr;
        dc.sp = ci->sp;
        dc.far = ci->far;
        dc.fsr = ci->fsr;
        dc.cpsr = ci->cpsr;
        dc.regs = ci->regs;
        dc.linear_free = s_info.linear_largest != NULL ? s_info.linear_largest() : 0;
        ctrdk_dump_gpu_part(); /* lists and queue (only with a GPU queue set); the registers are read at the end */
        ctrdk_dump_cpu(&dc);
        char tl[1536];
        int tn = 0;
        for (int i = 0; i < s_nstacks && i < MAX_THREADS; i++) {
            s32 prio = -1;
            if (s_stacks[i].handle != 0) svcGetThreadPriority(&prio, s_stacks[i].handle); /* the duplicated thread handle */
            int w = snprintf(tl + tn, sizeof(tl) - (size_t)tn, "%s stack %08lx %08lx prio %ld\n", s_stacks[i].name,
                             (unsigned long)s_stacks[i].lo, (unsigned long)s_stacks[i].hi, (long)prio);
            if (w <= 0 || tn + w >= (int)sizeof(tl)) break;
            tn += w;
        }
        ctrdk_dump_file("threads.txt", tl, (uint32_t)tn);
        ctrdk_dump_maps();
        ctrdk_dump_sys();
        ctrdk_dump_providers();
        ctrdk_dump_gpu_regs(); /* last: the GSP read can block while the GPU is stuck */
        ctrdk_dump_end();
        crash_printf("[CRASH] dump written: %s", s_cfg.dump_dir);
    }
    bool apt = !thread_dump_stuck;
    bool recovery = s_recovery_on != 0;
    if (s_cfg.on_recovery != NULL) {
        crash_printf(recovery ? "[CRASH] recovery mode: the updater server stays up until a restart, push or launch"
                              : "[CRASH] recovery refused (the updater is not running)");
    }
    STAGE("report sync");
    report_sync();
    STAGE("screen hooks");
    run_hooks(CRASH_STAGE_SCREEN);
    if (recovery) {
        STAGE("audio hooks");
        run_hooks(CRASH_STAGE_REPORT_END);
    }
    /* "drawn" is logged only after the draw and the swap returned. */
    STAGE("screen");
    crash_printf("[CRASH] drawing the crash screen (CPU, frame buffers)");
    s_bottom_cpu = bottom_draw_cpu();
    bool drawn = crash_screen_draw_bounded(ci, recovery);
    s_deadline_ms = 0; /* the screen is up (or given up): the watchdog stops timing the report */
    crash_guard_disarm();
    crash_printf(drawn ? "[CRASH] crash screen drawn" : "[CRASH] crash screen did not finish in 2.5 s, going on without it");
    report_sync();
    if (drawn && s_cfg.screen_dump != NULL) {
        dump_screen(s_cfg.screen_dump, GFX_TOP, "top");
        /* the bottom is double-buffered and the draw ended with a swap: swap back to read what was drawn, then forward */
        gfxSwapBuffers();
        dump_screen(s_cfg.screen_dump, GFX_BOTTOM, "bottom");
        gfxSwapBuffers();
    }
    STAGE("waiting");
    crash_screen_wait(recovery, apt, thread_dump_stuck != 0);
    if (thread_dump_stuck && (s_exit_why == CRASH_EXIT_CRASH || s_exit_why == CRASH_EXIT_RECOVERY_TIMEOUT)) {
        s_exit_why = hang_why();
    }
    crash_printf("[CRASH] exiting the process");
    STAGE("exit hooks");
    run_hooks(CRASH_STAGE_REPORT_END);
    crash_exit_process();
}

static void crash_handler(ERRF_ExceptionInfo* excep, CpuRegisters* regs) {
    static const char* const names[] = {"prefetch abort", "data abort", "undefined instruction", "VFP"};
    const StackRec* st = stack_of(regs->sp);
    CrashInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.kind = excep->type < 4 ? names[excep->type] : "exception";
    ci.thread = st ? st->name : "other";
    ci.pc = regs->pc;
    ci.lr = regs->lr;
    ci.sp = regs->sp;
    ci.far = excep->far;
    ci.fsr = excep->fsr;
    ci.cpsr = regs->cpsr;
    ci.is_exception = 1;
    ci.regs = regs->r;
    crash_report(&ci, 0);
}

void crash_install_handler(void) {
    threadOnException(crash_handler, s_handler_stack + HANDLER_STACK_BYTES, WRITE_DATA_TO_HANDLER_STACK);
}

static const char* thread_name_of(u32 sp) {
    const StackRec* st = stack_of(sp);
    return st ? st->name : "other";
}

void crash_vfatal_at(uint32_t pc, uint32_t sp, const char* fmt, va_list ap) {
    CrashInfo ci;
    memset(&ci, 0, sizeof(ci));
    vsnprintf(ci.detail, sizeof(ci.detail), fmt, ap);
    ci.kind = "fatal";
    ci.sp = sp;
    ci.thread = thread_name_of(ci.sp);
    ci.pc = pc;
    crash_report(&ci, 0);
    for (;;) {
    }
}

void crash_fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    crash_vfatal_at((u32)__builtin_return_address(0), (u32)__builtin_frame_address(0), fmt, ap);
}

/* Every svcBreak once the linker wraps it (-Wl,--wrap=svcBreak): libctru
 * and citro3d call it on a panic. The real one leaves the console stuck, so
 * it is called only when the app turned the capture off. */
extern void __real_svcBreak(UserBreakType reason) __attribute__((weak));
void __wrap_svcBreak(UserBreakType reason) __attribute__((noreturn));
void __wrap_svcBreak(UserBreakType reason) {
    static const char* const names[] = {"PANIC", "ASSERT", "USER", "LOADRO", "UNLOADRO"};
    if (!s_cfg.wrap_svcbreak && __real_svcBreak != NULL) {
        __real_svcBreak(reason);
    }
    CrashInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.kind = "svcBreak";
    snprintf(ci.detail, sizeof(ci.detail), "reason %d (%s)", (int)reason, (unsigned)reason < 5 ? names[reason] : "?");
    ci.sp = (u32)__builtin_frame_address(0);
    ci.thread = thread_name_of(ci.sp);
    ci.pc = (u32)__builtin_return_address(0);
    ci.lr = ci.pc;
    crash_report(&ci, 0);
    for (;;) {
    }
}

/* The watchdog thread runs the report in a thread of its own: the report may
 * be the thing that hangs, and the watchdog must still be able to end the
 * process. */
static int s_wd_stalled_s;
static void hang_report_main(void* arg) {
    (void)arg;
    crash_install_handler();
    CrashInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.kind = "watchdog";
    switch (s_hang_kind) {
    case 2: snprintf(ci.detail, sizeof(ci.detail), "only %d frames in %d s (limit %d)", s_slow_frames, s_slow_secs, s_cfg.slow_min_frames); break;
    case 3: snprintf(ci.detail, sizeof(ci.detail), "no frame in the first %d s", s_wd_stalled_s); break;
    case 4: snprintf(ci.detail, sizeof(ci.detail), "health check %d: %s", s_hang_health.code, s_hang_health.detail); break;
    default: snprintf(ci.detail, sizeof(ci.detail), "no frame for %d s", s_wd_stalled_s); break;
    }
    int ft = s_frame_thread;
    ci.thread = (ft >= 0 && ft < MAX_THREADS) ? s_stacks[ft].name : "?";
    crash_report(&ci, 1);
}

static void watchdog_main(void* arg) {
    (void)arg;
    ctrdk_thread_name_self_opt("watchdog");
    u32 last = s_wd_counter;
    u32 last_alive = s_wd_alive;
    int stalled = 0;
    u64 prev = svcGetSystemTick();
    u64 takeover_t0 = 0;
    int boot_stalled = 0, slow_secs = 0;
    u32 slow_base = last;
    for (;;) {
        svcSleepThread(s_crash_ms ? 100000000LL : 1000000000LL);
        u64 nowt = svcGetSystemTick();
        u32 gap_ms = (u32)((nowt - prev) / (SYSCLOCK_ARM11 / 1000u));
        prev = nowt;
        if (s_wd_quit) {
            return;
        }
        if (s_exit_mode) {
            continue; /* the app's exit controller owns the exit: no recovery attempt, no report, no second exit */
        }
        if (s_wd_takeover) {
            /* Recovery mode with a crashed thread that never reached its wait: START still ends the process. */
            hidScanInput();
            if (takeover_t0 == 0) {
                takeover_t0 = svcGetSystemTick();
            }
            int rec_s = s_cfg.recovery_wait_seconds > 0 ? s_cfg.recovery_wait_seconds : 600;
            if (recovery_wait_over(takeover_t0, rec_s) && claim_exit()) {
                static const char m[] = "[CRASH] watchdog: recovery mode waited long enough, ending the process\n";
                svcOutputDebugString(m, (int)sizeof(m) - 1);
                s_deadline_exit = 1;
                s_deadline_ms = (dl_ms() + 4500u) | 1u;
                s_exit_why = s_hang_kind != 0 ? hang_why() : CRASH_EXIT_RECOVERY_TIMEOUT;
                crash_exit_process();
            }
            if ((hidKeysDown() & KEY_START) && claim_exit()) {
                static const char m[] = "[CRASH] watchdog: START in recovery mode, ending the process\n";
                svcOutputDebugString(m, (int)sizeof(m) - 1);
                s_deadline_exit = 1;
                s_deadline_ms = (dl_ms() + 4500u) | 1u;
                s_exit_why = CRASH_EXIT_START;
                crash_exit_process();
            }
        }
        u32 started = s_crash_ms;
        if (started) {
            u32 dl = s_deadline_ms;
            if (dl && (s32)(dl_ms() - dl) >= 0 && !s_deadline_exit && try_recovery()) {
                /* The report missed its deadline, but the updater's recovery server runs on its own thread:
                 * keep the process. The crashed thread stays where it is; START is polled here. (A report
                 * thread that never even got to the hand-over is handed over from here.) */
                s_deadline_ms = 0;
                s_wd_takeover = 1;
                char m[160];
                int n = snprintf(m, sizeof(m), "[CRASH] watchdog: the crash handler did not finish in time (stage %s); "
                                 "recovery keeps the process\n", s_stage);
                n = n < (int)sizeof(m) ? n : (int)sizeof(m) - 1;
                svcOutputDebugString(m, n);
                report_copy_add(m, n); /* no card write here: the card may be what the crashed thread waits for */
                continue;
            }
            if (dl && (s32)(dl_ms() - dl) >= 0) {
                /* The stage first, to the debugger only (no I/O that could hang); the guard thread ends the
                 * process 2.5 s later if this exit path hangs too. */
                char m[160];
                int n = snprintf(m, sizeof(m), "[CRASH] watchdog: the crash handler did not finish in time (stage %s), ending the process\n",
                                 s_stage);
                n = n < (int)sizeof(m) ? n : (int)sizeof(m) - 1;
                svcOutputDebugString(m, n);
                crash_guard_arm("watchdog deadline", 2500);
                emit_line(m, n);
                s_exit_why = CRASH_EXIT_WATCHDOG;
                crash_exit_process();
            }
            continue;
        }
        u32 now = s_wd_counter;
        u32 alive = s_wd_alive;
        /* The monitor woke much later than it slept: the process was suspended (Rosalina menu, HOME
         * Menu, sleep), not hung. Start timing again. */
        if (gap_ms > 3500u) {
            log_msg(1, "watchdog: gap %lu ms, treated as suspend", (unsigned long)gap_ms);
            last = now;
            last_alive = alive;
            stalled = 0;
            continue;
        }
        /* Not armed before the first frame (the boot check below covers that); a suspended app (HOME Menu,
         * sleep) and a hold (saving) are not hangs. */
        const int exempt = s_cfg.watchdog_seconds <= 0 || s_wd_hold || crash_away();
        if (exempt) {
            slow_secs = 0;
            slow_base = now;
            boot_stalled = 0;
        }
        int hang = 0;
        if (!exempt && now == 0) {
            /* No frame since start: a hang before the first frame. Generous (loads are held, but not all of them). */
            if (s_cfg.boot_limit_seconds > 0 && ++boot_stalled >= s_cfg.boot_limit_seconds) {
                s_hang_kind = 3;
                s_wd_stalled_s = boot_stalled;
                hang = 1;
            }
        } else if (!exempt) {
            /* Too few frames over a long window is a hang too (progress watchdog), though frames still move. */
            if (s_cfg.slow_window_seconds > 0 && ++slow_secs >= s_cfg.slow_window_seconds) {
                u32 got = now - slow_base;
                slow_secs = 0;
                slow_base = now;
                if ((int)got < s_cfg.slow_min_frames) {
                    s_hang_kind = 2;
                    s_slow_frames = (int)got;
                    s_slow_secs = s_cfg.slow_window_seconds;
                    hang = 1;
                }
            }
        }
        if (!hang && !exempt && s_cfg.health != NULL) {
            CrashHealth h;
            memset(&h, 0, sizeof(h));
            if (s_cfg.health(&h, s_cfg.user) != 0 && h.code > 0) {
                s_hang_health = h;
                s_hang_kind = 4;
                s_report_noio = h.no_io != 0;
                hang = 1;
            }
        }
        if (hang) {
            last = now;
            last_alive = alive;
            stalled = 0;
            goto start_report;
        }
        if (exempt || now == 0 || now != last) {
            last = now;
            last_alive = alive;
            stalled = 0;
            continue;
        }
        /* No frame, and no other thread ran either: the process is suspended from outside or the GPU
         * wait is dead. Give that six times as long; a game hang with a running vblank thread keeps the
         * normal limit. */
        int limit = s_cfg.watchdog_seconds;
        if (alive == last_alive) {
            limit *= 6;
            if (stalled == 0 || stalled == s_cfg.watchdog_seconds) {
                log_msg(1, "watchdog: no frame and no vblank tick for %d s, limit %d s (suspended from outside?)",
                        stalled + 1, limit);
            }
        }
        last_alive = alive;
        if (++stalled < limit) {
            continue;
        }
        s_hang_kind = 1;
        s_wd_stalled_s = stalled;
    start_report:
        s_crash_ms = dl_ms() | 1u; /* the report below is timed from here */
        s_deadline_ms = (s_crash_ms + 5000u) | 1u;
        /* Above the app's worker priorities (0x30 and below): a core-1 thread that spins must not starve the
         * report (on the console the old 0x3F report took over 5 s for a dozen lines and was ended). */
        Thread t = threadCreate(hang_report_main, NULL, 16 * 1024, HANG_REPORT_PRIO, 1, false);
        if (t == NULL) {
            t = threadCreate(hang_report_main, NULL, 16 * 1024, HANG_REPORT_PRIO, 0, false);
        }
        if (t == NULL) {
            if (try_recovery()) {
                s_deadline_ms = 0;
                s_wd_takeover = 1;
                continue;
            }
            s_exit_why = CRASH_EXIT_WATCHDOG;
            crash_exit_process();
        }
    }
}

/* ---- Self tests ---- */

static void selftest(void) {
    ERRF_ExceptionInfo e;
    CpuRegisters r;
    memset(&e, 0, sizeof(e));
    memset(&r, 0, sizeof(r));
    e.type = ERRF_EXCEPTION_DATA_ABORT;
    e.fsr = 0x805;
    e.far = 4;
    for (int i = 0; i < 13; i++) {
        r.r[i] = 0x1000u + (u32)i;
    }
    r.sp = (u32)(uintptr_t)&e;
    r.lr = (u32)(uintptr_t)__builtin_return_address(0);
    r.pc = (u32)(uintptr_t)&selftest;
    r.cpsr = 0x60000010u;
    crash_handler(&e, &r);
}

__attribute__((noinline)) static void crashtest_segv(void) {
    volatile u32* volatile target = (volatile u32*)0;
    *target = 1;
}
__attribute__((noinline)) static void crashtest_fatal(void) { crash_fatal("crashtest fatal"); }
__attribute__((noinline)) static void crashtest_break(void) {
    svcBreak(USERBREAK_PANIC);
    __asm__ volatile("" ::: "memory"); /* no tail call: the return address stays in this function */
}
__attribute__((noinline)) static void crashtest_hang(void) {
    for (;;) {
        __asm__ volatile("" ::: "memory");
    }
}

void crash_test(const char* kind) {
    if (kind == NULL) {
        return;
    }
    if (strcmp(kind, "segv") == 0) {
        crashtest_segv();
    } else if (strcmp(kind, "fatal") == 0 || strcmp(kind, "boot-fatal") == 0) {
        crashtest_fatal();
    } else if (strcmp(kind, "break") == 0) {
        crashtest_break();
    } else if (strcmp(kind, "hang") == 0) {
        crashtest_hang();
    } else if (strcmp(kind, "self") == 0) {
        selftest();
    } else if (strcmp(kind, "null") == 0) {
        volatile u32* volatile target = (volatile u32*)s_cfg.test_addr;
        *target = 1;
    } else if (strcmp(kind, "undef") == 0) {
        __builtin_trap();
    }
}

static char s_test[16];

static void crashtest_frame(void) {
    int frame = s_cfg.test_frame != 0 ? s_cfg.test_frame : 60;
    if (s_test[0] == '\0' || (int)s_wd_counter != frame) {
        return;
    }
    static const char* const kinds[] = {"segv", "fatal", "break", "hang"};
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (strcmp(s_test, kinds[i]) == 0) {
            log_msg(1, "crashtest=%s at frame %lu", s_test, (unsigned long)s_wd_counter);
            crash_test(s_test);
            return;
        }
    }
}

/* ---- Setup ---- */

void crash_setup(const CrashConfig* cfg) {
    if (cfg != NULL) {
        s_cfg = *cfg;
    }
    s_boot_tick = s_cfg.boot_tick != 0 ? s_cfg.boot_tick : svcGetSystemTick();
    s_test[0] = '\0';
    if (s_cfg.test != NULL) {
        strncpy(s_test, s_cfg.test, sizeof(s_test) - 1);
        s_test[sizeof(s_test) - 1] = '\0';
    }
    s_cfg.test = s_test;
    crash_install_handler();
}

/* A closed lid stops the game's frames (no vblank) while the watchdog thread keeps running: on the console
 * (2026-11-30) a 60 s sleep was reported as a hang and the process ended. */
static aptHookCookie s_apt_cookie;
static void apt_hook(APT_HookType type, void* param) {
    (void)param;
    if (type == APTHOOK_ONSLEEP) {
        s_apt_sleep = 1;
    } else if (type == APTHOOK_ONWAKEUP) {
        s_apt_sleep = 0;
    }
}

void crash_start(void) {
    static bool hooked;
    if (!hooked) {
        hooked = true;
        aptHook(&s_apt_cookie, apt_hook, NULL);
    }
    if (s_wd_thread == NULL) {
        /* 16 KiB: after a missed deadline this thread runs the exit hooks, the log and aptExit itself (the frames
         * of one log line are 2 KiB: watchdog_main, log_msg, the app's log function, vsnprintf) */
        s_wd_thread = threadCreate(watchdog_main, NULL, WD_STACK_BYTES, 0x3F, 1, false);
        if (s_wd_thread == NULL) {
            s_wd_thread = threadCreate(watchdog_main, NULL, WD_STACK_BYTES, 0x3F, 0, false);
        }
    }
    if (s_guard_thread == NULL) {
        s_guard_thread = threadCreate(guard_main, NULL, 16 * 1024, 0x1A, 1, false);
        if (s_guard_thread == NULL) {
            s_guard_thread = threadCreate(guard_main, NULL, 16 * 1024, 0x1A, 0, false);
        }
    }
    log_msg(2, "watchdog: %d s, monitor thread %s, guard thread %s", s_cfg.watchdog_seconds,
            s_wd_thread ? "started" : "NOT STARTED", s_guard_thread ? "started" : "NOT STARTED");
    if (s_test[0] != '\0') {
        log_msg(1, "crashtest=%s", s_test);
        if (strcmp(s_test, "self") == 0 || strcmp(s_test, "null") == 0 || strcmp(s_test, "undef") == 0 ||
            strcmp(s_test, "boot-fatal") == 0) {
            crash_test(s_test);
        }
    }
}

void crash_init(const CrashConfig* cfg) {
    crash_setup(cfg);
    crash_start();
}
