/* ctr-devkit dump parts: the part spec parser and the range arithmetic. Pure C (no libctru), host-testable.
 *
 * A dump request names parts: cpu, maps, gpulist, gpuregs, gsp, cache, sys, app, mem:<addr>:<len>, phys:<addr>:<len>,
 * region:<name>[:<off>:<len>], hw:<addr>:<len>. Numbers are hex with 0x or decimal. See dump.h for the writer.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#ifndef CTRDK_DUMP_PARTS_H
#define CTRDK_DUMP_PARTS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CTRDK_PART_NAME_MAX 40
#define CTRDK_PARTS_DEFAULT_MAX (4u * 1024u * 1024u) /* the cap of one part, bytes (dump --max) */

typedef enum {
    CTRDK_PART_BAD = 0, /* the spec did not parse */
    CTRDK_PART_CPU,
    CTRDK_PART_MAPS,
    CTRDK_PART_GPULIST,
    CTRDK_PART_GPUREGS,
    CTRDK_PART_GSP,
    CTRDK_PART_CACHE,
    CTRDK_PART_SYS,
    CTRDK_PART_APP,
    CTRDK_PART_MEM,    /* virtual address range */
    CTRDK_PART_PHYS,   /* physical range, read by DMA */
    CTRDK_PART_REGION, /* a registered region by name, optional range inside it */
    CTRDK_PART_HW      /* a hardware register range */
} CtrdkPartKind;

typedef struct {
    CtrdkPartKind kind;
    char name[CTRDK_PART_NAME_MAX]; /* region name (REGION) */
    uint32_t addr;                  /* MEM, PHYS, HW: the start; REGION: the offset */
    uint32_t len;                   /* MEM, PHYS, HW, REGION: the length (0 = the whole region for REGION) */
    int has_range;                  /* 1 when addr and len were given */
} CtrdkPart;

/* Parses one spec. Returns 1 when it parsed, 0 otherwise (out->kind is then CTRDK_PART_BAD). */
int ctrdk_part_parse(const char* spec, CtrdkPart* out);

/* Range arithmetic: 1 when addr..addr+len lies in the 32-bit space without wrap, len is not 0 and len <= max.
 * The mapping check (svcQueryMemory, or the physical ranges) is the kit's job (dump.c). */
int ctrdk_part_range_ok(uint32_t addr, uint32_t len, uint32_t max);

/* The line "file <name>: rc <rc>\n" into out (n bytes). Returns its length. The writer appends it to parts.txt when a file
 * write fails, so a stop in the middle of a dump leaves a line for each file that did not finish. */
int ctrdk_dump_rc_line(char* out, uint32_t n, const char* name, int rc);

/* The physical ranges a DMA read may take: FCRAM 0x20000000..0x28000000, VRAM 0x18000000..0x18600000. 1 when the whole
 * range lies in one of them. */
int ctrdk_phys_range_known(uint32_t addr, uint32_t len);
/* The hardware register ranges the console reads: 0x1EB00000..0x1EB02000 (LCD), 0x1ED02000..0x1ED04000 (DMA) and
 * 0x1EF00000..0x1EF02000 (PICA). The LCD and DMA bounds are from the page, not from a console read (OPEN). 1 when the
 * whole range lies in one of them. */
int ctrdk_hw_range_known(uint32_t addr, uint32_t len);
/* The GSP register read takes an offset from 0x1EB00000. An absolute address abs (4-aligned, n bytes, n 1..0x80, inside
 * 0x1EB00000..0x1EF20000) gives the offset in *off and returns 1. Otherwise 0 and *off is not set. */
int ctrdk_gsp_offset(uint32_t abs, uint32_t n, uint32_t* off);

#ifdef __cplusplus
}
#endif

#endif
