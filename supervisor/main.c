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

#define HEAP_SIZE 0x30000      /* malloc: thread stacks, buffers */
#define SOC_SIZE 0x20000       /* soc:U context, from the heap below (memalign) */
#define SERVER_STACK 0x4000
#define SERVER_PRIO 0x30       /* below the system services; on the system core it never takes the app's time */

/* ---- Start-up overrides (libctru's are for applications) ---- */

extern char* fake_heap_start;
extern char* fake_heap_end;
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;

void __system_allocateHeaps(void) {
    u32 addr = 0;
    __ctru_heap_size = HEAP_SIZE + SOC_SIZE + 0x1000;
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

void __appInit(void) {
    /* srv may not be up yet at boot; 0xD88007FA is "port full / not ready", retried like Luma's own modules. */
    Result r;
    for (int i = 0; i < 200; i++) {
        r = srvInit();
        if (r != (Result)0xD88007FA) {
            break;
        }
        svcSleepThread(50000000LL);
    }
    if (R_FAILED(r)) {
        svcExitProcess();
    }
    if (R_FAILED(fsInit())) {
        svcExitProcess();
    }
    archiveMountSdmc();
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

static u8 s_exc_stack[4][0x800] __attribute__((aligned(8)));

static void on_exception(ERRF_ExceptionInfo* info, CpuRegisters* regs) {
    (void)info;
    (void)regs;
    svcExitProcess(); /* a fault here must never become an exception screen */
}

void sv_guard_thread(int i) {
    if (i >= 0 && i < 4) {
        threadOnException(on_exception, s_exc_stack[i] + sizeof(s_exc_stack[i]), WRITE_DATA_TO_HANDLER_STACK);
    }
}

/* ---- Server thread ---- */

static volatile bool s_quit;
static SvConfig s_cfg;

static void server_main(void* arg) {
    (void)arg;
    sv_guard_thread(1);
    void* soc_buf = memalign(0x1000, SOC_SIZE);
    if (soc_buf == NULL) {
        sv_log("supervisor: no memory for the soc:U context (%d bytes, heap %d): the network never starts", SOC_SIZE, HEAP_SIZE);
    }
    /* soc:U is registered by the socket module; at boot it may come late. A silent retry loop hid the failure
     * on the real console (port never opened): log each new reason, then one line per 30 s while it repeats. */
    int tries = 0;
    int last_why = -1;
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
        } else if (R_SUCCEEDED(rs = socInit(soc_buf, SOC_SIZE))) {
            break;
        } else {
            why = 4;
        }
        if (why != last_why || tries % 30 == 0) {
            sv_log("supervisor: no network yet (try %d): %s rc %08lx", tries,
                   why == 1 ? "no buffer" : why == 2 ? "srv lookup of soc:U failed" : why == 3 ? "soc:U not registered" : "socInit failed",
                   (unsigned long)(why == 4 ? rs : rr));
            last_why = why;
        }
        tries++;
        svcSleepThread(1000000000LL);
    }
    sv_log("supervisor %s up", s_cfg.version);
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
    sv_server_init_clock();
    sv_guard_thread(0);
    /* Opt-in (docs/CTR_DEVKIT_PLAN.md "Supervisor: boot safety"): only a game that wants the supervisor writes
     * enabled=1 to the configuration (ctrdk_supervisor_ensure). Without it, or with the kill switch, end now,
     * before any service (soc, hid, ctrdk:sv, pm), any thread or any log: the only things done are srv, fs
     * and one read of the configuration, which __appInit and this check need. */
    s_cfg.kind = "sysmodule";
    s_cfg.version = CTRDK_BUILD_STAMP;
    sv_config_defaults(&s_cfg);
    sv_config_load(&s_cfg, true);
    if (!s_cfg.enabled || file_exists_sv(CTRDK_SV_KILL)) {
        return 0;
    }
    if (boot_escape()) {
        return 0; /* nothing started yet: no log, no network, no service */
    }
    /* No service request may wait for a free session (pm:app has 4 system-wide): a full port fails at once. */
    srvSetBlockingPolicy(true);
    sv_log_enable_file(s_cfg.log_file);
    sv_log("supervisor %s start: game %016llx dir %s watch %lu gpureset %d launch %s ndm_hold %d", s_cfg.version,
           (unsigned long long)s_cfg.game_title_id, s_cfg.dir[0] ? s_cfg.dir : "none", (unsigned long)s_cfg.watch_s,
           s_cfg.gpureset, s_cfg.launch_pm ? "pm" : "ns", s_cfg.ndm_hold ? 1 : 0);
    if (s_cfg.ndm_hold) {
        sv_log("supervisor: NDM infrastructure hold: %08lx", (unsigned long)sv_ndm_hold(true));
    }
    sv_hb_start(); /* before the network: heartbeats count from the game's first frame */
    sv_hb_set_debug(s_cfg.debug);

    Handle notif = 0;
    if (R_FAILED(srvEnableNotification(&notif))) {
        return 0;
    }
    Thread t = threadCreate(server_main, NULL, SERVER_STACK, SERVER_PRIO, -2, false);
    if (t == NULL) {
        return 0;
    }
    for (;;) {
        Result r = svcWaitSynchronization(notif, 1000000000LL);
        if (sv_exit_requested) {
            break; /* the exit command, or a self-update */
        }
        if (r == (Result)0x09401BFE) {
            continue; /* timeout */
        }
        if (R_FAILED(r)) {
            break;
        }
        u32 id = 0;
        if (R_FAILED(srvReceiveNotification(&id))) {
            continue;
        }
        if (id == 0x100) { /* PM: terminate (shutdown, reboot, or PMAPP_TerminateTitle) */
            break;
        }
    }
    s_quit = true;
    threadJoin(t, 2000000000LL); /* the server checks s_quit every 0.5 s */
    sv_hb_stop();
    if (s_cfg.ndm_hold) {
        sv_ndm_hold(false);
    }
    sv_log("supervisor: exit");
    svcCloseHandle(notif);
    return 0;
}

