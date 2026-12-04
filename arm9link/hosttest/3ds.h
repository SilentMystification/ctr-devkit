/* Host shim of the few libctru calls arm9link.c uses (test only). */
#ifndef HOSTTEST_3DS_H
#define HOSTTEST_3DS_H
#include <stdint.h>
#include <stdlib.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t Result;
typedef u32 Handle;
#define CUR_PROCESS_HANDLE 0xFFFF8001u
#define SYSCLOCK_ARM11 268111856u
extern u64 host_tick;
extern unsigned host_store_calls, host_flush_calls, host_inval_calls;
static inline u64 svcGetSystemTick(void) { return host_tick += 1000; }
static inline Result svcStoreProcessDataCache(Handle h, u32 a, u32 n) { (void)h; (void)a; (void)n; host_store_calls++; return 0; }
static inline Result svcFlushProcessDataCache(Handle h, u32 a, u32 n) { (void)h; (void)a; (void)n; host_flush_calls++; return 0; }
static inline Result svcInvalidateProcessDataCache(Handle h, u32 a, u32 n) { (void)h; (void)a; (void)n; host_inval_calls++; return 0; }
static inline void* linearMemAlign(size_t n, size_t al) { return aligned_alloc(al, (n + al - 1) & ~(al - 1)); }
static inline void linearFree(void* p) { free(p); }
static inline u32 osConvertVirtToPhys(const void* p) { return 0x20000000u + ((u32)(uintptr_t)p & 0x0FFFFFFFu); }
static inline u64 osGetTime(void) { return 3900000000000ull; }
#endif
