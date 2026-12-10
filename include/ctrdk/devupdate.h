/* ctr-devkit devupdate: over-the-air CIA install and relaunch for libctru
 * homebrew, and a recovery mode after a crash. DEVELOPMENT USE ONLY: anyone
 * on the network can install a title while it runs (an optional token
 * limits that to whoever knows it).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * A server thread listens on a TCP port (default 5050). The PC tool
 * (devupdate/devupdate.py) sends a 64-byte header and a payload:
 *   ping     title ID, version, free space, whether it runs as a CIA or 3dsx
 *   push     a CIA, streamed into AM (no copy in RAM), CRC32-checked before
 *            the install is committed; on any error the install is cancelled
 *   restart  relaunch this title with the given switches
 *   report   the crash report and the app's log tail (recovery mode)
 *   launch   jump into an installed title (the bootstrap)
 *   files    put/get/ls/rm in one app-chosen SD folder (files_dir), CRC32-checked
 *   queue    add/list/clear/start/status: a list of test runs that the title
 *            works through by relaunching itself (see "Queue" below)
 *   reboot   dev recovery: the server thread reboots the console back into this title (always on; config no_reboot turns it off)
 *   set      "key=value" to the app's on_set callback while it runs (a live switch change, no relaunch)
 * The device answers with text lines and ends each request with "done" or
 * "error <code> <text>".
 *
 * Switches for the next launch travel as APT deliver arguments
 * (aptSetChainloaderArgs); devupdate_launch_args() reads them at boot. They
 * belong to that one launch: a cold start from the HOME Menu gets none.
 */
#ifndef CTRDK_DEVUPDATE_H
#define CTRDK_DEVUPDATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEVUPDATE_DEFAULT_PORT 5050
#define DEVUPDATE_MAX_ARGS 0x2F0 /* switch text per launch (APT allows 0x300 with the prefix) */

/* Where the files and queue commands put bytes on the SD card. All paths are
 * relative to the app's working directory (or absolute "sdmc:/..."). Every
 * callback may be NULL: a plain stdio default is used (fine for an app with
 * no SD layer of its own). An app that keeps SD access on one core passes
 * callbacks that queue the work there. All return 0 on success. */
typedef struct {
    /* offset 0 creates or truncates the file; later chunks follow in order */
    int (*write)(const char* path, uint64_t offset, const void* data, size_t n, void* user);
    int (*append)(const char* path, const void* data, size_t n, void* user);
    int (*rename)(const char* from, const char* to, void* user); /* replaces an existing target */
    int (*remove)(const char* path, void* user);
    int (*mkdir)(const char* path, void* user); /* 0 also if it exists */
    void (*flush)(void* user);                  /* everything queued so far has reached the card */
    /* whole file: malloc'd block with a NUL after the n bytes, NULL if absent */
    void* (*read)(const char* path, size_t* n, void* user);
} DevUpdateStore;

/* What an update is doing, for a progress screen (DevUpdateConfig.on_status). */
typedef enum {
    DEVUPDATE_PH_RECEIVING = 1, /* a CIA is arriving: done and total are bytes */
    DEVUPDATE_PH_CHECKING,      /* the CRC32 of the whole payload */
    DEVUPDATE_PH_INSTALLING,    /* AM writes from the staged copy, or AM_FinishCiaInstall (the commit) */
    DEVUPDATE_PH_RELAUNCHING,   /* the next launch is set; the process ends next. text: its switches */
    DEVUPDATE_PH_ERROR,         /* the request stopped; text says why; on_resume follows after a push */
    DEVUPDATE_PH_STEP,          /* a step began or ended (devupdate_progress has the list); text: its name */
    DEVUPDATE_PH_DONE           /* the request ended without a relaunch */
} DevUpdatePhase;

/* ---- Progress model ----
 * The library records every step a request really goes through (connection, the app's own steps such as the
 * game pause, receiving, the CRC check, the staging on the SD card, the AM install and commit, files and
 * queue commands, recovery mode, the relaunch) with its time, and the main stages of the request with the
 * current one. devupdate_format turns that into text lines for a progress screen. Written and read on the
 * server or recovery thread (on_status runs there). */
#define DEVUPDATE_STEP_NAME 30
#define DEVUPDATE_STEP_NOTE 20
#define DEVUPDATE_STEPS_KEPT 16 /* finished steps kept, the oldest are dropped */
#define DEVUPDATE_MAIN_MAX 4

typedef enum { DEVUPDATE_ST_PENDING = 0, DEVUPDATE_ST_ACTIVE, DEVUPDATE_ST_DONE, DEVUPDATE_ST_FAILED } DevUpdateState;

typedef enum {
    DEVUPDATE_REQ_NONE = 0,
    DEVUPDATE_REQ_PUSH,
    DEVUPDATE_REQ_RESTART,
    DEVUPDATE_REQ_LAUNCH,
    DEVUPDATE_REQ_FILES,
    DEVUPDATE_REQ_QUEUE,
    DEVUPDATE_REQ_PING,
    DEVUPDATE_REQ_REPORT,
    DEVUPDATE_REQ_RECOVERY, /* recovery mode starting (no PC request) */
    DEVUPDATE_REQ_QUEUE_RUN, /* a queue entry ended: the library relaunches for the next */
    DEVUPDATE_REQ_SET,       /* a live key=value change */
    DEVUPDATE_REQ_REBOOT,    /* dev recovery: reboot the console back into this title */
    DEVUPDATE_REQ_DUMP       /* the dump command (dump_cmd.c): list, now, full, parts */
} DevUpdateRequest;

typedef struct {
    char name[DEVUPDATE_STEP_NAME];
    char note[DEVUPDATE_STEP_NOTE]; /* "4.68 MB", "rc d8a083fa", "" */
    uint32_t ms;                    /* how long it took (running: so far, at the last update) */
    uint8_t state;                  /* DevUpdateState */
} DevUpdateStep;

typedef struct {
    uint32_t seq;      /* changes on every update */
    uint8_t request;   /* DevUpdateRequest of the request being shown */
    bool active;       /* the request is still running */
    bool recovery;     /* recovery mode (after a crash) */
    bool staged;       /* push through the SD card (--stage) */
    char peer[20];     /* the PC's address, "" if none */
    char incoming[40]; /* the PC tool's version text of the pushed build, "" if none */
    /* the request's main stages ("Receive CIA", "Install CIA", "Restart game"), in order */
    uint8_t nmain;
    const char* main_name[DEVUPDATE_MAIN_MAX];
    uint8_t main_state[DEVUPDATE_MAIN_MAX];
    uint32_t main_ms[DEVUPDATE_MAIN_MAX];
    /* the running step (cur.state ACTIVE) or the last one, with byte progress when bytes is set */
    DevUpdateStep cur;
    bool bytes;
    uint32_t done, total, rate_kib_s;
    uint32_t spin; /* advances on each received chunk, at most about 8 times a second */
    /* finished steps, oldest first */
    uint8_t nsteps;
    DevUpdateStep steps[DEVUPDATE_STEPS_KEPT];
    /* the failure (err_code 0: none) */
    int err_code;
    int32_t err_rc;
    uint32_t err_at;
    char err_stage[20];
    char err_text[64];
} DevUpdateProgress;

/* Line kinds from devupdate_format (the same order as FbTextKind in ctrdk/fbtext.h). */
typedef enum {
    DEVUPDATE_LINE_NORMAL = 0,
    DEVUPDATE_LINE_DIM,
    DEVUPDATE_LINE_TITLE,
    DEVUPDATE_LINE_ACTIVE,
    DEVUPDATE_LINE_DONE,
    DEVUPDATE_LINE_ERROR
} DevUpdateLineKind;

typedef struct {
    const char* title;   /* "My App updater" */
    const char* build;   /* the running build ("#745 457015be"), NULL = none */
    const char* footer;  /* the last row ("dev server 192.168.1.50:5050"), NULL = none */
} DevUpdateFormatInfo;

const DevUpdateProgress* devupdate_progress(void);
/* The whole screen as rows lines of cols characters (cols <= 64, NUL-terminated, not padded) in
 * lines[row * (cols + 1)], with a DevUpdateLineKind per row in kinds. Returns rows. */
int devupdate_format(const DevUpdateProgress* p, const DevUpdateFormatInfo* info, char* lines, uint8_t* kinds,
                     int cols, int rows);
/* "1.23 / 4.68 MB" (or KiB below 1 MiB); total 0: just done. */
void devupdate_fmt_bytes(char* out, size_t n, uint32_t done, uint32_t total);
/* "[#######-------]  45%" in width characters. */
void devupdate_fmt_bar(char* out, size_t n, int width, uint32_t done, uint32_t total);
/* One of - \ | / for a spin count. */
char devupdate_spinner(uint32_t spin);
/* An app's own steps inside a request (on_begin: "pause game"; on_ready: "wait for save write"): begin
 * ends a running step as done first. Server or recovery thread only (the callbacks run there). */
void devupdate_step_begin(const char* name);
void devupdate_step_end(bool ok, const char* note);

/* The shared updater screen: ctr-devkit draws the progress (devupdate_format) on the bottom screen while a request
 * holds the app (begin to resume), and in recovery mode once the PC sends a request. The app gives it only the
 * game-specific parts. Every callback runs on the server or recovery thread. */
typedef struct {
    /* Before on_begin, while the bottom screen is claimed: park the app at its next safe point and grey its top
     * screen. Bounded wait (the app picks the bound). Returns true when the app thread is parked (its GPU idle).
     * NULL: no pause (the update goes on with the app running). */
    bool (*pause)(void* user);
    /* After on_resume, before the bottom screen is released: undo pause (unmute, let the app draw again). NULL = none.
     * The error hold (a failed push keeps the updater screen up for a few seconds) is not in the library: the app
     * holds in its own on_resume, which runs before this callback. */
    void (*resume)(void* user);
    /* on=1: the bottom screen is the updater's; the app must not write it (log, HUD). on=0: released, the app
     * repaints its own bottom content. Not called in recovery mode (the crash screen owns the bottom then). */
    void (*claim_bottom)(bool on, void* user);
    /* The last row's text (server address, uptime), written into out (n bytes, NUL-terminated). Must not block.
     * NULL or an empty string = no footer. */
    void (*footer)(char* out, size_t n, void* user);
    const char* title; /* "My App updater"; NULL = "Updater" */
    const char* build; /* the running build line, NULL = none */
    /* true when the app's bottom screen may be drawn now (e.g. its console is up and not halted). NULL = always. */
    bool (*visible)(void* user);
} DevUpdateScreen;

typedef struct {
    uint16_t port;          /* 0 = 5050 */
    const char* token;       /* shared secret, up to 31 characters; NULL = none (LAN dev use only) */
    int core;                /* server and recovery threads; 0 = core 1 (falls back to core 0) */
    const char* version;     /* the app's version string, for ping */
    /* A 3dsx under the Homebrew Launcher refuses CIA installs unless this is
     * set (the generic bootstrap sets it). */
    bool allow_3dsx_install;
    const char* log_path;    /* the app's log, whose tail "report" sends; NULL = none */
    const char* report_path; /* the app's crash report file (ctrdk crash: report_path): "report" sends its tail when no
                                crash of this run left an in-memory report (a crash that never reached recovery, or the
                                launch after one); NULL = none */
    int recovery_net_seconds;    /* recovery ends the process if the network is not up in time; 0 = 30, negative =
                                    wait for it forever (the crash screen's START still ends the process) */
    uint32_t soc_buffer_size;    /* 0 = 0x80000; reserved at start if the app has not set up sockets */
    void* soc_buffer;            /* NULL = the kit allocates soc_buffer_size bytes with memalign. An app whose malloc heap is
                                    linear memory must pass its own page-aligned block in the normal heap area (libctru socInit
                                    fails with e0e01bf5 for a linear buffer); then soc_buffer_size is its size */

    /* A push or restart begins: pause the app at a safe point, quiet audio. */
    void (*on_begin)(void* user);
    void (*on_progress)(uint32_t done, uint32_t total, void* user);
    /* Every change of the progress model (devupdate_progress): steps, phases, and while bytes move at most
     * about 8 times a second. Called on the server thread, or on the recovery thread in recovery mode
     * (devupdate_in_recovery: draw with the CPU only then, e.g. ctrdk/fbtext.h; the GPU may be hung). Also
     * for requests that do not hold the app (ping, files, queue), outside on_begin/on_resume. text is NULL
     * or a short message that is only valid during the call. NULL: not called. */
    void (*on_status)(DevUpdatePhase phase, uint32_t done, uint32_t total, const char* text, void* user);
    /* At the start of the server and the recovery thread ("du-server", "du-recovery"), on that thread: the
     * app registers it with its crash handler (crash_thread_register; the recovery thread is the one that
     * must not die: crash_thread_essential). NULL: not called. */
    void (*on_thread)(const char* name, void* user);
    /* Installed (or restart): let running saves finish, close files. true =
     * relaunch now; false = the app calls devupdate_relaunch() later. */
    bool (*on_ready)(void* user);
    /* The request ended without a relaunch (it failed, or a push asked for
     * none) after on_begin: resume the app. */
    void (*on_resume)(void* user);
    /* Relaunch now: the chainloader and the arguments are set; the app ends
     * through its own exit path (exit() runs aptExit, which starts the next
     * title). NULL: the library only sets devupdate_relaunch_requested(),
     * which the app's main loop checks. */
    void (*on_relaunch)(void* user);
    /* Recovery mode ends the process: relaunch = the chainloader is set.
     * NULL: aptExit() when relaunching, then svcExitProcess(). */
    void (*on_recovery_exit)(bool relaunch, void* user);
    /* files and queue. files_dir (NULL = no files or queue commands) is the one
     * folder they may touch; the queue keeps queue.txt, state.txt, results.txt
     * and out/ in it. The store callbacks get the app's `user` pointer. */
    const char* files_dir;
    /* A second folder the PC may only read: "files get @/<path>", "files ls @/<dir>".
     * put, rm and queue refuse it (error 20). Read with stdio on the server
     * thread. NULL = none. */
    const char* files_ro_dir;
    /* A virtual file inside files_ro_dir (optional): the app serves "files get @/<rel>" from memory, e.g. its log
     * ring when the log is not on the card. Called on the server thread for every read-only get with the path
     * relative to files_ro_dir, before the folder is touched. Return (size_t)-1 when rel is not served now: the real
     * file is read as usual. Otherwise copy up to cap bytes of the virtual file, starting at byte offset off, into
     * out; return the count and set *total to the virtual file's size now (a stream that only grows may keep its
     * own count; bytes before the oldest it still holds are the app's to fill, e.g. with a "lost" note of the same
     * length, so the offsets the PC keeps stay valid). Must not block. */
    size_t (*virtual_read)(const char* rel, uint64_t off, void* out, size_t cap, uint64_t* total, void* user);
    const DevUpdateStore* store;     /* NULL = stdio */
    const char* queue_padfile_key;   /* switch word that gets an entry's padfile; NULL = "padfile" */
    /* The "set" command: the PC sent the text "key=value" (the arguments are split at the first '='; value may be
     * ""). Runs on the server thread, not the app's main thread: it only checks and queues, and the app applies the
     * change at its next frame boundary. Return 0 to accept (reply: a short text sent as "ok <reply>") or a
     * non-zero code to refuse (reply: the reason, sent as "error 30 <reply>"). reply has room for reply_n bytes and
     * starts as "". NULL: every set is refused. */
    int (*on_set)(const char* key, const char* value, char* reply, size_t reply_n, void* user);
    /* The "reboot" command (on whenever the server runs: the kit is a dev tool and a retail build does not link it; an app
     * that must refuse it sets no_reboot). For recovery from a dead GPU: the server thread, with no GPU or gfx call on the path,
     * flushes (on_reboot, optional: flush the app's log to the card; runs on the server thread; return non-zero to
     * refuse) and then reboots the console straight back into this title: NS_RebootToTitle(MEDIATYPE_SD, own title
     * ID, 0) over ns:s (the exheader needs "ns:s" in ServiceAccessControl). Fallback order, each step only when the
     * one before failed to start or did not end the process in 15 s: 1. NS_RebootToTitle (comes back in the app);
     * 2. APT_HardwareResetAsync (a hardware reset: comes back at the HOME Menu, not in the app). */
    bool no_reboot; /* default false = reboot allowed */
    int (*on_reboot)(void* user);
    /* The app's one exit controller (docs/PORT_3DS_EXIT_ROOTCAUSE.md). Set: the library never sets the chainloader,
     * ends a process or reboots the console itself; it only asks. kind: DEVUPDATE_EXIT_REBOOT (the "reboot"
     * command; the controller calls devupdate_reboot_own_title in its last state). A restart, push or launch is
     * on_relaunch (which the app turns into its exit request; the controller then calls devupdate_prepare_relaunch
     * in its last state), and a recovery exit is on_recovery_exit. Must only record the request and signal. */
    void (*on_exit_request)(int kind, bool relaunch, void* user);
    /* Informational messages: level 0 error, 1 warning, 2 info. */
    void (*log)(int level, const char* text, void* user);
    void* user;
    /* The shared updater screen (DevUpdateScreen). NULL = the app draws its own progress from on_status. */
    const DevUpdateScreen* screen;
} DevUpdateConfig;

/* Starts the server thread and prepares recovery mode (its thread, the
 * socket buffer, the AM session, the title ID). Returns 0 or an error. */
int32_t devupdate_start(const DevUpdateConfig* cfg);
#define DEVUPDATE_EXIT_REBOOT 1
/* The controller's last-state calls (exitprims.c): NS_RebootToTitle(SD, title) with the result, and the second step
 * of the reboot ladder, APT_HardwareResetAsync. Only the app's exit controller calls them. */
int32_t devupdate_reboot_own_title(uint64_t title_id);
int32_t devupdate_hardware_reset(void);
/* True when this process was started by our own devupdate_reboot_own_title (NS_RebootToTitle): the system then has no
 * HOME Menu, so an application jump (aptExit chainload) from this process hangs the console. A relaunch from such a
 * process must use devupdate_reboot_own_title(devupdate_next_title()) instead (the args reach the next process through
 * the args file). devupdate_next_title: the title the pending relaunch starts (own title for "self"). */
bool devupdate_launched_by_ns_reboot(void);
uint64_t devupdate_next_title(void);
/* The own title ID the reboot command targets (0 before devupdate_start). */
uint64_t devupdate_title_id(void);
/* The app's exit controller started: the server takes no new request (a running one finishes) and never ends the
 * process. devupdate_stop() then joins it. */
void devupdate_exit_begin(void);
void devupdate_stop(void);
/* The call devupdate_stop is in right now (or was in last): "join server", "join recovery", "close listener", "socExit",
 * "amExit". For an exit record that names the blocking call. */
const char* devupdate_stop_stage(void);
bool devupdate_running(void);

/* An update is installed and waits for the relaunch. */
bool devupdate_pending(void);
/* A request holds the app (between on_begin and on_resume, or a relaunch under way). The
 * supervisor client reports this as its "paused" heartbeat flag. */
bool devupdate_busy(void);
/* A relaunch was requested and on_relaunch is NULL: call devupdate_relaunch(). */
bool devupdate_relaunch_requested(void);
/* From the app's main thread: sets the chainloader (this title, or the
 * title a "launch" or bootstrap push named) with the requested arguments
 * and exits through exit(0). Under the Homebrew Launcher it jumps with
 * APT_PrepareToDoApplicationJump/APT_DoApplicationJump and returns; the
 * app's aptMainLoop then ends. */
void devupdate_relaunch(void);
/* Sets the chainloader for the pending relaunch without exiting, for apps
 * with their own exit path. */
void devupdate_prepare_relaunch(void);
/* The two halves of devupdate_prepare_relaunch, for an exit controller. The first writes the next launch's argument
 * file with raw FS calls (card I/O: call it before the card is stopped; bytes written, or negative on failure); the
 * second sets the chainloader and its arguments (memory only, no I/O). */
int devupdate_write_args_file(void);
void devupdate_set_chainloader(void);
/* The switch text the next launch of this title gets (as for a restart), for an app that
 * relaunches itself without a PC: set it, then devupdate_prepare_relaunch() and exit. */
void devupdate_set_next_args(const char* args);
/* Length of the switch text the next launch gets (without the library prefix), for logs. */
size_t devupdate_next_args_len(void);

/* The switch text this launch received as APT deliver arguments; "" if
 * none. Read once (the first call), any time, also before devupdate_start. */
const char* devupdate_launch_args(void);
const uint8_t* devupdate_launch_args_head(uint64_t* sender); /* first 16 bytes of the received deliver arg, and its sender */
void devupdate_launch_args_file(int* state, long* age); /* fallback file: -1 not looked, 0 absent, 1 stale, 2 used, 3 bad; age s */
void devupdate_launch_args_diag(int32_t* rc, bool* received, bool* prefix); /* APT_ReceiveDeliverArg result, received, our prefix seen */
/* This launch was started by devupdate (a restart, a push's relaunch, the
 * bootstrap's jump), even with no switches. */
bool devupdate_launched(void);
/* The version text the PC tool sent with the push being handled ("" if none): valid from on_begin on. */
const char* devupdate_incoming_version(void);
/* The running build's version (DevUpdateConfig.version) that relaunched this launch ("" if none or a cold start). */
const char* devupdate_launch_from(void);

/* From the app's crash handler, after its report and crash screen: wakes
 * the recovery thread prepared by devupdate_start and returns true (false
 * if devupdate is not running). The caller keeps its screen up and waits;
 * recovery ends the process through on_recovery_exit. */
bool devupdate_enter_recovery(const char* report);
bool devupdate_in_recovery(void);

/* ---- Queue ----
 * `queue add` stores entries on the card; `queue start` relaunches the title
 * for entry 1 with its switches (APT deliver arguments) plus
 * "<padfile key>=<files_dir>/<padfile>" and "ctrdkq=N". The launch that finds
 * ctrdkq=N is running entry N, and the library ends it when
 *   - a log line matches the entry's `until` regular expression (the app feeds
 *     its log lines to devupdate_queue_log_line), or
 *   - the entry's frame count is reached (the app calls devupdate_queue_frame
 *     once per frame), or
 *   - the app calls devupdate_queue_finish, or
 *   - the entry's timeout (seconds from process start) runs out, or
 *   - the app crashes into recovery mode (result "crash", the report is kept).
 * It then records one line in results.txt, moves the entry's `collect` paths to
 * out/<N>_<name>/, logs "[QUEUE] entry N <name> done result <result> ..." and
 * relaunches for entry N+1. After the last entry it logs "[QUEUE] done" and
 * relaunches with no switches (the title idles, reachable). */
bool devupdate_queue_active(void);               /* this launch runs a queue entry */
int devupdate_queue_entry(void);                 /* its number (1-based), 0 if none */
void devupdate_queue_frame(void);                /* once per app frame */
void devupdate_queue_log_line(const char* line); /* each log line, no sequence prefix; calls must not overlap */
void devupdate_queue_finish(const char* result); /* the app ends the entry itself (result: one word) */

#ifdef __cplusplus
}
#endif

#endif
