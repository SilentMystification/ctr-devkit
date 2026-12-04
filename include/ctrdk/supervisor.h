/* ctr-devkit supervisor: an optional, development-only system module that stays reachable on the
 * network while the app is hung, crashed, killed, boot-looping or not running, and the in-app
 * client API that installs, starts, checks and removes it.
 *
 * Development builds only. Never ship the supervisor or call these functions in a release build.
 * Design and the facts behind it: docs/CTR_DEVKIT_PLAN.md, "Supervisor".
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_SUPERVISOR_H
#define CTRDK_SUPERVISOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The supervisor's title: a system module (high word 00040130) whose low byte is 02. PM panics
 * when NATIVE_FIRM launches a 00040130 title whose low byte is not 02 (Luma3DS pm, launch.c). */
#define CTRDK_SV_TITLE_ID 0x0004013000FD8A02ULL
#define CTRDK_SV_PORT 5051
/* Configuration, read at the supervisor's start and again before each request (port= only at the
 * start). Lines "key=value":
 *   enabled=1         REQUIRED: written by ensure() only, i.e. only by an app that opted in. Without it
 *                     the module ends at once at start (before any service or thread: zero load), so a
 *                     module that is installed but not wanted does nothing. install() never writes it;
 *                     uninstall() removes the file.
 *   port=N            TCP port (default 5051)
 *   game=<16 hex>     the watched title (written by ensure() and install())
 *   dir=<path>        the app's own folder, served read-only by `files` (written by ensure(): the
 *                     app's working directory)
 *   token=<text>      shared secret, checked as devupdate checks its token
 *   watch=N           watchdog armed at start with N s (default 0: off until the PC arms it)
 *   max_relaunches=N  automatic relaunches per push (default 2)
 *   recover=0|1       the watchdog may reboot the console when a running game does not move (default 1; 0: it
 *                     logs and disarms). A game that still runs is never ended; the ladder is NS_RebootToTitle,
 *                     APT_HardwareResetAsync, PTMSYSM_RebootAsync, svcKernelSetState(7)
 *   reboot_max=N      ladder runs per reboot_window_s, counted in sdmc:/3ds/ctrdk/sv_reboots.txt (default 3)
 *   reboot_window_s=N the window in seconds (default 1800)
 *   relaunch_on_exit=0|1  relaunch a game whose process is gone (default 0: a clean exit to HOME stays)
 *   resume=0|1        after a ladder reboot, launch the game again with its last switches (default 1; needs the
 *                     supervisor to start after the reboot: the game's ensure(), or autostart)
 * State on the SD, written only on state changes: sv_state.txt (current), sv_crumbs.log (history).
 *   terminate_ms=N    PM's grace before it ends the game by force (default 3000)
 *   gpureset=0|1|2    between terminate and launch: 0 off, 1 ResetGpuCore only, 2 also with the
 *                     GPU right (default 2)
 *   launch=ns|pm      launch the game through NS (default) or PM
 *   launch_flags=N    PM launch flags for that call (default 1, PMLAUNCHFLAG_NORMAL_APPLICATION)
 *   ndm_hold=0|1      hold NDM's infrastructure state as Rosalina does (default 0)
 *   log=0|1           append to CTRDK_SV_LOG (default 1) */
#define CTRDK_SV_CONFIG "sdmc:/3ds/ctrdk/supervisor.cfg"
#define CTRDK_SV_LOG "sdmc:/3ds/ctrdk/supervisor.log"
/* The stage file: the module overwrites it at each start-up step ("step: result", the last 8 steps,
 * flushed and synced), so a silent stop is readable even when CTRDK_SV_LOG could not be written. */
#define CTRDK_SV_STAGE "sdmc:/3ds/ctrdk/sv_stage.txt"
/* The heartbeat service (one IPC port; the supervisor registers it). Command 3 (header 0x00030000)
 * answers the last stage: word 1 result, word 2 text length, then the text in words. */
#define CTRDK_SV_SERVICE "ctrdk:sv"

/* Commands. 1 (ping), 2 (push) and 6 (files) have devupdate's numbers and wire format; the
 * supervisor's own commands are 0x100 and up, so they never collide with devupdate's. The header is
 * devupdate's 64-byte CDU1 header. */
enum {
    CTRDK_SV_CMD_PING = 1,
    CTRDK_SV_CMD_PUSH = 2,
    CTRDK_SV_CMD_FILES = 6,
    CTRDK_SV_CMD_STATUS = 0x101,
    CTRDK_SV_CMD_TERMINATE = 0x102,
    CTRDK_SV_CMD_LAUNCH = 0x103,
    CTRDK_SV_CMD_WATCH = 0x104,
    CTRDK_SV_CMD_REBOOT = 0x105,
    CTRDK_SV_CMD_EXIT = 0x106,
    CTRDK_SV_CMD_TITLE = 0x107,     /* launch another title (ftpd, ...) */
    CTRDK_SV_CMD_SNAP = 0x108,      /* debugger: thread snapshot of the game */
    CTRDK_SV_CMD_GDB = 0x109,       /* debugger: GDB remote protocol on the socket */
    CTRDK_SV_CMD_AUTOSTART = 0x10A, /* the power-on start switch */
    CTRDK_SV_CMD_SELFTEST = 0x10B,  /* the module checks itself (no PM call, the game is not touched) */
};

/* ---- Power-on start (docs/CTR_DEVKIT_PLAN.md "Supervisor: autostart"; default off) ----
 *
 * Luma3DS starts no extra module at boot (F2). The one hook is its ExHeader override: with "Enable
 * game patching" on, loader takes /luma/titles/<TID>/exheader.bin for that title (loader.c
 * GetProgramInfoImpl, patcher.c loadTitleExheaderInfo), and PM loads every dependency listed there
 * before the title (pm launch.c loadWithDependencies). So "on" writes the HOME Menu's ExHeader with
 * the supervisor added as a dependency; "off" removes the file. The HOME Menu's ExHeader is not
 * readable from an app: the owner dumps it once (GodMode9) to CTRDK_SV_AUTOSTART_BASE.
 * Escapes, so a bad module never blocks the console's boot:
 *   - Luma3DS's boot menu (hold SELECT at power-on): turn off "Enable game patching" (no override
 *     is read) or "Enable loading external FIRMs and modules" (no SD module is loaded);
 *   - hold L+R at power-on: the supervisor ends at once when it was started at boot;
 *   - CTRDK_SV_NOAUTOSTART present: the same, and "on" is refused;
 *   - "on" is refused unless the module runs now from the SD route (it loaded and started once). */
#define CTRDK_SV_AUTOSTART "sdmc:/3ds/ctrdk/autostart"
#define CTRDK_SV_NOAUTOSTART "sdmc:/3ds/ctrdk/noautostart"
#define CTRDK_SV_AUTOSTART_BASE "sdmc:/3ds/ctrdk/autostart_base_exheader.bin"

/* on 1: enable, 0: disable, -1: only report. Returns 1 on, 0 off, or a negative error; why gets one
 * line (the override's path, or why "on" was refused). */
int ctrdk_supervisor_autostart(int on, char* why, size_t n);
/* The same, shared by the client and the module (supervisor/autostart.c); running: the module runs. */
int ctrdk_sv_autostart_apply(int on, bool running, char* why, size_t n);

/* ---- Debugger link from the app (docs/CTR_DEVKIT_PLAN.md "Debugger") ---- */

typedef struct {
    uint32_t tid, pc, lr, sp;
} CtrdkSvThread;

/* Asks the supervisor for a thread snapshot of this process (service command 2): it attaches as a
 * debugger, saves every thread's registers and stack top to sdmc:/3ds/ctrdk/snap/snap_NNN.txt,
 * detaches, and returns here. For a hang report: the kernel's svcGetThreadContext is a stub, so the
 * app cannot read its own other threads' registers. Blocks the calling thread for the snapshot
 * (tens of ms); every other thread of the process is stopped meanwhile. Fills up to max entries;
 * returns the thread count (>= 0), or a negative result (no supervisor, attach failed). snap_index
 * gets NNN. */
int32_t ctrdk_supervisor_snapshot(CtrdkSvThread* out, int max, uint32_t* snap_index);

/* The module's last stage line through ctrdk:sv command 3 (no PM, no network). Returns 0 or a negative
 * or libctru result (-1: the service is not registered). */
int32_t ctrdk_supervisor_stage(char* out, size_t n);

/* Heartbeat flags. */
#define CTRDK_SV_HB_PAUSED 1u   /* a menu or an update holds the game loop (never "hung") */
#define CTRDK_SV_HB_LOADING 2u  /* a load (the watchdog limit is 4 times longer) */
#define CTRDK_SV_HB_RECOVERY 4u /* the crash screen waits for the PC (never "hung") */
/* Before its first heartbeat after a launch, a game also gets the 4 times longer limit. */

/* ---- Boot safety (docs/CTR_DEVKIT_PLAN.md "Supervisor: boot safety") ----
 *
 * A system module is loaded by Luma3DS's loader, and every load failure there (a code read, a
 * size check, svcCreateProcess) ends in loader's panic(): the whole console stops, and the app
 * that asked never gets an answer. So the client never starts the supervisor blind:
 *   - CTRDK_SV_KILL present: never started (the owner's switch; create it with any file manager);
 *   - CTRDK_SV_PENDING present: the last start never returned (the console died in it): never
 *     started again until an install, an uninstall or ctrdk_supervisor_clear_block();
 *   - a preflight reads the module the way loader will and checks what loader checks first; a
 *     failure is written to CTRDK_SV_FAILED and nothing is started;
 *   - only then CTRDK_SV_PENDING is written, PM starts the module, and the marker is removed.
 *
 * Where the module comes from (the "route"):
 *   SD   (the default) CTRDK_SV_SD_CXI, which Luma3DS's loader uses for this title when its option
 *        "Enable loading external FIRMs and modules" is on (loader.c RegisterProgram). The loader
 *        reads that file itself: no title database, no FS content archive.
 *   NAND the AM-installed title. Used only when CTRDK_SV_ALLOW_NAND exists: on the owner's New 3DS
 *        loader failed to read this title's code from NAND (2026-11-30, FS result 0xE0C046F8). */
#define CTRDK_SV_SD_CXI "sdmc:/luma/sysmodules/0004013000FD8A02.cxi"
#define CTRDK_SV_PENDING "sdmc:/3ds/ctrdk/sv_launch.pending"
#define CTRDK_SV_FAILED "sdmc:/3ds/ctrdk/sv_launch.failed"
#define CTRDK_SV_KILL "sdmc:/3ds/ctrdk/nosupervisor"
#define CTRDK_SV_ALLOW_NAND "sdmc:/3ds/ctrdk/sv_nand"

enum { CTRDK_SV_ROUTE_NONE = 0, CTRDK_SV_ROUTE_SD = 1, CTRDK_SV_ROUTE_NAND = 2 };
enum {
    CTRDK_SV_BLOCK_NONE = 0,
    CTRDK_SV_BLOCK_KILL = 1,      /* CTRDK_SV_KILL exists */
    CTRDK_SV_BLOCK_PENDING = 2,   /* the last start never returned */
    CTRDK_SV_BLOCK_PREFLIGHT = 3, /* the last preflight (or start) failed: CTRDK_SV_FAILED */
};
/* Results of the client calls besides libctru's. */
#define CTRDK_SV_ERR_BLOCKED (-20)     /* a block above is set: nothing was started */
#define CTRDK_SV_ERR_LUMA_OPTION (-21) /* SD route without Luma3DS's external-modules option */
#define CTRDK_SV_ERR_PREFLIGHT (-22)   /* the module would not load (why: CTRDK_SV_FAILED) */

typedef struct {
    bool installed;          /* a route has a module to start (route != NONE) */
    bool running;            /* a process with the title ID runs */
    bool running_known;      /* false: the process list could not be read (not Luma3DS, or an emulator) */
    uint16_t version;        /* installed NAND title version (0 if none) */
    int route;               /* CTRDK_SV_ROUTE_* the next start uses */
    int blocked;             /* CTRDK_SV_BLOCK_* */
    bool nand_installed;     /* AM lists the title on NAND */
    bool sd_cxi;             /* CTRDK_SV_SD_CXI exists */
    bool luma_ext_modules;   /* Luma3DS's "external FIRMs and modules" option is on (and Luma runs from SD) */
    char why[120];           /* the block's text (CTRDK_SV_FAILED's first line), "" when none */
} CtrdkSvStatus;

/* Removes CTRDK_SV_PENDING and CTRDK_SV_FAILED (not CTRDK_SV_KILL): the next ensure() tries again. */
void ctrdk_supervisor_clear_block(void);

typedef struct {
    int32_t result;          /* 0, or the failing call's Result */
    const char* stage;       /* "open", "am-start", "am-write", "am-finish", "launch", "terminate", "delete" */
    bool started;            /* the supervisor runs now */
    bool reboot_needed;      /* true only when it is installed but could not be started */
} CtrdkSvResult;

/* Where it stands. Never blocks for long (AM and the process list only). */
int32_t ctrdk_supervisor_status(CtrdkSvStatus* out);

/* (Opt-in rule) An app that does not want the supervisor must call none of: ensure(), heartbeat(), status(),
 * autostart() or snapshot(): they open pm:app, am:net, srv lookups or a thread. install() starts the module
 * only when CTRDK_SV_CONFIG already has enabled=1; otherwise it only installs, and ensure() starts it. */

/* Installs the supervisor CIA at cia_path (sdmc:/... or romfs:/...), writes CTRDK_SV_CONFIG with
 * game_title_id and port (0 = CTRDK_SV_PORT) and clears the boot-safety block. It never starts the module
 * (start path 2026-12-03): the one start is ensure(), called once by an opted-in app after its first frames,
 * under the PM lock and at most once per 60 s. Route SD (default): the CIA's NCCH content is written to CTRDK_SV_SD_CXI; refused
 * with CTRDK_SV_ERR_LUMA_OPTION (stage "luma-option") when Luma3DS's external-modules option is off.
 * Route NAND (CTRDK_SV_ALLOW_NAND exists): AM installs the CIA to NAND. An older running supervisor
 * is ended first (PM, 3 s), so this is also the update path. The CIA must carry CTRDK_SV_TITLE_ID;
 * anything else is refused. Needs pm:app (and am:net for NAND). */
int32_t ctrdk_supervisor_install(const char* cia_path, uint64_t game_title_id, uint16_t port, CtrdkSvResult* out);

/* Ends the supervisor (PM, 3 s), deletes CTRDK_SV_SD_CXI and its NAND title (whichever exist), and
 * removes CTRDK_SV_CONFIG and the boot-safety block files. */
int32_t ctrdk_supervisor_uninstall(CtrdkSvResult* out);

/* Starts the supervisor when it is installed and not running; does nothing otherwise. For the
 * app, ONCE, after its first frames (not at boot: PM and NS are busy with the app's own start then;
 * incident 2026-12-03). Never from a loop or a second thread. Cheap when it already runs
 * (PM returns at once for a running title). When it is installed, it also writes this app's title
 * ID (game=) and working directory (dir=) to CTRDK_SV_CONFIG if they changed, so the supervisor
 * watches the app that started it. Every start is guarded (boot safety above). Returns 0, the PM
 * result, or CTRDK_SV_ERR_BLOCKED / CTRDK_SV_ERR_PREFLIGHT. */
int32_t ctrdk_supervisor_ensure(void);

/* The same one start on its own thread (lowest priority), for an app whose frame thread must never wait on PM or AM
 * (the start can take about 10 s). Once only: a second call returns 0 and does nothing. Returns 1 when the thread
 * runs, -1 when it could not be made. done (optional) is called on that thread when the start ended, with ensure()'s
 * result and the time in ms. */
int ctrdk_supervisor_ensure_async(void (*done)(int32_t result, uint32_t ms, void* user), void* user);

/* Exit path: ends the heartbeat thread and the ensure thread and joins them (at most timeout_ms each). Returns how
 * many did not end (the ensure thread inside a slow PM call). After it no supervisor thread is started again. */
int ctrdk_supervisor_stop(unsigned timeout_ms);

/* Once per frame (or less often) from the app's frame loop. It only stores frame and flags
 * (CTRDK_SV_HB_*) and never blocks: a low-priority client thread, made on the first call, sends the
 * latest values to the supervisor's service once per second. Without the supervisor it does
 * nothing but look for the service once every 10 s; it never calls ensure() or PM (the app calls
 * ensure() once, after its first frames). When devupdate is
 * linked, the thread adds CTRDK_SV_HB_PAUSED while an update holds the app and CTRDK_SV_HB_RECOVERY
 * in recovery mode. */
void ctrdk_supervisor_heartbeat(uint32_t frame, uint32_t flags);

/* HOME, sleep and the power menu are normal: the game's frame counter stops there, and the supervisor must never call that
 * a hang (no reset, no reboot). The client already registers its own libctru APT hook (on the first
 * ctrdk_supervisor_heartbeat call) that sets CTRDK_SV_HB_PAUSED between APT_HOOK_ONSUSPEND and ONRESTORE and between
 * ONSLEEP and ONWAKEUP, so a game that runs aptMainLoop needs nothing more. A game that handles APT in another way
 * (or wants it explicit) calls ctrdk_supervisor_set_suspended(true) when it is suspended or the console sleeps, and
 * (false) when it resumes or wakes. Both sources are independent; the heartbeat is paused while any is set. The supervisor
 * also restarts its hang timer after a sleep gap and after any pause, so the game gets a full watch time to move again. */
void ctrdk_supervisor_set_suspended(bool suspended);

/* The client thread's view: 1 a session to the service is open, 0 not; sent counts the heartbeats
 * the service took. For a status line. */
int ctrdk_supervisor_heartbeat_state(uint32_t* sent);

#ifdef __cplusplus
}
#endif

#endif
