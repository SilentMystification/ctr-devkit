/* ctr-devkit arm9link: the shared-memory protocol between an ARM11 application and ARM9 modules loaded by the
 * ctrdk-loader FIRM payload (third_party/luma-watchdog). MIT licence (this header only; the ARM9 side is GPLv3).
 * Design: docs/ARM9_COPROCESSOR_DESIGN.md sections 3, 4, 5, 7a.
 *
 * Rules:
 * - All structures live in FCRAM (application linear memory). Physical addresses only (the ARM9 has no MMU).
 * - Little endian, naturally aligned, no pointers, fixed sizes. Both sides check A9L_VERSION_MAJOR.
 * - Single writer per field. "G:" = written by the game (ARM11), "9:" = written by the ARM9.
 * - The game cleans its data cache (L1 + L2) for every range it wrote before the ARM9 may read it; the ARM9
 *   invalidates its D-cache lines for a range before it reads it and cleans its writes.
 * - Ring indexes are free-running u32 byte counts; size is a power of two; a record never wraps (padding record).
 *   Writers round every record (and so every PAD) up to 8 bytes, so a gap at the ring end is 0 or >= 8 bytes;
 *   a reader treats a gap under 8 bytes as padding (defensive).
 * - Fields that the other side writes may share a cache line with own fields: each side keeps its own written
 *   values privately and rewrites its mirror in the block; it never reads its own fields back from the block.
 * - Pure C99, no libctru types: the ARM9 build includes this file too.
 */
#ifndef CTRDK_ARM9LINK_PROTO_H
#define CTRDK_ARM9LINK_PROTO_H

#include <stdint.h>

#define A9L_VERSION_MAJOR 1u
#define A9L_VERSION_MINOR 0u

/* 128-bit magic + its bitwise NOT: a match needs all 8 words (no false hit in random data). */
#define A9L_MAGIC0 0x6B643943u /* "C9dk" */
#define A9L_MAGIC1 0x9E3779B9u
#define A9L_MAGIC2 0x7F4A7C15u
#define A9L_MAGIC3 0x2545F491u

#define A9L_BLOCK_ALIGN 4096u /* the block starts on a 4 KB page: the ARM9 scans at 4 KB steps */
#define A9L_MAX_MODULES 4u
#define A9L_HEARTBEATS 4u

/* Module ids (one control-block section each). */
enum {
    A9L_MOD_DEBUG = 1,
    A9L_MOD_PERF = 2,
};

/* Game flags (G). Debug mode off = no block at all. */
enum {
    A9L_F_HANG_DRY = 1u << 0,   /* hang detection reports only (status) */
    A9L_F_HANG_DUMP = 1u << 1,  /* hang: dump to the Luma area + MCU reboot (owner-attended, stock boot.firm) */
    A9L_F_RECORDER = 1u << 2,   /* drain the in-ring into the ARM9 history */
    A9L_F_STATS = 1u << 3,      /* frame statistics from A9L_R_FRAME records */
    A9L_F_HEAPAUDIT = 1u << 4,  /* scan the guard table */
    A9L_F_PAUSED = 1u << 5,     /* HOME / sleep / exit: heartbeats are not checked (gpuown state) */
};

/* ARM9 last action (9). */
enum {
    A9L_ACT_NONE = 0,
    A9L_ACT_HANG_SEEN = 1, /* dry: stale heartbeats seen */
    A9L_ACT_DUMPED = 2,    /* dump written to the Luma area; reboot follows */
    A9L_ACT_HEAP_BAD = 3,  /* a guard word changed: see status.heap_bad_* */
};

typedef struct {
    uint32_t phys; /* G: physical address of the ring data */
    uint32_t size; /* G: bytes, power of two, >= 4096 */
    uint32_t head; /* writer's free-running byte index */
    uint32_t tail; /* reader's free-running byte index */
    uint32_t dropped; /* writer: records lost because the ring was full */
    uint32_t pad[3];
} A9lRing; /* 32 bytes */

typedef struct {
    uint32_t id;      /* A9L_MOD_* (9 writes it when the module attaches; 0 = free slot) */
    uint32_t version; /* 9: module version */
    uint32_t alive;   /* 9: incremented by the module's idle work */
    uint32_t status;  /* 9: module-defined */
} A9lModule; /* 16 bytes */

typedef struct {
    /* 0x000 identity */
    uint32_t magic[8];          /* G: MAGIC0..3, then ~MAGIC0..3. Zeroed by the game's exit (E8) first. */
    uint32_t version;           /* G: (MAJOR << 16) | MINOR */
    uint32_t block_size;        /* G: bytes of this block (sizeof) */
    uint32_t self_phys;         /* G: physical address of this block; the ARM9 checks it == where it found it */
    uint32_t generation;        /* G: random per process start: a new game start = new generation */
    uint32_t flags;             /* G: A9L_F_* */
    uint32_t hang_limit_ms;     /* G: stale time before a hang counts (default 3000) */
    uint32_t pad0[2];
    /* 0x040 liveness (G) */
    uint32_t heartbeat[A9L_HEARTBEATS]; /* per thread role: 0 main, 1 render, 2 decode, 3 audio; 0 = role unused */
    uint32_t stage[A9L_HEARTBEATS];     /* last frame stage id per role (game-defined) */
    uint32_t frame;                     /* frame counter */
    uint32_t pad1[7];
    /* 0x080 ARM9 status (9) */
    uint32_t a9_alive;          /* incremented every tick the block is attached */
    uint32_t a9_version;        /* loader version */
    uint32_t a9_ticks_per_ms;   /* ARM9 timer rate as measured */
    uint32_t a9_idle_us;        /* idle work time used in the last second */
    uint32_t a9_action;         /* A9L_ACT_* */
    uint32_t a9_history_fill;   /* bytes in the ARM9 history */
    uint32_t heap_bad_index;    /* guard-table index of the first bad guard */
    uint32_t heap_bad_value;
    uint32_t pad2[8];
    /* 0x0C0 modules (9) */
    A9lModule module[A9L_MAX_MODULES];
    /* 0x100 rings */
    A9lRing in_ring;  /* game -> ARM9: records (A9lRecHdr + payload) */
    A9lRing out_ring; /* ARM9 -> game: history copies, statistics reports */
    /* 0x140 requests (G writes req_seq last; 9 answers with ack_seq = req_seq) */
    uint32_t req_seq;
    uint32_t req_op;            /* A9L_OP_* */
    uint32_t req_arg[2];
    uint32_t ack_seq;           /* 9 */
    uint32_t ack_result;        /* 9 */
    uint32_t pad3[2];
    /* 0x160 heap guard table (G): pairs of (phys address of a guard word, expected value) */
    uint32_t guard_phys;        /* physical address of the table */
    uint32_t guard_count;       /* entries in use */
    uint32_t guard_seq;         /* G increments after each table change (the ARM9 rescans from 0) */
    uint32_t pad4[5];
    /* 0x180 crash ring (G): the game's own last-words area, copied into a hang dump as is */
    uint32_t crash_phys;
    uint32_t crash_size;
    uint32_t pad5[30];
} A9lBlock; /* 0x200 bytes */

/* Requests (game -> ARM9). */
enum {
    A9L_OP_NONE = 0,
    A9L_OP_HISTORY = 1, /* copy the last arg[0] bytes of history into the out-ring */
    A9L_OP_STATS = 2,   /* write a statistics report (A9L_R_STATS) into the out-ring, then reset the window */
    A9L_OP_TEST_HANG = 3, /* dry test: report as if heartbeats were stale (never dumps) */
};

/* Records (both rings). 8-byte header, payload rounded up to 4 bytes. */
typedef struct {
    uint16_t type;   /* A9L_R_* */
    uint16_t size;   /* bytes of the whole record incl. header, multiple of 4 */
    uint32_t tick;   /* low 32 bits of the ARM11 system tick (268 MHz) */
} A9lRecHdr;

enum {
    A9L_R_PAD = 0,   /* skip to the ring end (no wrap inside a record) */
    A9L_R_LOG = 1,   /* u32 fmt_va (address of the format string in the ELF), u32 level, then 0-6 u32 args */
    A9L_R_FRAME = 2, /* u32 frame, u32 n, then n u32 stage durations in ticks (stage 0 = whole frame) */
    A9L_R_EVENT = 3, /* u32 id, u32 a, u32 b */
    A9L_R_STATS = 16, /* out: A9lStats */
    A9L_R_HISTORY = 17, /* out: raw history bytes follow */
};

#define A9L_STATS_STAGES 8u
#define A9L_STATS_BINS 32u /* frame time histogram, 1 ms bins, last bin = 31 ms or more */
typedef struct {
    uint32_t frames;
    uint32_t window_ms;
    uint32_t stage_sum_us[A9L_STATS_STAGES];
    uint32_t stage_max_us[A9L_STATS_STAGES];
    uint32_t frame_hist[A9L_STATS_BINS];
    uint32_t p50_us, p95_us, p99_us, max_us;
} A9lStats;

/* Hang dump: written by the ARM9 debug module at FCRAM 0x25000000 in the Luma v13.5 exception-dump layout
 * (header magic 0xDEADC0DE 0xDEADCAFE, processor 9, type 3), so stock Luma saves it to luma/dumps/arm9/. The
 * additional-data section starts with this header; the PC parser (devupdate.py luma-dumps) detects it. */
#define A9L_DUMP_MAGIC0 0x50444B44u /* "DKDP" */
#define A9L_DUMP_MAGIC1 0x31474C39u
typedef struct {
    uint32_t magic[2];
    uint32_t version;
    uint32_t reason;        /* A9L_ACT_* */
    uint32_t block_bytes;   /* then: the A9lBlock copy */
    uint32_t crash_bytes;   /* then: the crash ring copy */
    uint32_t history_bytes; /* then: the newest history bytes (records) */
    uint32_t pad;
} A9lDumpHdr;

#ifdef __cplusplus
_Static_assert(sizeof(A9lBlock) == 0x200, "A9lBlock layout");
#else
_Static_assert(sizeof(A9lBlock) == 0x200, "A9lBlock layout");
_Static_assert(sizeof(A9lRing) == 32, "A9lRing layout");
_Static_assert(sizeof(A9lRecHdr) == 8, "A9lRecHdr layout");
#endif

#endif
