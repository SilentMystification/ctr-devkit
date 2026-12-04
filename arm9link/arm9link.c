/* ctr-devkit arm9link client. See include/ctrdk/arm9link.h and arm9link_proto.h.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include "ctrdk/arm9link.h"

#include <3ds.h>
#include <stddef.h>
#include <string.h>

#define LINE 32u

A9lBlock* volatile a9l_blk;

/* Offsets in the block (the protocol header's layout). */
#define OFF_LIVE 0x040u  /* heartbeat, stage, frame (game writes) */
#define OFF_A9ST 0x080u  /* ARM9 status and the module table (the ARM9 writes; 0x80 bytes) */
#define OFF_INR 0x100u
#define OFF_OUTR 0x120u
#define OFF_REQ 0x140u
#define OFF_GUARD 0x160u
_Static_assert(offsetof(A9lBlock, heartbeat) == OFF_LIVE, "layout");
_Static_assert(offsetof(A9lBlock, a9_alive) == OFF_A9ST, "layout");
_Static_assert(offsetof(A9lBlock, in_ring) == OFF_INR, "layout");
_Static_assert(offsetof(A9lBlock, out_ring) == OFF_OUTR, "layout");
_Static_assert(offsetof(A9lBlock, req_seq) == OFF_REQ, "layout");
_Static_assert(offsetof(A9lBlock, guard_phys) == OFF_GUARD, "layout");

typedef struct {
    uint32_t phys, expected;
} GuardEntry;

static u8* s_mem;
static u8* s_in;
static u8* s_out;
static GuardEntry* s_guard;
static u8* s_crash;
static u32 s_in_size, s_out_size, s_guard_slots, s_crash_size;
static u32 s_head, s_flushed, s_tail_seen; /* in-ring, free-running (the block copy is published at a clean) */
static u32 s_out_tail;                     /* out-ring read index (private copy) */
static u32 s_guard_n, s_guard_seq;
static u32 s_req_seq;
static volatile u32 s_lock;
static volatile int s_dead;
static int s_sim; /* a9l_sim_arm9: this client plays the ARM9 (present, drains its own in-ring) */
static u32 s_frame_no;

static volatile u32 s_records, s_dropped, s_bytes, s_frames, s_frame_max, s_log_calls;
static volatile u64 s_frame_sum, s_log_sum;

/* Presence: the check runs at most once a second, driven by a9l_frame_end. */
static volatile int s_present;
static u64 s_last_check;
static u32 s_last_alive;
static int s_alive_valid;

static inline u32 rup(u32 v, u32 a) { return (v + a - 1u) & ~(a - 1u); }
static inline void store(const void* p, u32 n) { svcStoreProcessDataCache(CUR_PROCESS_HANDLE, (u32)p & ~(LINE - 1u), rup(n + ((u32)p & (LINE - 1u)), LINE)); }
static inline void flush(const void* p, u32 n) { svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)p & ~(LINE - 1u), rup(n + ((u32)p & (LINE - 1u)), LINE)); }
static inline void inval(const void* p, u32 n) { svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)p & ~(LINE - 1u), rup(n + ((u32)p & (LINE - 1u)), LINE)); }

static int lock_try(unsigned spins) {
    do {
        if (__atomic_exchange_n(&s_lock, 1u, __ATOMIC_ACQUIRE) == 0u) {
            return 1;
        }
    } while (spins-- > 0u);
    return 0;
}
static void lock_free(void) { __atomic_store_n(&s_lock, 0u, __ATOMIC_RELEASE); }

static u32 mix(u64 v) {
    v += 0x9E3779B97F4A7C15ull;
    v = (v ^ (v >> 30)) * 0xBF58476D1CE4E5B9ull;
    v = (v ^ (v >> 27)) * 0x94D049BB133111EBull;
    return (u32)((v ^ (v >> 31)) >> 8) | 1u;
}

static int pow2(u32 v) { return v >= 4096u && (v & (v - 1u)) == 0u; }

int a9l_init(const A9lConfig* cfg_in) {
    if (a9l_blk != NULL) {
        return 0;
    }
    A9lConfig cfg = A9L_CONFIG_DEFAULT;
    if (cfg_in != NULL) {
        cfg = *cfg_in;
    }
    if (!pow2(cfg.in_ring_bytes) || !pow2(cfg.out_ring_bytes) || cfg.guard_slots > 65536u || cfg.crash_bytes > (1u << 20)) {
        return -2;
    }
    u32 guard_bytes = rup(cfg.guard_slots * (u32)sizeof(GuardEntry), 4096u);
    u32 crash_bytes = rup(cfg.crash_bytes, 4096u);
    u32 total = 4096u + cfg.in_ring_bytes + cfg.out_ring_bytes + guard_bytes + crash_bytes;
    u8* m = linearMemAlign(total, 4096u);
    if (m == NULL) {
        return -1;
    }
    memset(m, 0, total);
    u32 phys = osConvertVirtToPhys(m);
    if (phys == 0u) {
        linearFree(m);
        return -3;
    }
    s_mem = m;
    A9lBlock* b = (A9lBlock*)m;
    s_in = m + 4096u;
    s_out = s_in + cfg.in_ring_bytes;
    s_guard = (GuardEntry*)(s_out + cfg.out_ring_bytes);
    s_crash = (u8*)s_guard + guard_bytes;
    s_in_size = cfg.in_ring_bytes;
    s_out_size = cfg.out_ring_bytes;
    s_guard_slots = cfg.guard_slots;
    s_crash_size = crash_bytes;
    s_head = s_flushed = s_tail_seen = s_out_tail = 0;
    s_guard_n = s_guard_seq = s_req_seq = 0;
    s_records = s_dropped = s_bytes = s_frames = s_frame_max = s_log_calls = 0;
    s_frame_sum = s_log_sum = 0;
    s_present = 0;
    s_sim = 0;
    s_frame_no = 0;
    s_alive_valid = 0;
    s_dead = 0;
    s_last_check = svcGetSystemTick();

    b->version = (A9L_VERSION_MAJOR << 16) | A9L_VERSION_MINOR;
    b->block_size = (u32)sizeof(A9lBlock);
    b->self_phys = phys;
    b->generation = mix(svcGetSystemTick() ^ ((u64)osGetTime() << 20) ^ phys);
    b->flags = cfg.flags;
    b->hang_limit_ms = cfg.hang_limit_ms ? cfg.hang_limit_ms : 3000u;
    b->in_ring.phys = phys + 4096u;
    b->in_ring.size = cfg.in_ring_bytes;
    b->out_ring.phys = phys + 4096u + cfg.in_ring_bytes;
    b->out_ring.size = cfg.out_ring_bytes;
    b->guard_phys = phys + 4096u + cfg.in_ring_bytes + cfg.out_ring_bytes;
    b->crash_phys = b->guard_phys + guard_bytes;
    b->crash_size = crash_bytes;
    store(m, total); /* the whole allocation (zeroed rings, guard table, crash area) */
    /* The magic last: the ARM9 never sees a half-built block. */
    b->magic[0] = A9L_MAGIC0;
    b->magic[1] = A9L_MAGIC1;
    b->magic[2] = A9L_MAGIC2;
    b->magic[3] = A9L_MAGIC3;
    for (int i = 0; i < 4; i++) {
        b->magic[4 + i] = ~b->magic[i];
    }
    store(b, LINE);
    a9l_blk = b;
    return 0;
}

/* ---- the in-ring (producers hold s_lock) ---- */

/* The ARM9's tail, read through a clean + invalidate of the ring header line. */
static void refresh_tail(A9lBlock* b) {
    flush(&b->in_ring, LINE);
    s_tail_seen = *(volatile u32*)&b->in_ring.tail;
}

static int emit(A9lBlock* b, uint16_t type, const u32* w, unsigned nw) {
    u32 size = rup(8u + 4u * (u32)nw, 8u);
    u32 mask = s_in_size - 1u;
    u32 off = s_head & mask;
    u32 pad = off + size > s_in_size ? s_in_size - off : 0u;
    u32 need = size + pad;
    if (s_in_size - (s_head - s_tail_seen) < need) {
        refresh_tail(b);
        if (s_in_size - (s_head - s_tail_seen) < need) {
            return 1;
        }
    }
    u32 tick = (u32)svcGetSystemTick();
    if (pad != 0u) {
        A9lRecHdr* p = (A9lRecHdr*)(s_in + off);
        p->type = A9L_R_PAD;
        p->size = (uint16_t)pad;
        p->tick = tick;
        s_head += pad;
        off = 0u;
    }
    A9lRecHdr* h = (A9lRecHdr*)(s_in + off);
    u32* d = (u32*)(h + 1);
    for (unsigned i = 0; i < nw; i++) {
        d[i] = w[i];
    }
    if ((8u + 4u * (u32)nw) != size) {
        d[nw] = 0u;
    }
    h->type = type;
    h->size = (uint16_t)size;
    h->tick = tick;
    s_head += size;
    s_bytes += size + pad;
    s_records++;
    return 0;
}

/* Cleans the ring bytes written since the last clean (data first), then publishes head and dropped. */
static void publish(A9lBlock* b) {
    u32 head = s_head, from = s_flushed;
    if (head != from) {
        u32 mask = s_in_size - 1u, o0 = from & mask, len = head - from;
        if (o0 + len > s_in_size) {
            store(s_in + o0, s_in_size - o0);
            store(s_in, len - (s_in_size - o0));
        } else {
            store(s_in + o0, len);
        }
        s_flushed = head;
    }
    b->in_ring.head = head;
    b->in_ring.dropped = s_dropped;
}

static int record(int level, uint16_t type, const u32* w, unsigned nw) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead || !s_present) {
        return 1; /* no ARM9 module reads the ring: nothing is written (not a drop) */
    }
    if (!lock_try(0)) {
        __atomic_fetch_add(&s_dropped, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    int r = emit(b, type, w, nw);
    if (r == 0 && level >= 0 && level <= A9L_LOG_FLUSH_LEVEL) {
        publish(b);
        store(&b->in_ring, LINE);
    }
    lock_free();
    if (r != 0) {
        __atomic_fetch_add(&s_dropped, 1u, __ATOMIC_RELAXED);
    }
    return r;
}

void a9l_flush(void) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead || !lock_try(200)) {
        return;
    }
    publish(b);
    store(&b->in_ring, LINE);
    lock_free();
}

/* ---- format check ---- */

/* The number of 32-bit arguments of fmt, or -1 when a conversion is not allowed. */
static int fmt_args(const char* f) {
    int n = 0;
    for (; *f != '\0'; f++) {
        if (*f != '%') {
            continue;
        }
        f++;
        if (*f == '%') {
            continue;
        }
        while (*f == '-' || *f == '+' || *f == ' ' || *f == '#' || *f == '0') {
            f++;
        }
        if (*f == '*') {
            return -1;
        }
        while (*f >= '0' && *f <= '9') {
            f++;
        }
        if (*f == '.') {
            f++;
            if (*f == '*') {
                return -1;
            }
            while (*f >= '0' && *f <= '9') {
                f++;
            }
        }
        int l = 0;
        while (*f == 'h' || *f == 'l' || *f == 'z' || *f == 't') {
            if (*f == 'l') {
                if (f[1] == 'l') {
                    return -1;
                }
                l = 1;
            }
            f++;
        }
        switch (*f) {
        case 'c': if (l) return -1; /* fallthrough */
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': n++; break;
        default: return -1; /* %s, floats, %j, %L, %n, a lone % at the end */
        }
    }
    return n <= 6 ? n : -1;
}

#define FC_SLOTS 64u
static volatile u64 s_fc[FC_SLOTS]; /* (fmt address) | (nargs + 1) << 32; one atomic word: no torn entry */

static int fmt_lookup(const char* fmt) {
    u32 k = (((u32)fmt >> 2) ^ ((u32)fmt >> 8)) & (FC_SLOTS - 1u);
    u64 e = __atomic_load_n(&s_fc[k], __ATOMIC_RELAXED);
    if ((u32)e == (u32)fmt && (e >> 32) != 0u) {
        return (int)(e >> 32) - 2; /* stored as nargs + 2: -1 -> 1 */
    }
    int n = fmt_args(fmt);
    __atomic_store_n(&s_fc[k], (u64)(u32)fmt | ((u64)(u32)(n + 2) << 32), __ATOMIC_RELAXED);
    return n;
}

int a9l_fmt_ok(const char* fmt) { return fmt != NULL && fmt_lookup(fmt) >= 0; }

int a9l_vlog(int level, const char* fmt, va_list ap) {
    if (fmt == NULL) {
        return -1;
    }
    int n = fmt_lookup(fmt);
    if (n < 0) {
        return -1;
    }
    if (a9l_blk == NULL) {
        return 1;
    }
    u64 t0 = svcGetSystemTick();
    u32 w[8];
    w[0] = (u32)fmt;
    w[1] = (u32)level;
    for (int i = 0; i < n; i++) {
        w[2 + i] = va_arg(ap, u32);
    }
    int r = record(level, A9L_R_LOG, w, 2u + (unsigned)n);
    __atomic_fetch_add(&s_log_calls, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_log_sum, svcGetSystemTick() - t0, __ATOMIC_RELAXED); /* 64-bit: ldrexd on ARMv6K */
    return r;
}

int a9l_log(int level, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = a9l_vlog(level, fmt, ap);
    va_end(ap);
    return r;
}

int a9l_event(uint32_t id, uint32_t a, uint32_t bb) {
    u32 w[3] = {id, a, bb};
    return record(-1, A9L_R_EVENT, w, 3);
}

/* ---- presence ---- */

static void presence_check(A9lBlock* b) {
    inval(&b->a9_alive, 0x80u); /* 0x80..0x100: the ARM9's lines; the game never writes them */
    u32 alive = *(volatile u32*)&b->a9_alive;
    int mod = 0;
    for (unsigned i = 0; i < A9L_MAX_MODULES; i++) {
        if (*(volatile u32*)&b->module[i].id != 0u) {
            mod = 1;
        }
    }
    s_present = s_sim || (mod && s_alive_valid && alive != s_last_alive);
    s_last_alive = alive;
    s_alive_valid = 1;
}

int a9l_present(void) { return a9l_blk != NULL && s_present; }

const A9lModule* a9l_module(uint32_t id) {
    A9lBlock* b = a9l_blk;
    if (b == NULL) {
        return NULL;
    }
    for (unsigned i = 0; i < A9L_MAX_MODULES; i++) {
        if (b->module[i].id == id) {
            return &b->module[i];
        }
    }
    return NULL;
}

/* ---- frame end ---- */

void a9l_frame_end(uint32_t frame, const uint32_t* st, unsigned n) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead) {
        return;
    }
    u64 t0 = svcGetSystemTick();
    b->frame = frame;
    if (!s_present) {
        /* No ARM9 module answers: nothing is written to the ring. One clean for the liveness lines, so a module that
         * attaches finds live heartbeats. */
        store((u8*)b + OFF_LIVE, 0x40u);
    } else if (lock_try(200)) {
        u32 w[2 + A9L_STATS_STAGES];
        if (n > A9L_STATS_STAGES) {
            n = A9L_STATS_STAGES;
        }
        w[0] = frame;
        w[1] = (u32)n;
        for (unsigned i = 0; i < n; i++) {
            w[2 + i] = st[i];
        }
        emit(b, A9L_R_FRAME, w, 2u + n);
        /* A fresh tail only when the ring is a quarter full or every 32nd frame (it is read through a flush of the
         * header line, which also drops our stale copy before the head write). */
        if (s_head - s_tail_seen > s_in_size / 4u || (s_frame_no & 31u) == 0u) {
            refresh_tail(b);
        }
        publish(b); /* ring data first */
        if (s_sim) {
            b->in_ring.tail = s_head; /* the simulated ARM9 has read everything */
            s_tail_seen = s_head;
        }
        store((u8*)b + OFF_LIVE, OFF_OUTR - OFF_LIVE); /* liveness lines + in-ring header, one svc */
        lock_free();
    } else {
        __atomic_fetch_add(&s_dropped, 1u, __ATOMIC_RELAXED);
        store((u8*)b + OFF_LIVE, 0x40u); /* the heartbeats at least */
    }
    s_frame_no++;
    if (t0 - s_last_check >= (u64)SYSCLOCK_ARM11) {
        s_last_check = t0;
        presence_check(b);
    }
    u32 dt = (u32)(svcGetSystemTick() - t0);
    __atomic_fetch_add(&s_frame_sum, (u64)dt, __ATOMIC_RELAXED);
    if (dt > s_frame_max) {
        s_frame_max = dt;
    }
    s_frames++;
}

void a9l_sim_arm9(int on) {
    s_sim = on != 0;
    if (s_sim) {
        s_present = 1;
    }
}

/* ---- flags, requests, out-ring ---- */

void a9l_set_flags(uint32_t set, uint32_t clear) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead) {
        return;
    }
    u32 f = __atomic_load_n(&b->flags, __ATOMIC_RELAXED);
    __atomic_store_n(&b->flags, (f | set) & ~clear, __ATOMIC_RELAXED);
    store(&b->flags, 4);
}

void a9l_pause(int on) { a9l_set_flags(on ? A9L_F_PAUSED : 0u, on ? 0u : A9L_F_PAUSED); }

uint32_t a9l_request(uint32_t op, uint32_t arg0, uint32_t arg1) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead || !lock_try(0)) {
        return 0;
    }
    uint32_t r = 0;
    flush(&b->req_seq, LINE);
    if (s_req_seq == 0u || *(volatile u32*)&b->ack_seq == s_req_seq) {
        b->req_op = op;
        b->req_arg[0] = arg0;
        b->req_arg[1] = arg1;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        s_req_seq++;
        if (s_req_seq == 0u) {
            s_req_seq = 1u;
        }
        b->req_seq = s_req_seq; /* last */
        store(&b->req_seq, LINE);
        r = s_req_seq;
    }
    lock_free();
    return r;
}

int a9l_request_done(uint32_t seq, uint32_t* result) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || seq == 0u) {
        return 0;
    }
    flush(&b->req_seq, LINE);
    if (*(volatile u32*)&b->ack_seq != seq) {
        return 0;
    }
    if (result != NULL) {
        *result = *(volatile u32*)&b->ack_result;
    }
    return 1;
}

int a9l_poll_out(A9lOutCb cb, void* user) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead) {
        return 0;
    }
    flush(&b->out_ring, LINE);
    u32 head = *(volatile u32*)&b->out_ring.head;
    u32 tail = s_out_tail, mask = s_out_size - 1u;
    if (head == tail) {
        return 0;
    }
    if (head - tail > s_out_size) { /* not possible for a sane writer: resync */
        s_out_tail = head;
        return 0;
    }
    u32 o0 = tail & mask, len = head - tail;
    if (o0 + len > s_out_size) {
        inval(s_out + o0, s_out_size - o0);
        inval(s_out, len - (s_out_size - o0));
    } else {
        inval(s_out + o0, len);
    }
    int count = 0;
    while (tail != head) {
        u32 o = tail & mask;
        const A9lRecHdr* h = (const A9lRecHdr*)(s_out + o);
        u32 sz = h->size;
        if (sz < 8u || (sz & 3u) != 0u || sz > s_out_size - o || sz > head - tail) {
            tail = head; /* corrupt: skip to the writer */
            break;
        }
        if (h->type != A9L_R_PAD && cb != NULL) {
            cb(h->type, h->tick, h + 1, sz - 8u, user);
            count++;
        }
        tail += sz;
    }
    s_out_tail = tail;
    flush(&b->out_ring, LINE); /* drop our copy so the tail store below does not write back a stale head */
    b->out_ring.tail = tail;
    store(&b->out_ring, LINE);
    return count;
}

/* ---- guard table ---- */

static void guard_publish(A9lBlock* b, u32 from, u32 to) {
    if (to > from) {
        store(&s_guard[from], (to - from) * (u32)sizeof(GuardEntry));
    }
    b->guard_count = s_guard_n;
    b->guard_seq = ++s_guard_seq;
    store(&b->guard_phys, LINE);
}

int a9l_guard_add(const volatile uint32_t* word, uint32_t expected) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead) {
        return -1;
    }
    u32 phys = osConvertVirtToPhys((const void*)word);
    if (phys == 0u || !lock_try(200)) {
        return -1;
    }
    int r = -1;
    if (s_guard_n < s_guard_slots) {
        s_guard[s_guard_n].phys = phys;
        s_guard[s_guard_n].expected = expected;
        s_guard_n++;
        guard_publish(b, s_guard_n - 1u, s_guard_n);
        r = 0;
    }
    lock_free();
    return r;
}

int a9l_guard_remove(const volatile uint32_t* word) {
    A9lBlock* b = a9l_blk;
    if (b == NULL || s_dead) {
        return -1;
    }
    u32 phys = osConvertVirtToPhys((const void*)word);
    if (phys == 0u || !lock_try(200)) {
        return -1;
    }
    int r = -1;
    for (u32 i = 0; i < s_guard_n; i++) {
        if (s_guard[i].phys == phys) {
            s_guard[i] = s_guard[s_guard_n - 1u];
            s_guard_n--;
            guard_publish(b, i, i + 1u);
            r = 0;
            break;
        }
    }
    lock_free();
    return r;
}

void* a9l_crash_area(uint32_t* bytes) {
    if (bytes != NULL) {
        *bytes = s_crash_size;
    }
    return a9l_blk != NULL ? s_crash : NULL;
}

void a9l_crash_flush(uint32_t len) {
    if (a9l_blk != NULL && len != 0u) {
        store(s_crash, len > s_crash_size ? s_crash_size : len);
    }
}

/* ---- exit ---- */

void a9l_exit(void) {
    A9lBlock* b = a9l_blk;
    if (b == NULL) {
        return;
    }
    s_dead = 1;
    for (int i = 0; i < 8; i++) {
        b->magic[i] = 0u; /* first: the ARM9 stops watching */
    }
    store(b, LINE); /* one svc, no wait */
    a9l_blk = NULL;
    s_present = 0;
}

void a9l_stats(A9lStatsClient* o) {
    memset(o, 0, sizeof(*o));
    o->records = s_records;
    o->dropped = s_dropped;
    o->bytes = s_bytes;
    o->frames = s_frames;
    o->frame_ticks_sum = s_frame_sum;
    o->frame_ticks_max = s_frame_max;
    o->log_calls = s_log_calls;
    o->log_ticks_sum = s_log_sum;
    o->present = (uint32_t)s_present;
}
