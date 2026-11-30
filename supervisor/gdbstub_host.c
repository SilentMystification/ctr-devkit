/* ctr-devkit supervisor: host build of gdbstub.c with a mock target, for the PC tests
 * (devupdate/test_ctrdk_dbg.py). Not part of any console build.
 *
 *   gdbstub_host serve CODE.bin CODE_BASE LEAF_BP MIDDLE_RET TOP_RET DATA_ADDR
 *       speaks RSP on stdin/stdout (gdb: target remote | gdbstub_host serve ...). Two threads:
 *       0x21 stopped at LEAF_BP inside leaf() called by middle() called by top() (the frames as
 *       the test program's CFI describes them), 0x22 at the entry of middle() called by top().
 *       resume: a debug string, then thread 0x21 runs to the next breakpoint instruction within 16
 *       bytes (else it stops with SIGINT where it is); the word at DATA_ADDR counts the resumes.
 *   gdbstub_host nextpc CPSR PC INSN [R13 WORD]   prints gdbstub_next_pcs (memory: WORD everywhere)
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gdbstub.h"

typedef struct {
    uint32_t base;
    uint32_t size;
    uint8_t* data;
} Region;

static Region s_mem[3]; /* code, data, stack */
static GdbRegs s_th[2];
static const uint32_t s_tid[2] = {0x21, 0x22};
static uint32_t s_data_addr, s_last_stop_pc;
static int s_pending; /* 0 none, 1 output then stop, 2 stop */
static bool s_detached;

static Region* region(uint32_t a) {
    for (int i = 0; i < 3; i++) {
        if (s_mem[i].data && a >= s_mem[i].base && a < s_mem[i].base + s_mem[i].size) {
            return &s_mem[i];
        }
    }
    return NULL;
}

static int m_read(void* u, uint32_t a, void* out, uint32_t n) {
    (void)u;
    uint32_t i = 0;
    for (; i < n; i++) {
        Region* r = region(a + i);
        if (r == NULL) {
            break;
        }
        ((uint8_t*)out)[i] = r->data[a + i - r->base];
    }
    return i == 0 && n > 0 ? -1 : (int)i;
}

static int m_write(void* u, uint32_t a, const void* in, uint32_t n) {
    (void)u;
    for (uint32_t i = 0; i < n; i++) {
        Region* r = region(a + i);
        if (r == NULL) {
            return -1;
        }
        r->data[a + i - r->base] = ((const uint8_t*)in)[i];
    }
    return 0;
}

static int idx(uint32_t tid) { return tid == s_tid[0] ? 0 : tid == s_tid[1] ? 1 : -1; }

static int m_get(void* u, uint32_t tid, GdbRegs* out) {
    (void)u;
    int i = idx(tid);
    if (i < 0) {
        return -1;
    }
    *out = s_th[i];
    return 0;
}

static int m_set(void* u, uint32_t tid, const GdbRegs* in) {
    (void)u;
    int i = idx(tid);
    if (i < 0) {
        return -1;
    }
    s_th[i] = *in;
    return 0;
}

static int m_threads(void* u, uint32_t* ids, int max) {
    (void)u;
    int n = 0;
    for (; n < 2 && n < max; n++) {
        ids[n] = s_tid[n];
    }
    return n;
}

static void m_info(void* u, uint32_t tid, char* out, size_t n) {
    (void)u;
    snprintf(out, n, "prio 0x%x core %d", tid == 0x21 ? 0x30 : 0x18, tid == 0x21 ? 0 : 1);
}

static int m_resume(void* u) {
    (void)u;
    uint32_t c = 0;
    m_read(NULL, s_data_addr, &c, 4);
    c++;
    m_write(NULL, s_data_addr, &c, 4);
    s_pending = 1;
    return 0;
}

static int m_wait(void* u, GdbStop* st, int timeout_ms, char* text, size_t max) {
    (void)u;
    (void)timeout_ms;
    if (s_pending == 1) {
        snprintf(text, max, "mock: running\n");
        st->kind = GDB_STOP_OUTPUT;
        s_pending = 2;
        return 1;
    }
    if (s_pending != 2) {
        return 0;
    }
    s_pending = 0;
    GdbRegs* r = &s_th[0];
    uint32_t pc = r->r[15];
    uint32_t from = pc == s_last_stop_pc ? pc + 4 : pc;
    st->kind = GDB_STOP_SIGNAL;
    st->tid = s_tid[0];
    st->sig = 2;
    for (uint32_t a = from; a < pc + 20; a += 4) {
        uint32_t w = 0;
        if (m_read(NULL, a, &w, 4) == 4 && w == 0xEF0000FFu) {
            r->r[15] = a;
            st->sig = 5;
            break;
        }
    }
    s_last_stop_pc = r->r[15];
    return 1;
}

static int m_interrupt(void* u) {
    (void)u;
    s_pending = 2;
    return 0;
}

static void m_detach(void* u) {
    (void)u;
    s_detached = true;
    fprintf(stderr, "mock: detached\n");
}

static void m_kill(void* u) {
    (void)u;
    fprintf(stderr, "mock: killed\n");
}

static int io_recv(void* u, char* buf, int n, int timeout_ms) {
    (void)u;
    struct pollfd p = {0, POLLIN, 0};
    int r = poll(&p, 1, timeout_ms);
    if (r <= 0) {
        return -1;
    }
    ssize_t got = read(0, buf, (size_t)n);
    return got <= 0 ? 0 : (int)got;
}

static int io_send(void* u, const char* buf, int n) {
    (void)u;
    return fwrite(buf, 1, (size_t)n, stdout) == (size_t)n && fflush(stdout) == 0 ? 0 : -1;
}

static uint32_t mem_word(void* u, uint32_t a) {
    (void)a;
    return *(uint32_t*)u;
}

int main(int argc, char** argv) {
    if (argc >= 5 && strcmp(argv[1], "nextpc") == 0) {
        GdbRegs r;
        memset(&r, 0, sizeof(r));
        r.cpsr = (uint32_t)strtoul(argv[2], NULL, 0);
        r.r[15] = (uint32_t)strtoul(argv[3], NULL, 0);
        uint32_t insn = (uint32_t)strtoul(argv[4], NULL, 0), word = 0;
        if (argc >= 7) {
            r.r[13] = (uint32_t)strtoul(argv[5], NULL, 0);
            word = (uint32_t)strtoul(argv[6], NULL, 0);
        }
        for (int i = 0; i < 15; i++) {
            if (i != 13) {
                r.r[i] = 0x1000u * (uint32_t)(i + 1) + 1; /* rN = 0x(N+1)001: distinct, Thumb bit set */
            }
        }
        uint32_t out[2];
        int n = gdbstub_next_pcs(&r, insn, mem_word, &word, out);
        printf("%d", n);
        for (int i = 0; i < n; i++) {
            printf(" %08x", out[i]);
        }
        printf("\n");
        return 0;
    }
    if (argc != 8 || strcmp(argv[1], "serve") != 0) {
        fprintf(stderr, "usage: gdbstub_host serve CODE.bin BASE LEAF_BP MIDDLE_RET TOP_RET DATA | nextpc CPSR PC INSN\n");
        return 2;
    }
    FILE* f = fopen(argv[2], "rb");
    if (f == NULL) {
        perror(argv[2]);
        return 2;
    }
    static uint8_t code[0x10000], stack[0x1000];
    size_t n = fread(code, 1, sizeof(code), f);
    fclose(f);
    uint32_t base = (uint32_t)strtoul(argv[3], NULL, 0), leaf_bp = (uint32_t)strtoul(argv[4], NULL, 0),
             mid_ret = (uint32_t)strtoul(argv[5], NULL, 0), top_ret = (uint32_t)strtoul(argv[6], NULL, 0);
    s_data_addr = (uint32_t)strtoul(argv[7], NULL, 0);
    s_mem[0] = (Region){base, (uint32_t)(n + 0xFFF) & ~0xFFFu, code};
    if (s_data_addr < base || s_data_addr >= base + s_mem[0].size) {
        static uint8_t data[0x1000];
        s_mem[1] = (Region){s_data_addr & ~0xFFFu, sizeof(data), data};
        uint32_t v = 0x12345678;
        m_write(NULL, s_data_addr, &v, 4);
    }
    s_mem[2] = (Region){0x08000000, sizeof(stack), stack};
    /* thread 0x21: in leaf (no frame), called by middle (push {r4, lr}), called by top (push {r4, lr}) */
    uint32_t S = 0x08000800;
    uint32_t frames[] = {0x44, top_ret, 0x44, 0};
    m_write(NULL, S, frames, sizeof(frames));
    memset(s_th, 0, sizeof(s_th));
    s_th[0].r[13] = S;
    s_th[0].r[14] = mid_ret;
    s_th[0].r[15] = leaf_bp;
    s_th[0].cpsr = 0x60000010;
    s_th[0].r[0] = 1;
    s_th[0].fpscr = 0x03000000;
    /* thread 0x22: at the entry of middle, called by top */
    uint32_t S2 = 0x08000C00, f2[] = {0x55, 0};
    m_write(NULL, S2 + 8, f2, sizeof(f2));
    s_th[1].r[13] = S2 + 8;
    s_th[1].r[14] = top_ret;
    s_th[1].r[15] = mid_ret - 8; /* the push of middle */
    s_th[1].cpsr = 0x60000010;
    s_last_stop_pc = leaf_bp;
    GdbTarget t = {NULL, m_read, m_write, m_get, m_set, m_threads, m_info, m_resume, m_wait, m_interrupt, m_detach,
                   m_kill};
    GdbIo io = {NULL, io_recv, io_send};
    GdbStop first = {GDB_STOP_SIGNAL, 5, 0x21, 0, 0};
    int r = gdbstub_serve(&io, &t, &first);
    fprintf(stderr, "mock: serve returned %d detached %d\n", r, s_detached);
    return 0;
}
