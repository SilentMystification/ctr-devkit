/* Host test of arm9link.c: the C test plays the ARM9 (module id, alive counter, ring consumer) and writes
 *   ring.bin      every record the client published, in order
 *   expected.txt  what each log call should decode to ("L text")
 *   strings.txt   "address-hex<TAB>string" for every format (the Python test builds an ELF from it)
 * Run by test_a9l_host.py. */
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "ctrdk/arm9link.h"

u64 host_tick;
unsigned host_store_calls, host_flush_calls, host_inval_calls;

static FILE* g_exp;
static FILE* g_ring;
static FILE* g_str;
static u32 g_consumed;
static unsigned g_dropped_logs;

#define LOGX(level, fmt, ...)                                                                                       \
    do {                                                                                                            \
        fprintf(g_str, "%08x\t%s\n", (u32)(uintptr_t)(fmt), fmt);                                                    \
        int r_ = a9l_log(level, fmt, ##__VA_ARGS__);                                                                 \
        if (r_ == 0) {                                                                                              \
            fprintf(g_exp, "%d " fmt "\n", level, ##__VA_ARGS__);                                                    \
        } else if (r_ == 1) {                                                                                       \
            g_dropped_logs++;                                                                                       \
        }                                                                                                           \
    } while (0)

/* The ARM9 side: copy [consumed, head) out of the ring, then publish tail (it keeps its own private copy). */
static void arm9_consume(void) {
    A9lBlock* b = a9l_blk;
    u32 head = b->in_ring.head, size = b->in_ring.size;
    const u8* ring = (const u8*)b + 4096;
    while (g_consumed != head) {
        u32 o = g_consumed & (size - 1);
        fwrite(ring + o, 1, ((const A9lRecHdr*)(ring + o))->size, g_ring);
        g_consumed += ((const A9lRecHdr*)(ring + o))->size;
    }
    b->in_ring.tail = g_consumed;
}

int main(int argc, char** argv) {
    const char* dir = argc > 1 ? argv[1] : ".";
    char path[512];
    snprintf(path, sizeof path, "%s/ring.bin", dir);
    g_ring = fopen(path, "wb");
    snprintf(path, sizeof path, "%s/expected.txt", dir);
    g_exp = fopen(path, "w");
    snprintf(path, sizeof path, "%s/strings.txt", dir);
    g_str = fopen(path, "w");

    A9lConfig cfg = A9L_CONFIG_DEFAULT;
    cfg.in_ring_bytes = 4096; /* small: forces the wrap and the PAD records */
    if (a9l_init(&cfg) != 0) {
        return 2;
    }
    A9lBlock* b = a9l_blk;
    int bad = 0;
    bad += b->magic[0] != A9L_MAGIC0 || b->magic[4] != ~A9L_MAGIC0;
    bad += b->self_phys != osConvertVirtToPhys(b) || b->in_ring.phys != b->self_phys + 4096;
    bad += ((uintptr_t)b & 4095) != 0;
    /* before any ARM9 module: nothing is written */
    LOGX(2, "before present %d", 1);
    a9l_frame_end(1, NULL, 0);
    bad += b->in_ring.head != 0 || a9l_present();
    /* the string %s and a 64-bit conversion are refused */
    bad += a9l_log(2, "name %s", "x") != -1;
    bad += a9l_log(2, "big %lld", 1ll) != -1;
    bad += a9l_log(2, "float %f", 1.0) != -1;
    bad += a9l_log(2, "star %*d", 3, 4) != -1;
    bad += a9l_log(2, "seven %d %d %d %d %d %d %d", 1, 2, 3, 4, 5, 6, 7) != -1;
    bad += a9l_log(2, "six %d %d %d %d %d %d", 1, 2, 3, 4, 5, 6) == -1;
    /* the ARM9 attaches: module id, an alive counter that advances between two checks */
    b->module[0].id = A9L_MOD_DEBUG;
    for (u32 f = 2; f < 400; f++) {
        b->a9_alive++;
        host_tick += 300000000ull; /* > 1 s: every frame_end runs the presence check */
        if (f == 2) {
            a9l_frame_end(f, NULL, 0); /* first sample: baseline */
            b->a9_alive++;
            host_tick += 300000000ull;
        }
        LOGX(2, "frame %u start", f);
        LOGX(3, "pos %d %d %d", (int)f - 200, (int)(f * 7), (int)(f ^ 0xA5));
        if ((f % 7) == 0) {
            LOGX(1, "warn code %x flag %#x ch %c u %u pad[%5d][%-4d]", f * 4099, f, 'a' + (int)(f % 26), 0xFFFFFFF0u + f % 16, -(int)f, (int)f);
        }
        if ((f % 50) == 0) {
            for (int i = 0; i < 80; i++) { /* a burst: overflows the 4 KB ring before the next frame_end */
                LOGX(2, "burst %d %d", i, (int)f);
            }
        }
        a9l_event(7, f, f * 2);
        u32 st[3] = {268111u + f, 1000u, 2000u + f};
        a9l_frame_end(f, st, 3);
        arm9_consume();
        if (f == 300) {
            a9l_pause(1);
            bad += !(b->flags & A9L_F_PAUSED);
            a9l_pause(0);
            bad += (b->flags & A9L_F_PAUSED) != 0;
        }
    }
    bad += !a9l_present();
    /* heap guard table */
    static volatile u32 word[4];
    bad += a9l_guard_add(&word[0], 0x1234u) != 0 || a9l_guard_add(&word[2], 0x5678u) != 0 || b->guard_count != 2;
    u32 seq = b->guard_seq;
    bad += a9l_guard_remove(&word[0]) != 0 || b->guard_count != 1 || b->guard_seq == seq || a9l_guard_remove(&word[1]) != -1;
    /* request */
    u32 q = a9l_request(A9L_OP_STATS, 5, 6);
    bad += q == 0 || b->req_seq != q || b->req_op != A9L_OP_STATS;
    bad += a9l_request(A9L_OP_STATS, 0, 0) != 0; /* no ack yet: busy */
    u32 res = 0;
    bad += a9l_request_done(q, &res) != 0;
    b->ack_seq = q;
    b->ack_result = 42;
    bad += !a9l_request_done(q, &res) || res != 42;
    /* exit: the magic is gone */
    a9l_exit();
    bad += b->magic[0] != 0 || b->magic[7] != 0 || a9l_blk != NULL || a9l_present();
    bad += a9l_log(2, "after exit %d", 1) == 0;
    A9lStatsClient st;
    a9l_stats(&st);
    fprintf(stderr, "records %u dropped %u frames %u dropped_logs %u frame_ticks_avg %llu bad %d stores %u flushes %u\n", st.records,
            st.dropped, st.frames, g_dropped_logs, (unsigned long long)(st.frames ? st.frame_ticks_sum / st.frames : 0), bad,
            host_store_calls, host_flush_calls);
    fclose(g_ring);
    fclose(g_exp);
    fclose(g_str);
    return bad ? 1 : 0;
}
