/* ctr-devkit devupdate: the progress model (devupdate_progress) and its text form (devupdate_format).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * The model is fed by the real transitions of a request (devupdate.c, files.c, queue.c and the app's own
 * steps through devupdate_step_begin/end): a step is listed only once it has started. Integer math only.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "ctrdk/devupdate.h"
#include "internal.h"

#define TICKS_PER_MS (SYSCLOCK_ARM11 / 1000u)
#define NOTIFY_TICKS (SYSCLOCK_ARM11 / 8u) /* bytes: at most about 8 updates (and spinner steps) a second */
#define RATE_TICKS (SYSCLOCK_ARM11 / 2u)

static DevUpdateProgress s_p;
static u64 s_step_t0, s_main_t0, s_last_notify, s_rate_t0;
static u32 s_rate_done;

const DevUpdateProgress* devupdate_progress(void) { return &s_p; }
DevUpdateProgress* du_view(void) { return &s_p; }

static u32 ms_since(u64 t0) { return (u32)((svcGetSystemTick() - t0) / TICKS_PER_MS); }

static void notify(DevUpdatePhase phase, const char* text) {
    s_p.seq++;
    du_notify(phase, s_p.done, s_p.total, text);
}

static void push_history(const DevUpdateStep* st) {
    if (s_p.nsteps == DEVUPDATE_STEPS_KEPT) {
        memmove(&s_p.steps[0], &s_p.steps[1], sizeof(s_p.steps) - sizeof(s_p.steps[0]));
        s_p.nsteps--;
    }
    s_p.steps[s_p.nsteps++] = *st;
}

/* Ends the running step (if any) into the history. */
static void end_cur(uint8_t state, const char* note) {
    if (s_p.cur.state != DEVUPDATE_ST_ACTIVE) {
        return;
    }
    s_p.cur.state = state;
    s_p.cur.ms = ms_since(s_step_t0);
    if (note != NULL) {
        snprintf(s_p.cur.note, sizeof(s_p.cur.note), "%s", note);
    }
    push_history(&s_p.cur);
    s_p.bytes = false;
}

void du_view_request(int req, bool recovery, const char* peer) {
    end_cur(DEVUPDATE_ST_DONE, NULL);
    s_p.request = (uint8_t)req;
    s_p.active = true;
    s_p.recovery = recovery;
    s_p.staged = false;
    s_p.nmain = 0;
    memset(s_p.main_state, 0, sizeof(s_p.main_state));
    memset(s_p.main_ms, 0, sizeof(s_p.main_ms));
    memset(&s_p.cur, 0, sizeof(s_p.cur));
    s_p.bytes = false;
    s_p.done = s_p.total = s_p.rate_kib_s = 0;
    s_p.err_code = 0;
    s_p.err_rc = 0;
    s_p.err_at = 0;
    s_p.err_stage[0] = s_p.err_text[0] = '\0';
    if (peer != NULL) {
        snprintf(s_p.peer, sizeof(s_p.peer), "%s", peer);
    }
}

void du_view_incoming(const char* version) { snprintf(s_p.incoming, sizeof(s_p.incoming), "%s", version != NULL ? version : ""); }

void du_view_plan(int n, const char* const* names) {
    if (n > DEVUPDATE_MAIN_MAX) {
        n = DEVUPDATE_MAIN_MAX;
    }
    s_p.nmain = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        s_p.main_name[i] = names[i];
        s_p.main_state[i] = DEVUPDATE_ST_PENDING;
    }
}

void du_view_main(int i) {
    for (int k = 0; k < s_p.nmain; k++) {
        if (k < i && s_p.main_state[k] == DEVUPDATE_ST_ACTIVE) {
            s_p.main_state[k] = DEVUPDATE_ST_DONE;
            s_p.main_ms[k] = ms_since(s_main_t0);
        }
    }
    if (i >= 0 && i < s_p.nmain && s_p.main_state[i] != DEVUPDATE_ST_ACTIVE) {
        s_p.main_state[i] = DEVUPDATE_ST_ACTIVE;
        s_main_t0 = svcGetSystemTick();
    }
}

void du_view_step(const char* fmt, ...) {
    end_cur(DEVUPDATE_ST_DONE, NULL);
    memset(&s_p.cur, 0, sizeof(s_p.cur));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_p.cur.name, sizeof(s_p.cur.name), fmt, ap);
    va_end(ap);
    s_p.cur.state = DEVUPDATE_ST_ACTIVE;
    s_step_t0 = svcGetSystemTick();
    s_p.bytes = false;
    notify(DEVUPDATE_PH_STEP, s_p.cur.name);
}

void du_view_bytes(uint32_t done, uint32_t total, int phase) {
    u64 now = svcGetSystemTick();
    if (!s_p.bytes || done < s_p.done) {
        s_p.bytes = true;
        s_rate_t0 = now;
        s_rate_done = done;
        s_p.rate_kib_s = 0;
        s_last_notify = 0;
    } else if (now - s_rate_t0 >= RATE_TICKS) {
        s_p.rate_kib_s = (u32)((u64)(done - s_rate_done) * (SYSCLOCK_ARM11 / 1024u) / (now - s_rate_t0));
        s_rate_t0 = now;
        s_rate_done = done;
    }
    s_p.done = done;
    s_p.total = total;
    if (done == 0 || done == total || now - s_last_notify >= NOTIFY_TICKS) {
        s_last_notify = now;
        s_p.spin++;
        s_p.cur.ms = ms_since(s_step_t0);
        notify((DevUpdatePhase)phase, NULL);
    }
}

void du_view_end(bool ok, const char* fmt, ...) {
    if (s_p.cur.state != DEVUPDATE_ST_ACTIVE) {
        return;
    }
    char note[DEVUPDATE_STEP_NOTE] = "";
    if (fmt != NULL) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(note, sizeof(note), fmt, ap);
        va_end(ap);
    }
    char name[DEVUPDATE_STEP_NAME];
    memcpy(name, s_p.cur.name, sizeof(name));
    end_cur(ok ? DEVUPDATE_ST_DONE : DEVUPDATE_ST_FAILED, note);
    notify(DEVUPDATE_PH_STEP, name);
}

/* A whole step that is already over (a connection, a refused request). */
void du_view_event(bool ok, const char* note, const char* fmt, ...) {
    end_cur(DEVUPDATE_ST_DONE, NULL);
    memset(&s_p.cur, 0, sizeof(s_p.cur));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_p.cur.name, sizeof(s_p.cur.name), fmt, ap);
    va_end(ap);
    s_p.cur.state = DEVUPDATE_ST_ACTIVE;
    s_step_t0 = svcGetSystemTick();
    end_cur(ok ? DEVUPDATE_ST_DONE : DEVUPDATE_ST_FAILED, note);
    notify(DEVUPDATE_PH_STEP, s_p.steps[s_p.nsteps - 1].name);
}

void du_view_fail(int code, const char* stage, uint32_t at, int32_t rc, const char* text) {
    if (s_p.err_code != 0) {
        return; /* the first failure is the one shown */
    }
    s_p.err_code = code != 0 ? code : -1;
    s_p.err_rc = rc;
    s_p.err_at = at;
    snprintf(s_p.err_stage, sizeof(s_p.err_stage), "%s", stage != NULL ? stage : "-");
    snprintf(s_p.err_text, sizeof(s_p.err_text), "%s", text != NULL ? text : "");
    char note[DEVUPDATE_STEP_NOTE];
    if (rc != 0) {
        snprintf(note, sizeof(note), "rc %08lx", (unsigned long)(uint32_t)rc);
    } else {
        snprintf(note, sizeof(note), "error %d", code);
    }
    end_cur(DEVUPDATE_ST_FAILED, note);
    for (int k = 0; k < s_p.nmain; k++) {
        if (s_p.main_state[k] == DEVUPDATE_ST_ACTIVE) {
            s_p.main_state[k] = DEVUPDATE_ST_FAILED;
            s_p.main_ms[k] = ms_since(s_main_t0);
        }
    }
    s_p.active = false;
    notify(DEVUPDATE_PH_ERROR, s_p.err_text);
}

/* A reply line "error <code> <text>" from any command: recorded as the request's failure unless one is. */
void du_view_error_line(const char* line, size_t n) {
    if (!s_p.active || s_p.err_code != 0 || n < 7 || memcmp(line, "error ", 6) != 0) {
        return;
    }
    int code = 0;
    size_t i = 6;
    while (i < n && line[i] >= '0' && line[i] <= '9') {
        code = code * 10 + (line[i++] - '0');
    }
    while (i < n && line[i] == ' ') {
        i++;
    }
    char text[64];
    size_t len = n - i < sizeof(text) - 1 ? n - i : sizeof(text) - 1;
    memcpy(text, line + i, len);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r')) {
        len--;
    }
    text[len] = '\0';
    du_view_fail(code, s_p.cur.state == DEVUPDATE_ST_ACTIVE ? s_p.cur.name : "request", 0, 0, text);
}

void du_view_finish(void) {
    if (!s_p.active) {
        return;
    }
    end_cur(DEVUPDATE_ST_DONE, NULL);
    du_view_main(s_p.nmain);
    s_p.active = false;
    notify(DEVUPDATE_PH_DONE, NULL);
}

/* ---- Text ---- */

char devupdate_spinner(uint32_t spin) { return "-\\|/"[spin & 3]; }

void devupdate_fmt_bytes(char* out, size_t n, uint32_t done, uint32_t total) {
    uint32_t ref = total > done ? total : done;
    if (ref >= (1u << 20)) {
        u32 d = (u32)((u64)done * 100u >> 20), t = (u32)((u64)total * 100u >> 20);
        if (total != 0) {
            snprintf(out, n, "%lu.%02lu / %lu.%02lu MB", (unsigned long)(d / 100), (unsigned long)(d % 100),
                     (unsigned long)(t / 100), (unsigned long)(t % 100));
        } else {
            snprintf(out, n, "%lu.%02lu MB", (unsigned long)(d / 100), (unsigned long)(d % 100));
        }
    } else if (total != 0) {
        snprintf(out, n, "%lu / %lu KiB", (unsigned long)(done >> 10), (unsigned long)(total >> 10));
    } else {
        snprintf(out, n, "%lu KiB", (unsigned long)(done >> 10));
    }
}

void devupdate_fmt_bar(char* out, size_t n, int width, uint32_t done, uint32_t total) {
    int pc = total != 0 ? (int)((u64)done * 100u / total) : 0;
    if (pc > 100) {
        pc = 100;
    }
    int inner = width - 7; /* "[" + "] " + "100%" */
    if (inner < 1 || (size_t)width >= n) {
        snprintf(out, n, "%3d%%", pc);
        return;
    }
    int fill = inner * pc / 100;
    int i = 0;
    out[i++] = '[';
    for (int k = 0; k < inner; k++) {
        out[i++] = k < fill ? '#' : '-';
    }
    snprintf(out + i, n - (size_t)i, "] %3d%%", pc);
}

static void fmt_ms(char* out, size_t n, uint32_t ms) {
    if (ms < 100000u) {
        snprintf(out, n, "%lu.%lu s", (unsigned long)(ms / 1000u), (unsigned long)(ms / 100u % 10u));
    } else {
        snprintf(out, n, "%lu s", (unsigned long)(ms / 1000u));
    }
}

/* left, then right flush with the last column (left is cut to leave room). */
static void lr(char* out, int cols, const char* left, const char* right) {
    int rl = (int)strlen(right);
    if (rl > cols) {
        rl = cols;
    }
    int room = cols - rl - (rl ? 1 : 0);
    if (room < 0) {
        room = 0;
    }
    snprintf(out, (size_t)cols + 1, "%-*.*s%s%.*s", room, room, left, rl ? " " : "", rl, right);
}

static const char* request_word(const DevUpdateProgress* p) {
    switch (p->request) {
    case DEVUPDATE_REQ_PUSH: return p->staged ? "push (staged on SD)" : "push";
    case DEVUPDATE_REQ_RESTART: return "restart";
    case DEVUPDATE_REQ_LAUNCH: return "launch";
    case DEVUPDATE_REQ_FILES: return "files";
    case DEVUPDATE_REQ_QUEUE: return "queue";
    case DEVUPDATE_REQ_PING: return "ping";
    case DEVUPDATE_REQ_REPORT: return "report";
    case DEVUPDATE_REQ_RECOVERY: return "recovery mode";
    case DEVUPDATE_REQ_QUEUE_RUN: return "queue run";
    case DEVUPDATE_REQ_SET: return "set";
    case DEVUPDATE_REQ_REBOOT: return "reboot";
    case DEVUPDATE_REQ_DUMP: return "dump";
    default: return "-";
    }
}

static const char* mark(uint8_t state) {
    switch (state) {
    case DEVUPDATE_ST_ACTIVE: return ">>";
    case DEVUPDATE_ST_DONE: return "ok";
    case DEVUPDATE_ST_FAILED: return "!!";
    default: return "  ";
    }
}

static uint8_t kind_of(uint8_t state) {
    switch (state) {
    case DEVUPDATE_ST_ACTIVE: return DEVUPDATE_LINE_ACTIVE;
    case DEVUPDATE_ST_DONE: return DEVUPDATE_LINE_DONE;
    case DEVUPDATE_ST_FAILED: return DEVUPDATE_LINE_ERROR;
    default: return DEVUPDATE_LINE_DIM;
    }
}

/* Layout (40x30):
 *    0  title                                  RECOVERY
 *    1  build <running>
 *    2  new   <incoming>
 *    3  PC <address>                        <request>
 *    4  ----------------------------------------
 *    5+ the main stages: "ok 1 Receive CIA       3.2 s", ">> 2 Install CIA", "   3 Restart game"
 *       blank
 *       the running step: "| AM: finish + commit   0.4 s", its bytes and rate, its bar; or the failure
 *       -- steps ------------------------------
 *       finished steps, oldest first: "ok receive CIA -> AM  4.68 MB  3.2 s"
 *   29  footer */
int devupdate_format(const DevUpdateProgress* p, const DevUpdateFormatInfo* info, char* lines, uint8_t* kinds,
                     int cols, int rows) {
    if (cols > 64) {
        cols = 64;
    }
    for (int r = 0; r < rows; r++) {
        lines[r * (cols + 1)] = '\0';
        kinds[r] = DEVUPDATE_LINE_NORMAL;
    }
#define L(r) (lines + (r) * (cols + 1))
    char a[80], b[80];
    int r = 0;
    lr(L(r), cols, info->title != NULL ? info->title : "updater", p->recovery ? "RECOVERY" : "");
    kinds[r++] = p->recovery ? DEVUPDATE_LINE_ERROR : DEVUPDATE_LINE_TITLE;
    snprintf(L(r++), (size_t)cols + 1, "build %s", info->build != NULL ? info->build : "?");
    if (p->incoming[0] != '\0' && p->request == DEVUPDATE_REQ_PUSH) {
        snprintf(L(r), (size_t)cols + 1, "new   %s", p->incoming);
    }
    r++;
    snprintf(a, sizeof(a), "PC %s", p->peer[0] ? p->peer : "-");
    lr(L(r++), cols, a, request_word(p));
    memset(L(r), '-', (size_t)cols);
    L(r)[cols] = '\0';
    kinds[r++] = DEVUPDATE_LINE_DIM;

    for (int i = 0; i < p->nmain && r < rows; i++, r++) {
        snprintf(a, sizeof(a), "%s %d %s", mark(p->main_state[i]), i + 1, p->main_name[i]);
        b[0] = '\0';
        if (p->main_state[i] == DEVUPDATE_ST_DONE || p->main_state[i] == DEVUPDATE_ST_FAILED) {
            fmt_ms(b, sizeof(b), p->main_ms[i]);
        }
        lr(L(r), cols, a, b);
        kinds[r] = kind_of(p->main_state[i]);
    }
    r++;

    if (p->err_code != 0 && r + 3 < rows) {
        snprintf(L(r), (size_t)cols + 1, "FAILED at %s (error %d)", p->err_stage, p->err_code);
        kinds[r++] = DEVUPDATE_LINE_ERROR;
        snprintf(L(r), (size_t)cols + 1, "  %s", p->err_text);
        kinds[r++] = DEVUPDATE_LINE_ERROR;
        devupdate_fmt_bytes(b, sizeof(b), p->err_at, 0);
        snprintf(L(r), (size_t)cols + 1, "  rc %08lx at %s", (unsigned long)(uint32_t)p->err_rc, b);
        kinds[r++] = DEVUPDATE_LINE_ERROR;
    } else if (p->cur.state == DEVUPDATE_ST_ACTIVE && r + 3 < rows) {
        snprintf(a, sizeof(a), "%c %s", devupdate_spinner(p->spin), p->cur.name);
        fmt_ms(b, sizeof(b), p->cur.ms);
        lr(L(r), cols, a, b);
        kinds[r++] = DEVUPDATE_LINE_ACTIVE;
        if (p->bytes) {
            devupdate_fmt_bytes(a, sizeof(a), p->done, p->total);
            snprintf(b, sizeof(b), "%lu KiB/s", (unsigned long)p->rate_kib_s);
            char t[84];
            snprintf(t, sizeof(t), "  %s", a);
            lr(L(r++), cols, t, b);
            devupdate_fmt_bar(a, sizeof(a), cols - 2, p->done, p->total);
            snprintf(L(r), (size_t)cols + 1, "  %s", a);
            kinds[r++] = DEVUPDATE_LINE_ACTIVE;
        } else {
            r += 2;
        }
    } else if (r + 3 < rows) {
        snprintf(L(r), (size_t)cols + 1, "%s",
                 p->active ? "working" : p->recovery ? "waiting for the PC" : p->request ? "finished" : "idle");
        kinds[r] = p->active || p->recovery ? DEVUPDATE_LINE_NORMAL : DEVUPDATE_LINE_DONE;
        r += 3;
    }
    if (r < rows - 2) {
        lr(L(r), cols, "-- steps ------------------------------------------------------------", "");
        L(r)[cols] = '\0';
        kinds[r++] = DEVUPDATE_LINE_DIM;
    }
    int last = info->footer != NULL ? rows - 1 : rows; /* rows r .. last-1 for the history */
    int room = last - r;
    int first = p->nsteps > room ? p->nsteps - room : 0;
    for (int i = first; i < p->nsteps && r < last; i++, r++) {
        const DevUpdateStep* st = &p->steps[i];
        snprintf(a, sizeof(a), "%s %s", mark(st->state), st->name);
        char t[16];
        fmt_ms(t, sizeof(t), st->ms);
        snprintf(b, sizeof(b), "%s%s%s", st->note, st->note[0] ? "  " : "", t);
        lr(L(r), cols, a, b);
        kinds[r] = kind_of(st->state);
    }
    if (info->footer != NULL) {
        snprintf(L(rows - 1), (size_t)cols + 1, "%s", info->footer);
        kinds[rows - 1] = DEVUPDATE_LINE_DIM;
    }
#undef L
    return rows;
}

void devupdate_step_begin(const char* name) { du_view_step("%s", name); }
void devupdate_step_end(bool ok, const char* note) { du_view_end(ok, note != NULL ? "%s" : NULL, note); }
