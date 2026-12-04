/* ctr-devkit supervisor: the parts shared by the system module and its app build (for emulators).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_SV_INTERNAL_H
#define CTRDK_SV_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "policy.h"

typedef struct {
    uint16_t port;
    bool enabled;             /* enabled=1: an opted-in game wrote it (client ensure()); without it the module ends at once */
    uint64_t game_title_id;   /* the title it watches (0 = none) */
    char token[32];
    char dir[96];             /* the app's folder, read-only through `files` ("" = none) */
    uint32_t watch_s;         /* watchdog armed at start (0 = off until the PC arms it) */
    uint32_t max_relaunches;  /* automatic relaunches per push */
    uint32_t terminate_ms;    /* PM's grace before it ends the game by force */
    int gpureset;             /* 0 off, 1 ResetGpuCore only, 2 also with the GPU right */
    bool launch_pm;           /* launch through PM instead of NS */
    uint32_t launch_flags;    /* PM launch flags */
    bool ndm_hold;            /* hold NDM's infrastructure state */
    bool log_file;            /* append to CTRDK_SV_LOG */
    bool debug;               /* the debugger commands and the hang snapshot (default on) */
    bool snap_on_hang;        /* a thread snapshot before a watchdog relaunch of a process that still runs (default on) */
    bool recover;             /* the watchdog may climb the reboot ladder (default on; off: it only logs and disarms) */
    uint32_t reboot_max;      /* ladder runs per reboot_window_s (default 3) */
    uint32_t reboot_window_s; /* default 1800 */
    bool relaunch_on_exit;    /* relaunch a game whose process is gone (default off: a clean exit to HOME stays) */
    bool resume;              /* after a ladder reboot, launch the game again with its last switches (default on) */
    const char* kind;         /* "sysmodule" or "app" */
    const char* version;      /* build stamp */
} SvConfig;

/* The defaults (port, watch off, 2 relaunches, 3 s, gpureset 2, NS, flags 1, no NDM hold, log on). */
void sv_config_defaults(SvConfig* cfg);
/* Reads CTRDK_SV_CONFIG over the values already in cfg (port= only when with_port).
 * Returns SV_CONFIG_OK, SV_CONFIG_ABSENT (no such file) or SV_CONFIG_ERROR (open or read failed: an unreliable SD). */
enum { SV_CONFIG_OK = 0, SV_CONFIG_ABSENT = 1, SV_CONFIG_ERROR = -1 };
int sv_config_load(SvConfig* cfg, bool with_port);

/* The game's title: game= or the one a push named. */
uint64_t sv_game_tid(const SvConfig* cfg);
/* The watchdog thread's calls into the server (server.c). */
int32_t sv_server_relaunch(const SvConfig* cfg);                       /* terminate, GPU reset, launch with the last switches */
int32_t sv_server_launch_only(const SvConfig* cfg, const char* sw);    /* launch (no terminate); remembers sw */
void sv_server_note(const char* text);                                  /* the `last=` line of status */
void sv_server_switches(char* out, size_t n);                           /* the last launch's switches */

/* The server loop: accepts one client at a time and answers it, and runs the watchdog between
 * requests. Returns when *quit is set (checked at least every 0.5 s) or after the exit command
 * (then sv_exit_requested is true). socInit must have succeeded. */
void sv_serve(SvConfig* cfg, volatile bool* quit);
extern volatile bool sv_exit_requested;
/* Uptime starts here (call first thing in main). */
void sv_server_init_clock(void);

/* Line to the debug output (svcOutputDebugString), to CTRDK_SV_LOG when enabled and, when set, to
 * the app build's screen. Any thread. */
extern void (*sv_log_hook)(const char* line);
void sv_log_enable_file(bool on);
void sv_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
/* The stage file CTRDK_SV_STAGE: one step per call ("step: result"), written, flushed and synced at once. */
void sv_stage(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
/* The last step as one line ("N [uptime] text"; "none" before the first). */
void sv_stage_last(char* out, size_t n);

/* The fault guard of thread slot i (0 main, 1 server, 2 heartbeat, 3 GPU reset): an exception
 * handler that ends the process. A no-op in the app build. */
void sv_guard_thread(int i);
/* Guard slots: 0 main, 1 server, 2 heartbeat, 3 GPU reset, 4 watchdog, SV_GUARD_JOB0 + n the watchdog's helper job n
 * (each concurrent thread needs its own exception stack: two threads on one slot corrupt each other's handler stack). */
#define SV_GUARD_JOB0 5
#define SV_GUARD_JOBS 8
#define SV_GUARD_SLOTS (SV_GUARD_JOB0 + SV_GUARD_JOBS)

/* ---- wd.c: the watchdog thread (no network, no server loop) ---- */
/* Idempotent. Sets the policy from cfg and arms it when watch= is set; starts the watchdog thread when a game
 * is known and the watchdog is armed (or a post-reboot resume is pending); otherwise nothing is created. */
void sv_wdg_init(SvConfig* cfg);
void sv_wdg_arm(uint32_t secs);   /* the PC's `watch N`: arms (creates the thread when needed) or disarms */
void sv_wdg_launched(void);       /* after any launch by the supervisor */
void sv_wdg_pushed(void);         /* after a push or a launch by the PC: the relaunch budget is full again */
void sv_wdg_expect_stopped(void); /* the PC ended the game: its absence is wanted until the next launch */
void sv_wdg_set_max(uint32_t max_relaunches);
void sv_wdg_pull(void);           /* copy the newest heartbeat into the policy */
void sv_wdg_get(SvWatch* out, uint32_t* beats_seen);
void sv_wdg_stop(void);           /* ends the thread (the module's exit) */
/* The server's actions (terminate, launch, push, title, gdb, reboot, snap) and the watchdog's recovery exclude
 * each other. begin waits up to wait_ms; false = the watchdog is recovering right now. */
bool sv_act_begin(unsigned wait_ms, unsigned busy_max_s); /* busy_max_s: how long the watchdog respects it (0: 600) */
void sv_act_end(void);
/* One line for status ("wd core=3 state=... "). */
void sv_wdg_status_line(char* out, size_t n);

/* ---- hb.c: the heartbeat service ---- */
typedef struct {
    uint32_t frame, flags, count; /* count: heartbeats since the start */
    uint64_t tick;                /* svcGetSystemTick of the last one */
} SvBeat;
bool sv_hb_start(void);
void sv_hb_stop(void);
void sv_hb_get(SvBeat* out);
int32_t sv_hb_result(void); /* the registration's result */
uint32_t sv_hb_sessions(void);
void sv_hb_set_watch(uint32_t secs);
void sv_hb_set_debug(bool on); /* command 2 (the app's snapshot request) on or off */

/* ---- actions.c: what the supervisor does to the game and the system ---- */
int sv_game_state(uint64_t tid, uint32_t* pid); /* SV_GAME_* (policy.h) */
/* PM ends the game (terminate_ms, then by force); if it still runs after that, svcTerminateProcess.
 * Fills a one-line report. Returns PM's result. */
int32_t sv_terminate(const SvConfig* cfg, uint64_t tid, char* report, size_t n);
/* The GPU reset attempt (level as cfg->gpureset): never waits more than 2 s; one-line report. */
void sv_gpu_reset(int level, char* report, size_t n);
/* Writes the launch arguments file, then launches the game. Returns the launch result. */
int32_t sv_launch(const SvConfig* cfg, uint64_t tid, const char* switches, char* report, size_t n);
/* Reboot: NS_RebootToTitle(SD, tid) unless hard; when that fails (or 15 s pass with no reboot),
 * APT_HardwareResetAsync. Returns only on failure of both. */
int32_t sv_reboot(uint64_t tid, bool hard, char* report, size_t n);
/* NDM's infrastructure hold (on) or its release (off). */
int32_t sv_ndm_hold(bool on);

#define SV_LAUNCH_ARGS_FILE "sdmc:/3ds/ctrdk-launch-args.txt"

/* ---- dbg.c: the debugger (docs/CTR_DEVKIT_PLAN.md "Debugger") ---- */
#define SV_SNAP_DIR "sdmc:/3ds/ctrdk/snap"
#define SV_SNAP_KEEP 16 /* snap_NNN.txt files kept */
typedef void (*SvDbgLine)(void* user, const char* line);
typedef struct {
    uint32_t tid, pc, lr, sp;
} SvDbgThread;
/* Attaches to pid, writes every thread's registers and the first stack_bytes (<= 1024) of its stack
 * as "snap"/"thread"/"regs"/"stack" lines to out (when set) and to a new SV_SNAP_DIR file (save;
 * its path in path), fills brief (tid, pc, lr, sp per thread), detaches. The game is stopped for
 * the time it takes (logged; tens of ms). Returns 0 or the attach result. */
int32_t sv_dbg_snapshot(uint32_t pid, const char* why, uint32_t stack_bytes, bool save, SvDbgLine out, void* user,
                        SvDbgThread* brief, int* nbrief, int max_brief, char* path, size_t path_n);
/* gdb: attach to a running pid, or launch tid suspended at its entry (NS launch with PM's debug
 * queue), then serve the GDB remote protocol on fd until gdb detaches or goes away. The game is
 * always detached (running) afterwards. */
int32_t sv_dbg_attach_pid(uint32_t pid);
int32_t sv_dbg_launch_attach(const SvConfig* cfg, uint64_t tid, const char* switches, char* report, size_t n);
int sv_dbg_gdb_serve(int fd);
void sv_dbg_detach_all(void);

#endif
