/* ctr-devkit supervisor: the debugger (docs/CTR_DEVKIT_PLAN.md "Debugger").
 *
 * The supervisor debugs the game itself with the kernel's debug SVCs; Rosalina's debugger and its
 * menu are not used. Two Luma3DS facts make that possible (Luma3DS source, see the plan's D-facts):
 *   - the kernel extension dispatches every SVC without the caller's SVC mask (k11_extension
 *     svcHandler.s; F6), and
 *   - Luma3DS patches svcDebugActiveProcess so any process may debug any process (arm9
 *     patches.c patchKernel11, "Patch DebugActiveProcess": tst r1,#1 -> movs r1,#1).
 *
 * Pieces:
 *   sv_dbg_snapshot   attach, every thread's registers and the top of its stack as text lines,
 *                     detach (the game goes on). For hangs: svcGetThreadContext (0x3B) is a stub in
 *                     the kernel (f8c007f4), so the app's own watchdog has no PCs; this has them.
 *   sv_dbg_gdb        the GDB remote protocol (gdbstub.c) on the PC's socket, attached to the
 *                     running game or to a game launched suspended at its first instruction.
 * Only one debugger per process: when Rosalina's debugger is attached, svcDebugActiveProcess fails
 * and the commands say so.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <3ds.h>

#include "ctrdk/supervisor.h"
#include "gdbstub.h"
#include "policy.h"
#include "sv_internal.h"

#define MAX_THREADS 64
#define EVENT_WAIT_NS 500000000LL
#define MAX_DRAIN 512
#define PAGE 0x1000u

typedef struct {
    Handle dbg, proc;
    u32 pid;
    u32 tids[MAX_THREADS];
    int ntids;
    bool pending;          /* a blocking event waits for svcContinueDebugEvent: every thread is stopped */
    bool gone;
    DebugFlags flags;      /* for svcContinueDebugEvent */
    DebugEventInfo last;
} Dbg;

static Dbg s_dbg;

static void add_tid(Dbg* d, u32 tid) {
    for (int i = 0; i < d->ntids; i++) {
        if (d->tids[i] == tid) {
            return;
        }
    }
    if (d->ntids < MAX_THREADS) {
        d->tids[d->ntids++] = tid;
    }
}

static void del_tid(Dbg* d, u32 tid) {
    for (int i = 0; i < d->ntids; i++) {
        if (d->tids[i] == tid) {
            d->tids[i] = d->tids[--d->ntids];
            return;
        }
    }
}

/* The next event within the wait: 1 got (in d->last), 0 none, -1 the debug object is gone. */
static int next_event(Dbg* d, s64 wait_ns) {
    Result r = svcWaitSynchronization(d->dbg, wait_ns);
    if (r == (Result)0x09401BFE) {
        return 0; /* timeout */
    }
    if (R_FAILED(r)) {
        return -1;
    }
    r = svcGetProcessDebugEvent(&d->last, d->dbg);
    if (R_FAILED(r)) {
        return 0;
    }
    if (d->last.type == DBGEVENT_ATTACH_THREAD) {
        add_tid(d, d->last.thread_id);
    } else if (d->last.type == DBGEVENT_EXIT_THREAD) {
        del_tid(d, d->last.thread_id);
    } else if (d->last.type == DBGEVENT_EXIT_PROCESS) {
        d->gone = true;
    }
    return 1;
}

static void cont(Dbg* d) {
    if (d->last.flags & 1) {
        svcContinueDebugEvent(d->dbg, d->flags);
    }
    d->pending = false;
}

/* Every thread from the kernel's list too (a thread made before the attach whose event was missed). */
static void refresh_threads(Dbg* d) {
    if (d->proc == 0 && R_FAILED(svcOpenProcess(&d->proc, d->pid))) {
        d->proc = 0;
        return;
    }
    s32 n = 0;
    u32 ids[MAX_THREADS];
    if (R_SUCCEEDED(svcGetThreadList(&n, ids, MAX_THREADS, d->proc))) {
        for (s32 i = 0; i < n; i++) {
            add_tid(d, ids[i]);
        }
    }
}

/* Events up to the one that leaves the process stopped: the attach break (attach), or the first
 * thread of a process launched for debugging (its main thread at the entry point). */
static Result settle(Dbg* d, bool launched) {
    for (int i = 0; i < MAX_DRAIN; i++) {
        int r = next_event(d, EVENT_WAIT_NS);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            return -2; /* no stop event came */
        }
        /* Launched: attach process and the debugger break come first, then the main thread
         * (Rosalina gdb.c GDB_AttachToProcess, GDB_FLAG_ATTACHED_AT_START); stop there, so gdb
         * has a thread. Attached: the attach break, after one attach-thread event per thread. */
        bool stop = launched ? d->last.type == DBGEVENT_ATTACH_THREAD
                             : (d->last.type == DBGEVENT_EXCEPTION && d->last.exception.type == EXCEVENT_ATTACH_BREAK);
        if (stop) {
            d->pending = (d->last.flags & 1) != 0;
            return 0;
        }
        if (d->last.type == DBGEVENT_EXIT_PROCESS) {
            return -3;
        }
        cont(d);
    }
    return -4;
}

static Result dbg_attach(Dbg* d, u32 pid) {
    memset(d, 0, sizeof(*d));
    d->pid = pid;
    d->flags = (DebugFlags)(DBG_SIGNAL_FAULT_EXCEPTION_EVENTS | DBG_INHIBIT_USER_CPU_EXCEPTION_HANDLERS);
    Result r = svcDebugActiveProcess(&d->dbg, pid);
    if (R_FAILED(r)) {
        d->dbg = 0;
        return r;
    }
    r = settle(d, false);
    refresh_threads(d);
    return r;
}

/* Lets the process go: every queued event continued with no debug flags (the app's own exception
 * handlers run again), then the debug object closed. */
static void dbg_detach(Dbg* d, bool kill) {
    if (d->dbg == 0) {
        return;
    }
    d->flags = (DebugFlags)0;
    if (kill) {
        svcTerminateDebugProcess(d->dbg);
    }
    for (int pass = 0; pass < 2; pass++) {
        DebugEventInfo e;
        while (R_SUCCEEDED(svcGetProcessDebugEvent(&e, d->dbg))) {
        }
        while (R_SUCCEEDED(svcContinueDebugEvent(d->dbg, d->flags))) {
        }
    }
    svcCloseHandle(d->dbg);
    if (d->proc) {
        svcCloseHandle(d->proc);
    }
    d->dbg = d->proc = 0;
    d->pending = false;
}

/* Reads up to n bytes, page by page; returns the count read (0 at an unmapped address). */
static u32 read_mem(Dbg* d, u32 addr, void* out, u32 n) {
    u32 done = 0;
    while (done < n) {
        u32 a = addr + done, chunk = PAGE - (a & (PAGE - 1));
        if (chunk > n - done) {
            chunk = n - done;
        }
        if (R_FAILED(svcReadProcessMemory((u8*)out + done, d->dbg, a, chunk))) {
            break;
        }
        done += chunk;
    }
    return done;
}

/* ---- snapshot ---- */

typedef struct {
    SvDbgLine out;
    void* user;
    FILE* file;
} Sink;

static void emit(Sink* s, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void emit(Sink* s, const char* fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (s->out) {
        s->out(s->user, line);
    }
    if (s->file) {
        fputs(line, s->file);
        fputc('\n', s->file);
    }
}

static void thread_param(Dbg* d, u32 tid, DebugThreadParameter p, u32* out) {
    s64 unused;
    *out = 0xFFFFFFFFu;
    svcGetDebugThreadParam(&unused, out, d->dbg, tid, p);
}

static u32 s_words[256]; /* the stack words of one thread (stack_bytes at most 1 KiB) */

static void snap_threads(Dbg* d, Sink* s, u32 stack_bytes, SvDbgThread* brief, int* nbrief, int max_brief) {
    for (int i = 0; i < d->ntids; i++) {
        u32 tid = d->tids[i];
        ThreadContext c;
        Result r = svcGetDebugThreadContext(&c, d->dbg, tid, THREADCONTEXT_CONTROL_ALL);
        u32 prio, core;
        thread_param(d, tid, DBGTHREAD_PARAMETER_PRIORITY, &prio);
        thread_param(d, tid, DBGTHREAD_PARAMETER_CPU_IDEAL, &core);
        if (R_FAILED(r)) {
            emit(s, "thread tid=%lu prio=%ld core=%ld error=%08lx", (unsigned long)tid, (long)prio, (long)core,
                 (unsigned long)r);
            continue;
        }
        const CpuRegisters* g = &c.cpu_registers;
        emit(s, "thread tid=%lu prio=%ld core=%ld pc=%08lx lr=%08lx sp=%08lx cpsr=%08lx fpscr=%08lx", (unsigned long)tid,
             (long)prio, (long)core, (unsigned long)g->pc, (unsigned long)g->lr, (unsigned long)g->sp,
             (unsigned long)g->cpsr, (unsigned long)c.fpu_registers.fpscr);
        emit(s,
             "regs tid=%lu r0=%08lx r1=%08lx r2=%08lx r3=%08lx r4=%08lx r5=%08lx r6=%08lx r7=%08lx r8=%08lx r9=%08lx "
             "r10=%08lx r11=%08lx r12=%08lx",
             (unsigned long)tid, (unsigned long)g->r[0], (unsigned long)g->r[1], (unsigned long)g->r[2],
             (unsigned long)g->r[3], (unsigned long)g->r[4], (unsigned long)g->r[5], (unsigned long)g->r[6],
             (unsigned long)g->r[7], (unsigned long)g->r[8], (unsigned long)g->r[9], (unsigned long)g->r[10],
             (unsigned long)g->r[11], (unsigned long)g->r[12]);
        if (brief != NULL && *nbrief < max_brief) {
            brief[*nbrief] = (SvDbgThread){tid, g->pc, g->lr, g->sp};
            (*nbrief)++;
        }
        u32 sp = g->sp & ~3u, want = stack_bytes > sizeof(s_words) ? sizeof(s_words) : stack_bytes;
        u32 got = read_mem(d, sp, s_words, want) / 4;
        for (u32 w = 0; w < got; w += 16) {
            char line[200];
            int n = snprintf(line, sizeof(line), "stack tid=%lu addr=%08lx", (unsigned long)tid, (unsigned long)(sp + w * 4));
            for (u32 k = w; k < got && k < w + 16; k++) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %08lx", (unsigned long)s_words[k]);
            }
            emit(s, "%s", line);
        }
    }
}

static int s_snap_index = -1;

static FILE* open_snap_file(char* path, size_t n) {
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/ctrdk", 0777);
    mkdir(SV_SNAP_DIR, 0777);
    if (s_snap_index < 0) {
        s_snap_index = 0;
        for (int i = 0; i < SV_SNAP_KEEP * 4; i++) { /* continue after the newest one kept */
            char p[64];
            struct stat st;
            snprintf(p, sizeof(p), SV_SNAP_DIR "/snap_%03d.txt", i);
            if (stat(p, &st) == 0) {
                s_snap_index = i + 1;
            }
        }
    }
    int i = s_snap_index++;
    char old[64];
    snprintf(old, sizeof(old), SV_SNAP_DIR "/snap_%03d.txt", i - SV_SNAP_KEEP);
    remove(old);
    snprintf(path, n, SV_SNAP_DIR "/snap_%03d.txt", i);
    return fopen(path, "w");
}

int32_t sv_dbg_snapshot(u32 pid, const char* why, u32 stack_bytes, bool save, SvDbgLine out, void* user,
                        SvDbgThread* brief, int* nbrief, int max_brief, char* path, size_t path_n) {
    Sink s = {out, user, NULL};
    if (path != NULL && path_n > 0) {
        path[0] = '\0';
    }
    if (nbrief != NULL) {
        *nbrief = 0;
    }
    if (save) {
        char p[64];
        s.file = open_snap_file(p, sizeof(p));
        if (path != NULL && s.file != NULL) {
            snprintf(path, path_n, "%s", p);
        }
    }
    Dbg* d = &s_dbg;
    u64 t0 = svcGetSystemTick();
    Result r = dbg_attach(d, pid);
    if (R_FAILED(r)) {
        emit(&s, "snap v1 pid=%lu why=%s error=%08lx attach failed%s", (unsigned long)pid, why, (unsigned long)r,
             d->dbg == 0 ? " (another debugger attached? Rosalina's debugger takes the process)" : "");
        dbg_detach(d, false);
        if (s.file) {
            fclose(s.file);
        }
        return r;
    }
    s64 tid64 = 0;
    if (d->proc) {
        svcGetProcessInfo(&tid64, d->proc, 0x10001);
    }
    emit(&s, "snap v1 pid=%lu title=%016llx why=%s threads=%d tick=%llu", (unsigned long)pid,
         (unsigned long long)tid64, why, d->ntids, (unsigned long long)t0);
    snap_threads(d, &s, stack_bytes, brief, nbrief, max_brief);
    dbg_detach(d, false);
    unsigned ms = (unsigned)((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000u));
    emit(&s, "snap end threads=%d stopped_ms=%u", d->ntids, ms);
    if (s.file) {
        fclose(s.file);
    }
    sv_log("supervisor: snapshot pid %lu (%s): %d threads, %u ms%s%s", (unsigned long)pid, why, d->ntids, ms,
           path && path[0] ? " -> " : "", path ? path : "");
    return 0;
}

/* ---- GDB ---- */

typedef struct {
    int fd;
} SockIo;

static int t_read(void* u, uint32_t addr, void* out, uint32_t n) {
    (void)u;
    u32 got = read_mem(&s_dbg, addr, out, n);
    return got == 0 && n > 0 ? -1 : (int)got;
}

static int t_write(void* u, uint32_t addr, const void* in, uint32_t n) {
    (void)u;
    return R_SUCCEEDED(svcWriteProcessMemory(s_dbg.dbg, in, addr, n)) ? 0 : -1;
}

static int t_get(void* u, uint32_t tid, GdbRegs* o) {
    (void)u;
    ThreadContext c;
    if (R_FAILED(svcGetDebugThreadContext(&c, s_dbg.dbg, tid, THREADCONTEXT_CONTROL_ALL))) {
        return -1;
    }
    memcpy(o->r, c.cpu_registers.r, 13 * 4);
    o->r[13] = c.cpu_registers.sp;
    o->r[14] = c.cpu_registers.lr;
    o->r[15] = c.cpu_registers.pc;
    o->cpsr = c.cpu_registers.cpsr;
    memcpy(o->d, &c.fpu_registers, 16 * 8);
    o->fpscr = c.fpu_registers.fpscr;
    o->fpexc = c.fpu_registers.fpexc;
    return 0;
}

static int t_set(void* u, uint32_t tid, const GdbRegs* in) {
    (void)u;
    ThreadContext c;
    memcpy(c.cpu_registers.r, in->r, 13 * 4);
    c.cpu_registers.sp = in->r[13];
    c.cpu_registers.lr = in->r[14];
    c.cpu_registers.pc = in->r[15];
    c.cpu_registers.cpsr = in->cpsr;
    memcpy(&c.fpu_registers, in->d, 16 * 8);
    c.fpu_registers.fpscr = in->fpscr;
    c.fpu_registers.fpexc = in->fpexc;
    return R_SUCCEEDED(svcSetDebugThreadContext(s_dbg.dbg, tid, &c, THREADCONTEXT_CONTROL_ALL)) ? 0 : -1;
}

static int t_threads(void* u, uint32_t* ids, int max) {
    (void)u;
    if (s_dbg.ntids == 0) {
        refresh_threads(&s_dbg);
    }
    int n = 0;
    for (; n < s_dbg.ntids && n < max; n++) {
        ids[n] = s_dbg.tids[n];
    }
    return n;
}

static void t_info(void* u, uint32_t tid, char* out, size_t n) {
    (void)u;
    u32 prio, core;
    thread_param(&s_dbg, tid, DBGTHREAD_PARAMETER_PRIORITY, &prio);
    thread_param(&s_dbg, tid, DBGTHREAD_PARAMETER_CPU_IDEAL, &core);
    snprintf(out, n, "prio 0x%lx core %ld", (unsigned long)prio, (long)core);
}

static int t_resume(void* u) {
    (void)u;
    if (s_dbg.pending) {
        cont(&s_dbg);
    }
    return 0;
}

static int sig_of(const ExceptionEvent* e) {
    switch (e->type) {
    case EXCEVENT_UNDEFINED_INSTRUCTION: return 4;  /* SIGILL */
    case EXCEVENT_PREFETCH_ABORT:
    case EXCEVENT_DATA_ABORT: return 11;           /* SIGSEGV */
    case EXCEVENT_UNALIGNED_DATA_ACCESS: return 7;  /* SIGBUS */
    case EXCEVENT_UNDEFINED_SYSCALL: return 31;     /* SIGSYS */
    case EXCEVENT_USER_BREAK: return 6;             /* SIGABRT: svcBreak */
    case EXCEVENT_DEBUGGER_BREAK: return 2;         /* SIGINT */
    default: return 5;                              /* SIGTRAP: stop points, attach */
    }
}

static int t_wait(void* u, GdbStop* st, int timeout_ms, char* text, size_t max) {
    (void)u;
    Dbg* d = &s_dbg;
    if (d->gone) {
        return -1;
    }
    for (;;) {
        int r = next_event(d, (s64)timeout_ms * 1000000LL);
        if (r <= 0) {
            return r;
        }
        DebugEventInfo* e = &d->last;
        switch (e->type) {
        case DBGEVENT_EXIT_PROCESS:
            st->kind = GDB_STOP_EXITED;
            st->code = e->exit_process.reason;
            return 1;
        case DBGEVENT_OUTPUT_STRING:
            if (e->output_string.string_addr < 0xFFFFFFFEu && e->output_string.string_size > 0) {
                u32 n = e->output_string.string_size < max - 1 ? e->output_string.string_size : (u32)max - 1;
                n = read_mem(d, e->output_string.string_addr, text, n);
                text[n] = '\0';
                cont(d);
                st->kind = GDB_STOP_OUTPUT;
                return 1;
            }
            cont(d);
            continue;
        case DBGEVENT_EXCEPTION: {
            ExceptionEvent* x = &e->exception;
            u32 tid = e->thread_id;
            if (x->type == EXCEVENT_DEBUGGER_BREAK) {
                tid = 0;
                for (int i = 0; i < 4 && tid == 0; i++) {
                    if (x->debugger_break.thread_ids[i] > 0) {
                        tid = (u32)x->debugger_break.thread_ids[i];
                    }
                }
                if (tid == 0 && d->ntids > 0) {
                    tid = d->tids[0];
                }
            } else if (x->type == EXCEVENT_UNDEFINED_INSTRUCTION) {
                /* the kernel's Thumb pc is 2 short (Rosalina debug.c, "kernel bugfix for thumb mode") */
                ThreadContext c;
                if (R_SUCCEEDED(svcGetDebugThreadContext(&c, d->dbg, tid, THREADCONTEXT_CONTROL_CPU_SPRS)) &&
                    (c.cpu_registers.cpsr & 0x20)) {
                    c.cpu_registers.pc += 2;
                    svcSetDebugThreadContext(d->dbg, tid, &c, THREADCONTEXT_CONTROL_CPU_SPRS);
                }
            }
            d->pending = (e->flags & 1) != 0;
            st->kind = GDB_STOP_SIGNAL;
            st->sig = sig_of(x);
            st->tid = tid;
            st->addr = x->type == EXCEVENT_DATA_ABORT ? x->fault.fault_information : 0;
            return 1;
        }
        default:
            cont(d); /* attach/exit thread, DLL, schedule, syscall, map: not stops */
            continue;
        }
    }
}

static int t_interrupt(void* u) {
    (void)u;
    return R_SUCCEEDED(svcBreakDebugProcess(s_dbg.dbg)) ? 0 : -1;
}

static void t_detach(void* u) {
    (void)u;
    dbg_detach(&s_dbg, false);
}

static void t_kill(void* u) {
    (void)u;
    dbg_detach(&s_dbg, true);
}

static int io_recv(void* u, char* buf, int n, int timeout_ms) {
    SockIo* io = u;
    struct pollfd p = {io->fd, POLLIN, 0};
    int r = poll(&p, 1, timeout_ms);
    if (r < 0) {
        return 0;
    }
    if (r == 0) {
        return -1;
    }
    int got = recv(io->fd, buf, (size_t)n, 0);
    return got <= 0 ? 0 : got;
}

static int io_send(void* u, const char* buf, int n) {
    SockIo* io = u;
    while (n > 0) {
        int w = send(io->fd, buf, (size_t)n, 0);
        if (w <= 0) {
            return -1;
        }
        buf += w;
        n -= w;
    }
    return 0;
}

/* pm:dbg 0x101 (Luma3DS pm pmdbg.c): the next application PM launches is queued for a debugger. */
static Result debug_next_app(bool on) {
    Handle h = 0;
    Result r = srvGetServiceHandle(&h, "pm:dbg");
    if (R_FAILED(r)) {
        return r;
    }
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(0x101, 1, 0);
    c[1] = on ? 1 : 0;
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) {
        r = (Result)c[1];
    }
    svcCloseHandle(h);
    return r;
}

/* pm:dbg 3: runs the queued application and returns a debug handle to it. */
static Result run_queued(Handle* out) {
    Handle h = 0;
    Result r = srvGetServiceHandle(&h, "pm:dbg");
    if (R_FAILED(r)) {
        return r;
    }
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(3, 0, 0);
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) {
        r = (Result)c[1];
        *out = c[3];
    }
    svcCloseHandle(h);
    return r;
}

Result sv_dbg_launch_attach(const SvConfig* cfg, uint64_t tid, const char* switches, char* report, size_t n) {
    Dbg* d = &s_dbg;
    memset(d, 0, sizeof(*d));
    d->flags = (DebugFlags)(DBG_SIGNAL_FAULT_EXCEPTION_EVENTS | DBG_INHIBIT_USER_CPU_EXCEPTION_HANDLERS);
    Result r = debug_next_app(true);
    if (R_FAILED(r)) {
        snprintf(report, n, "debug launch: pm:dbg DebugNextApplicationByForce failed %08lx (session busy?)",
                 (unsigned long)r);
        return r;
    }
    char rep[200];
    r = sv_launch(cfg, tid, switches, rep, sizeof(rep)); /* NS launches it; PM queues it for us */
    if (R_FAILED(r)) {
        debug_next_app(false);
        snprintf(report, n, "debug launch: %s", rep);
        return r;
    }
    Handle h = 0;
    r = run_queued(&h);
    if (R_FAILED(r) || h == 0) {
        debug_next_app(false);
        snprintf(report, n, "debug launch: RunQueuedProcess %08lx (%s)", (unsigned long)r, rep);
        return R_FAILED(r) ? r : -1;
    }
    d->dbg = h;
    r = settle(d, true);
    u32 pid = 0;
    sv_game_state(tid, &pid);
    d->pid = pid;
    refresh_threads(d);
    snprintf(report, n, "debug launch: %s; pid=%lu threads=%d settle=%ld", rep, (unsigned long)pid, d->ntids, (long)r);
    return r;
}

Result sv_dbg_attach_pid(u32 pid) { return dbg_attach(&s_dbg, pid); }

void sv_dbg_detach_all(void) { dbg_detach(&s_dbg, false); }

int sv_dbg_gdb_serve(int fd) {
    static const GdbTarget t = {NULL, t_read, t_write, t_get, t_set, t_threads, t_info, t_resume, t_wait, t_interrupt,
                                t_detach, t_kill};
    SockIo io = {fd};
    GdbIo gio = {&io, io_recv, io_send};
    GdbStop first = {GDB_STOP_SIGNAL, 5, s_dbg.last.thread_id, 0, 0};
    if (s_dbg.last.type != DBGEVENT_ATTACH_THREAD) {
        first.tid = s_dbg.ntids > 0 ? s_dbg.tids[0] : 0;
    }
    int r = gdbstub_serve(&gio, &t, &first);
    dbg_detach(&s_dbg, false); /* in every case: never leave the game stopped */
    return r;
}
