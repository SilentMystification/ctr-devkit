/* ctr-devkit supervisor: the system module (development only).
 *
 * Started by PM (the app calls ctrdk_supervisor_ensure(), which uses PMAPP_LaunchTitle), it runs
 * until the console reboots, outside the app's process: the app hanging, crashing, being ended
 * or not running at all does not touch it. It must never take the console down with it:
 *   - fixed, small heap (libctru's default would take all free memory of the region);
 *   - no APT session, no HID; GSP only for the short GPU-reset attempt after it ended the game
 *     (actions.c): it never competes with the app or the HOME Menu for them;
 *   - every fault ends this process quietly: an exception handler on each thread and a wrapped
 *     svcBreak call svcExitProcess, so Luma3DS's exception screen (which needs a reboot) is
 *     never reached from here;
 *   - it ends on PM's termination notification (0x100); PM ends it by force after its timeout
 *     anyway (Luma3DS pm, termination.c), so it cannot hold up a shutdown or reboot.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "build_stamp.h"
#include "ctrdk/supervisor.h"
#include "sv_internal.h"

#define HEAP_SIZE 0x30000      /* malloc: thread stacks, buffers (the process's own region: Base) */
/* The soc:U context is not in that heap: as Rosalina does (sysmodules/rosalina/source/minisoc.c), it is its own
 * allocation from the SYSTEM region, 0x60000 bytes (the only size known to work in a sysmodule). */
#define SOC_SIZE 0x60000
#define SOC_ADDR (OS_HEAP_AREA_BEGIN + 0x100000) /* above the malloc heap (0x31000 bytes at OS_HEAP_AREA_BEGIN) */
#define CONFIG_TRIES 3         /* reads of supervisor.cfg before a failure counts (100 ms apart) */
#define SERVER_STACK 0x4000
#define SERVER_PRIO 0x30       /* below the system services; on the system core it never takes the app's time */

/* ---- Start-up overrides (libctru's are for applications) ---- */

extern char* fake_heap_start;
extern char* fake_heap_end;
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;

void __system_allocateHeaps(void) {
    u32 addr = 0;
    __ctru_heap_size = HEAP_SIZE + 0x1000;
    __ctru_heap = OS_HEAP_AREA_BEGIN;
    if (R_FAILED(svcControlMemory(&addr, __ctru_heap, 0, __ctru_heap_size, MEMOP_ALLOC,
                                  (MemPerm)(MEMPERM_READ | MEMPERM_WRITE)))) {
        svcExitProcess();
    }
    __ctru_linear_heap = 0;
    __ctru_linear_heap_size = 0; /* nothing here needs linear (GPU/DSP) memory */
    fake_heap_start = (char*)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
}

/* Luma3DS's svcControlMemoryEx (SVC 0xA2; sysmodules/rosalina/source/csvc.s, Luma3DS is MIT OR GPL-2.0-or-later,
 * Copyright (C) 2016-2020 Aurora Wright, TuxSH): ControlMemory with the region attributes in op honoured
 * (isLoader), so a Base process can allocate from the SYSTEM region. */
extern Result sv_svcControlMemoryEx(u32* addr_out, u32 addr0, u32 addr1, u32 size, MemOp op, MemPerm perm, bool isLoader);
__asm__(".text\n.arm\n.align 2\n.global sv_svcControlMemoryEx\n.type sv_svcControlMemoryEx, %function\n"
        "sv_svcControlMemoryEx:\n"
        "    push {r0, r4, r5}\n"
        "    ldr  r0, [sp, #0xC]\n"
        "    ldr  r4, [sp, #0xC+0x4]\n"
        "    ldr  r5, [sp, #0xC+0x8]\n"
        "    svc  0xA2\n"
        "    pop  {r2, r4, r5}\n"
        "    str  r1, [r2]\n"
        "    bx   lr\n");

/* What __appInit did, logged once the log file is enabled (nothing can be logged before the SD card is mounted). */
static Result s_init_srv, s_init_fs;
static int s_init_srv_tries;

/* Progress without any service: the main thread's priority is 0x30 + step (the exheader priority 48 is step 0).
 * A client reads it with svcOpenThread + svcGetThreadPriority (ctrdk_supervisor_probe), so a module that stops
 * before the SD card or the log works still shows where. Steps: 1 appInit, 2 srv, 3 fs, 4 sdmc, 5 main, 6 config
 * read, 7 enabled, 8 soc buffer, 9 threads, 10 main loop. */
void sv_prog(int step) {
    if (step >= 0 && step <= 15) {
        svcSetThreadPriority(CUR_THREAD_HANDLE, 0x30 + step);
    }
}

void __appInit(void) {
    sv_prog(1);
    /* srv may not be up yet at boot; 0xD88007FA is "named port not registered" (svcConnectToPort: srv: is not up yet),
     * retried like Luma's own modules. */
    Result r = 0;
    for (int i = 0; i < 200; i++) {
        r = srvInit();
        s_init_srv_tries = i + 1;
        if (r != (Result)0xD88007FA) {
            break;
        }
        svcSleepThread(50000000LL);
    }
    s_init_srv = r;
    if (R_FAILED(r)) {
        svcExitProcess();
    }
    sv_prog(2);
    s_init_fs = fsInit();
    if (R_FAILED(s_init_fs)) {
        svcExitProcess();
    }
    sv_prog(3);
    archiveMountSdmc();
    sv_prog(4);
}

void __appExit(void) {
    socExit();
    archiveUnmountAll();
    fsExit();
    srvExit();
}

/* libctru and newlib call svcBreak on a fatal error: end quietly instead (linked with --wrap=svcBreak). */
void __wrap_svcBreak(UserBreakType reason) {
    (void)reason;
    svcExitProcess();
}

/* ---- Faults ---- */

static u8 s_exc_stack[SV_GUARD_SLOTS][0x800] __attribute__((aligned(8)));

static void on_exception(ERRF_ExceptionInfo* info, CpuRegisters* regs) {
    (void)info;
    (void)regs;
    svcExitProcess(); /* a fault here must never become an exception screen */
}

void sv_guard_thread(int i) {
    if (i >= 0 && i < SV_GUARD_SLOTS) {
        threadOnException(on_exception, s_exc_stack[i] + sizeof(s_exc_stack[i]), WRITE_DATA_TO_HANDLER_STACK);
    }
}

/* ---- Server thread ---- */

static volatile bool s_quit;
static SvConfig s_cfg;
static void* s_soc_buf; /* the soc:U context, SYSTEM region (soc_alloc) */
static Result s_soc_rc;  /* the allocation's result */
static int s_soc_how;    /* 1 SVC 0xA2 (as Rosalina), 2 svcControlMemory with the region flag */

static void soc_alloc(void) {
    u32 out = 0;
    Result r = sv_svcControlMemoryEx(&out, SOC_ADDR, 0, SOC_SIZE, (MemOp)(MEMOP_ALLOC | MEMOP_REGION_SYSTEM),
                                     (MemPerm)(MEMPERM_READ | MEMPERM_WRITE), true);
    s_soc_how = 1;
    if (R_FAILED(r)) {
        sv_stage("soc alloc svc 0xA2 rc %08lx, trying svcControlMemory", (unsigned long)r);
        r = svcControlMemory(&out, SOC_ADDR, 0, SOC_SIZE, (MemOp)(MEMOP_ALLOC | MEMOP_REGION_SYSTEM),
                             (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
        s_soc_how = 2;
    }
    s_soc_rc = r;
    s_soc_buf = R_SUCCEEDED(r) ? (void*)out : NULL;
}

static const char* soc_why_text(int why, Result rc) {
    if (why == 4 && rc == (Result)0xD0401834) {
        return "socInit failed: soc:U port full (0xD0401834)";
    }
    return why == 1 ? "no buffer" : why == 2 ? "srv lookup of soc:U failed" : why == 3 ? "soc:U not registered" : "socInit failed";
}

/* The heap's state as one log line (newlib's malloc over the fixed fake heap: HEAP_SIZE + SOC_SIZE + 0x1000). */
void sv_heap_report(char* out, size_t n) {
    struct mallinfo mi = mallinfo();
    snprintf(out, n, "heap total 0x%lx, malloc arena 0x%lx in use 0x%lx free 0x%lx, soc buffer %p (0x%x bytes, rc %08lx, via %d)",
             (unsigned long)(fake_heap_end - fake_heap_start), (unsigned long)mi.arena, (unsigned long)mi.uordblks,
             (unsigned long)mi.fordblks, s_soc_buf, SOC_SIZE, (unsigned long)s_soc_rc, s_soc_how);
}

static void server_main(void* arg) {
    (void)arg;
    sv_guard_thread(1);
    void* soc_buf = s_soc_buf;
    sv_log("supervisor: server thread started, soc buffer %p", soc_buf);
    if (soc_buf == NULL) {
        sv_log("supervisor: no memory for the soc:U context (%d bytes, rc %08lx): the network never starts", SOC_SIZE,
               (unsigned long)s_soc_rc);
    }
    /* soc:U is registered by the socket module; at boot it may come late. A silent retry loop hid the failure
     * on the real console (port never opened): log each new reason, then one line per 30 s while it repeats. */
    int tries = 0;
    int last_why = -1;
    Result last_rc = 0;
    for (;;) {
        if (s_quit) {
            return;
        }
        bool reg = false;
        Result rr = 0, rs = 0;
        int why = 0; /* 1 no buffer, 2 srv lookup failed, 3 soc:U not registered, 4 socInit failed */
        if (soc_buf == NULL) {
            why = 1;
        } else if (R_FAILED(rr = srvIsServiceRegistered(&reg, "soc:U"))) {
            why = 2;
        } else if (!reg) {
            why = 3;
        } else {
            /* Blocking, like Rosalina (the policy is per thread in libctru): a full soc:U port waits for a free
             * session instead of failing at once; a failure is logged with its code either way. */
            srvSetBlockingPolicy(false);
            sv_stage("socInit try %d", tries);
            rs = socInit(soc_buf, SOC_SIZE);
            srvSetBlockingPolicy(true);
            if (R_SUCCEEDED(rs)) {
                sv_log("supervisor: socInit ok (try %d)", tries);
                sv_stage("socInit ok (try %d)", tries);
                break;
            }
            why = 4;
        }
        sv_prog(why); /* server thread priority 0x30 + why: 1 no buffer, 2 srv lookup, 3 not registered, 4 socInit */
        if (why != last_why || rs != last_rc || tries % 30 == 0) {
            Result code = why == 4 ? rs : rr;
            sv_log("supervisor: no network yet (try %d): %s rc %08lx", tries, soc_why_text(why, code), (unsigned long)code);
            sv_stage("no network (try %d): %s rc %08lx", tries, soc_why_text(why, code), (unsigned long)code);
            last_why = why;
            last_rc = rs;
        }
        tries++;
        svcSleepThread(1000000000LL);
    }
    sv_log("supervisor %s up: network ready, entering the server loop", s_cfg.version);
    sv_stage("server loop (network ready)");
    sv_prog(11); /* server thread: network ready, serving */
    sv_serve(&s_cfg, &s_quit);
}

/* A start at power-on (the autostart ExHeader dependency, include/ctrdk/supervisor.h) ends at once
 * when the owner asks: CTRDK_SV_NOAUTOSTART exists, or L+R are held. "At power-on": the system tick
 * says less than BOOT_WINDOW_S since the console started (a start from the app comes later). */
#define BOOT_WINDOW_S 90

static bool boot_escape(void) {
    if (svcGetSystemTick() > (u64)BOOT_WINDOW_S * SYSCLOCK_ARM11) {
        return false;
    }
    FILE* f = fopen(CTRDK_SV_NOAUTOSTART, "r");
    if (f != NULL) {
        fclose(f);
        return true;
    }
    bool held = false;
    bool reg = false;
    if (R_SUCCEEDED(srvIsServiceRegistered(&reg, "hid:USER")) && reg && R_SUCCEEDED(hidInit())) {
        for (int i = 0; i < 5 && !held; i++) { /* hid fills its shared memory every few ms */
            svcSleepThread(20000000LL);
            hidScanInput();
            held = (hidKeysHeld() & (KEY_L | KEY_R)) == (KEY_L | KEY_R);
        }
        hidExit();
    }
    return held;
}

static bool file_exists_sv(const char* path) {
    FILE* f = fopen(path, "r");
    if (f == NULL) {
        return false;
    }
    fclose(f);
    return true;
}

int main(void) {
    sv_prog(5);
    sv_server_init_clock();
    sv_guard_thread(0);
    /* Opt-in (docs/CTR_DEVKIT_PLAN.md "Supervisor: boot safety"): only a game that wants the supervisor writes
     * enabled=1 to the configuration (ctrdk_supervisor_ensure). Without it, or with the kill switch, end now,
     * before any service (soc, hid, ctrdk:sv, pm), any thread or any log: the only things done are srv, fs
     * and one read of the configuration, which __appInit and this check need. */
    s_cfg.kind = "sysmodule";
    s_cfg.version = CTRDK_BUILD_STAMP;
    sv_config_defaults(&s_cfg);
    /* A failed read (an unreliable SD) is retried and recorded; the module ends quietly only for a file that is
     * absent after the retries (never opted in), "enabled=0" or the kill switch. */
    int cr = sv_config_load(&s_cfg, true);
    for (int i = 1; i < CONFIG_TRIES && cr != SV_CONFIG_OK; i++) {
        svcSleepThread(100000000LL);
        cr = sv_config_load(&s_cfg, true);
    }
    sv_prog(6);
    if (cr == SV_CONFIG_ERROR) {
        sv_stage("main: config read failed after %d tries (SD error), ending", CONFIG_TRIES);
        return 0;
    }
    if (cr == SV_CONFIG_ABSENT || !s_cfg.enabled || file_exists_sv(CTRDK_SV_KILL)) {
        return 0;
    }
    sv_prog(7);
    sv_stage("main: config read, enabled=1, no kill switch");
    if (boot_escape()) {
        sv_stage("main: boot escape (L+R or noautostart), ending");
        return 0; /* nothing started yet: no log, no network, no service */
    }
    /* No PM or other service request of the main thread may wait for a free session (pm:app has 4 system-wide):
     * a full port fails at once. (The server thread blocks around socInit, server_main.) */
    srvSetBlockingPolicy(true);
    sv_log_enable_file(s_cfg.log_file);
    /* Every init step is logged (supervisor.log), so a silent stop shows where it stopped (2026-12-03: port 5051
     * never opened and nothing said why). The last line in the log is the step that did not finish. */
    sv_log("supervisor: init: srvInit %08lx after %d tries, fsInit %08lx, SD mounted, config enabled=%d",
           (unsigned long)s_init_srv, s_init_srv_tries, (unsigned long)s_init_fs, s_cfg.enabled ? 1 : 0);
    soc_alloc();
    sv_prog(8);
    sv_stage("soc buffer %p rc %08lx via %d", s_soc_buf, (unsigned long)s_soc_rc, s_soc_how);
    {
        char hl[160];
        sv_heap_report(hl, sizeof(hl));
        sv_log("supervisor: init: %s", hl);
    }
    sv_log("supervisor %s start: game %016llx dir %s watch %lu gpureset %d launch %s ndm_hold %d", s_cfg.version,
           (unsigned long long)s_cfg.game_title_id, s_cfg.dir[0] ? s_cfg.dir : "none", (unsigned long)s_cfg.watch_s,
           s_cfg.gpureset, s_cfg.launch_pm ? "pm" : "ns", s_cfg.ndm_hold ? 1 : 0);
    if (s_cfg.ndm_hold) {
        sv_log("supervisor: NDM infrastructure hold: %08lx", (unsigned long)sv_ndm_hold(true));
    }
    bool hb_ok = sv_hb_start(); /* before the network: heartbeats count from the game's first frame */
    sv_stage("heartbeat service %s rc %08lx", hb_ok ? "registered" : "FAILED", (unsigned long)sv_hb_result());
    sv_hb_set_debug(s_cfg.debug);
    /* The watchdog has its own thread, started here and not in the server loop: it needs no network. Nothing is
     * created unless a game is known and watch > 0 (or a resume after a reboot is pending). */
    sv_wdg_init(&s_cfg);
    sv_log("supervisor: init: watchdog %s (watch %lu, game %016llx)", s_cfg.watch_s != 0 ? "armed" : "off",
           (unsigned long)s_cfg.watch_s, (unsigned long long)s_cfg.game_title_id);
    sv_log("supervisor: init: heartbeat service %s: %s rc %08lx", CTRDK_SV_SERVICE, hb_ok ? "registered" : "FAILED",
           (unsigned long)sv_hb_result());

    Handle notif = 0;
    Result nr = srvEnableNotification(&notif);
    sv_log("supervisor: init: srvEnableNotification %08lx", (unsigned long)nr);
    sv_stage("srvEnableNotification rc %08lx", (unsigned long)nr);
    if (R_FAILED(nr)) {
        sv_log("supervisor: stop: no notification handle (the process ends, PM sees an exit)");
        return 0;
    }
    Thread t = threadCreate(server_main, NULL, SERVER_STACK, SERVER_PRIO, -2, false);
    sv_log("supervisor: init: server thread %s", t != NULL ? "created" : "FAILED");
    sv_stage("server thread %s", t != NULL ? "created" : "FAILED");
    sv_prog(9);
    if (t == NULL) {
        sv_log("supervisor: stop: threadCreate failed (stack 0x%x)", SERVER_STACK);
        return 0;
    }
    {
        char hl[160];
        sv_heap_report(hl, sizeof(hl));
        sv_log("supervisor: init: done, main loop. %s", hl);
        sv_stage("main loop");
    }
    sv_prog(10);
    for (;;) {
        Result r = svcWaitSynchronization(notif, 1000000000LL);
        if (sv_exit_requested) {
            break; /* the exit command, or a self-update */
        }
        if (r == (Result)0x09401BFE) {
            continue; /* timeout */
        }
        if (R_FAILED(r)) {
            sv_log("supervisor: stop: notification wait failed %08lx", (unsigned long)r);
            break;
        }
        u32 id = 0;
        if (R_FAILED(srvReceiveNotification(&id))) {
            continue;
        }
        if (id == 0x100) { /* PM: terminate (shutdown, reboot, or PMAPP_TerminateTitle) */
            sv_log("supervisor: PM terminate notification");
            break;
        }
    }
    s_quit = true;
    threadJoin(t, 2000000000LL); /* the server checks s_quit every 0.5 s */
    sv_wdg_stop();
    sv_hb_stop();
    if (s_cfg.ndm_hold) {
        sv_ndm_hold(false);
    }
    sv_log("supervisor: exit");
    sv_stage("exit");
    svcCloseHandle(notif);
    return 0;
}

