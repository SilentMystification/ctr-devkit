/* ctr-devkit dump parts: the spec parser and the range arithmetic (include/ctrdk/dump_parts.h). Pure C.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <string.h>

#include "ctrdk/dump_parts.h"

#include <stdio.h>

int ctrdk_dump_rc_line(char* out, uint32_t n, const char* name, int rc) {
    if (!out || !n) return 0;
    int w = snprintf(out, n, "file %s: rc %d\n", name ? name : "?", rc);
    if (w < 0) return 0;
    if ((uint32_t)w >= n) return (int)(n - 1);
    return w;
}

/* A number: hex with 0x, else decimal. Returns 1 when the whole text is a number that fits in 32 bits. */
static int parse_num(const char* text, int n, uint32_t* out) {
    if (n <= 0) return 0;
    uint64_t v = 0;
    int i = 0, hex = 0;
    if (n > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        hex = 1;
        i = 2;
    }
    if (i >= n) return 0;
    for (; i < n; i++) {
        char c = text[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (hex && c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return 0;
        v = v * (hex ? 16u : 10u) + d;
        if (v > 0xFFFFFFFFu) return 0;
    }
    *out = (uint32_t)v;
    return 1;
}

static int is_word(const char* spec, const char* word) { return strcmp(spec, word) == 0; }

/* Splits spec at ':' into up to 4 fields. Returns the count, or -1 when there are more. */
static int split(const char* spec, const char** start, int* len) {
    int count = 0;
    const char* p = spec;
    for (;;) {
        if (count == 4) return -1;
        const char* q = p;
        while (*q && *q != ':') q++;
        start[count] = p;
        len[count] = (int)(q - p);
        count++;
        if (!*q) return count;
        p = q + 1;
    }
}

static int parse_core(const char* spec, CtrdkPart* out) {
    if (!spec) return 0;
    if (is_word(spec, "cpu")) out->kind = CTRDK_PART_CPU;
    else if (is_word(spec, "maps")) out->kind = CTRDK_PART_MAPS;
    else if (is_word(spec, "gpulist")) out->kind = CTRDK_PART_GPULIST;
    else if (is_word(spec, "gpuregs")) out->kind = CTRDK_PART_GPUREGS;
    else if (is_word(spec, "gsp")) out->kind = CTRDK_PART_GSP;
    else if (is_word(spec, "cache")) out->kind = CTRDK_PART_CACHE;
    else if (is_word(spec, "sys")) out->kind = CTRDK_PART_SYS;
    else if (is_word(spec, "app")) out->kind = CTRDK_PART_APP;
    if (out->kind != CTRDK_PART_BAD) return 1;

    const char* f[4];
    int l[4];
    int n = split(spec, f, l);
    if (n < 0) return 0;
    if (n == 3 && l[0] == 3 && !strncmp(f[0], "mem", 3)) out->kind = CTRDK_PART_MEM;
    else if (n == 3 && l[0] == 4 && !strncmp(f[0], "phys", 4)) out->kind = CTRDK_PART_PHYS;
    else if (n == 3 && l[0] == 2 && !strncmp(f[0], "hw", 2)) out->kind = CTRDK_PART_HW;
    else if ((n == 2 || n == 4) && l[0] == 6 && !strncmp(f[0], "region", 6)) out->kind = CTRDK_PART_REGION;
    else return 0;

    if (out->kind == CTRDK_PART_REGION) {
        if (l[1] <= 0 || l[1] >= CTRDK_PART_NAME_MAX) return 0;
        memcpy(out->name, f[1], (size_t)l[1]);
        out->name[l[1]] = 0;
        if (n == 2) return 1; /* the whole region */
        if (!parse_num(f[2], l[2], &out->addr) || !parse_num(f[3], l[3], &out->len)) return 0;
        if (out->len == 0) return 0;
        out->has_range = 1;
        return 1;
    }
    if (!parse_num(f[1], l[1], &out->addr) || !parse_num(f[2], l[2], &out->len)) return 0;
    if (out->len == 0) return 0;
    out->has_range = 1;
    return 1;
}

int ctrdk_part_parse(const char* spec, CtrdkPart* out) {
    memset(out, 0, sizeof(*out));
    out->kind = CTRDK_PART_BAD;
    if (parse_core(spec, out)) return 1;
    memset(out, 0, sizeof(*out));
    out->kind = CTRDK_PART_BAD;
    return 0;
}

int ctrdk_part_range_ok(uint32_t addr, uint32_t len, uint32_t max) {
    if (len == 0 || len > max) return 0;
    if (addr + len < addr) return 0; /* wraps the 32-bit space */
    return 1;
}

static int in_range(uint32_t addr, uint32_t len, uint32_t lo, uint32_t hi) {
    if (!ctrdk_part_range_ok(addr, len, 0xFFFFFFFFu)) return 0;
    return addr >= lo && addr + len <= hi;
}

int ctrdk_phys_range_known(uint32_t addr, uint32_t len) {
    return in_range(addr, len, 0x20000000u, 0x28000000u) || in_range(addr, len, 0x18000000u, 0x18600000u);
}

int ctrdk_hw_range_known(uint32_t addr, uint32_t len) {
    return in_range(addr, len, 0x1EB00000u, 0x1EB02000u) || in_range(addr, len, 0x1ED02000u, 0x1ED04000u) ||
           in_range(addr, len, 0x1EF00000u, 0x1EF02000u);
}

int ctrdk_gsp_offset(uint32_t abs, uint32_t n, uint32_t* off) {
    if (!off || (abs & 3u) || n == 0 || n > 0x80u) return 0;
    if (!in_range(abs, n, 0x1EB00000u, 0x1EB00000u + 0x420000u)) return 0;
    *off = abs - 0x1EB00000u;
    return 1;
}
