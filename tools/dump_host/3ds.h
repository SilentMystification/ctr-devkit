/* Host stand-in for the libctru <3ds.h> surface that dump/dump.c uses (the writer test, tools/test_dump_parts.py).
 * Only the types and the prototypes of this test; the functions are in stub.c. Not the devkit header.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_HOST_3DS_H
#define CTRDK_HOST_3DS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;
typedef int32_t Result;

#define R_FAILED(res) ((res) < 0)

#define CUR_PROCESS_HANDLE 0xFFFF8001u
#define MEMPERM_READ 0x1u
#define MEMSTATE_FREE 0x0u

typedef enum { MEMREGION_ALL = 0, MEMREGION_APPLICATION = 1, MEMREGION_SYSTEM = 2, MEMREGION_BASE = 3 } MemRegion;

typedef struct {
    u32 base_addr;
    u32 size;
    u32 perm;
    u32 state;
} MemInfo;

typedef struct {
    u32 flags;
} PageInfo;

typedef struct {
    u32 data[4];
} gxCmdEntry_s;

typedef struct {
    u32 numEntries;
    u32 maxEntries;
    u16 curEntry;
    u16 lastEntry;
    gxCmdEntry_s* entries;
} gxCmdQueue_s;

typedef void* Thread;
typedef void (*ThreadFunc)(void*);
typedef enum { RESET_ONESHOT = 0, RESET_STICKY = 1 } ResetType;
typedef struct {
    int signalled;
    int reset;
    _Alignas(8) unsigned char impl[128]; /* the host mutex and condition variable (stub.c) */
} LightEvent;

Result svcQueryMemory(MemInfo* mi, PageInfo* pi, u32 addr);
u64 svcGetSystemTick(void);
Result svcGetProcessInfo(s64* out, u32 handle, u32 type);
Result svcGetSystemInfo(s64* out, u32 type, s32 param);
u32 osGetMemRegionUsed(MemRegion region);
u32 osGetMemRegionSize(MemRegion region);
u32 osConvertVirtToPhys(const void* virt);
u32 linearSpaceFree(void);

Result GX_RequestDma(u32* src, u32* dst, u32 size);
void gxCmdQueueRun(gxCmdQueue_s* queue);
bool gxCmdQueueWait(gxCmdQueue_s* queue, s64 timeout_ns);
Result GSPGPU_ReadHWRegs(u32 reg_offset, u32* data, u8 size);
Result GSPGPU_FlushDataCache(const void* adr, u32 size);
Result GSPGPU_InvalidateDataCache(const void* adr, u32 size);

Thread threadCreate(ThreadFunc entrypoint, void* arg, size_t stack_size, s32 prio, s32 affinity, bool detached);
void LightEvent_Init(LightEvent* event, ResetType reset_type);
void LightEvent_Signal(LightEvent* event);
int LightEvent_WaitTimeout(LightEvent* event, s64 timeout_ns);

/* host test hooks (stub.c): the last offset given to GSPGPU_ReadHWRegs */
u32 stub_gsp_last_offset(void);

#endif
