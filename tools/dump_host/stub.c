/* Host stand-ins for the libctru calls dump/dump.c makes (tools/dump_host/3ds.h). The GPU queue calls abort: the writer test
 * fails if the writer touches a queue with unfinished entries. The GSP register read blocks forever (a stuck GPU), so the
 * hw worker thread stays in it and the caller's 3 s timeout is what the test sees.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <3ds.h>

static volatile u32 s_gsp_off;

u32 stub_gsp_last_offset(void) { return s_gsp_off; }

Result svcQueryMemory(MemInfo* mi, PageInfo* pi, u32 addr) {
    /* every address is mapped, readable, and in use: one 16 MB region from the 4 KB page of addr */
    if (pi) pi->flags = 0;
    mi->base_addr = addr & ~0xFFFu;
    mi->size = 0x1000000u;
    mi->perm = MEMPERM_READ;
    mi->state = 1;
    return 0;
}

u64 svcGetSystemTick(void) { return 12345u; }

Result svcGetProcessInfo(s64* out, u32 handle, u32 type) {
    (void)handle;
    *out = (s64)type;
    return 0;
}

Result svcGetSystemInfo(s64* out, u32 type, s32 param) {
    *out = (s64)type * 10 + param;
    return 0;
}

u32 osGetMemRegionUsed(MemRegion region) { return 100u + (u32)region; }
u32 osGetMemRegionSize(MemRegion region) { return 200u + (u32)region; }
u32 osConvertVirtToPhys(const void* virt) {
    (void)virt;
    return 0;
}
u32 linearSpaceFree(void) { return 4096u; }

/* The GPU queue: any call here is a failure of the writer (the queue has unfinished entries in this test). */
Result GX_RequestDma(u32* src, u32* dst, u32 size) {
    (void)src;
    (void)dst;
    (void)size;
    fprintf(stderr, "FAIL: GX_RequestDma called on a queue with unfinished entries\n");
    abort();
}

void gxCmdQueueRun(gxCmdQueue_s* queue) {
    (void)queue;
    fprintf(stderr, "FAIL: gxCmdQueueRun called on a queue with unfinished entries\n");
    abort();
}

bool gxCmdQueueWait(gxCmdQueue_s* queue, s64 timeout_ns) {
    (void)queue;
    (void)timeout_ns;
    fprintf(stderr, "FAIL: gxCmdQueueWait called on a queue with unfinished entries\n");
    abort();
}

Result GSPGPU_FlushDataCache(const void* adr, u32 size) {
    (void)adr;
    (void)size;
    return 0;
}

Result GSPGPU_InvalidateDataCache(const void* adr, u32 size) {
    (void)adr;
    (void)size;
    return 0;
}

/* The offsets are from 0x1EB00000 (GSPGPU_ReadHWRegs). The stuck windows are 0x400000..0x4000FF (0x1EF00000..0x1EF000FF) and
 * 0x400400..0x4005FF (0x1EF00400..0x1EF005FF). A read outside them stopped the console (build 8185): the stub aborts. The read
 * at 0x400400 never returns (a stuck GPU), so the caller's 3 s timeout is what the writer sees. */
Result GSPGPU_ReadHWRegs(u32 reg_offset, u32* data, u8 size) {
    s_gsp_off = reg_offset;
    int in_window = (reg_offset >= 0x400000u && reg_offset + size <= 0x400100u) ||
                    (reg_offset >= 0x400400u && reg_offset + size <= 0x400600u);
    if (!in_window) {
        fprintf(stderr, "FAIL: GSP read outside the stuck windows at offset %08lx size %u\n", (unsigned long)reg_offset, (unsigned)size);
        abort();
    }
    if (reg_offset == 0x400400u) for (;;) sleep(1000);
    for (u32 k = 0; k < size / 4u; k++) data[k] = 0xA5000000u | (reg_offset + 4u * k);
    return 0;
}

typedef struct {
    ThreadFunc fn;
    void* arg;
} StartArg;

static void* thread_main(void* p) {
    StartArg* sa = (StartArg*)p;
    ThreadFunc fn = sa->fn;
    void* arg = sa->arg;
    free(sa);
    fn(arg);
    return NULL;
}

Thread threadCreate(ThreadFunc entrypoint, void* arg, size_t stack_size, s32 prio, s32 affinity, bool detached) {
    (void)prio;
    (void)affinity;
    pthread_t tid;
    pthread_attr_t attr;
    StartArg* sa = (StartArg*)malloc(sizeof *sa);
    if (!sa) return NULL;
    sa->fn = entrypoint;
    sa->arg = arg;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    if (detached) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, thread_main, sa);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(sa);
        return NULL;
    }
    return (Thread)(uintptr_t)tid;
}

/* An event: a flag under a mutex and a condition variable (the libctru LightEvent semantics the writer uses). */
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
} EvImpl;

void LightEvent_Init(LightEvent* event, ResetType reset_type) {
    EvImpl* e = (EvImpl*)event->impl;
    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->c, NULL);
    event->signalled = 0;
    event->reset = reset_type == RESET_ONESHOT;
}

void LightEvent_Signal(LightEvent* event) {
    EvImpl* e = (EvImpl*)event->impl;
    pthread_mutex_lock(&e->m);
    event->signalled = 1;
    pthread_cond_broadcast(&e->c);
    pthread_mutex_unlock(&e->m);
}

int LightEvent_WaitTimeout(LightEvent* event, s64 timeout_ns) {
    EvImpl* e = (EvImpl*)event->impl;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    s64 ns = ts.tv_nsec + (timeout_ns % 1000000000LL);
    ts.tv_sec += (time_t)(timeout_ns / 1000000000LL + ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    int rc = 0;
    int got = 0;
    pthread_mutex_lock(&e->m);
    while (!event->signalled && rc == 0) rc = pthread_cond_timedwait(&e->c, &e->m, &ts);
    got = event->signalled;
    if (got && event->reset) event->signalled = 0;
    pthread_mutex_unlock(&e->m);
    return got ? 0 : -1;
}
