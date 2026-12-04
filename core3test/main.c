/* core3test: standalone test CIA for ARM11 core 3 and the MPCore watchdog.
 * Not a game: it holds no game assets. See docs/CORE3_TESTS.md.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * Reads sdmc:/3ds/core3test/tests.txt (test ids, separated by spaces, commas or
 * lines; default S7.0 S7.1 S7.2 S7.3), runs the listed tests in order of risk,
 * and appends every result line to sdmc:/3ds/core3test/log.txt with fsync after
 * each line, so a crash or reset leaves the log. Ends back in HOME.
 *
 *   S7.0  read only: processes and threads per core, APT limit, own affinity
 *   S7.1  svcCreateThread on core 3 from this process (expected 0xD9001BEA)
 *   S7.2  thread on core 2, then move to core 3 by affinity / ideal processor
 *   S7.3  read only dump of the MPCore private timer and watchdog (svcBackdoor)
 *   MP.W  DESTRUCTIVE, never in the default list: arm the MPCore watchdog in
 *         watchdog mode with a long timeout and never service it. May reset
 *         the console. Runs only with the exact line "MP.W=YES" in tests.txt.
 */
#include <3ds.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "build_stamp.h"

#define DIR "sdmc:/3ds/core3test"
#define LOGPATH DIR "/log.txt"
#define CFGPATH DIR "/tests.txt"
#define DEFAULT_TESTS "S7.0 S7.1 S7.2 S7.3"

/* kernel VA of the MPCore private region (Luma k11 extension, types.h MPCORE_REGS_BASE) */
#define MPCORE_VA 0x97E00000u

static FILE* s_log;

static void logf_(const char* fmt, ...) {
    char line[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (s_log != NULL) {
        fputs(line, s_log);
        fputc('\n', s_log);
        fflush(s_log);
        fsync(fileno(s_log));
    }
    svcOutputDebugString(line, strlen(line));
    printf("%.39s\n", line); /* bottom screen is 40 columns; the log has the full line */
    gfxFlushBuffers();
    gfxSwapBuffers();
}

#define RC(r) ((unsigned long)(r))

/* ---- worker threads (raw SVC threads: no libc, no TLS inside) ---- */

typedef struct {
    volatile u32 stop;
    volatile u32 count;      /* loop iterations (counter loop) */
    volatile u32 seen;       /* bit mask of svcGetProcessorID values seen */
    volatile s32 start_core; /* svcGetProcessorID at entry */
    volatile u32 busy;       /* 1: count loop, 0: idle, run jobs */
    volatile u32 job_req;    /* 1: main asks, worker clears */
    s32 (*volatile job)(void);
    volatile s32 job_rc;
    volatile u32 job_core; /* svcGetProcessorID right before the job */
} Worker;

typedef struct {
    Handle h;
    u32* stack;
    Worker* w;
} Thr;

static void __attribute__((noreturn)) worker_main(void* arg) {
    Worker* w = (Worker*)arg;
    w->start_core = svcGetProcessorID();
    while (!w->stop) {
        w->seen |= 1u << (svcGetProcessorID() & 31);
        if (w->job_req) {
            w->job_core = svcGetProcessorID();
            w->job_rc = svcBackdoor(w->job);
            w->job_req = 0;
        } else if (w->busy) {
            w->count++;
        } else {
            svcSleepThread(1000000);
        }
    }
    svcExitThread();
    for (;;) {
    }
}

#define STACK_BYTES 0x4000

static Result thr_start(Thr* t, Worker* w, int core) {
    t->stack = memalign(8, STACK_BYTES);
    t->w = w;
    t->h = 0;
    if (t->stack == NULL) {
        return -1;
    }
    return svcCreateThread(&t->h, worker_main, (u32)(uintptr_t)w, t->stack + STACK_BYTES / 4, 0x3F, core);
}

/* Returns true when the thread ended and everything was freed. On a join timeout the thread may still run:
 * clear the job, then LEAK the stack, the handle and (by the caller) the Worker so it never touches freed memory. */
static bool thr_stop(Thr* t) {
    if (t->h != 0) {
        t->w->stop = 1;
        Result r = svcWaitSynchronization(t->h, 2000000000LL);
        if (R_FAILED(r)) {
            t->w->job = NULL;
            t->w->job_req = 0;
            t->h = 0;
            t->stack = NULL;
            return false;
        }
        svcCloseHandle(t->h);
        t->h = 0;
    }
    free(t->stack);
    t->stack = NULL;
    return true;
}

static void sleep_ms(int ms) { svcSleepThread((s64)ms * 1000000LL); }

/* Try to put the worker on core 3 by affinity and ideal processor. Logs each result. */
static bool move_to_core3(Thr* t, const char* tag) {
    s32 ideal = -1;
    Result r = svcGetThreadIdealProcessor(&ideal, t->h);
    logf_("%s get ideal before: rc %08lX ideal %ld", tag, RC(r), (long)ideal);
    u8 m[8] = {0};
    r = svcGetThreadAffinityMask(m, t->h, 4);
    logf_("%s get affinity before: rc %08lX bytes %02X %02X %02X %02X", tag, RC(r), m[0], m[1], m[2], m[3]);

    u8 bits[8] = {0x08, 0, 0, 0};
    r = svcSetThreadAffinityMask(t->h, bits, 4);
    logf_("%s SetThreadAffinityMask(bitmask 0x08, count 4): rc %08lX", tag, RC(r));
    u8 arr[8] = {0, 0, 0, 1};
    r = svcSetThreadAffinityMask(t->h, arr, 4);
    logf_("%s SetThreadAffinityMask(byte array 0,0,0,1, count 4): rc %08lX", tag, RC(r));
    r = svcSetThreadIdealProcessor(t->h, 3);
    logf_("%s SetThreadIdealProcessor(3): rc %08lX", tag, RC(r));

    ideal = -1;
    r = svcGetThreadIdealProcessor(&ideal, t->h);
    logf_("%s get ideal after: rc %08lX ideal %ld", tag, RC(r), (long)ideal);
    memset(m, 0, sizeof(m));
    r = svcGetThreadAffinityMask(m, t->h, 4);
    logf_("%s get affinity after: rc %08lX bytes %02X %02X %02X %02X", tag, RC(r), m[0], m[1], m[2], m[3]);

    /* did it really move? the worker records every core it runs on */
    t->w->seen = 0;
    sleep_ms(300);
    u32 seen = t->w->seen;
    logf_("%s cores seen after move (mask): 0x%lX -> %s", tag, (unsigned long)seen,
          (seen & 8) ? "RAN ON CORE 3" : "never on core 3");
    return (seen & 8) != 0;
}

/* ---- S7.0 ---- */

static const char* cname(int c) {
    static const char* n[] = {"core0", "core1", "core2", "core3"};
    return (c >= 0 && c < 4) ? n[c] : "core?";
}

static void thread_info(Handle proc, u32 pid, u32 tid, int per_core[4], u32 core_pids[4][16], int core_np[4]) {
    Handle th = 0;
    Result r = svcOpenThread(&th, proc, tid);
    if (R_FAILED(r)) {
        logf_("  pid %lu tid %lu OpenThread rc %08lX", (unsigned long)pid, (unsigned long)tid, RC(r));
        return;
    }
    s32 ideal = -1;
    Result r1 = svcGetThreadIdealProcessor(&ideal, th);
    u8 m[8] = {0};
    Result r2 = svcGetThreadAffinityMask(m, th, 4);
    s32 prio = -1;
    svcGetThreadPriority(&prio, th);
    logf_("  pid %lu tid %lu prio 0x%lX ideal %ld (rc %08lX) aff %02X %02X %02X %02X (rc %08lX)", (unsigned long)pid,
          (unsigned long)tid, (unsigned long)prio, (long)ideal, RC(r1), m[0], m[1], m[2], m[3], RC(r2));
    if (R_SUCCEEDED(r1) && ideal >= 0 && ideal < 4) {
        per_core[ideal]++;
        bool have = false;
        for (int i = 0; i < core_np[ideal] && i < 16; i++) {
            have |= core_pids[ideal][i] == pid;
        }
        if (!have && core_np[ideal] < 16) {
            core_pids[ideal][core_np[ideal]++] = pid;
        }
    }
    svcCloseHandle(th);
}

static void test_s70(void) {
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    logf_("model: %s", n3ds ? "New 3DS" : "Old 3DS");
    s64 lv = -1;
    Result r = svcGetSystemInfo(&lv, 0x10000, 0);
    logf_("luma version query: rc %08lX value 0x%llX", RC(r), (unsigned long long)lv);
    u32 kv = osGetKernelVersion();
    logf_("kernel %lu.%lu-%lu", (unsigned long)GET_VERSION_MAJOR(kv), (unsigned long)GET_VERSION_MINOR(kv),
          (unsigned long)GET_VERSION_REVISION(kv));
    u32 lim = 0;
    r = APT_GetAppCpuTimeLimit(&lim);
    logf_("APT_GetAppCpuTimeLimit: rc %08lX limit %lu%%", RC(r), (unsigned long)lim);
    s32 ideal = -1;
    r = svcGetProcessIdealProcessor(&ideal, CUR_PROCESS_HANDLE);
    logf_("own process ideal processor: rc %08lX ideal %ld", RC(r), (long)ideal);
    u8 m[8] = {0};
    r = svcGetProcessAffinityMask(m, CUR_PROCESS_HANDLE, 4);
    logf_("own process affinity: rc %08lX bytes %02X %02X %02X %02X", RC(r), m[0], m[1], m[2], m[3]);
    logf_("main thread runs on core %ld", (long)svcGetProcessorID());

    int per_core[4] = {0};
    u32 core_pids[4][16];
    int core_np[4] = {0};
    memset(core_pids, 0, sizeof(core_pids));

    u32* tids = malloc(256 * sizeof(u32));
    u32* pids = malloc(128 * sizeof(u32));
    if (tids == NULL || pids == NULL) {
        logf_("S7.0: out of memory");
        free(tids);
        free(pids);
        return;
    }
    s32 tn = 0;
    r = svcGetThreadList(&tn, tids, 256, CUR_PROCESS_HANDLE);
    logf_("own threads: GetThreadList rc %08lX count %ld", RC(r), (long)tn);
    if (R_SUCCEEDED(r)) {
        u32 self = 0;
        svcGetProcessId(&self, CUR_PROCESS_HANDLE);
        for (s32 i = 0; i < tn && i < 256; i++) {
            thread_info(CUR_PROCESS_HANDLE, self, tids[i], per_core, core_pids, core_np);
        }
    }
    s32 pn = 0;
    r = svcGetProcessList(&pn, pids, 128);
    logf_("GetProcessList: rc %08lX count %ld", RC(r), (long)pn);
    if (R_SUCCEEDED(r)) {
        for (s32 p = 0; p < pn && p < 128; p++) {
            Handle ph = 0;
            r = svcOpenProcess(&ph, pids[p]);
            if (R_FAILED(r)) {
                logf_("pid %lu OpenProcess rc %08lX", (unsigned long)pids[p], RC(r));
                continue;
            }
            s32 n = 0;
            r = svcGetThreadList(&n, tids, 256, ph);
            logf_("pid %lu: GetThreadList rc %08lX threads %ld", (unsigned long)pids[p], RC(r), (long)n);
            if (R_SUCCEEDED(r)) {
                for (s32 i = 0; i < n && i < 256; i++) {
                    thread_info(ph, pids[p], tids[i], per_core, core_pids, core_np);
                }
            }
            svcCloseHandle(ph);
        }
    }
    for (int c = 0; c < 4; c++) {
        char buf[200];
        int k = snprintf(buf, sizeof(buf), "%s: %d threads by ideal processor; pids:", cname(c), per_core[c]);
        for (int i = 0; i < core_np[c] && k < (int)sizeof(buf) - 12; i++) {
            k += snprintf(buf + k, sizeof(buf) - k, " %lu", (unsigned long)core_pids[c][i]);
        }
        logf_("%s", buf);
    }
    free(tids);
    free(pids);
}

/* ---- S7.1 ---- */

static void test_s71(void) {
    Worker* w = calloc(1, sizeof(Worker));
    Thr t;
    if (w == NULL) {
        logf_("S7.1: out of memory");
        return;
    }
    w->busy = 1;
    Result r = thr_start(&t, w, 3);
    logf_("S7.1 svcCreateThread(processor 3): rc %08lX (expected D9001BEA)", RC(r));
    if (R_SUCCEEDED(r)) {
        logf_("S7.1 SUCCEEDED: thread created on core 3; counting for 2 s");
        sleep_ms(2000);
        w->stop = 1;
        sleep_ms(50);
        logf_("S7.1 counter loop: %lu iterations, entry core %ld, cores seen mask 0x%lX", (unsigned long)w->count,
              (long)w->start_core, (unsigned long)w->seen);
        if (!thr_stop(&t)) {
            return; /* leaked on purpose */
        }
    } else {
        free(t.stack);
    }
    free(w);
}

/* ---- S7.2 ---- */

static void test_s72(void) {
    Worker* w = calloc(1, sizeof(Worker));
    Thr t;
    if (w == NULL) {
        logf_("S7.2: out of memory");
        return;
    }
    w->busy = 1;
    Result r = thr_start(&t, w, 2);
    logf_("S7.2 svcCreateThread(processor 2): rc %08lX", RC(r));
    if (R_FAILED(r)) {
        logf_("S7.2: core 2 thread not possible, nothing to move");
        free(t.stack);
        free(w);
        return;
    }
    sleep_ms(100);
    logf_("S7.2 worker entry core %ld, seen mask 0x%lX", (long)w->start_core, (unsigned long)w->seen);
    bool on3 = move_to_core3(&t, "S7.2");
    if (on3) {
        w->count = 0;
        sleep_ms(1000);
        logf_("S7.2 counter loop on core 3: %lu iterations in 1 s", (unsigned long)w->count);
    }
    logf_("S7.2 result: %s", on3 ? "MOVE TO CORE 3 WORKS" : "no move to core 3");
    if (thr_stop(&t)) {
        free(w);
    }
}

/* ---- kernel mode callbacks (svcBackdoor): no libc, no stack protector ---- */

static volatile u32 g_kr[16];
static volatile u32 g_arm_load, g_arm_ctrl;

/* Read only: MPIDR, private timer 0x600..0x60C, watchdog 0x620..0x630. */
static s32 bd_dump(void) {
    u32 mpidr;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    volatile u32* b = (volatile u32*)(MPCORE_VA + 0x600);
    g_kr[0] = mpidr;
    for (int i = 0; i < 4; i++) {
        g_kr[1 + i] = b[i];
    }
    for (int i = 0; i < 5; i++) {
        g_kr[5 + i] = b[8 + i];
    }
    return 0;
}

static s32 bd_nop(void) { return 0x1234; }

/* MP.W only: write load, then control (enable | watchdog mode | prescaler). */
static s32 bd_arm(void) {
    volatile u32* b = (volatile u32*)(MPCORE_VA + 0x600);
    b[8] = g_arm_load;
    b[10] = g_arm_ctrl;
    return 0;
}

/* MP.W only: the disable sequence (clears watchdog mode). */
static s32 bd_disarm(void) {
    volatile u32* b = (volatile u32*)(MPCORE_VA + 0x600);
    b[13] = 0x12345678;
    b[13] = 0x87654321;
    return 0;
}

static bool have_luma(void) {
    s64 lv = 0;
    return R_SUCCEEDED(svcGetSystemInfo(&lv, 0x10000, 0)) && lv != 0;
}

static void print_dump(const char* tag) {
    logf_("%s MPIDR 0x%08lX (core %lu)", tag, (unsigned long)g_kr[0], (unsigned long)(g_kr[0] & 3));
    logf_("%s timer   load %08lX count %08lX ctrl %08lX istat %08lX", tag, (unsigned long)g_kr[1],
          (unsigned long)g_kr[2], (unsigned long)g_kr[3], (unsigned long)g_kr[4]);
    logf_("%s watchdog load %08lX count %08lX ctrl %08lX istat %08lX rstat %08lX", tag, (unsigned long)g_kr[5],
          (unsigned long)g_kr[6], (unsigned long)g_kr[7], (unsigned long)g_kr[8], (unsigned long)g_kr[9]);
}

/* Run fn on `core` through a worker (core 3: create on 2, then move). Returns false when not possible. */
static bool run_on_core(int core, s32 (*fn)(void), const char* tag) {
    Worker* w = calloc(1, sizeof(Worker));
    Thr t;
    if (w == NULL) {
        return false;
    }
    int create_core = core == 3 ? 2 : core;
    Result r = thr_start(&t, w, create_core);
    if (R_FAILED(r)) {
        logf_("%s core %d: create thread on core %d rc %08lX, skipped", tag, core, create_core, RC(r));
        free(t.stack);
        free(w);
        return false;
    }
    bool ok = true;
    if (core == 3) {
        ok = move_to_core3(&t, tag);
        if (!ok) {
            logf_("%s core 3: cannot reach core 3, skipped", tag);
        }
    }
    if (ok) {
        sleep_ms(50);
        w->job = fn;
        w->job_req = 1;
        for (int i = 0; i < 200 && w->job_req; i++) {
            sleep_ms(5);
        }
        if (w->job_req) {
            logf_("%s core %d: job did not complete", tag, core);
            w->job = NULL;
            w->job_req = 0;
            ok = false;
        } else {
            logf_("%s core %d: backdoor rc %08lX, ran on core %lu", tag, core, RC(w->job_rc),
                  (unsigned long)w->job_core);
            ok = R_SUCCEEDED(w->job_rc);
        }
    }
    if (thr_stop(&t)) {
        free(w);
    }
    return ok;
}

/* ---- S7.3 ---- */

static void test_s73(void) {
    if (!have_luma()) {
        logf_("S7.3 skipped: no Luma (kernel VA of the MPCore region 0x%08lX is Luma's mapping)", (unsigned long)MPCORE_VA);
        return;
    }
    Result r = svcBackdoor(bd_nop);
    logf_("S7.3 svcBackdoor probe: rc %08lX (a value of 0x1234 or success means kernel mode works)", RC(r));
    if ((u32)r != 0x1234 && R_FAILED(r)) {
        logf_("S7.3 skipped: svcBackdoor not available");
        return;
    }
    for (int c = 0; c < 4; c++) {
        char tag[16];
        snprintf(tag, sizeof(tag), "S7.3 c%d", c);
        memset((void*)g_kr, 0, sizeof(g_kr));
        if (run_on_core(c, bd_dump, tag)) {
            print_dump(tag);
        }
    }
}

/* ---- MP.W (destructive) ---- */

static void test_mpw(void) {
    logf_("MP.W DESTRUCTIVE: may hard-reset the console");
    if (!have_luma()) {
        logf_("MP.W skipped: no Luma");
        return;
    }
    Result r = svcBackdoor(bd_nop);
    if ((u32)r != 0x1234 && R_FAILED(r)) {
        logf_("MP.W skipped: svcBackdoor rc %08lX", RC(r));
        return;
    }
    Worker* w = calloc(1, sizeof(Worker));
    Thr t;
    if (w == NULL) {
        return;
    }
    int core = 3;
    r = thr_start(&t, w, 2);
    if (R_FAILED(r)) {
        logf_("MP.W skipped: no thread on core 2 (rc %08lX)", RC(r));
        free(t.stack);
        free(w);
        return;
    }
    if (!move_to_core3(&t, "MP.W")) {
        core = 2;
        logf_("MP.W: core 3 not reachable, using core 2");
    }
    /* Prescaler 255 (clock/256), load 0x00F00000: about 10 to 30 s, depends on the MPCore clock. */
    g_arm_load = 0x00F00000;
    g_arm_ctrl = (255u << 8) | 8u | 1u; /* watchdog mode, enable; no interrupt */
    logf_("MP.W target core %d, load 0x%08lX, control 0x%08lX; about to ARM, will NOT service", core,
          (unsigned long)g_arm_load, (unsigned long)g_arm_ctrl);
    logf_("MP.W armed");
    w->job = bd_arm;
    w->job_req = 1;
    for (int i = 0; i < 200 && w->job_req; i++) {
        sleep_ms(5);
    }
    logf_("MP.W arm job: rc %08lX on core %lu%s", RC(w->job_rc), (unsigned long)w->job_core,
          w->job_req ? " (NOT COMPLETED)" : "");
    for (int i = 0; i < 45; i++) { /* 90 s */
        sleep_ms(2000);
        w->job = bd_dump;
        w->job_req = 1;
        for (int k = 0; k < 100 && w->job_req; k++) {
            sleep_ms(5);
        }
        logf_("MP.W t+%d s: watchdog count %08lX ctrl %08lX istat %08lX rstat %08lX (core %lu)", (i + 1) * 2,
              (unsigned long)g_kr[6], (unsigned long)g_kr[7], (unsigned long)g_kr[8], (unsigned long)g_kr[9],
              (unsigned long)(g_kr[0] & 3));
    }
    logf_("MP.W: no reset in 90 s; disarming with the disable sequence");
    w->job = bd_disarm;
    w->job_req = 1;
    for (int k = 0; k < 100 && w->job_req; k++) {
        sleep_ms(5);
    }
    w->job = bd_dump;
    w->job_req = 1;
    for (int k = 0; k < 100 && w->job_req; k++) {
        sleep_ms(5);
    }
    logf_("MP.W after disarm: count %08lX ctrl %08lX istat %08lX rstat %08lX", (unsigned long)g_kr[6],
          (unsigned long)g_kr[7], (unsigned long)g_kr[8], (unsigned long)g_kr[9]);
    if (thr_stop(&t)) {
        free(w);
    }
}

/* ---- config and main ---- */

typedef struct {
    const char* id;
    void (*fn)(void);
} Test;

static const Test TESTS[] = {
    {"S7.0", test_s70}, {"S7.1", test_s71}, {"S7.2", test_s72}, {"S7.3", test_s73}, {"MP.W", test_mpw},
};
#define NTESTS (sizeof(TESTS) / sizeof(TESTS[0]))

/* MP.W is destructive: only the exact, case-sensitive line "MP.W=YES" runs it; a line with '#' is ignored. */
static bool mpw_confirmed(const char* raw) {
    for (const char* p = raw; *p;) {
        const char* e = p;
        while (*e && *e != '\n') {
            e++;
        }
        size_t n = (size_t)(e - p);
        if (n > 0 && p[n - 1] == '\r') {
            n--;
        }
        if (n == 8 && memcmp(p, "MP.W=YES", 8) == 0) {
            return true;
        }
        p = *e ? e + 1 : e;
    }
    return false;
}

static bool listed(const char* cfg, const char* id) {
    size_t n = strlen(id);
    for (const char* p = cfg; *p; p++) {
        if (strncasecmp(p, id, n) == 0 && (p == cfg || strchr(" ,;\r\n\t", p[-1]) != NULL) &&
            (p[n] == '\0' || strchr(" ,;\r\n\t", p[n]) != NULL)) {
            return true;
        }
    }
    return false;
}

int main(int argc, char** argv) {
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    mkdir("sdmc:/3ds", 0777);
    mkdir(DIR, 0777);
    s_log = fopen(LOGPATH, "a");

    char cfg[512] = "";
    FILE* f = fopen(CFGPATH, "r");
    if (f != NULL) {
        size_t got = fread(cfg, 1, sizeof(cfg) - 1, f);
        cfg[got] = '\0';
        fclose(f);
    } else {
        snprintf(cfg, sizeof(cfg), "%s", DEFAULT_TESTS);
        f = fopen(CFGPATH, "w");
        if (f != NULL) {
            fputs(DEFAULT_TESTS "\n", f);
            fclose(f);
        }
    }
    bool mpw_ok = mpw_confirmed(cfg);
    /* Lines containing '#' are ignored. */
    for (char* ls = cfg; *ls;) {
        char* le = ls;
        bool hash = false;
        while (*le && *le != '\n') {
            hash |= *le == '#';
            le++;
        }
        if (hash) {
            memset(ls, ' ', (size_t)(le - ls));
        }
        ls = *le ? le + 1 : le;
    }
    for (char* c = cfg; *c; c++) {
        if (*c == '\r' || *c == '\n') {
            *c = ' ';
        }
    }
    logf_("==== core3test %s ====", CTRDK_BUILD_STAMP);
    logf_("tests.txt: %s", cfg);
    /* Check the config for ids that are not tests. */
    {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "%s", cfg);
        for (char* tok = strtok(tmp, " ,;\t"); tok != NULL; tok = strtok(NULL, " ,;\t")) {
            bool known = strcmp(tok, "MP.W=YES") == 0;
            for (size_t i = 0; i < NTESTS; i++) {
                known |= strcasecmp(tok, TESTS[i].id) == 0;
            }
            if (!known) {
                logf_("unknown test id '%s' ignored", tok);
            }
        }
    }
    for (size_t i = 0; i < NTESTS; i++) {
        bool is_mpw = strcmp(TESTS[i].id, "MP.W") == 0;
        if (is_mpw ? !mpw_ok : !listed(cfg, TESTS[i].id)) {
            continue;
        }
        logf_("---- %s start ----", TESTS[i].id);
        TESTS[i].fn();
        logf_("---- %s end ----", TESTS[i].id);
    }
    logf_("ALL DONE. Exiting to HOME in 8 s (log: " LOGPATH ")");
    if (s_log != NULL) {
        fclose(s_log);
        s_log = NULL;
    }
    for (int i = 0; i < 480 && aptMainLoop(); i++) {
        gspWaitForVBlank();
    }
    gfxExit();
    return 0;
}
