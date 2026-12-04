/* ctr-devkit supervisor: the watchdog thread and the recovery ladder.
 *
 * Until 2026-12-04 the watchdog ran on the server thread between requests (server.c), which starts only
 * after socInit. A hang in soc, in a request, or in a socket call stopped the watchdog with it, and after
 * its relaunches it gave up. Now:
 *
 *   - One thread of its own, created only when a game is known and the watchdog is armed (watch > 0) or a
 *     post-reboot resume is pending. Otherwise nothing is created: no thread, no timer, no load.
 *   - It waits on an event with a one-second timeout (the kernel's timer), copies the newest heartbeat from
 *     hb.c (a locked copy, no IPC), reads the process list (kernel calls only) and applies policy.c.
 *     It uses no socket, no GSP, no server state. It tries core 3 (New 3DS; processes of the BASE memory
 *     region may create threads there, libctru thread.h) and falls back to the system core.
 *   - A game that still runs and does not move is NEVER terminated (ending a process stuck in GSP crashed
 *     the console): the ladder reboots instead. A game whose process is gone is relaunched (only with
 *     relaunch_on_exit=1); a relaunch that did not bring it back leads to the ladder too.
 *   - Every service call of the ladder, and every SD write on its path, runs on a helper thread with a
 *     bounded wait, so a hung ns, apt, ptm or fs cannot stop the next step.
 *   - Breadcrumbs: sv_state.txt (the current state, overwritten) and sv_crumbs.log (history), written only
 *     when the state changes: armed, stale, each ladder step, limit, failed, resumed. No periodic writes.
 *   - The reboot limit lives on the SD (sv_reboots.txt): at most reboot_max per reboot_window_s. A boot loop
 *     is impossible even when the game hangs every time.
 *
 * A full kernel hang (all cores stopped) cannot be recovered by any user-mode module: no thread runs.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <3ds.h>

#include "ctrdk/supervisor.h"
#include "policy.h"
#include "sv_internal.h"

#define WD_STACK 0x4000
#define JOB_STACK 0x3000 /* helper threads run stdio (fopen, fprintf): 0x2000 was too near */
#define WD_PRIO 0x2E /* above the server (0x30) and just above the heartbeat service (0x2F) */
#define WD_CORE 3    /* New 3DS: a BASE process may create threads there; falls back to the default core */
#define TICK_NS 1000000000LL
#define IDLE_NS 5000000000LL /* disarmed (a resume wait only): look every 5 s */
#define TIMEOUT_RC ((Result)0x09401BFE)
#define BUSY_MAX_DEFAULT_S 600u

#define SV_DIR "sdmc:/3ds/ctrdk"
#define CR_STATE SV_DIR "/sv_state.txt"
#define CR_LOG SV_DIR "/sv_crumbs.log"
#define CR_LOG_MAX (16u << 10)
#define RB_FILE SV_DIR "/sv_reboots.txt"
#define RESUME_MAX_AGE_S 900u    /* a resume flag older than this (wall clock) is stale: a later manual boot */
#define RESUME_AFTER_BOOT_S 30u  /* the HOME Menu, NS and PM need this long after power-on */
#define RESUME_WAIT_S 150u       /* give up the resume after this long (since power-on) */

static LightLock s_wl = 1; /* guards s_w, s_beats_seen */
static SvWatch s_w;
static uint32_t s_beats_seen;
static SvConfig* s_cfg;
static bool s_inited;
static Handle s_quit_ev;
static Thread s_thread;
static volatile int s_core = -1;       /* the core the thread reported (svcGetProcessorID) */
static volatile Result s_core_rc;      /* the core-3 attempt's result: 0, or why it fell back */
static volatile int s_state_code;      /* 0 idle, 1 stale seen, 2 ladder running, 3 limit, 4 failed */
static LightLock s_act = 1;
static volatile uint64_t s_busy_since;
static volatile uint32_t s_busy_max_s = BUSY_MAX_DEFAULT_S;

/* From the last run (read once at start, before any breadcrumb overwrites it). */
static char s_prev_state[24] = "none";
static char s_prev_detail[120];
static char s_prev_switches[0x2F0 + 1];
static int s_prev_resume;
static uint64_t s_prev_wall;
static bool s_resume_pending;
static volatile int s_resume; /* the flag in the state file now */

static u64 now_ms(void) { return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000u); }
static unsigned up_s(void) { return (unsigned)(svcGetSystemTick() / SYSCLOCK_ARM11); }
static uint64_t wall_s(void) { return (uint64_t)time(NULL); }

/* ---- Bounded helper threads ---- */

typedef struct {
    void (*fn)(void*);
    void* arg;
    Handle ev;
    int slot;              /* the exception-stack slot (SV_GUARD_JOB0 + index), fixed per job */
    volatile int busy;
    int closer;            /* atomic: the second of {job end, waiter give-up} closes the event */
} Job;
static Job s_jobs[SV_GUARD_JOBS];
static LightLock s_job_lock = 1;

static void job_main(void* p) {
    Job* j = p;
    sv_guard_thread(j->slot);
    j->fn(j->arg);
    svcSignalEvent(j->ev);
    /* If the waiter gave up first (closer already 1), nobody else will close the event: this thread does.
     * Otherwise the waiter closes it (success path, or its own give-up path when it comes second). */
    if (__atomic_exchange_n(&j->closer, 1, __ATOMIC_ACQ_REL) == 1) {
        svcCloseHandle(j->ev);
    }
    j->busy = 0;
}

/* Runs fn(arg) on its own thread; waits at most ms. true: it finished in time. false: no slot or thread, or
 * it still runs (the thread is left alone; its slot frees when it ends). */
static bool bounded(void (*fn)(void*), void* arg, unsigned ms) {
    Job* j = NULL;
    LightLock_Lock(&s_job_lock);
    for (size_t i = 0; i < sizeof(s_jobs) / sizeof(s_jobs[0]); i++) {
        if (!s_jobs[i].busy) {
            j = &s_jobs[i];
            j->slot = SV_GUARD_JOB0 + (int)i;
            j->busy = 1;
            break;
        }
    }
    LightLock_Unlock(&s_job_lock);
    if (j == NULL) {
        return false;
    }
    j->fn = fn;
    j->arg = arg;
    __atomic_store_n(&j->closer, 0, __ATOMIC_RELEASE);
    if (R_FAILED(svcCreateEvent(&j->ev, RESET_ONESHOT))) {
        j->busy = 0;
        return false;
    }
    if (threadCreate(job_main, j, JOB_STACK, 0x31, -2, true) == NULL) {
        svcCloseHandle(j->ev);
        j->busy = 0;
        return false;
    }
    if (R_SUCCEEDED(svcWaitSynchronization(j->ev, (s64)ms * 1000000LL))) {
        svcCloseHandle(j->ev);
        return true;
    }
    /* Gave up. If the job ended in the meantime (closer already 1) the event is ours to close; else the job closes it. */
    if (__atomic_exchange_n(&j->closer, 1, __ATOMIC_ACQ_REL) == 1) {
        svcCloseHandle(j->ev);
    }
    return false;
}

/* ---- Breadcrumbs ---- */

typedef struct {
    char state[24], detail[160], sw[0x2F0 + 1];
    uint64_t tid, wall;
    unsigned up;
    int core, resume;
    volatile int busy, started;
} Crumb;
static Crumb s_cr[4];
static LightLock s_cr_lock = 1;

static void crumb_job(void* p) {
    Crumb* c = p;
    c->started = 1;
    mkdir("sdmc:/3ds", 0777);
    mkdir(SV_DIR, 0777);
    static const char tmp[] = CR_STATE ".tmp";
    FILE* f = fopen(tmp, "w");
    if (f != NULL) {
        fprintf(f, "state=%s\ndetail=%s\nuptime_s=%u\nwall=%llu\ncore=%d\nresume=%d\ngame=%016llx\nswitches=%s\n", c->state,
                c->detail, c->up, (unsigned long long)c->wall, c->core, c->resume, (unsigned long long)c->tid, c->sw);
        bool ok = fflush(f) == 0;
        ok = fclose(f) == 0 && ok;
        if (ok) {
            remove(CR_STATE);
            rename(tmp, CR_STATE);
        } else {
            remove(tmp);
        }
    }
    struct stat st;
    if (stat(CR_LOG, &st) == 0 && (unsigned long)st.st_size > CR_LOG_MAX) {
        remove(SV_DIR "/sv_crumbs.old.log");
        rename(CR_LOG, SV_DIR "/sv_crumbs.old.log");
    }
    f = fopen(CR_LOG, "a");
    if (f != NULL) {
        fprintf(f, "wall=%llu up=%u core=%d %s: %s\n", (unsigned long long)c->wall, c->up, c->core, c->state, c->detail);
        fclose(f);
    }
    c->busy = 0;
}

static void crumb(const char* state, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void crumb(const char* state, const char* fmt, ...) {
    char detail[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    char line[200];
    snprintf(line, sizeof(line), "supervisor: wd %s: %s", state, detail);
    svcOutputDebugString(line, (s32)strlen(line)); /* not the log file: that write can hang with the SD */
    Crumb* c = NULL;
    LightLock_Lock(&s_cr_lock);
    for (size_t i = 0; i < sizeof(s_cr) / sizeof(s_cr[0]); i++) {
        if (!s_cr[i].busy) {
            c = &s_cr[i];
            c->busy = 1;
            break;
        }
    }
    LightLock_Unlock(&s_cr_lock);
    if (c == NULL) {
        return; /* the earlier writes are stuck: the debug line above is all there is */
    }
    snprintf(c->state, sizeof(c->state), "%s", state);
    snprintf(c->detail, sizeof(c->detail), "%s", detail);
    sv_server_switches(c->sw, sizeof(c->sw));
    if (c->sw[0] == '\0') {
        snprintf(c->sw, sizeof(c->sw), "%s", s_prev_switches);
    }
    c->tid = s_cfg != NULL ? sv_game_tid(s_cfg) : 0;
    c->wall = wall_s();
    c->up = up_s();
    c->core = s_core;
    c->resume = s_resume;
    c->started = 0;
    if (!bounded(crumb_job, c, 3000) && !c->started) {
        c->busy = 0; /* no thread was made: nothing will free the slot */
    } /* else: the job still runs (a slow SD); its slot is freed when it ends */
}

static void load_prev(void) {
    FILE* f = fopen(CR_STATE, "r");
    if (f == NULL) {
        return;
    }
    char line[0x2F0 + 20];
    while (fgets(line, sizeof(line), f) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        char* v = strchr(line, '=');
        if (v == NULL) {
            continue;
        }
        *v++ = '\0';
        if (strcmp(line, "state") == 0) {
            snprintf(s_prev_state, sizeof(s_prev_state), "%s", v);
        } else if (strcmp(line, "detail") == 0) {
            snprintf(s_prev_detail, sizeof(s_prev_detail), "%s", v);
        } else if (strcmp(line, "resume") == 0) {
            s_prev_resume = atoi(v) != 0;
        } else if (strcmp(line, "wall") == 0) {
            s_prev_wall = strtoull(v, NULL, 10);
        } else if (strcmp(line, "switches") == 0) {
            snprintf(s_prev_switches, sizeof(s_prev_switches), "%s", v);
        }
    }
    fclose(f);
}

/* ---- Policy state, used by the server through the sv_wdg_* calls ---- */

void sv_wdg_pull(void) {
    SvBeat b;
    sv_hb_get(&b);
    LightLock_Lock(&s_wl);
    if (b.count != s_beats_seen) {
        s_beats_seen = b.count;
        sv_wd_heartbeat(&s_w, b.frame, b.flags, b.tick / (SYSCLOCK_ARM11 / 1000u));
    }
    LightLock_Unlock(&s_wl);
}

void sv_wdg_get(SvWatch* out, uint32_t* beats_seen) {
    LightLock_Lock(&s_wl);
    *out = s_w;
    if (beats_seen != NULL) {
        *beats_seen = s_beats_seen;
    }
    LightLock_Unlock(&s_wl);
}

void sv_wdg_launched(void) {
    LightLock_Lock(&s_wl);
    sv_wd_launched(&s_w, now_ms());
    LightLock_Unlock(&s_wl);
}

void sv_wdg_pushed(void) {
    LightLock_Lock(&s_wl);
    sv_wd_pushed(&s_w, now_ms());
    LightLock_Unlock(&s_wl);
}

void sv_wdg_expect_stopped(void) {
    LightLock_Lock(&s_wl);
    s_w.expect_stopped = true;
    LightLock_Unlock(&s_wl);
}

void sv_wdg_set_max(uint32_t max_relaunches) {
    LightLock_Lock(&s_wl);
    s_w.max_relaunches = max_relaunches;
    if (s_cfg != NULL) {
        s_w.relaunch_on_exit = s_cfg->relaunch_on_exit;
    }
    LightLock_Unlock(&s_wl);
}

bool sv_act_begin(unsigned wait_ms, unsigned busy_max_s) {
    for (unsigned t = 0;; t += 50) {
        if (LightLock_TryLock(&s_act) == 0) {
            s_busy_max_s = busy_max_s != 0 ? busy_max_s : BUSY_MAX_DEFAULT_S;
            s_busy_since = now_ms() | 1u;
            return true;
        }
        if (t >= wait_ms) {
            return false;
        }
        svcSleepThread(50000000LL);
    }
}

void sv_act_end(void) {
    s_busy_since = 0;
    LightLock_Unlock(&s_act);
}

/* ---- The reboot limit (persistent) ---- */

typedef struct {
    uint64_t now_s;
    uint32_t max, window;
    uint64_t t[16];
    size_t n;
    bool allowed, wrote;
} RbJob;
static RbJob s_rb;

static void rb_job(void* p) {
    RbJob* r = p;
    char text[512] = "";
    FILE* f = fopen(RB_FILE, "r");
    if (f != NULL) {
        size_t got = fread(text, 1, sizeof(text) - 1, f);
        text[got] = '\0';
        fclose(f);
    }
    r->n = sv_rb_parse(text, r->t, 16);
    r->allowed = sv_rb_allowed(r->t, r->n, r->now_s, r->max, r->window);
    r->wrote = false;
    if (r->allowed) {
        char out[512];
        if (sv_rb_format(r->t, r->n, r->now_s, r->window, out, sizeof(out)) > 0) {
            mkdir("sdmc:/3ds", 0777);
            mkdir(SV_DIR, 0777);
            f = fopen(RB_FILE, "w");
            if (f != NULL) {
                bool ok = fputs(out, f) >= 0;
                ok = fclose(f) == 0 && ok;
                r->wrote = ok;
            }
        }
    }
}

/* ---- The ladder's calls (each on a helper thread) ---- */

typedef struct {
    int step;
    uint64_t tid;
    volatile Result rc;
} StepArg;
static StepArg s_step;

/* APT command 0x4E (HardwareResetAsync), own IPC: libctru's APT_HardwareResetAsync needs aptInit's session, which a
 * system module does not have. libctru sends it on APT:S; we try APT:A first (the service the rsf lists) and APT:S as the
 * fallback, and report the first success or the last failure. */
static Result apt_reset_async_on(const char* name) {
    Handle h = 0;
    Result r = srvGetServiceHandle(&h, name);
    if (R_FAILED(r)) {
        return r;
    }
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(0x4E, 0, 0);
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) {
        r = (Result)c[1];
    }
    svcCloseHandle(h);
    return r;
}

static Result apt_reset_async(void) {
    Result r = apt_reset_async_on("APT:A");
    if (R_FAILED(r)) {
        sv_log("supervisor: wd: APT:A reset rc=%08lx, trying APT:S", (unsigned long)r);
        r = apt_reset_async_on("APT:S");
    }
    return r;
}

static void step_job(void* p) {
    StepArg* a = p;
    Result r = -1;
    switch (a->step) {
    case SV_STEP_NS:
        r = nsInit();
        if (R_SUCCEEDED(r)) {
            r = NS_RebootToTitle(MEDIATYPE_SD, a->tid, 0); /* boots straight into the game, whose ensure() starts us */
            nsExit();
        }
        break;
    case SV_STEP_APT:
        r = apt_reset_async();
        break;
    case SV_STEP_PTM:
        r = ptmSysmInit();
        if (R_SUCCEEDED(r)) {
            r = PTMSYSM_RebootAsync(0);
            ptmSysmExit();
        }
        break;
    default:
        break;
    }
    a->rc = r;
}

/* Waits up to s seconds for the console to go down; false when the module is asked to quit first. */
static bool wait_down(unsigned s) { return R_FAILED(svcWaitSynchronization(s_quit_ev, (s64)s * 1000000000LL)); }

static void disarm(void) {
    LightLock_Lock(&s_wl);
    s_w.watch_s = 0;
    LightLock_Unlock(&s_wl);
    sv_hb_set_watch(0);
}

/* stale: the game runs and does not move (or relaunches did not help). Never ends the game. */
static void ladder(uint64_t tid, const char* why) {
    s_state_code = 1;
    crumb("stale", "%s", why);
    if (!s_cfg->recover) {
        crumb("disarmed", "recover=0: nothing done");
        sv_server_note("watchdog: stale, recover=0 (disarmed)");
        disarm();
        s_state_code = 4;
        return;
    }
    if (strcmp(s_cfg->kind, "app") == 0) {
        crumb("disarmed", "app build: no reboot");
        disarm();
        s_state_code = 4;
        return;
    }
    s_rb.now_s = wall_s();
    s_rb.max = s_cfg->reboot_max;
    s_rb.window = s_cfg->reboot_window_s;
    s_rb.allowed = true; /* the SD does not answer: the limit cannot be read; one try is better than none */
    s_rb.wrote = false;
    bool read_ok = bounded(rb_job, &s_rb, 5000);
    if (read_ok && !s_rb.allowed) {
        crumb("limit", "%u reboots in %u s already (max %u): no reboot; the game is left as it is (delete %s to reset)",
              (unsigned)sv_rb_count(s_rb.t, s_rb.n, s_rb.now_s, s_rb.window), (unsigned)s_rb.window, (unsigned)s_rb.max, RB_FILE);
        sv_server_note("watchdog: reboot limit reached (disarmed)");
        disarm();
        s_state_code = 3;
        return;
    }
    if (!read_ok) {
        crumb("ladder", "reboot counter not readable in 5 s: going on");
    }
    s_state_code = 2;
    s_resume = s_cfg->resume ? 1 : 0;
    sv_server_note("watchdog: stale, rebooting");
    int step = SV_STEP_NONE;
    for (;;) {
        step = sv_ladder_next(step, tid != 0);
        if (step == SV_STEP_NONE) {
            break;
        }
        crumb("ladder", "step %d %s%s (counter %s, resume=%d)", step, sv_step_name(step),
              step == SV_STEP_KERNEL ? " (untested: its effect on hardware is not verified)" : "",
              s_rb.wrote ? "written" : "not written", s_resume);
        Result rc = -1;
        bool in_time = true;
        if (step == SV_STEP_KERNEL) {
            rc = svcKernelSetState(7); /* no service: the last local step */
        } else {
            s_step.step = step;
            s_step.tid = tid;
            s_step.rc = -1;
            in_time = bounded(step_job, &s_step, 5000);
            rc = s_step.rc;
        }
        crumb("ladder", "step %d %s returned rc=%08lx%s", step, sv_step_name(step), (unsigned long)rc,
              in_time ? "" : " (no answer in 5 s)");
        if (in_time && R_SUCCEEDED(rc)) {
            if (!wait_down(sv_step_wait_s(step))) {
                return; /* the module is asked to end: the system goes down */
            }
            crumb("ladder", "step %d: no reboot %u s after it", step, (unsigned)sv_step_wait_s(step));
        }
    }
    s_resume = 0;
    crumb("failed", "every reboot step failed or did nothing; watchdog disarmed, the game is left as it is");
    sv_server_note("watchdog: reboot failed (disarmed)");
    disarm();
    s_state_code = 4;
}

/* ---- After a reboot ---- */

static void boot_resume(void) {
    uint64_t tid = sv_game_tid(s_cfg);
    crumb("boot", "previous run: state=%s resume=%d detail=%.80s", s_prev_state, s_prev_resume, s_prev_detail);
    uint64_t now = wall_s();
    if (s_prev_wall > 1000000000ull && now > 1000000000ull && now > s_prev_wall + RESUME_MAX_AGE_S) {
        s_resume = 0;
        crumb("resume-expired", "the reboot was %llu s ago: no launch", (unsigned long long)(now - s_prev_wall));
        return;
    }
    int tries = 0;
    for (;;) {
        if (R_SUCCEEDED(svcWaitSynchronization(s_quit_ev, 1000000000LL))) {
            return;
        }
        unsigned up = up_s();
        int st = sv_game_state(tid, NULL);
        if (st == SV_GAME_RUNNING) {
            s_resume = 0;
            crumb("resumed", "the game already runs (a title reboot, or started by hand): nothing to launch");
            return;
        }
        if (up > RESUME_WAIT_S) {
            break;
        }
        if (st == SV_GAME_UNKNOWN || up < RESUME_AFTER_BOOT_S) {
            continue;
        }
        int32_t r = sv_server_launch_only(s_cfg, s_prev_switches);
        tries++;
        if (R_SUCCEEDED(r)) {
            s_resume = 0;
            crumb("resumed", "launched %016llx with the last switches", (unsigned long long)tid);
            return;
        }
        crumb("resume-retry", "launch try %d rc=%08lx", tries, (unsigned long)r);
        if (tries >= 3) {
            break;
        }
        if (R_SUCCEEDED(svcWaitSynchronization(s_quit_ev, 10000000000LL))) {
            return;
        }
    }
    s_resume = 0;
    crumb("resume-failed", "no launch of %016llx after the reboot (up %u s)", (unsigned long long)tid, up_s());
}

/* ---- The thread ---- */

static void tick(void) {
    sv_wdg_pull();
    SvWatch w;
    sv_wdg_get(&w, NULL);
    if (w.watch_s == 0) {
        return;
    }
    uint64_t tid = sv_game_tid(s_cfg);
    if (tid == 0) {
        return;
    }
    uint64_t now = now_ms();
    LightLock_Lock(&s_wl);
    bool gap = sv_wd_gap(&s_w, now);
    LightLock_Unlock(&s_wl);
    if (gap) {
        /* The module did not run for over SV_TICK_GAP_MS: the console slept (this module is not runnable in sleep) or
         * something froze it. The frame timer restarted; the game gets a full limit to move. No action this tick. */
        sv_log("supervisor: watchdog: tick gap, timer restarted (sleep?)");
        return;
    }
    if (!sv_wd_due(&w, now) && !w.relaunch_on_exit) {
        return; /* fresh: no process list needed */
    }
    bool locked = LightLock_TryLock(&s_act) == 0;
    if (!locked) {
        uint64_t b = s_busy_since;
        if (b == 0 || now < b + (uint64_t)s_busy_max_s * 1000u) {
            return; /* the server runs an action (push, launch, ...): the timer restarts after it */
        }
        sv_log("supervisor: watchdog: the server's action runs for over %u s: going on without the lock", (unsigned)s_busy_max_s);
    }
    uint32_t pid = 0;
    int st = sv_game_state(tid, &pid);
    LightLock_Lock(&s_wl);
    uint64_t stale = sv_wd_stale_ms(&s_w, now);
    int act = sv_wd_tick(&s_w, st, now);
    w = s_w;
    if (s_w.gave_up) {
        s_w.gave_up = false;
    }
    LightLock_Unlock(&s_wl);
    if (w.gave_up) {
        crumb("disarmed", "game stopped and %lu of %lu relaunches spent: watchdog disarmed, no reboot for a stopped game",
              (unsigned long)w.relaunches, (unsigned long)w.max_relaunches);
        sv_server_note("watchdog: game gone, relaunches spent (disarmed)");
        sv_hb_set_watch(0);
    } else if (act == SV_WD_RELAUNCH) {
        crumb("relaunch", "no heartbeat change for %llu ms, state %s: relaunch %lu of %lu", (unsigned long long)stale,
              st == SV_GAME_STOPPED ? "stopped" : st == SV_GAME_RUNNING ? "running" : "unknown", (unsigned long)w.relaunches,
              (unsigned long)w.max_relaunches);
        if (s_cfg->debug && s_cfg->snap_on_hang && st == SV_GAME_RUNNING) {
            char path[64];
            sv_dbg_snapshot(pid, "watchdog", 512, true, NULL, NULL, NULL, NULL, 0, path, sizeof(path));
        }
        int32_t r = sv_server_relaunch(s_cfg);
        crumb("relaunched", "rc=%08lx", (unsigned long)r);
    } else if (act == SV_WD_REBOOT) {
        char why[150];
        snprintf(why, sizeof(why), "frame %lu flags %lu unchanged %llu ms, game %s, relaunches %lu of %lu, beats %lu",
                 (unsigned long)w.frame, (unsigned long)w.flags, (unsigned long long)stale,
                 st == SV_GAME_STOPPED ? "stopped" : st == SV_GAME_RUNNING ? "running (not ended)" : "unknown",
                 (unsigned long)w.relaunches, (unsigned long)w.max_relaunches, (unsigned long)w.beats);
        ladder(tid, why);
    }
    if (locked) {
        LightLock_Unlock(&s_act);
    }
}

static void wd_main(void* arg) {
    (void)arg;
    sv_guard_thread(4);
    s_core = svcGetProcessorID();
    SvWatch w;
    sv_wdg_get(&w, NULL);
    crumb("armed", "watch %lus game %016llx core %d (core %d asked: rc %08lx) relaunch_on_exit=%d recover=%d reboot %u per %u s",
          (unsigned long)w.watch_s, (unsigned long long)sv_game_tid(s_cfg), (int)s_core, WD_CORE, (unsigned long)s_core_rc,
          s_cfg->relaunch_on_exit ? 1 : 0, s_cfg->recover ? 1 : 0, (unsigned)s_cfg->reboot_max, (unsigned)s_cfg->reboot_window_s);
    if (s_resume_pending) {
        boot_resume();
        s_resume_pending = false;
    }
    for (;;) {
        sv_wdg_get(&w, NULL);
        Result r = svcWaitSynchronization(s_quit_ev, w.watch_s != 0 ? TICK_NS : IDLE_NS);
        if (R_SUCCEEDED(r)) {
            break;
        }
        if (r != TIMEOUT_RC) {
            svcSleepThread(TICK_NS);
        }
        tick();
    }
}

static u8 s_probe_stack[0x200] __attribute__((aligned(8)));
static void probe_entry(void* arg) {
    (void)arg;
    svcExitThread();
}

/* The kernel's result for a thread on `core` (0 = allowed). The probe thread only exits. */
static Result probe_core(int core, int prio) {
    Handle h = 0;
    Result r = svcCreateThread(&h, probe_entry, 0, (u32*)(s_probe_stack + sizeof(s_probe_stack)), prio, core);
    if (R_SUCCEEDED(r)) {
        svcWaitSynchronization(h, 200000000LL);
        svcCloseHandle(h);
    }
    return r;
}

static void ensure_thread(void) {
    if (s_thread != NULL || !s_inited) {
        return;
    }
    bool armed = s_w.watch_s != 0 && sv_game_tid(s_cfg) != 0;
    if (armed && sv_hb_result() != 0) {
        sv_log("supervisor: watchdog not started: the heartbeat service is not registered (rc %08lx)", (unsigned long)sv_hb_result());
        return;
    }
    if (!armed && !s_resume_pending) {
        return;
    }
    if (R_FAILED(svcCreateEvent(&s_quit_ev, RESET_ONESHOT))) {
        return;
    }
    /* libctru's threadCreate returns only NULL on failure. To log the kernel's real answer for core 3 a tiny raw thread
     * (no libc, no TLS use: it only exits) is made first with svcCreateThread on that core. Its result is s_core_rc
     * (0 = core 3 allowed). The rsf's AffinityMask (2) is not changed: the kernel's rule for core 2 and 3 on the New 3DS
     * depends on the memory region, not on the mask bits (libctru thread.h), and Rosalina (mask 3) runs on core 1 only;
     * if this rc is not 0 on hardware, the crumb "armed" shows it and the thread runs on the system core. */
    s_core_rc = probe_core(WD_CORE, WD_PRIO);
    s_thread = NULL;
    if (s_core_rc == 0) {
        s_thread = threadCreate(wd_main, NULL, WD_STACK, WD_PRIO, WD_CORE, false);
        if (s_thread == NULL) {
            s_core_rc = -3; /* the probe passed but the real thread (memory?) did not: the default core */
        }
    }
    if (s_thread == NULL) {
        s_thread = threadCreate(wd_main, NULL, WD_STACK, WD_PRIO, -2, false);
    }
    if (s_thread == NULL) {
        svcCloseHandle(s_quit_ev);
        s_quit_ev = 0;
        sv_log("supervisor: watchdog thread could not be created");
    }
}

void sv_wdg_init(SvConfig* cfg) {
    if (s_inited) {
        return;
    }
    s_inited = true;
    s_cfg = cfg;
    memset(&s_w, 0, sizeof(s_w));
    sv_wd_init(&s_w, cfg->max_relaunches);
    s_w.relaunch_on_exit = cfg->relaunch_on_exit;
    load_prev();
    s_resume = s_prev_resume;
    if (cfg->watch_s != 0) {
        sv_wd_arm(&s_w, cfg->watch_s, now_ms());
        sv_hb_set_watch(cfg->watch_s);
    }
    s_resume_pending = s_prev_resume != 0 && cfg->resume && sv_game_tid(cfg) != 0;
    ensure_thread();
}

void sv_wdg_arm(uint32_t secs) {
    LightLock_Lock(&s_wl);
    bool changed = s_w.watch_s != secs;
    sv_wd_arm(&s_w, secs, now_ms());
    LightLock_Unlock(&s_wl);
    sv_hb_set_watch(secs);
    if (secs != 0) {
        ensure_thread();
    }
    if (changed && s_thread != NULL) {
        crumb(secs != 0 ? "armed" : "disarmed", "watch %lus by the PC", (unsigned long)secs);
    }
}

void sv_wdg_stop(void) {
    if (s_thread == NULL) {
        return;
    }
    svcSignalEvent(s_quit_ev);
    threadJoin(s_thread, 2000000000LL);
    s_thread = NULL;
}

void sv_wdg_status_line(char* out, size_t n) {
    snprintf(out, n, "wd thread=%s core=%d core_rc=%08lx state=%d resume=%d prev=%s", s_thread != NULL ? "yes" : "no", (int)s_core,
             (unsigned long)s_core_rc, (int)s_state_code, (int)s_resume, s_prev_state);
}
