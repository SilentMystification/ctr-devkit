/* ctr-devkit supervisor: the watchdog policy and the small text helpers. Plain C with no libctru,
 * so `devupdate.py selftest` builds the same file with gcc (supervisor/selftest_host.c) and runs the
 * policy through its cases. Not part of the public API.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_SV_POLICY_H
#define CTRDK_SV_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Heartbeat flags (the same bits as CTRDK_SV_HB_* in ctrdk/supervisor.h). */
#define SV_HB_PAUSED 1u   /* a menu or an update holds the game loop: never hung */
#define SV_HB_LOADING 2u  /* a load: the limit is SV_LOADING_FACTOR times longer */
#define SV_HB_RECOVERY 4u /* the crash screen waits for the PC: never hung */
#define SV_LOADING_FACTOR 4u

#define SV_TICK_GAP_MS 3000u /* two ticks further apart than this: the module was frozen (sleep); the timer restarts */
#define SV_EXIT_GRACE_MS 5000u /* a launched game may be missing from the process list for this long */
#define SV_RECOVERY_HEALTHY_MS 300000u /* a game that ran this long with a moving frame gets its relaunch budget back */

enum { SV_GAME_UNKNOWN = -1, SV_GAME_STOPPED = 0, SV_GAME_RUNNING = 1 };
/* SV_WD_RELAUNCH: the process is gone (or the state is unknown and the budget is left): terminate if
 * needed, GPU reset, launch. SV_WD_REBOOT: a game that still runs does not move (or relaunches did
 * not help): never end it, climb the reboot ladder. */
enum { SV_WD_NONE = 0, SV_WD_RELAUNCH = 1, SV_WD_REBOOT = 2 };
/* The reboot ladder, in order. The first four are the steps; SV_STEP_NONE ends it. */
enum { SV_STEP_NS = 0, SV_STEP_APT = 1, SV_STEP_PTM = 2, SV_STEP_KERNEL = 3, SV_STEP_COUNT = 4, SV_STEP_NONE = -1 };

typedef struct {
    uint32_t watch_s;        /* 0 = off */
    uint32_t max_relaunches; /* automatic relaunches allowed per push (or per arm) */
    uint32_t relaunches;     /* done since the last push or arm */
    uint32_t frame;          /* the last heartbeat's frame value */
    uint32_t flags;          /* the last heartbeat's flags */
    uint32_t beats;          /* heartbeats since the last launch */
    uint64_t change_ms;      /* when the frame value last changed (or the last launch / arm) */
    uint64_t beat_ms;        /* when the last heartbeat came */
    uint64_t launch_ms;      /* when the supervisor last launched the game (or the arm) */
    bool relaunch_on_exit;   /* relaunch a game whose process is gone (default off: a clean exit to HOME stays) */
    bool expect_stopped;     /* the PC ended the game (terminate, title): its absence is wanted */
    bool seen_alive;         /* a heartbeat came since the module started: only then is a vanished process a game that ended */
    bool gave_up;            /* the relaunches for a vanished game are spent: the watchdog disarmed itself (the caller logs it once) */
    uint64_t last_tick_ms;   /* the last sv_wd_gap call (0 = none yet) */
} SvWatch;

void sv_wd_init(SvWatch* w, uint32_t max_relaunches);
/* watch N (0 = off). Arming resets the relaunch count and the timer. */
void sv_wd_arm(SvWatch* w, uint32_t secs, uint64_t now_ms);
/* After any launch by the supervisor: the timer starts again, the heartbeat count is 0. */
void sv_wd_launched(SvWatch* w, uint64_t now_ms);
/* After a push: the relaunch count is 0 again, then as sv_wd_launched. */
void sv_wd_pushed(SvWatch* w, uint64_t now_ms);
void sv_wd_heartbeat(SvWatch* w, uint32_t frame, uint32_t flags, uint64_t now_ms);
/* True when the frame value has not moved for the limit (watch_s, x SV_LOADING_FACTOR while loading or
 * before the first heartbeat): the only case where the process list matters besides relaunch_on_exit. */
bool sv_wd_due(const SvWatch* w, uint64_t now_ms);
/* Called about once a second. game: SV_GAME_*. Returns:
 *   SV_WD_NONE     off; the PC ended the game (expect_stopped); fresh heartbeats; paused or recovery (the
 *                  timer restarts); a stopped game while relaunch_on_exit is off (the PC decides).
 *                  A stopped game never causes a reboot: when relaunch_on_exit is on, the game was seen alive and
 *                  the relaunch budget is spent, the watchdog disarms (watch_s = 0, gave_up = true) and returns NONE.
 *   SV_WD_RELAUNCH a stopped game with relaunch_on_exit (after SV_EXIT_GRACE_MS from the launch, and only when a
 *                  heartbeat was seen: no launch at boot of a game that never ran), or an
 *                  unknown state (emulator: no process list), while relaunches < max_relaunches. The count
 *                  is raised. The caller terminates, resets the GPU, launches, then calls sv_wd_launched.
 *   SV_WD_REBOOT   a game that still runs and did not move for the limit: NEVER terminate it (ending a
 *                  process stuck in GSP crashed the console), the caller climbs the ladder; or the relaunch
 *                  budget is spent and the game is still missing or still silent. No GIVE_UP: the caller
 *                  disarms only when the ladder is refused or fails.
 * "Unknown" counts as running only for the stale test (emulators). */
int sv_wd_tick(SvWatch* w, int game, uint64_t now_ms);
/* Call once per tick (about 1 s), before sv_wd_tick, with the same now_ms. True when the last call was more than
 * SV_TICK_GAP_MS ago (the module did not run: the console slept): the frame timer restarts and the caller skips
 * this tick. The first call after sv_wd_arm is never a gap. */
bool sv_wd_gap(SvWatch* w, uint64_t now_ms);
/* Milliseconds since the frame value changed (for status). */
uint64_t sv_wd_stale_ms(const SvWatch* w, uint64_t now_ms);

/* ---- Reboot ladder and its persistent limit ---- */
/* The step after `step` (SV_STEP_NONE to start: the first), skipping SV_STEP_NS when no game is known. */
int sv_ladder_next(int step, bool have_game);
const char* sv_step_name(int step);
/* How long the caller waits after a step returned success for the console to go down. */
uint32_t sv_step_wait_s(int step);
/* Reboot times (wall-clock seconds, as kept in the counter file). now < 1e9 means the clock is not
 * set: every entry counts. */
uint32_t sv_rb_count(const uint64_t* t, size_t n, uint64_t now_s, uint32_t window_s);
bool sv_rb_allowed(const uint64_t* t, size_t n, uint64_t now_s, uint32_t max, uint32_t window_s);
/* Counter file text: numbers separated by white space. Returns how many were read (at most max). */
size_t sv_rb_parse(const char* text, uint64_t* out, size_t max);
/* The new file text: the entries still inside the window, then now_s. Returns the length, -1 if it does not fit. */
int sv_rb_format(const uint64_t* t, size_t n, uint64_t now_s, uint32_t window_s, char* out, size_t cap);

/* "key=value" words in a command's argument text: the value as an integer (decimal, or hex with 0x),
 * or def if the key is missing or bad. */
long sv_kv_int(const char* args, const char* key, long def);
/* The word "word" stands alone in args. */
bool sv_has_word(const char* args, const char* word);
/* The launch arguments file's text: "ctrdk:" + switches + " ctrdk_from=supervisor" (no leading
 * space when switches is empty). Returns the length, or -1 if it does not fit in n (out is then ""). */
int sv_launch_args_text(char* out, size_t n, const char* switches);
/* A path below a root for the read-only files command: false for "", absolute paths, "." and ".."
 * components, "//", and characters outside letters, digits and . _ - + /. */
bool sv_rel_ok(const char* rel);

#endif
