/* ctr-devkit supervisor: the GDB remote serial protocol stub (see gdbstub.h).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include "gdbstub.h"

#include <stdio.h>
#include <string.h>

#define PKT_MAX 0x1000 /* PacketSize: gdb's m packets ask for at most (PKT_MAX - 32) / 2 bytes */
#define BP_MAX 64
#define BKPT_ARM 0xEF0000FFu /* svc 0xFF, as Rosalina */
#define BKPT_THUMB 0xDFFFu

static const char s_target_xml[] =
    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target version=\"1.0\">"
    "<architecture>arm</architecture><feature name=\"org.gnu.gdb.arm.core\">"
    "<reg name=\"r0\" bitsize=\"32\"/><reg name=\"r1\" bitsize=\"32\"/><reg name=\"r2\" bitsize=\"32\"/>"
    "<reg name=\"r3\" bitsize=\"32\"/><reg name=\"r4\" bitsize=\"32\"/><reg name=\"r5\" bitsize=\"32\"/>"
    "<reg name=\"r6\" bitsize=\"32\"/><reg name=\"r7\" bitsize=\"32\"/><reg name=\"r8\" bitsize=\"32\"/>"
    "<reg name=\"r9\" bitsize=\"32\"/><reg name=\"r10\" bitsize=\"32\"/><reg name=\"r11\" bitsize=\"32\"/>"
    "<reg name=\"r12\" bitsize=\"32\"/><reg name=\"sp\" bitsize=\"32\" type=\"data_ptr\"/>"
    "<reg name=\"lr\" bitsize=\"32\"/><reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/>"
    "<reg name=\"cpsr\" bitsize=\"32\" regnum=\"25\"/></feature><feature name=\"org.gnu.gdb.arm.vfp\">"
    "<reg name=\"d0\" bitsize=\"64\" type=\"float\"/><reg name=\"d1\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d2\" bitsize=\"64\" type=\"float\"/><reg name=\"d3\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d4\" bitsize=\"64\" type=\"float\"/><reg name=\"d5\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d6\" bitsize=\"64\" type=\"float\"/><reg name=\"d7\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d8\" bitsize=\"64\" type=\"float\"/><reg name=\"d9\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d10\" bitsize=\"64\" type=\"float\"/><reg name=\"d11\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d12\" bitsize=\"64\" type=\"float\"/><reg name=\"d13\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"d14\" bitsize=\"64\" type=\"float\"/><reg name=\"d15\" bitsize=\"64\" type=\"float\"/>"
    "<reg name=\"fpscr\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
    "<reg name=\"fpexc\" bitsize=\"32\" type=\"int\" group=\"float\"/></feature></target>";

typedef struct {
    uint32_t addr;
    uint8_t size; /* 2 Thumb, 4 ARM */
    uint8_t saved[4];
    bool used, temp;
} Bp;

typedef struct {
    const GdbIo* io;
    const GdbTarget* t;
    char rx[512];
    int rxlen, rxpos;
    char pkt[PKT_MAX + 1];
    char out[PKT_MAX + 64];
    bool noack, gone;
    uint32_t cur_tid, g_tid, c_tid;
    GdbStop last;
    Bp bp[BP_MAX];
    uint32_t tl[128]; /* qfThreadInfo list */
    int tl_n;
} Stub;

static Stub s_stub; /* one session at a time: no stack for 9 KiB */

/* ---- hex ---- */

static const char s_hex[] = "0123456789abcdef";

static int hexval(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static char* put_hex(char* o, const void* data, size_t n) {
    const uint8_t* p = data;
    for (size_t i = 0; i < n; i++) {
        *o++ = s_hex[p[i] >> 4];
        *o++ = s_hex[p[i] & 15];
    }
    *o = '\0';
    return o;
}

/* Hex digits to bytes; returns the count, or -1 on a bad digit. */
static int get_hex(const char* s, void* out, size_t max) {
    uint8_t* o = out;
    size_t n = 0;
    while (s[0] && s[1] && n < max) {
        int a = hexval(s[0]), b = hexval(s[1]);
        if (a < 0 || b < 0) {
            return -1;
        }
        o[n++] = (uint8_t)(a << 4 | b);
        s += 2;
    }
    return (int)n;
}

/* A hex number; *end after it. */
static uint32_t get_num(const char* s, const char** end) {
    uint32_t v = 0;
    int d;
    while ((d = hexval(*s)) >= 0) {
        v = v << 4 | (uint32_t)d;
        s++;
    }
    if (end) {
        *end = s;
    }
    return v;
}

uint8_t gdbstub_checksum(const char* p, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c = (uint8_t)(c + (uint8_t)p[i]);
    }
    return c;
}

/* ---- transport ---- */

/* One byte: >=0, -1 timeout, -2 the connection ended. */
static int getb(Stub* s, int timeout_ms) {
    if (s->rxpos >= s->rxlen) {
        int r = s->io->recv(s->io->user, s->rx, (int)sizeof(s->rx), timeout_ms);
        if (r == 0) {
            return -2;
        }
        if (r < 0) {
            return -1;
        }
        s->rxlen = r;
        s->rxpos = 0;
    }
    return (uint8_t)s->rx[s->rxpos++];
}

static int send_raw(Stub* s, const char* p, size_t n) { return s->io->send(s->io->user, p, (int)n); }

static int send_pkt(Stub* s, const char* payload) {
    size_t n = strlen(payload);
    char tail[4];
    uint8_t c = gdbstub_checksum(payload, n);
    tail[0] = '#';
    tail[1] = s_hex[c >> 4];
    tail[2] = s_hex[c & 15];
    for (int tries = 0; tries < 3; tries++) {
        if (send_raw(s, "$", 1) < 0 || send_raw(s, payload, n) < 0 || send_raw(s, tail, 3) < 0) {
            return -1;
        }
        if (s->noack) {
            return 0;
        }
        int b;
        do {
            b = getb(s, 5000);
        } while (b >= 0 && b != '+' && b != '-');
        if (b == '+') {
            return 0;
        }
        if (b == -2) {
            return -1;
        }
    }
    return 0;
}

/* One packet into s->pkt: 1 got, 0 interrupt byte (^C) while idle, -1 the connection ended. */
static int recv_pkt(Stub* s) {
    for (;;) {
        int b = getb(s, 60000);
        if (b == -2) {
            return -1;
        }
        if (b < 0) {
            continue;
        }
        if (b == 0x03) {
            return 0;
        }
        if (b != '$') {
            continue;
        }
        size_t n = 0;
        bool over = false;
        for (;;) {
            b = getb(s, 5000);
            if (b < 0) {
                return b == -2 ? -1 : 0;
            }
            if (b == '#') {
                break;
            }
            if (n < PKT_MAX) {
                s->pkt[n++] = (char)b;
            } else {
                over = true;
            }
        }
        int h1 = getb(s, 5000), h2 = getb(s, 5000);
        if (h1 < 0 || h2 < 0) {
            return -1;
        }
        s->pkt[n] = '\0';
        int want = hexval((char)h1) << 4 | hexval((char)h2);
        if (over || (!s->noack && want != gdbstub_checksum(s->pkt, n))) {
            send_raw(s, "-", 1);
            continue;
        }
        if (!s->noack) {
            send_raw(s, "+", 1);
        }
        return 1;
    }
}

/* ---- breakpoints ---- */

static uint32_t rd32(void* user, uint32_t addr) {
    Stub* s = user;
    uint32_t v = 0;
    if (s->t->read_mem(s->t->user, addr, &v, 4) != 4) {
        return 0;
    }
    return v;
}

static Bp* bp_find(Stub* s, uint32_t addr) {
    for (int i = 0; i < BP_MAX; i++) {
        if (s->bp[i].used && s->bp[i].addr == addr) {
            return &s->bp[i];
        }
    }
    return NULL;
}

static int bp_insert(Stub* s, uint32_t addr, int size, bool temp) {
    Bp* b = bp_find(s, addr);
    if (b != NULL) {
        if (!temp) {
            b->temp = false; /* gdb's own one there now: it stays */
        }
        return 0;
    }
    for (int i = 0; i < BP_MAX; i++) {
        if (!s->bp[i].used) {
            b = &s->bp[i];
            break;
        }
    }
    if (b == NULL) {
        return -1;
    }
    uint8_t ins[4];
    uint32_t arm = BKPT_ARM;
    uint16_t th = BKPT_THUMB;
    memcpy(ins, size == 2 ? (const void*)&th : (const void*)&arm, (size_t)size);
    if (s->t->read_mem(s->t->user, addr, b->saved, (uint32_t)size) != size ||
        s->t->write_mem(s->t->user, addr, ins, (uint32_t)size) != 0) {
        return -1;
    }
    b->addr = addr;
    b->size = (uint8_t)size;
    b->used = true;
    b->temp = temp;
    return 0;
}

static int bp_remove(Stub* s, Bp* b) {
    int r = s->t->write_mem(s->t->user, b->addr, b->saved, b->size);
    b->used = false;
    return r;
}

static void bp_remove_temps(Stub* s) {
    for (int i = 0; i < BP_MAX; i++) {
        if (s->bp[i].used && s->bp[i].temp) {
            bp_remove(s, &s->bp[i]);
        }
    }
}

static void bp_remove_all(Stub* s) {
    for (int i = 0; i < BP_MAX; i++) {
        if (s->bp[i].used) {
            bp_remove(s, &s->bp[i]);
        }
    }
}

/* ---- next pc (for 's') ---- */

static int32_t sext(uint32_t v, int bits) {
    uint32_t m = 1u << (bits - 1);
    return (int32_t)((v ^ m) - m);
}

static uint32_t regv(const GdbRegs* r, unsigned n, uint32_t pcval) { return n == 15 ? pcval : r->r[n]; }

static bool cond_always(uint32_t cond) { return cond == 0xE; }

int gdbstub_next_pcs(const GdbRegs* r, uint32_t insn, uint32_t (*read32)(void*, uint32_t), void* user, uint32_t out[2]) {
    uint32_t pc = r->r[15];
    if (r->cpsr & 0x20) { /* Thumb */
        uint32_t i = insn & 0xFFFF, h2 = insn >> 16, pc4 = pc + 4;
        if ((i & 0xF800) == 0xF000 && ((h2 & 0xD000) == 0xD000 || (h2 & 0xD000) == 0xC000)) {
            uint32_t S = (i >> 10) & 1, j1 = (h2 >> 13) & 1, j2 = (h2 >> 11) & 1;
            uint32_t i1 = !(j1 ^ S), i2 = !(j2 ^ S);
            uint32_t off = S << 24 | i1 << 23 | i2 << 22 | (i & 0x3FF) << 12 | (h2 & 0x7FF) << 1;
            uint32_t t = pc4 + (uint32_t)sext(off, 25);
            out[0] = (h2 & 0xD000) == 0xD000 ? (t | 1) : (t & ~3u); /* BL stays Thumb; BLX to ARM */
            return 1;
        }
        if ((i & 0xF800) == 0xE800 || (i & 0xF800) == 0xF000 || (i & 0xF800) == 0xF800) {
            out[0] = (pc + 4) | 1; /* another 32-bit encoding */
            return 1;
        }
        if ((i & 0xF000) == 0xD000 && ((i >> 8) & 0xF) < 0xE) {
            out[0] = (pc4 + (uint32_t)(sext(i & 0xFF, 8) << 1)) | 1;
            out[1] = (pc + 2) | 1;
            return 2;
        }
        if ((i & 0xF800) == 0xE000) {
            out[0] = (pc4 + (uint32_t)(sext(i & 0x7FF, 11) << 1)) | 1;
            return 1;
        }
        if ((i & 0xFF07) == 0x4700 || (i & 0xFF87) == 0x4780) { /* bx / blx rm */
            out[0] = regv(r, (i >> 3) & 0xF, pc4);
            return 1;
        }
        if ((i & 0xFF00) == 0xBD00) { /* pop {..., pc} */
            uint32_t n = (uint32_t)__builtin_popcount(i & 0xFF);
            out[0] = read32(user, r->r[13] + 4 * n);
            return 1;
        }
        if ((i & 0xFF87) == 0x4687) { /* mov pc, rm */
            out[0] = regv(r, (i >> 3) & 0xF, pc4) | 1;
            return 1;
        }
        out[0] = (pc + 2) | 1;
        return 1;
    }
    uint32_t cond = insn >> 28, pc8 = pc + 8;
    uint32_t target;
    if ((insn & 0x0E000000) == 0x0A000000) { /* B, BL, BLX imm */
        target = pc8 + (uint32_t)(sext(insn & 0xFFFFFF, 24) << 2);
        if (cond == 0xF) {
            out[0] = target | ((insn >> 23) & 2) | 1;
            return 1;
        }
    } else if ((insn & 0x0FFFFFD0) == 0x012FFF10) { /* BX, BLX reg */
        target = regv(r, insn & 0xF, pc8);
    } else if ((insn & 0x0E108000) == 0x08108000) { /* LDM with pc */
        uint32_t n = (uint32_t)__builtin_popcount(insn & 0xFFFF), base = regv(r, (insn >> 16) & 0xF, pc8);
        bool p = (insn >> 24) & 1, u = (insn >> 23) & 1;
        uint32_t lowest = u ? base + (p ? 4 : 0) : base - 4 * n + (p ? 0 : 4);
        target = read32(user, lowest + 4 * (n - 1));
    } else if ((insn & 0x0E50F000) == 0x0410F000) { /* LDR pc, [rn, #imm] */
        uint32_t rn = regv(r, (insn >> 16) & 0xF, pc8), imm = insn & 0xFFF;
        bool p = (insn >> 24) & 1, u = (insn >> 23) & 1;
        target = read32(user, p ? (u ? rn + imm : rn - imm) : rn);
    } else if ((insn & 0x0DEFFFF0) == 0x01A0F000) { /* MOV pc, rm */
        target = regv(r, insn & 0xF, pc8);
    } else if ((insn & 0x0C00F000) == 0x0000F000) {
        return 0; /* another data-processing write of pc: not decoded */
    } else {
        out[0] = pc + 4;
        return 1;
    }
    if (cond_always(cond)) {
        out[0] = target;
        return 1;
    }
    out[0] = target;
    out[1] = pc + 4;
    return 2;
}

/* ---- stop replies ---- */

static void stop_reply(Stub* s, const GdbStop* st) {
    if (st->kind == GDB_STOP_EXITED) {
        snprintf(s->out, sizeof(s->out), "W%02x", st->code & 0xFF);
        send_pkt(s, s->out);
        return;
    }
    char extra[24] = "";
    if (st->sig == 5) {
        GdbRegs r;
        if (s->t->get_regs(s->t->user, st->tid, &r) == 0 && bp_find(s, r.r[15] & ~1u) != NULL) {
            snprintf(extra, sizeof(extra), "swbreak:;");
        }
    }
    snprintf(s->out, sizeof(s->out), "T%02xthread:%lx;%s", st->sig & 0xFF, (unsigned long)st->tid, extra);
    send_pkt(s, s->out);
}

/* Resumes and waits for the next stop (debug strings go to gdb as O packets on the way; ^C from gdb
 * stops the target). 0 stopped (reply sent), 1 the connection ended, -1 the target went away. */
static int run(Stub* s) {
    if (s->t->resume(s->t->user) != 0) {
        send_pkt(s, "E01");
        return 0;
    }
    static char text[256];
    for (;;) {
        GdbStop st;
        memset(&st, 0, sizeof(st));
        text[0] = '\0';
        int r = s->t->wait(s->t->user, &st, 100, text, sizeof(text));
        if (r < 0) {
            send_pkt(s, "X09");
            return -1;
        }
        if (r == 1) {
            if (st.kind == GDB_STOP_OUTPUT) {
                size_t n = strlen(text);
                if (n > (sizeof(s->out) - 2) / 2) {
                    n = (sizeof(s->out) - 2) / 2;
                }
                s->out[0] = 'O';
                put_hex(s->out + 1, text, n);
                send_pkt(s, s->out);
                continue;
            }
            bp_remove_temps(s);
            s->last = st;
            if (st.kind == GDB_STOP_SIGNAL && st.tid != 0) {
                s->cur_tid = s->g_tid = st.tid;
            }
            stop_reply(s, &st);
            return st.kind == GDB_STOP_EXITED ? -1 : 0;
        }
        int b = getb(s, 0);
        if (b == -2) {
            return 1;
        }
        if (b == 0x03) {
            s->t->interrupt(s->t->user);
        }
    }
}

static int step(Stub* s, uint32_t tid) {
    GdbRegs r;
    if (tid == 0) {
        tid = s->cur_tid;
    }
    if (s->t->get_regs(s->t->user, tid, &r) != 0) {
        send_pkt(s, "E01");
        return 0;
    }
    uint32_t pc = r.r[15] & ~1u, insn = 0;
    Bp* at = bp_find(s, pc);
    if (s->t->read_mem(s->t->user, pc, &insn, 4) < 2) {
        send_pkt(s, "E01");
        return 0;
    }
    if (at != NULL) { /* our breakpoint's bytes are in memory: decode what was there */
        memcpy(&insn, at->saved, at->size);
    }
    uint32_t next[2];
    int n = gdbstub_next_pcs(&r, insn, rd32, s, next);
    if (n == 0) {
        send_pkt(s, "E02");
        return 0;
    }
    for (int i = 0; i < n; i++) {
        bp_insert(s, next[i] & ~1u, (next[i] & 1) ? 2 : 4, true);
    }
    return run(s);
}

/* ---- packets ---- */

static uint32_t pick_tid(Stub* s, uint32_t t) { return (t == 0 || t == 0xFFFFFFFFu) ? s->cur_tid : t; }

static void reply_regs(Stub* s) {
    GdbRegs r;
    if (s->t->get_regs(s->t->user, pick_tid(s, s->g_tid), &r) != 0) {
        send_pkt(s, "E01");
        return;
    }
    put_hex(s->out, &r, sizeof(r));
    send_pkt(s, s->out);
}

/* gdb register number -> offset and size in GdbRegs (-1 unknown). */
static int reg_slot(uint32_t n, int* size) {
    *size = 4;
    if (n <= 15) {
        return (int)(n * 4);
    }
    if (n == 25) {
        return 64;
    }
    if (n >= 26 && n <= 41) {
        *size = 8;
        return 68 + (int)(n - 26) * 8;
    }
    if (n == 42 || n == 43) {
        return 196 + (int)(n - 42) * 4;
    }
    return -1;
}

static void xfer_features(Stub* s, const char* args) {
    /* "features:read:target.xml:off,len" */
    const char* p = strstr(args, "target.xml:");
    if (p == NULL) {
        send_pkt(s, "E00");
        return;
    }
    const char* e;
    uint32_t off = get_num(p + 11, &e), len = get_num(*e == ',' ? e + 1 : e, NULL);
    size_t total = sizeof(s_target_xml) - 1;
    if (off >= total) {
        send_pkt(s, "l");
        return;
    }
    if (len > PKT_MAX - 8) {
        len = PKT_MAX - 8;
    }
    size_t n = total - off < len ? total - off : len;
    s->out[0] = off + n >= total ? 'l' : 'm';
    memcpy(s->out + 1, s_target_xml + off, n);
    s->out[1 + n] = '\0';
    send_pkt(s, s->out);
}

static void thread_list(Stub* s, bool first) {
    if (first) {
        s->tl_n = s->t->threads(s->t->user, s->tl, (int)(sizeof(s->tl) / sizeof(s->tl[0])));
        char* o = s->out;
        *o++ = 'm';
        for (int i = 0; i < s->tl_n; i++) {
            o += snprintf(o, 12, "%s%lx", i ? "," : "", (unsigned long)s->tl[i]);
        }
        *o = '\0';
        send_pkt(s, s->tl_n > 0 ? s->out : "l");
        return;
    }
    send_pkt(s, "l");
}

static bool query(Stub* s, const char* p) {
    if (strncmp(p, "qSupported", 10) == 0) {
        snprintf(s->out, sizeof(s->out), "PacketSize=%x;qXfer:features:read+;swbreak+;vContSupported+;QStartNoAckMode+",
                 PKT_MAX);
        send_pkt(s, s->out);
    } else if (strncmp(p, "qXfer:features:read:", 20) == 0) {
        xfer_features(s, p + 6);
    } else if (strcmp(p, "qAttached") == 0) {
        send_pkt(s, "1");
    } else if (strcmp(p, "qC") == 0) {
        snprintf(s->out, sizeof(s->out), "QC%lx", (unsigned long)s->cur_tid);
        send_pkt(s, s->out);
    } else if (strcmp(p, "qfThreadInfo") == 0) {
        thread_list(s, true);
    } else if (strcmp(p, "qsThreadInfo") == 0) {
        thread_list(s, false);
    } else if (strncmp(p, "qThreadExtraInfo,", 17) == 0) {
        char info[96] = "";
        if (s->t->thread_info) {
            s->t->thread_info(s->t->user, get_num(p + 17, NULL), info, sizeof(info));
        }
        put_hex(s->out, info, strlen(info));
        send_pkt(s, s->out);
    } else if (strncmp(p, "qSymbol", 7) == 0) {
        send_pkt(s, "OK");
    } else if (strcmp(p, "QStartNoAckMode") == 0) {
        send_pkt(s, "OK");
        s->noack = true;
    } else {
        return false;
    }
    return true;
}

static void mem_read(Stub* s, const char* p) {
    const char* e;
    uint32_t addr = get_num(p, &e), len = *e == ',' ? get_num(e + 1, NULL) : 0;
    static uint8_t buf[(PKT_MAX - 32) / 2];
    if (len > sizeof(buf)) {
        len = sizeof(buf);
    }
    int got = s->t->read_mem(s->t->user, addr, buf, len);
    if (got <= 0 && len > 0) {
        send_pkt(s, "E14"); /* EFAULT */
        return;
    }
    /* gdb sees its own breakpoints' original bytes */
    for (int i = 0; i < BP_MAX; i++) {
        const Bp* b = &s->bp[i];
        for (int k = 0; b->used && k < b->size; k++) {
            uint32_t a = b->addr + (uint32_t)k;
            if (a >= addr && a < addr + (uint32_t)got) {
                buf[a - addr] = b->saved[k];
            }
        }
    }
    put_hex(s->out, buf, (size_t)got);
    send_pkt(s, s->out);
}

static void mem_write(Stub* s, const char* p) {
    const char* e;
    uint32_t addr = get_num(p, &e), len = *e == ',' ? get_num(e + 1, &e) : 0;
    static uint8_t buf[PKT_MAX / 2];
    if (*e != ':' || len > sizeof(buf) || get_hex(e + 1, buf, len) != (int)len) {
        send_pkt(s, "E16");
        return;
    }
    send_pkt(s, s->t->write_mem(s->t->user, addr, buf, len) == 0 ? "OK" : "E14");
}

static void regs_write(Stub* s, const char* p) {
    GdbRegs r;
    if (get_hex(p, &r, sizeof(r)) != (int)sizeof(r)) {
        send_pkt(s, "E16");
        return;
    }
    send_pkt(s, s->t->set_regs(s->t->user, pick_tid(s, s->g_tid), &r) == 0 ? "OK" : "E01");
}

static void reg_one(Stub* s, const char* p, bool write) {
    const char* e;
    uint32_t n = get_num(p, &e);
    int size, off = reg_slot(n, &size);
    GdbRegs r;
    if (off < 0) {
        send_pkt(s, write ? "E16" : "xxxxxxxx");
        return;
    }
    if (s->t->get_regs(s->t->user, pick_tid(s, s->g_tid), &r) != 0) {
        send_pkt(s, "E01");
        return;
    }
    if (!write) {
        put_hex(s->out, (uint8_t*)&r + off, (size_t)size);
        send_pkt(s, s->out);
        return;
    }
    if (*e != '=' || get_hex(e + 1, (uint8_t*)&r + off, (size_t)size) != size) {
        send_pkt(s, "E16");
        return;
    }
    send_pkt(s, s->t->set_regs(s->t->user, pick_tid(s, s->g_tid), &r) == 0 ? "OK" : "E01");
}

static void breakpoint(Stub* s, const char* p, bool insert) {
    if (p[0] != '0' || p[1] != ',') {
        send_pkt(s, ""); /* only software breakpoints */
        return;
    }
    const char* e;
    uint32_t addr = get_num(p + 2, &e), kind = *e == ',' ? get_num(e + 1, NULL) : 4;
    int size = kind == 4 ? 4 : 2;
    if (insert) {
        send_pkt(s, bp_insert(s, addr & ~1u, size, false) == 0 ? "OK" : "E0e");
        return;
    }
    Bp* b = bp_find(s, addr & ~1u);
    if (b != NULL && !b->temp) {
        bp_remove(s, b);
    }
    send_pkt(s, "OK");
}

/* run()'s result as handle()'s: 0 go on, 2 the connection ended while running, 3 the target went away. */
static int run_result(int r) { return r == 1 ? 2 : r < 0 ? 3 : 0; }

/* 0 go on, 1 the session is over (D or k done), 2 the connection ended, 3 the target went away. */
static int handle(Stub* s) {
    const char* p = s->pkt;
    switch (p[0]) {
    case '?': stop_reply(s, &s->last); return 0;
    case 'g': reply_regs(s); return 0;
    case 'G': regs_write(s, p + 1); return 0;
    case 'p': reg_one(s, p + 1, false); return 0;
    case 'P': reg_one(s, p + 1, true); return 0;
    case 'm': mem_read(s, p + 1); return 0;
    case 'M': mem_write(s, p + 1); return 0;
    case 'H':
        if (p[1] == 'g') {
            s->g_tid = (p[2] == '-') ? 0 : get_num(p + 2, NULL);
        } else if (p[1] == 'c') {
            s->c_tid = (p[2] == '-') ? 0 : get_num(p + 2, NULL);
        }
        send_pkt(s, "OK");
        return 0;
    case 'T': {
        uint32_t want = get_num(p + 1, NULL), ids[128];
        int n = s->t->threads(s->t->user, ids, 128);
        for (int i = 0; i < n; i++) {
            if (ids[i] == want) {
                send_pkt(s, "OK");
                return 0;
            }
        }
        send_pkt(s, "E01");
        return 0;
    }
    case 'q':
    case 'Q':
        if (!query(s, p)) {
            send_pkt(s, "");
        }
        return 0;
    case 'Z': breakpoint(s, p + 1, true); return 0;
    case 'z': breakpoint(s, p + 1, false); return 0;
    case 'c':
    case 'C': return run_result(run(s));
    case 's':
    case 'S': return run_result(step(s, s->c_tid));
    case 'v':
        if (strcmp(p, "vCont?") == 0) {
            send_pkt(s, "vCont;c;C;s;S");
        } else if (strncmp(p, "vCont;", 6) == 0) {
            /* vCont;s:<tid>[;c] or vCont;c: step the named thread, everything else runs */
            const char* a = p + 6;
            if (a[0] == 's' || a[0] == 'S') {
                const char* colon = strchr(a, ':');
                uint32_t tid = colon ? get_num(colon + 1, NULL) : 0;
                return run_result(step(s, pick_tid(s, tid)));
            }
            return run_result(run(s));
        } else if (strncmp(p, "vKill", 5) == 0) {
            bp_remove_all(s);
            s->t->kill(s->t->user);
            send_pkt(s, "OK");
            return 1;
        } else {
            send_pkt(s, "");
        }
        return 0;
    case 'D':
        bp_remove_all(s);
        send_pkt(s, "OK");
        s->t->detach(s->t->user);
        return 1;
    case 'k':
        bp_remove_all(s);
        s->t->kill(s->t->user);
        return 1;
    default: send_pkt(s, ""); return 0;
    }
}

int gdbstub_serve(const GdbIo* io, const GdbTarget* t, const GdbStop* first) {
    Stub* s = &s_stub;
    memset(s, 0, sizeof(*s));
    s->io = io;
    s->t = t;
    s->last = *first;
    s->cur_tid = first->tid;
    if (s->cur_tid == 0) {
        uint32_t ids[1];
        if (t->threads(t->user, ids, 1) == 1) {
            s->cur_tid = ids[0];
        }
    }
    s->last.tid = s->cur_tid;
    for (;;) {
        int r = recv_pkt(s);
        if (r < 0) {
            bp_remove_all(s);
            t->detach(t->user); /* gdb went away: the process goes on */
            return 1;
        }
        if (r == 0) {
            continue; /* ^C while stopped: nothing to stop */
        }
        int h = handle(s);
        if (h == 1) {
            return 0;
        }
        if (h == 2) {
            bp_remove_all(s);
            t->detach(t->user);
            return 1;
        }
        if (h == 3) {
            return -1;
        }
    }
}
