/* ctr-devkit supervisor: a small GDB remote serial protocol stub over an abstract target.
 *
 * Plain C, no libctru: the system module drives it with the kernel's debug SVCs (dbg.c), and the
 * host self-test (gdbstub_host.c) drives the same file with a mock target, so arm-none-eabi-gdb is
 * tested against it on the PC. docs/CTR_DEVKIT_PLAN.md "Debugger".
 *
 * Packets: ? g G p P m M qSupported qXfer:features:read qAttached qC qfThreadInfo qsThreadInfo
 * qThreadExtraInfo qSymbol qOffsets(empty) H T c C s S vCont? vCont;c/s Z0 z0 D k and ^C.
 * The register layout is Luma3DS Rosalina's (sysmodules/rosalina/source/gdb/xml/target.xml): r0-r15,
 * cpsr (gdb number 25), d0-d15 (26-41), fpscr (42), fpexc (43); 'g' is those 204 bytes in order.
 * Software breakpoints are "svc 0xFF" (ARM 0xEF0000FF, Thumb 0xDFFF) as in Rosalina: on a debugged
 * process the Luma3DS kernel reports them as stop points. The kernel has no single step, so 's'
 * is done here with temporary breakpoints at the next instruction(s) (gdbstub_next_pcs).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_GDBSTUB_H
#define CTRDK_GDBSTUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct __attribute__((packed)) {
    uint32_t r[16]; /* r0-r12, sp, lr, pc */
    uint32_t cpsr;
    uint64_t d[16];
    uint32_t fpscr, fpexc;
} GdbRegs; /* 204 bytes: the 'g' packet */

enum {
    GDB_STOP_SIGNAL = 0, /* stopped: sig, tid (swbreak when at one of the stub's breakpoints) */
    GDB_STOP_EXITED = 1, /* the process ended: code */
    GDB_STOP_OUTPUT = 2, /* a debug string (text), the process goes on */
};

typedef struct {
    int kind;
    int sig;        /* 5 SIGTRAP, 2 SIGINT, 4 SIGILL, 11 SIGSEGV, 7 SIGBUS, 31 SIGSYS, 0 none */
    uint32_t tid;
    int code;       /* exit code / reason */
    uint32_t addr;  /* the fault address (data abort), 0 */
} GdbStop;

typedef struct {
    void* user;
    /* Returns the bytes read (0..n; fewer at an unmapped page), or -1. */
    int (*read_mem)(void* user, uint32_t addr, void* out, uint32_t n);
    /* 0 or -1. Code writes must reach the instruction cache (the kernel's svcWriteProcessMemory does). */
    int (*write_mem)(void* user, uint32_t addr, const void* in, uint32_t n);
    int (*get_regs)(void* user, uint32_t tid, GdbRegs* out);
    int (*set_regs)(void* user, uint32_t tid, const GdbRegs* in);
    /* Up to max thread IDs; returns the count. */
    int (*threads)(void* user, uint32_t* ids, int max);
    /* One line about the thread for "info threads" (priority, core), "" when none. */
    void (*thread_info)(void* user, uint32_t tid, char* out, size_t n);
    /* Lets every thread run. 0 or -1. */
    int (*resume)(void* user);
    /* After resume: 1 an event (filled), 0 nothing within timeout_ms, -1 the target is gone.
     * text gets a debug string (GDB_STOP_OUTPUT). */
    int (*wait)(void* user, GdbStop* out, int timeout_ms, char* text, size_t textmax);
    /* Stops every thread; the stop is then reported by wait. */
    int (*interrupt)(void* user);
    /* Detach (the process goes on) or end it. */
    void (*detach)(void* user);
    void (*kill)(void* user);
} GdbTarget;

typedef struct {
    void* user;
    /* Up to n bytes: >0 got, 0 the connection ended, -1 nothing within timeout_ms. */
    int (*recv)(void* user, char* buf, int n, int timeout_ms);
    /* 0 or -1. */
    int (*send)(void* user, const char* buf, int n);
} GdbIo;

/* Serves one gdb connection until it detaches, kills, or goes away. first: the stop the target is
 * in (attach or launch). Breakpoints left by gdb are removed before the return. Returns 0 after
 * D or k, 1 when the connection ended, -1 when the target went away. */
int gdbstub_serve(const GdbIo* io, const GdbTarget* t, const GdbStop* first);

/* The possible next instruction addresses after the one at pc (ARM or Thumb by regs->cpsr bit 5,
 * insn its bytes, 4 for ARM, 2 or 4 for Thumb as read). Returns how many (0: cannot tell). For 's'
 * and for the step over a breakpoint. Exposed for the host self-test. */
int gdbstub_next_pcs(const GdbRegs* regs, uint32_t insn, uint32_t (*read32)(void* user, uint32_t addr), void* user,
                     uint32_t out[2]);

/* "rsp checksum": the two-digit hex sum of a payload (for the host test). */
uint8_t gdbstub_checksum(const char* p, size_t n);

#endif
