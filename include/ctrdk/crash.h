/* ctr-devkit crash: crash and hang handler for libctru homebrew.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * One report path serves CPU exceptions, crash_fatal(), the hang watchdog
 * and svcBreak (link with -Wl,--wrap=svcBreak to catch libctru and citro3d
 * panics). A report is a run of lines starting with "[CRASH]", the first
 * one tagged with the format version ("[CRASH] v1 data abort ..."). They go
 * to the app's line sink, the debugger (svcOutputDebugString) and an
 * optional report file (appended, kept across boots). Then a crash screen
 * shows what happened on the top screen and the call chain on the bottom
 * one until START or a timeout, and the process ends with svcExitProcess.
 *
 * Every thread calls crash_thread_register() at its entry: that installs
 * the handler for the thread (one shared handler stack) and records the
 * thread's name, a handle and its stack bounds, for the stack scan and the
 * watchdog's thread dump.
 *
 * The watchdog thread (core 1, lowest priority) reports a hang when the app
 * makes no crash_wd_progress() call for watchdog_seconds while it is in the
 * foreground, and ends the process when a report itself takes too long.
 *
 * Usage:
 *     CrashConfig cfg = {0};
 *     cfg.app_name = "My App";
 *     cfg.report_path = "sdmc:/3ds/myapp/crash.txt";
 *     cfg.watchdog_seconds = 10;
 *     crash_init(&cfg);                     // in main, first thing
 *     extern u32 __stacksize__;            // libctru's main thread stack size
 *     crash_thread_register("main", __stacksize__);
 *     for (;;) { crash_wd_progress(); ... } // once per frame
 */
#ifndef CTRDK_CRASH_H
#define CTRDK_CRASH_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CRASH_REPORT_VERSION 1

/* Filled by the app's app_info callback during a report. Every field may be
 * left NULL. The strings must stay valid until the callback's caller is
 * done with them (static storage is the safe choice). */
typedef struct {
    const char* build;       /* "#171 2681d5eb": names the ELF for the report resolver */
    const char* phase;       /* what the app is doing ("game frame") */
    const char* scene_label; /* what a scene is called ("map"); NULL = "scene" */
    const char* scene;       /* the current scene */
    const char* memory_note; /* appended to the memory line ("QTM on") */
    const char* lines[4];    /* extra report lines, written as "[CRASH] <line>" */
    /* Largest free linear block in bytes, for the memory line; NULL = not shown. Called on the crash path: it
     * must be bounded and must not block (the game side owns the allocator, so the library does not guess). */
    unsigned (*linear_largest)(void);
    /* Writes the uptime text ("uptime 1:23:45") into out (n bytes) for the bottom screen's last row, right-aligned;
     * NULL = not shown. Called on the crash path: no locks, no allocation (read the system tick and format). */
    void (*uptime_text)(char* out, int n);
} CrashAppInfo;

/* When a shutdown hook runs. Hooks of a stage run in ascending order. */
typedef enum {
    CRASH_STAGE_SCREEN = 0, /* before the crash screen: take the GPU down (must not wait for other threads) */
    CRASH_STAGE_REPORT_END, /* after the screen, at the end of a complete report: release audio */
    CRASH_STAGE_EXIT,       /* every exit the library makes, before aptExit: hand services back (an app's GPU hook:
                             * reset a hung GPU, gfxExit, so the HOME Menu gets a working GPU), restore system
                             * settings, close files. Each hook bounds its own waits; the watchdog deadline (6 s)
                             * and the guard end the process if one does not return. */
    CRASH_STAGE_COUNT
} CrashStage;

/* One thread's registers from outside the process (a debugger: the ctr-devkit supervisor). */
typedef struct {
    uint32_t tid, pc, lr, sp;
} CrashRemoteThread;

/* Why the library asks the app to end the process (CrashConfig.on_exit_request). */
typedef enum {
    CRASH_EXIT_CRASH = 0,         /* an exception or fatal, after the report and the screen */
    CRASH_EXIT_WATCHDOG = 1,      /* a deadline of the report or of an exit passed, or the monitor could not report */
    CRASH_EXIT_RECOVERY = 2,      /* the recovery service ends the process */
    CRASH_EXIT_RECOVERY_CHAINLOAD = 3, /* ... and starts the next title (the chainloader is set) */
    CRASH_EXIT_START = 4,         /* START on the crash screen */
    CRASH_EXIT_HANG = 5,          /* a hang report for "no frame" ended: key, timeout or the recovery bound */
    CRASH_EXIT_HANG_SLOW = 7,     /* ... for "too few frames in the window" */
    CRASH_EXIT_HANG_BOOT = 8,     /* ... for "no frame since start" */
    CRASH_EXIT_RECOVERY_TIMEOUT = 6, /* recovery mode waited recovery_wait_seconds and nobody asked for an exit */
    CRASH_EXIT_APP_HANG = 16      /* + the code of CrashHealth: a hang the app's health check found (16 + code) */
} CrashExitWhy;

/* The app's health check (CrashConfig.health): one call per second from the monitor thread. */
typedef struct {
    int code;        /* out: > 0 names the hang class (the exit request carries CRASH_EXIT_APP_HANG + code) */
    int no_io;       /* out: the card is suspected: the report writes no file and does no sync (ring and screen only) */
    char detail[120]; /* out: one line for the report */
} CrashHealth;

typedef struct {
    const char* app_name;    /* crash screen title: "<app_name> crashed" */
    const char* report_path; /* report file, appended; NULL = none. Written with open/write, no heap */
    /* Every report line (with its '\n'), for the app's log. Called on the
     * crashing thread: it must not take locks another thread may hold. */
    void (*line_sink)(const char* line, int len, void* user);
    void (*app_info)(CrashAppInfo* out, void* user);
    /* Informational messages (not reports): level 0 error, 1 warning, 2 info. */
    void (*log)(int level, const char* text, void* user);
    int watchdog_seconds;    /* hang limit; 0 = no hang detection (report deadlines still apply) */
    int screen_wait_seconds; /* crash screen timeout; 0 = 300, negative = no wait (the exit follows at once) */
    /* true: svcBreak is turned into a report (needs -Wl,--wrap=svcBreak).
     * false: a wrapped svcBreak goes to the real one. */
    bool wrap_svcbreak;
    /* First thing in a report, before any card write, the thread dump, the hooks or the screen: hand the
     * process to a recovery service (devupdate_enter_recovery). report is the report text, which keeps
     * filling while the report runs. Return true if it took over; from then on no crash path ends the
     * process by itself: a missed report deadline leaves the crashed thread where it is (the watchdog
     * thread then polls START), the guard is disarmed, a second fault only parks its thread (except on a
     * crash_thread_essential thread). The crash screen says "recovery: the updater waits for the PC" and
     * the crashed thread waits for START or crash_recovery_exit(). Must only signal (no I/O, no locks).
     * NULL or false: the normal screen wait and exit. */
    bool (*on_recovery)(const char* report, void* user);
    void* user;
    /* Self tests (the app reads its own switches and fills these):
     * test = "self", "null", "undef", "boot-fatal" (run by crash_start), or
     * "segv", "fatal", "break", "hang" (run on the thread that calls
     * crash_wd_progress, at its test_frame-th call). */
    const char* test;
    int test_frame;          /* 0 = 60 */
    uintptr_t test_addr;     /* address the "null" test writes */
    uint64_t boot_tick;      /* svcGetSystemTick at process start, for "uptime"; 0 = at crash_setup */
    const char* screen_dump; /* test aid: path prefix; once the crash screen is drawn both screens are written as
                                <prefix>_top.ppm and <prefix>_bottom.ppm; NULL = off */
    /* Hang reports (watchdog): the kernel's svcGetThreadContext is a stub, so the app cannot read
     * its other threads' registers. When set, the report asks this for them (e.g. the supervisor's
     * debugger snapshot, ctrdk_supervisor_snapshot): fills up to max entries, returns the count or
     * a negative error; snap_index names the saved snapshot. Called on the watchdog's report thread;
     * it may block (the report's 5 s deadline covers it). NULL = none. */
    int (*remote_threads)(CrashRemoteThread* out, int max, uint32_t* snap_index, void* user);
    /* The app's one exit controller. Set: every exit the library would make (after a crash, a watchdog deadline,
     * START, crash_recovery_exit) is this call (why is a CrashExitWhy) and nothing else: the library neither runs
     * the EXIT hooks nor calls aptExit or svcExitProcess itself, and the calling thread then parks. It must only
     * record the request and signal (no I/O, no waits). NULL: the library ends the process itself (the fallback
     * for apps without a controller). */
    void (*on_exit_request)(int why, void* user);
    /* The guard (crash_guard_arm) expired: the controller is stuck. The app's last-resort exit (reset guarded and
     * bounded, gfxExit bounded, aptExit bounded, then the process ends). Called on the guard thread (16 KiB stack).
     * NULL: the library ends the process. */
    void (*on_guard_expired)(const char* what, void* user);
    /* Clock of the library's deadlines (guard, report, exit), in ms. NULL: the uptime. An app gives its owned-time
     * clock, so HOME, an applet and sleep are not counted (a deadline must not fire while the GPU is released). */
    uint32_t (*owned_ms)(void* user);
    /* Progress watchdog (all in the monitor thread, which depends on no app thread, no log and no GPU):
     * slow_window_seconds > 0: when fewer than slow_min_frames frame-progress calls happen in a window of that length
     * (a held watchdog, an inactive app and a suspend restart the window) the process is hung, though frames still move.
     * boot_limit_seconds > 0: no frame at all for that long after start is a hang as well (0 = not checked). */
    int slow_window_seconds;
    int slow_min_frames;
    int boot_limit_seconds;
    /* The app's own health check, called once per second while the watchdog is armed (not held, app active, not
     * asleep). It must only read counters (no locks, no I/O). Return nonzero for a hang and fill *out. NULL: none. */
    int (*health)(CrashHealth* out, void* user);
    /* Screen wait of a hang report in seconds (0 = 30, negative = none). A crash uses screen_wait_seconds. */
    int hang_wait_seconds;
    /* Recovery mode (the updater's server stays up) ends after this many seconds with CRASH_EXIT_RECOVERY_TIMEOUT
     * (0 = 600). A running request (recovery_busy true) extends it. */
    int recovery_wait_seconds;
    bool (*recovery_busy)(void* user);
    /* Dump directory (dump.h): every crash and hang report writes the CPU files and the app's providers there, before
     * the screen. NULL = no dump. Added last: an app that zero-fills the config is unchanged. */
    const char* dump_dir;
    /* true: a fault or hang writes the full dump (ctrdk_dump_full) instead of the small set. */
    bool dump_full_on_fault;
} CrashConfig;

/* crash_setup + crash_start. */
void crash_init(const CrashConfig* cfg);
/* Copies the config and installs the handler on the calling thread. No
 * threads are started. Safe to call before the app's log exists if the sink
 * copes with that. */
void crash_setup(const CrashConfig* cfg);
/* Starts the watchdog and guard threads and runs a boot self test if one is set. Optional: without it the
 * handlers, fatals, the crash screen and the report file still work, but there is no hang detection and no
 * time limit on a report or on the crash exit (an app's "nothing in the background" mode may skip it). */
void crash_start(void);

/* Call at each thread's entry (including main). stack_bytes is the thread's
 * stack size; the unused part is filled with a pattern. Up to 24 threads. */
void crash_thread_register(const char* name, unsigned stack_bytes);
/* Installs the handler on the calling thread only (no registry entry). */
void crash_install_handler(void);
/* The calling (registered) thread is the recovery service itself: a fault on it while recovery runs ends
 * the process (nobody would serve the PC any more); a fault on any other thread then only parks it. */
void crash_thread_essential(void);

/* Up to 8 hooks per stage. */
void crash_add_shutdown_hook(CrashStage stage, void (*fn)(void* user), void* user, int order);

/* Watchdog. progress: once per frame from the main loop. hold: a long
 * legitimate wait (saving), nestable. quiesce: before a normal exit, waits
 * up to 1 s for holds to end, then stops the watchdog. */
void crash_wd_progress(void);
void crash_wd_hold(bool hold);
void crash_wd_quiesce(void);
/* Exit path, after crash_wd_quiesce: ends the watchdog monitor and the guard thread and joins them (at most
 * timeout_ms in all). Returns how many did not end. The guard (which ends the process when a checkpoint is missed)
 * stops last, so the exit is guarded until then. Call it after the last step that could hang. */
int crash_stop_threads(unsigned timeout_ms);
int crash_wd_held(void);
/* Test only (a Debug-mode switch): pretend the app is suspended (HOME Menu, sleep). Every watchdog, progress, boot and
 * health check and every crash-screen timeout then takes the same exemption as a real suspend (crash_away). */
void crash_test_away(bool on);
/* 1 while the app is suspended (HOME Menu, an applet, sleep) or a test pretends so: no frames is then not a hang. */
int crash_away(void);
/* Call from a thread that keeps ticking while the game thread may not (the vblank thread). */
void crash_wd_alive(void);
uint32_t crash_frame_count(void);

/* A report of kind "fatal" with the message, then the exit. */
void crash_fatal(const char* fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
/* The same, with the caller's pc and sp given (for an app's own wrapper). */
void crash_vfatal_at(uint32_t pc, uint32_t sp, const char* fmt, va_list ap) __attribute__((noreturn));
/* Runs a self test now: "segv", "null", "undef", "fatal", "break", "hang", "self". */
void crash_test(const char* kind);

/* The crash exit: waits for holds (up to 1 s), runs the EXIT hooks, aptExit
 * (the HOME Menu takes the screens back; bounded by the watchdog) and ends the
 * process with svcExitProcess. */
void crash_exit_process(void) __attribute__((noreturn));
/* The app's exit controller has taken over: the watchdog monitor only counts (no hang report, no recovery attempt,
 * no deadline exit). The guard stays armed as the last resort. */
void crash_exit_mode(void);
/* The library's one place that ends the process (crash/exitprims.c): aptExit first when chainload is true, then
 * svcExitProcess. Only the library's fallback exit and the guard's last resort call it; an app with an exit
 * controller never reaches it (CrashConfig.on_exit_request). */
void ctrdk_crash_end_process(bool chainload) __attribute__((noreturn));
/* From a recovery service: ends the crashed thread's wait. chainload: run
 * aptExit() before the exit, so a chainloader set with aptSetChainloader*
 * takes effect. */
void crash_recovery_exit(bool chainload);
/* The last-resort guard: a thread of its own that does no I/O and takes no lock. If a checkpoint is armed and
 * not disarmed in ms, it ends the process with svcExitProcess (so the HOME Menu or a supervisor can start
 * the app again) instead of leaving a console with a stuck process and nobody listening. The crash path
 * arms it itself (report, exit); an app arms it around its own waits that depend on a service or on
 * another thread (a relaunch, an update). what is only for the debugger's log line and must stay valid
 * (a literal). One checkpoint at a time: a later arm replaces the earlier one. */
void crash_guard_arm(const char* what, unsigned ms);
void crash_guard_disarm(void);
/* Whether the report file was opened and written (for the crash screen). */
bool crash_report_file_ok(void);

#ifdef __cplusplus
}
#endif

#endif
