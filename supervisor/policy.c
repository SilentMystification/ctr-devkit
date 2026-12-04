/* ctr-devkit supervisor: the watchdog policy and text helpers (see policy.h).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "policy.h"

void sv_wd_init(SvWatch* w, uint32_t max_relaunches) {
    memset(w, 0, sizeof(*w));
    w->max_relaunches = max_relaunches;
}

void sv_wd_arm(SvWatch* w, uint32_t secs, uint64_t now_ms) {
    w->watch_s = secs;
    w->relaunches = 0;
    w->change_ms = now_ms;
    w->launch_ms = now_ms;
    w->last_tick_ms = 0;
    w->gave_up = false;
}

void sv_wd_launched(SvWatch* w, uint64_t now_ms) {
    w->beats = 0;
    w->flags = 0;
    w->change_ms = now_ms;
    w->launch_ms = now_ms;
    w->expect_stopped = false;
}

void sv_wd_pushed(SvWatch* w, uint64_t now_ms) {
    w->relaunches = 0;
    sv_wd_launched(w, now_ms);
}

void sv_wd_heartbeat(SvWatch* w, uint32_t frame, uint32_t flags, uint64_t now_ms) {
    bool was_paused = w->beats > 0 && (w->flags & (SV_HB_PAUSED | SV_HB_RECOVERY)) != 0;
    bool paused = (flags & (SV_HB_PAUSED | SV_HB_RECOVERY)) != 0;
    bool moved = w->beats == 0 || frame != w->frame;
    /* HOME, sleep and update hold the frame counter while the beat count keeps moving: that is never a hang.
     * The timer is held while paused and restarts when the pause ends (a full limit to resume). */
    if (moved || paused || was_paused) {
        w->change_ms = now_ms;
    }
    if (moved && w->relaunches > 0 && w->beats > 0 && now_ms > w->launch_ms && now_ms - w->launch_ms >= SV_RECOVERY_HEALTHY_MS) {
        w->relaunches = 0; /* it has run well for a long time: the next trouble is a new one */
    }
    w->frame = frame;
    w->flags = flags;
    w->beats++;
    w->beat_ms = now_ms;
    w->seen_alive = true;
}

bool sv_wd_gap(SvWatch* w, uint64_t now_ms) {
    bool gap = w->last_tick_ms != 0 && now_ms > w->last_tick_ms && now_ms - w->last_tick_ms > SV_TICK_GAP_MS;
    w->last_tick_ms = now_ms != 0 ? now_ms : 1;
    if (gap) {
        w->change_ms = now_ms;
    }
    return gap;
}

uint64_t sv_wd_stale_ms(const SvWatch* w, uint64_t now_ms) { return now_ms > w->change_ms ? now_ms - w->change_ms : 0; }

static uint64_t limit_ms(const SvWatch* w) {
    uint64_t limit = (uint64_t)w->watch_s * 1000u;
    if (w->beats == 0 || (w->flags & SV_HB_LOADING)) {
        limit *= SV_LOADING_FACTOR; /* before the first heartbeat the game is starting: a load */
    }
    return limit;
}

bool sv_wd_due(const SvWatch* w, uint64_t now_ms) {
    return w->watch_s != 0 && sv_wd_stale_ms(w, now_ms) >= limit_ms(w);
}

int sv_wd_tick(SvWatch* w, int game, uint64_t now_ms) {
    if (w->watch_s == 0) {
        return SV_WD_NONE;
    }
    if (w->expect_stopped) {
        if (game == SV_GAME_STOPPED) {
            return SV_WD_NONE; /* the PC ended it */
        }
        if (game == SV_GAME_RUNNING) {
            w->expect_stopped = false; /* it runs again (started by hand): watch it */
            w->beats = 0;
            w->change_ms = now_ms;
            return SV_WD_NONE;
        }
    }
    if (game == SV_GAME_STOPPED) {
        if (!w->relaunch_on_exit || !w->seen_alive || now_ms < w->launch_ms + SV_EXIT_GRACE_MS) {
            return SV_WD_NONE; /* it ended (or never ran); the PC decides (a clean exit to HOME stays) */
        }
        if (w->relaunches < w->max_relaunches) {
            w->relaunches++;
            return SV_WD_RELAUNCH;
        }
        /* Relaunches did not keep it alive. A stopped game is no hang: never reboot for it; give up. */
        w->watch_s = 0;
        w->gave_up = true;
        return SV_WD_NONE;
    }
    if (w->beats > 0 && (w->flags & (SV_HB_PAUSED | SV_HB_RECOVERY))) {
        w->change_ms = now_ms; /* a paused or recovering game is never hung */
        return SV_WD_NONE;
    }
    if (!sv_wd_due(w, now_ms)) {
        return SV_WD_NONE;
    }
    if (game == SV_GAME_UNKNOWN && w->relaunches < w->max_relaunches) {
        w->relaunches++;
        return SV_WD_RELAUNCH; /* no process list: the old path */
    }
    return SV_WD_REBOOT;
}

/* ---- Reboot ladder ---- */

int sv_ladder_next(int step, bool have_game) {
    int n = step + 1;
    if (n < 0) {
        n = 0;
    }
    if (n == SV_STEP_NS && !have_game) {
        n++;
    }
    return n < SV_STEP_COUNT ? n : SV_STEP_NONE;
}

const char* sv_step_name(int step) {
    switch (step) {
    case SV_STEP_NS: return "NS_RebootToTitle";
    case SV_STEP_APT: return "APT_HardwareResetAsync";
    case SV_STEP_PTM: return "PTMSYSM_RebootAsync";
    case SV_STEP_KERNEL: return "svcKernelSetState(7)";
    default: return "none";
    }
}

uint32_t sv_step_wait_s(int step) {
    switch (step) {
    case SV_STEP_NS: return 20;
    case SV_STEP_APT: return 15;
    default: return 10;
    }
}

#define SV_RB_CLOCK_MIN 1000000000ull /* below this the RTC reads as unset */
#define SV_RB_KEEP 16

uint32_t sv_rb_count(const uint64_t* t, size_t n, uint64_t now_s, uint32_t window_s) {
    uint32_t c = 0;
    for (size_t i = 0; i < n; i++) {
        if (now_s < SV_RB_CLOCK_MIN || t[i] < SV_RB_CLOCK_MIN || t[i] + window_s > now_s) {
            c++;
        }
    }
    return c;
}

bool sv_rb_allowed(const uint64_t* t, size_t n, uint64_t now_s, uint32_t max, uint32_t window_s) {
    return sv_rb_count(t, n, now_s, window_s) < max;
}

size_t sv_rb_parse(const char* text, uint64_t* out, size_t max) {
    size_t n = 0;
    const char* p = text;
    while (p != NULL && *p != '\0' && n < max) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
            p++;
        }
        if (*p < '0' || *p > '9') {
            break;
        }
        char* end = NULL;
        out[n++] = strtoull(p, &end, 10);
        p = end;
    }
    return n;
}

int sv_rb_format(const uint64_t* t, size_t n, uint64_t now_s, uint32_t window_s, char* out, size_t cap) {
    size_t used = 0;
    uint64_t keep[SV_RB_KEEP];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (sv_rb_count(&t[i], 1, now_s, window_s) == 1) {
            if (k == SV_RB_KEEP - 1) { /* full: drop the oldest */
                memmove(keep, keep + 1, (k - 1) * sizeof(keep[0]));
                k--;
            }
            keep[k++] = t[i];
        }
    }
    if (k == SV_RB_KEEP) {
        memmove(keep, keep + 1, (k - 1) * sizeof(keep[0]));
        k--;
    }
    keep[k++] = now_s;
    if (cap > 0) {
        out[0] = '\0';
    }
    for (size_t i = 0; i < k; i++) {
        int w = snprintf(out + used, cap > used ? cap - used : 0, "%llu\n", (unsigned long long)keep[i]);
        if (w < 0 || used + (size_t)w >= cap) {
            return -1;
        }
        used += (size_t)w;
    }
    return (int)used;
}

/* ---- Text ---- */

/* The value after "key=" when key starts a word, else NULL. */
static const char* kv_find(const char* args, const char* key) {
    size_t k = strlen(key);
    for (const char* p = args; p != NULL && *p != '\0';) {
        while (*p == ' ') {
            p++;
        }
        if (strncmp(p, key, k) == 0 && p[k] == '=') {
            return p + k + 1;
        }
        p = strchr(p, ' ');
    }
    return NULL;
}

long sv_kv_int(const char* args, const char* key, long def) {
    const char* v = kv_find(args, key);
    if (v == NULL || *v == '\0' || *v == ' ') {
        return def;
    }
    char* end = NULL;
    long x = strtol(v, &end, 0);
    if (end == v || (*end != '\0' && *end != ' ')) {
        return def;
    }
    return x;
}

bool sv_has_word(const char* args, const char* word) {
    size_t k = strlen(word);
    for (const char* p = args; p != NULL && *p != '\0';) {
        while (*p == ' ') {
            p++;
        }
        if (strncmp(p, word, k) == 0 && (p[k] == '\0' || p[k] == ' ')) {
            return true;
        }
        p = strchr(p, ' ');
    }
    return false;
}

int sv_launch_args_text(char* out, size_t n, const char* switches) {
    int w = snprintf(out, n, "ctrdk:%s%sctrdk_from=supervisor", switches, switches[0] != '\0' ? " " : "");
    if (w < 0 || (size_t)w >= n) {
        if (n > 0) {
            out[0] = '\0';
        }
        return -1;
    }
    return w;
}

bool sv_rel_ok(const char* rel) {
    size_t n = strlen(rel);
    if (n == 0 || n > 100 || rel[0] == '/') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = rel[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                  c == '-' || c == '+' || c == '/';
        if (!ok) {
            return false;
        }
        if (c == '.' && (i == 0 || rel[i - 1] == '/') && (rel[i + 1] == '.' || rel[i + 1] == '/' || rel[i + 1] == '\0')) {
            return false;
        }
        if (c == '/' && rel[i + 1] == '/') {
            return false;
        }
    }
    return rel[n - 1] != '/';
}
