/* ctr-devkit supervisor: the power-on start switch (include/ctrdk/supervisor.h "Power-on start").
 * Built into the in-app client and into the module, so either side can turn it on or off.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <3ds.h>

#include "ctrdk/supervisor.h"

#define EXH_INFO 0x400 /* ExHeader_Info: SCI + ACI, what loader reads from the override */
#define DEP_OFF 0x40   /* SCI dependency list: 48 program IDs */
#define DEP_MAX 48

static bool exists(const char* p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static uint64_t rd64(const u8* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = v << 8 | p[i];
    }
    return v;
}

/* Luma3DS's loader options (loader main.c: 0x10000/3; patcher.h singleOptions: bit 1 external
 * modules, bit 2 game patching) and SD mode (0x10000/0x203). */
static bool luma_options(bool* ext, bool* patch) {
    s64 out = 0, cfg = 0, sd = 0;
    *ext = *patch = false;
    if (svcGetSystemInfo(&out, 0x20000, 0) != 1 || R_FAILED(svcGetSystemInfo(&cfg, 0x10000, 3)) ||
        R_FAILED(svcGetSystemInfo(&sd, 0x10000, 0x203)) || sd == 0) {
        return false;
    }
    *ext = ((u32)cfg & 2u) != 0;
    *patch = ((u32)cfg & 4u) != 0;
    return true;
}

/* The base ExHeader (the owner's dump) and its title. false with why on any problem. */
static bool read_base(u8* exh, uint64_t* tid, char* why, size_t n) {
    FILE* f = fopen(CTRDK_SV_AUTOSTART_BASE, "rb");
    if (f == NULL) {
        snprintf(why, n, "no %s (dump the HOME Menu's ExHeader once with GodMode9)", CTRDK_SV_AUTOSTART_BASE);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    bool ok = (size == EXH_INFO || size == 0x800) && fread(exh, 1, EXH_INFO, f) == EXH_INFO;
    fclose(f);
    if (!ok) {
        snprintf(why, n, "%s: %ld bytes (0x400 or 0x800 expected)", CTRDK_SV_AUTOSTART_BASE, size);
        return false;
    }
    *tid = rd64(exh + 0x200); /* ACI program ID */
    if ((*tid >> 32) != 0x00040030u) {
        snprintf(why, n, "base ExHeader title %016llx is not a HOME Menu (00040030...)", (unsigned long long)*tid);
        return false;
    }
    return true;
}

static void override_path(uint64_t tid, char* out, size_t n) {
    snprintf(out, n, "sdmc:/luma/titles/%016llX/exheader.bin", (unsigned long long)tid);
}

int ctrdk_sv_autostart_apply(int on, bool running, char* why, size_t n) {
    static u8 exh[EXH_INFO];
    uint64_t tid = 0;
    char path[64] = "";
    why[0] = '\0';
    bool have_base = read_base(exh, &tid, why, n);
    if (have_base) {
        override_path(tid, path, sizeof(path));
    }
    if (on == 0) {
        remove(CTRDK_SV_AUTOSTART);
        if (path[0]) {
            remove(path);
        }
        snprintf(why, n, "off%s%s", path[0] ? ": removed " : "", path);
        return 0;
    }
    if (on < 0) {
        bool is_on = exists(CTRDK_SV_AUTOSTART) && path[0] && exists(path);
        snprintf(why, n, "%s%s%s", is_on ? "on: " : "off", is_on ? path : "",
                 exists(CTRDK_SV_NOAUTOSTART) ? " (escape file present: the module ends at a boot start)" : "");
        return is_on ? 1 : 0;
    }
    if (!have_base) {
        return -1;
    }
    bool ext, patch;
    if (exists(CTRDK_SV_NOAUTOSTART)) {
        snprintf(why, n, "refused: %s exists", CTRDK_SV_NOAUTOSTART);
        return -2;
    }
    if (!luma_options(&ext, &patch) || !ext || !patch) {
        snprintf(why, n, "refused: Luma3DS needs \"Enable loading external FIRMs and modules\" and \"Enable game "
                         "patching\" on (SD boot)");
        return -3;
    }
    if (!exists(CTRDK_SV_SD_CXI) || !running) {
        snprintf(why, n, "refused: the module must run now from %s (start it from the app first)", CTRDK_SV_SD_CXI);
        return -4;
    }
    int slot = -1;
    for (int i = 0; i < DEP_MAX; i++) {
        uint64_t d = rd64(exh + DEP_OFF + 8 * i);
        if (d == CTRDK_SV_TITLE_ID) {
            slot = i; /* already listed in the base */
            break;
        }
        if (d == 0 && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        snprintf(why, n, "refused: no free dependency slot in the base ExHeader");
        return -5;
    }
    for (int b = 0; b < 8; b++) {
        exh[DEP_OFF + 8 * slot + b] = (u8)(CTRDK_SV_TITLE_ID >> (8 * b));
    }
    char dir[48];
    mkdir("sdmc:/luma", 0777);
    mkdir("sdmc:/luma/titles", 0777);
    snprintf(dir, sizeof(dir), "sdmc:/luma/titles/%016llX", (unsigned long long)tid);
    mkdir(dir, 0777);
    char tmp[72];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    bool ok = f != NULL && fwrite(exh, 1, EXH_INFO, f) == EXH_INFO;
    if (f != NULL && fclose(f) != 0) {
        ok = false;
    }
    if (ok) {
        remove(path);
        ok = rename(tmp, path) == 0;
    }
    if (!ok) {
        remove(tmp);
        snprintf(why, n, "write of %s failed", path);
        return -6;
    }
    f = fopen(CTRDK_SV_AUTOSTART, "w");
    if (f != NULL) {
        fprintf(f, "on %s\n", path);
        fclose(f);
    }
    snprintf(why, n, "on: %s (dependency slot %d); escapes: SELECT at boot (Luma menu), L+R at boot, %s", path, slot,
             CTRDK_SV_NOAUTOSTART);
    return 1;
}
