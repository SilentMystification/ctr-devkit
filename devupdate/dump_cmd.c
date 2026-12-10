/* devupdate: the dump command (server thread). The kit's dump module (dump.h, dump_parts.h) reads the bytes; this file
 * frames them for the socket.
 *
 * Request args: "list" | "now" | "full" | <part>... ; options "max=<n>" (the cap, 0 = none; default 4 MB) and "sd" (the
 * parts go to the app's files folder dump/ instead of the socket).
 * Reply per part: "size <spec> <n>", n raw bytes, "crc <spec> <hex8>" (CRC-32 as zlib). With sd: "saved <spec> <n>
 * <hex8> <rel>" and no bytes. A part the kit refuses: "refused <spec> <code> <text>". A read that fails inside a part
 * ends the request with no "done": the host reads a short part. "done" ends a good reply.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ctrdk/dump.h"
#include "ctrdk/dump_parts.h"
#include "internal.h"

#define DUMP_MAX_PARTS 16

/* The parts of "now" and "full". full is the kit's ctrdk_dump_full list (dump.c). */
static const char* const k_dump_now[] = {"cpu", "gpulist", "gpuregs", "sys"};
static const char* const k_dump_full[] = {"cpu", "maps", "gpulist", "gpuregs", "gsp", "cache", "sys", "app",
                                          "hw:0x1EF00000:0x2000", "hw:0x1EB00000:0x100", "hw:0x1ED02000:0x100"};
/* "list": the parts a request can name (the regions are not listed here: the kit has no region list call (OPEN)). */
static const char* const k_dump_list[] = {"cpu", "maps", "gpulist", "gpuregs", "gsp", "cache", "sys", "app"};

/* The file name of a part with sd: the spec with every byte outside [A-Za-z0-9._-] as '_'. */
static void spec_name(char* out, size_t n, const char* spec) {
    size_t i = 0;
    for (; spec[i] != '\0' && i + 1 < n; i++) {
        char c = spec[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                 c == '_';
        out[i] = ok ? c : '_';
    }
    out[i] = '\0';
}

/* Streams one part (size known). Returns 0 when the part went out whole, -1 when a read or a write failed inside it. */
static int stream_part(int fd, const char* spec, const CtrdkPart* part, uint32_t size, bool sd) {
    char name[64];
    char rel[96];
    char path[256];
    uint8_t* buf = du_buf();
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t off = 0;
    if (sd) {
        spec_name(name, sizeof name, spec);
        snprintf(rel, sizeof rel, "dump/%s.bin", name);
        if (!du_files_path(path, sizeof path, rel)) {
            du_send_line(fd, "refused %s 42 bad file name", spec);
            return 0;
        }
        du_files_mkdirs(rel);
        du_store_remove(path);
    } else {
        du_send_line(fd, "size %s %u", spec, (unsigned)size);
    }
    while (off < size) {
        uint32_t k = size - off;
        if (k > DU_CHUNK) {
            k = DU_CHUNK;
        }
        int r = ctrdk_dump_part_read(part, off, buf, k);
        if (r <= 0) {
            du_log(1, "devupdate: dump %s: read failed at %lu of %lu", spec, (unsigned long)off, (unsigned long)size);
            return -1;
        }
        if (sd) {
            if (du_store_write(path, off, buf, (size_t)r) != 0) {
                du_log(1, "devupdate: dump %s: write to %s failed", spec, rel);
                return -1;
            }
        } else {
            du_send_all(fd, (const char*)buf, (size_t)r);
        }
        crc = du_crc_update(crc, buf, (uint32_t)r);
        off += (uint32_t)r;
    }
    crc = ~crc;
    if (sd) {
        du_send_line(fd, "saved %s %u %08x %s", spec, (unsigned)size, (unsigned)crc, rel);
    } else {
        du_send_line(fd, "crc %s %08x", spec, (unsigned)crc);
    }
    return 0;
}

void du_cmd_dump(int fd, const char* args) {
    char text[DEVUPDATE_MAX_ARGS + 1];
    const char* specs[DUMP_MAX_PARTS];
    const char* verb = NULL;
    uint32_t max = CTRDK_PARTS_DEFAULT_MAX;
    bool sd = false;
    int count = 0;
    char* save = NULL;

    strncpy(text, args, sizeof text - 1);
    text[sizeof text - 1] = '\0';
    for (char* tok = strtok_r(text, " ", &save); tok != NULL; tok = strtok_r(NULL, " ", &save)) {
        if (strncmp(tok, "max=", 4) == 0) {
            char* end = NULL;
            unsigned long v = strtoul(tok + 4, &end, 10);
            if (end == tok + 4 || *end != '\0' || v > 0xFFFFFFFFul) {
                du_send_line(fd, "error 3 dump: bad max (%s)", tok);
                return;
            }
            max = v == 0 ? 0xFFFFFFFFu : (uint32_t)v; /* 0 = no cap */
        } else if (strcmp(tok, "sd") == 0) {
            sd = true;
        } else if (strcmp(tok, "list") == 0 || strcmp(tok, "now") == 0 || strcmp(tok, "full") == 0) {
            verb = tok;
        } else {
            if (count == DUMP_MAX_PARTS) {
                du_send_line(fd, "error 3 dump: more than %d parts", DUMP_MAX_PARTS);
                return;
            }
            specs[count++] = tok;
        }
    }
    if (verb != NULL && count > 0) {
        du_send_line(fd, "error 3 dump: %s takes no parts", verb);
        return;
    }
    if (verb != NULL && strcmp(verb, "list") == 0) {
        for (size_t i = 0; i < sizeof k_dump_list / sizeof k_dump_list[0]; i++) {
            du_send_line(fd, "list part %s", k_dump_list[i]);
        }
        du_send_line(fd, "done");
        return;
    }
    if (verb != NULL && strcmp(verb, "now") == 0) {
        for (size_t i = 0; i < sizeof k_dump_now / sizeof k_dump_now[0]; i++) {
            specs[count++] = k_dump_now[i];
        }
    } else if (verb != NULL && strcmp(verb, "full") == 0) {
        max = 0xFFFFFFFFu; /* full has no cap */
        for (size_t i = 0; i < sizeof k_dump_full / sizeof k_dump_full[0]; i++) {
            specs[count++] = k_dump_full[i];
        }
    }
    if (count == 0) {
        du_send_line(fd, "error 3 dump needs list, now, full or part specs");
        return;
    }
    if (sd && !du_files_enabled()) {
        du_send_line(fd, "error 41 dump sd: the app has no files folder");
        return;
    }
    for (int i = 0; i < count; i++) {
        const char* spec = specs[i];
        CtrdkPart part;
        uint32_t size = 0;
        const char* why = NULL;
        if (!ctrdk_part_parse(spec, &part)) {
            du_send_line(fd, "refused %s 3 not a part spec", spec);
            continue;
        }
        if (!ctrdk_dump_part_size(&part, max, &size, &why)) {
            du_send_line(fd, "refused %s 40 %s", spec, why != NULL ? why : "refused");
            continue;
        }
        if (stream_part(fd, spec, &part, size, sd) != 0) {
            return; /* no done: the host reads the part as short */
        }
    }
    du_send_line(fd, "done");
}
