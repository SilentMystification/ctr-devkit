/* ctr-devkit supervisor: the in-app client (install, update, start, status, uninstall, heartbeat).
 *
 * Runs in the app's process, development builds only. Needs am:net (install, delete) and
 * pm:app (start, end); Luma3DS's sm does not check the service access list, so an app CIA can
 * open both. pm:app has only 4 sessions system-wide, so each call opens and closes its own.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>

#include "ctrdk/threadname.h"
#include "ctrdk/supervisor.h"

#define CHUNK 0x10000
#define END_TIMEOUT_NS 3000000000LL

static const FS_ProgramInfo s_prog = {CTRDK_SV_TITLE_ID, MEDIATYPE_NAND, {0}};

static uint32_t be32(const u8* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const u8* p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
static uint32_t align64(uint32_t x) { return (x + 63u) & ~63u; }

/* The title ID from the CIA's TMD (the same walk as devupdate.py's cia_title_id). 0 = unreadable. */
static uint64_t cia_title_id(FILE* f) {
    u8 h[0x20];
    if (fseek(f, 0, SEEK_SET) != 0 || fread(h, 1, sizeof(h), f) != sizeof(h)) {
        return 0;
    }
    uint32_t off = align64(le32(h)) + align64(le32(h + 8)) + align64(le32(h + 12));
    u8 sig[4];
    if (fseek(f, (long)off, SEEK_SET) != 0 || fread(sig, 1, 4, f) != 4) {
        return 0;
    }
    uint32_t len;
    switch (be32(sig)) {
    case 0x10003: len = 0x200 + 0x3C; break;
    case 0x10004: len = 0x100 + 0x3C; break;
    case 0x10005: len = 0x3C + 0x40; break;
    default: return 0;
    }
    u8 id[8];
    if (fseek(f, (long)(off + 4 + len + 0x4C), SEEK_SET) != 0 || fread(id, 1, 8, f) != 8) {
        return 0;
    }
    return (uint64_t)be32(id) << 32 | be32(id + 4);
}

static bool is_running(bool* known) {
    static u32 pids[96];
    s32 n = 0;
    *known = false;
    if (R_FAILED(svcGetProcessList(&n, pids, (s32)(sizeof(pids) / sizeof(pids[0]))))) {
        return false;
    }
    for (s32 i = 0; i < n; i++) {
        Handle h;
        if (R_FAILED(svcOpenProcess(&h, pids[i]))) {
            continue;
        }
        s64 tid = 0;
        Result r = svcGetProcessInfo(&tid, h, 0x10001); /* Luma3DS kernel extension: the title ID */
        svcCloseHandle(h);
        if (R_SUCCEEDED(r)) {
            *known = true;
            if ((uint64_t)tid == CTRDK_SV_TITLE_ID) {
                return true;
            }
        }
    }
    return false;
}

/* ---- Boot safety: where the module comes from, the block files, the preflight ---- */

static bool file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

/* Luma3DS's loader takes CTRDK_SV_SD_CXI only with "Enable loading external FIRMs and modules" on
 * and Luma on the SD card (loader main.c loadCFWInfo: svcGetSystemInfo 0x10000/3 bit 1 and
 * 0x10000/0x203; openSysmoduleCxi uses ARCHIVE_SDMC only in SD mode). */
static bool luma_ext_modules(void) {
    s64 out = 0;
    if (svcGetSystemInfo(&out, 0x20000, 0) != 1) {
        return false; /* not Luma3DS with its kernel extension */
    }
    s64 cfg = 0, sd = 0;
    if (R_FAILED(svcGetSystemInfo(&cfg, 0x10000, 3)) || R_FAILED(svcGetSystemInfo(&sd, 0x10000, 0x203))) {
        return false;
    }
    return ((u32)cfg & 2u) != 0 && sd != 0;
}

static bool nand_installed(uint16_t* version) {
    bool yes = false;
    if (R_SUCCEEDED(amInit())) {
        AM_TitleEntry e;
        u64 tid = CTRDK_SV_TITLE_ID;
        if (R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_NAND, 1, &tid, &e))) {
            yes = true;
            *version = e.version;
        }
        amExit();
    }
    return yes;
}

static void fill_route(CtrdkSvStatus* st) {
    st->sd_cxi = file_exists(CTRDK_SV_SD_CXI);
    st->luma_ext_modules = luma_ext_modules();
    st->nand_installed = nand_installed(&st->version);
    if (st->sd_cxi && st->luma_ext_modules) {
        st->route = CTRDK_SV_ROUTE_SD; /* loader takes the file over any NAND title */
    } else if (st->nand_installed && file_exists(CTRDK_SV_ALLOW_NAND)) {
        st->route = CTRDK_SV_ROUTE_NAND;
    } else {
        st->route = CTRDK_SV_ROUTE_NONE;
    }
    st->installed = st->route != CTRDK_SV_ROUTE_NONE;
}

static void first_line(const char* path, char* out, size_t n) {
    out[0] = '\0';
    FILE* f = fopen(path, "r");
    if (f == NULL) {
        return;
    }
    if (fgets(out, (int)n, f) == NULL) {
        out[0] = '\0';
    }
    fclose(f);
    out[strcspn(out, "\r\n")] = '\0';
}

static void fill_block(CtrdkSvStatus* st) {
    st->why[0] = '\0';
    if (file_exists(CTRDK_SV_KILL)) {
        st->blocked = CTRDK_SV_BLOCK_KILL;
        snprintf(st->why, sizeof(st->why), "kill switch %s", CTRDK_SV_KILL);
    } else if (file_exists(CTRDK_SV_PENDING)) {
        st->blocked = CTRDK_SV_BLOCK_PENDING;
        char t[80];
        first_line(CTRDK_SV_PENDING, t, sizeof(t));
        snprintf(st->why, sizeof(st->why), "last start never returned (%s)", t);
    } else if (file_exists(CTRDK_SV_FAILED)) {
        st->blocked = CTRDK_SV_BLOCK_PREFLIGHT;
        first_line(CTRDK_SV_FAILED, st->why, sizeof(st->why));
    } else {
        st->blocked = CTRDK_SV_BLOCK_NONE;
    }
}

static void write_text(const char* path, const char* text) {
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/ctrdk", 0777);
    FILE* f = fopen(path, "w");
    if (f != NULL) {
        fputs(text, f);
        fputc('\n', f);
        fclose(f); /* FSFILE_Close commits it: it must be on the card before PM is asked */
    }
}

static void record_failure(const char* stage, Result r, const char* detail) {
    char t[200];
    snprintf(t, sizeof(t), "%s failed: %08lx %s", stage, (unsigned long)r, detail);
    write_text(CTRDK_SV_FAILED, t);
}

void ctrdk_supervisor_clear_block(void) {
    remove(CTRDK_SV_PENDING);
    remove(CTRDK_SV_FAILED);
}

int32_t ctrdk_supervisor_status(CtrdkSvStatus* out) {
    memset(out, 0, sizeof(*out));
    fill_route(out);
    fill_block(out);
    out->running = is_running(&out->running_known);
    return 0;
}

/* -- preflight: the checks loader makes before it can fail (loader.c LoadProcessImpl, loadCode;
 * patcher.c readSysmoduleCxiCode), on the bytes loader will read -- */

#define NCCH_FLAG_NOCRYPTO 4u

typedef struct {
    u8 hdr[0x200];   /* NCCH header */
    u8 exh[0x400];   /* ExHeader (SCI + ACI) */
} NcchHead;

static uint32_t rd32(const u8* p) { return le32(p); }

/* The ExHeader checks: the title, the compress flag, a memory-region descriptor among the kernel
 * capabilities (LoadProcessImpl returns an error, and loader panics, without one), and the
 * decompressed size against the code set's pages (loadCode: 0xC900464F, then panic). code is the
 * .code bytes' last 8 (the LZSS footer) when compressed. */
static bool exh_ok(const u8* exh, uint32_t code_size, const u8* footer, char* why, size_t n) {
    uint64_t tid = (uint64_t)rd32(exh + 0x200) | (uint64_t)rd32(exh + 0x204) << 32;
    if (tid != CTRDK_SV_TITLE_ID) {
        snprintf(why, n, "ExHeader title %016llx", (unsigned long long)tid);
        return false;
    }
    bool compressed = (exh[0xD] & 1u) != 0;
    uint32_t pages = ((rd32(exh + 0x18) + 4095u) >> 12) + ((rd32(exh + 0x28) + 4095u) >> 12) +
                     ((rd32(exh + 0x38) + 4095u) >> 12);
    uint32_t region = 0;
    for (int i = 0; i < 28; i++) {
        uint32_t d = rd32(exh + 0x370 + 4 * i);
        if ((d >> 23) == 0x1FE) {
            region = d & 0xF00;
        }
    }
    if (region == 0) {
        snprintf(why, n, "no memory-region kernel descriptor");
        return false;
    }
    uint32_t full = code_size;
    if (compressed) {
        if (code_size < 8) {
            snprintf(why, n, "compressed .code of %lu bytes", (unsigned long)code_size);
            return false;
        }
        full = code_size + rd32(footer + 4); /* LZSS footer: the size the data grows by */
    }
    if (code_size > pages << 12 || full > pages << 12) {
        snprintf(why, n, ".code %lu bytes (%lu decompressed) > %lu pages", (unsigned long)code_size,
                 (unsigned long)full, (unsigned long)pages);
        return false;
    }
    return true;
}

/* Route SD: the file as readSysmoduleCxiCode reads it. */
static Result preflight_sd(char* why, size_t n) {
    FILE* f = fopen(CTRDK_SV_SD_CXI, "rb");
    if (f == NULL) {
        snprintf(why, n, "%s missing", CTRDK_SV_SD_CXI);
        return CTRDK_SV_ERR_PREFLIGHT;
    }
    static NcchHead h;
    Result r = CTRDK_SV_ERR_PREFLIGHT;
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fread(&h, 1, sizeof(h), f) != sizeof(h) || memcmp(h.hdr + 0x100, "NCCH", 4) != 0) {
        snprintf(why, n, "not an NCCH");
        goto out;
    }
    uint64_t pid = (uint64_t)rd32(h.hdr + 0x118) | (uint64_t)rd32(h.hdr + 0x11C) << 32;
    if (pid != CTRDK_SV_TITLE_ID || rd32(h.hdr + 0x180) != 0x400) {
        snprintf(why, n, "program %016llx, ExHeader size %lx", (unsigned long long)pid, (unsigned long)rd32(h.hdr + 0x180));
        goto out;
    }
    if (!(h.hdr[0x18F] & NCCH_FLAG_NOCRYPTO)) {
        snprintf(why, n, "encrypted NCCH (flags %02x): loader reads the file raw", h.hdr[0x18F]);
        goto out;
    }
    uint32_t unit = 9u + h.hdr[0x18E];
    uint32_t exefs = rd32(h.hdr + 0x1A0) << unit, exefs_size = rd32(h.hdr + 0x1A4) << unit;
    u8 ex[0x200];
    if (exefs_size < sizeof(ex) || exefs < 0x600 || fseek(f, (long)exefs, SEEK_SET) != 0 ||
        fread(ex, 1, sizeof(ex), f) != sizeof(ex)) {
        snprintf(why, n, "ExeFS at %lx size %lx unreadable", (unsigned long)exefs, (unsigned long)exefs_size);
        goto out;
    }
    uint32_t coff = 0, csize = 0;
    for (int i = 0; i < 8; i++) {
        if (memcmp(ex + 16 * i, ".code\0\0\0", 8) == 0) {
            coff = rd32(ex + 16 * i + 8);
            csize = rd32(ex + 16 * i + 12);
        }
    }
    long cend = (long)exefs + 0x200 + (long)coff + (long)csize;
    u8 footer[8] = {0};
    if (csize == 0 || cend > fsize || fseek(f, cend - 8, SEEK_SET) != 0 || fread(footer, 1, 8, f) != 8) {
        snprintf(why, n, ".code at %lx size %lx past the file end (%ld)", (unsigned long)coff, (unsigned long)csize, fsize);
        goto out;
    }
    if (exh_ok(h.exh, csize, footer, why, n)) {
        r = 0;
    }
out:
    fclose(f);
    return r;
}

/* Route NAND: the same FS read as loader's (one FSFILE_Read of the whole ExeFS .code), through the
 * title-content archive with the title ID instead of loader's program handle. The ExHeader is not
 * reachable this way; the FS read is the call that failed on the owner's console. */
static Result preflight_nand(char* why, size_t n) {
    u32 apath[4] = {(u32)CTRDK_SV_TITLE_ID, (u32)(CTRDK_SV_TITLE_ID >> 32), MEDIATYPE_NAND, 0};
    u32 fpath[5] = {0, 0, 2 /* ExeFS */, 0, 0};
    memcpy(&fpath[3], ".code\0\0\0", 8);
    FS_Path ap = {PATH_BINARY, sizeof(apath), apath}, fp = {PATH_BINARY, sizeof(fpath), fpath};
    Handle fh = 0;
    Result r = FSUSER_OpenFileDirectly(&fh, ARCHIVE_SAVEDATA_AND_CONTENT, ap, fp, FS_OPEN_READ, 0);
    if (R_FAILED(r)) {
        snprintf(why, n, "open .code (title content archive): %08lx", (unsigned long)r);
        return r;
    }
    u64 size = 0;
    r = FSFILE_GetSize(fh, &size);
    u8* buf = R_SUCCEEDED(r) && size > 0 && size <= (1u << 20) ? malloc((size_t)size) : NULL;
    if (buf == NULL) {
        snprintf(why, n, "size of .code: %08lx %llu", (unsigned long)r, (unsigned long long)size);
        FSFILE_Close(fh);
        return R_FAILED(r) ? r : CTRDK_SV_ERR_PREFLIGHT;
    }
    u32 got = 0;
    r = FSFILE_Read(fh, &got, 0, buf, (u32)size);
    FSFILE_Close(fh);
    free(buf);
    if (R_FAILED(r) || got != size) {
        snprintf(why, n, "read of .code (%llu bytes): %08lx, got %lu", (unsigned long long)size, (unsigned long)r,
                 (unsigned long)got);
        return R_FAILED(r) ? r : CTRDK_SV_ERR_PREFLIGHT;
    }
    return 0;
}

/* One PM call at a time (incident 2026-12-03, ranked cause 2): libctru's pmAppInit/pmAppExit use an unlocked
 * reference count, so two threads in them can use a handle that is 0 or already closed. Every PMAPP call of this
 * file runs under this lock, from pmAppInit to pmAppExit. */
static LightLock s_pm_lock = 1; /* LightLock_Init state */
#define START_MIN_INTERVAL_S 60 /* at most one PMAPP_LaunchTitle per this time in one process (cause 1: PM busy) */
static u64 s_last_start_tick;

static Result pm_end(void) {
    LightLock_Lock(&s_pm_lock);
    Result r = pmAppInit();
    if (R_SUCCEEDED(r)) {
        r = PMAPP_TerminateTitle(CTRDK_SV_TITLE_ID, END_TIMEOUT_NS);
        pmAppExit();
    }
    LightLock_Unlock(&s_pm_lock);
    return r;
}

/* The only place that asks PM to start the module. */
static Result guarded_start(const CtrdkSvStatus* st) {
    if (st->blocked != CTRDK_SV_BLOCK_NONE) {
        return CTRDK_SV_ERR_BLOCKED;
    }
    if (st->route == CTRDK_SV_ROUTE_NONE) {
        return 0; /* nothing to start */
    }
    char why[120] = "";
    Result r = st->route == CTRDK_SV_ROUTE_SD ? preflight_sd(why, sizeof(why)) : preflight_nand(why, sizeof(why));
    if (R_FAILED(r)) {
        record_failure(st->route == CTRDK_SV_ROUTE_SD ? "preflight sd" : "preflight nand", r, why);
        return CTRDK_SV_ERR_PREFLIGHT;
    }
    LightLock_Lock(&s_pm_lock);
    u64 now = svcGetSystemTick();
    if (s_last_start_tick != 0 && now - s_last_start_tick < (u64)START_MIN_INTERVAL_S * SYSCLOCK_ARM11) {
        LightLock_Unlock(&s_pm_lock);
        return CTRDK_SV_ERR_BLOCKED; /* a start was asked less than START_MIN_INTERVAL_S ago: no second one */
    }
    s_last_start_tick = now;
    char mark[96];
    snprintf(mark, sizeof(mark), "route=%s tick=%llu", st->route == CTRDK_SV_ROUTE_SD ? "sd" : "nand",
             (unsigned long long)now);
    write_text(CTRDK_SV_PENDING, mark);
    /* Read-back (the SD card is unreliable): a marker that is not on the card would not protect the next start,
     * so without it nothing is started. */
    char back[96];
    first_line(CTRDK_SV_PENDING, back, sizeof(back));
    if (strcmp(back, mark) != 0) {
        remove(CTRDK_SV_PENDING);
        LightLock_Unlock(&s_pm_lock);
        record_failure("pending marker", (Result)CTRDK_SV_ERR_BLOCKED, "written marker not read back, module not started");
        return CTRDK_SV_ERR_BLOCKED;
    }
    r = pmAppInit();
    if (R_SUCCEEDED(r)) {
        r = PMAPP_LaunchTitle(&s_prog, 0); /* no flags: not an application, not tied to the caller */
        pmAppExit();
    }
    /* PM answered: loader did not take the console down. A marker that stays (remove failed) only blocks the
     * next start, which is the safe side; retry the remove, and say so. */
    for (int i = 0; i < 3 && remove(CTRDK_SV_PENDING) != 0 && file_exists(CTRDK_SV_PENDING); i++) {
        svcSleepThread(50000000LL);
    }
    bool marker_left = file_exists(CTRDK_SV_PENDING);
    LightLock_Unlock(&s_pm_lock);
    if (marker_left) {
        record_failure("pending marker", 0, "could not be removed after the start (next starts stay blocked until clear_block)");
    }
    if (R_FAILED(r)) {
        record_failure("launch", r, st->route == CTRDK_SV_ROUTE_SD ? "(sd)" : "(nand)");
    }
    return r;
}

static void fail(CtrdkSvResult* out, const char* stage, Result r) {
    out->stage = stage;
    out->result = r;
}

/* The CIA's first content (the NCCH) to CTRDK_SV_SD_CXI, through a .tmp file and a rename. */
static Result cia_to_sd_cxi(FILE* f, u8* buf) {
    u8 h[0x20];
    if (fseek(f, 0, SEEK_SET) != 0 || fread(h, 1, sizeof(h), f) != sizeof(h)) {
        return -6;
    }
    uint32_t off = align64(le32(h)) + align64(le32(h + 8)) + align64(le32(h + 12)) + align64(le32(h + 16));
    uint64_t size = (uint64_t)le32(h + 0x18) | (uint64_t)le32(h + 0x1C) << 32;
    if (size < 0x600 || size > (8u << 20)) {
        return -7;
    }
    mkdir("sdmc:/luma", 0777);
    mkdir("sdmc:/luma/sysmodules", 0777);
    const char* tmp = CTRDK_SV_SD_CXI ".tmp";
    FILE* o = fopen(tmp, "wb");
    if (o == NULL) {
        return -8;
    }
    Result r = 0;
    if (fseek(f, (long)off, SEEK_SET) != 0) {
        r = -6;
    }
    for (uint64_t left = size; r == 0 && left > 0;) {
        size_t want = left > CHUNK ? CHUNK : (size_t)left;
        if (fread(buf, 1, want, f) != want) {
            r = -6;
        } else if (fwrite(buf, 1, want, o) != want) {
            r = -9;
        }
        if (r == 0 && left == size && memcmp(buf + 0x100, "NCCH", 4) != 0) {
            r = -10; /* not an NCCH: an encrypted or unusual CIA */
        }
        left -= want;
    }
    if (fclose(o) != 0 && r == 0) {
        r = -9;
    }
    if (r == 0) {
        remove(CTRDK_SV_SD_CXI);
        if (rename(tmp, CTRDK_SV_SD_CXI) != 0) {
            r = -11;
        }
    }
    if (r != 0) {
        remove(tmp);
    }
    return r;
}

/* ---- The configuration file: game=, port= and dir= are this app's; every other line is kept ---- */

#define CFG_MAX 2048

static uint64_t own_title_id(void) {
    s64 v = 0;
    if (R_SUCCEEDED(svcGetProcessInfo(&v, CUR_PROCESS_HANDLE, 0x10001)) && v != 0) { /* Luma3DS kernel extension */
        return (uint64_t)v;
    }
    u64 id = 0;
    return R_SUCCEEDED(APT_GetProgramID(&id)) ? id : 0;
}

/* This app's working directory without a trailing slash ("sdmc:/3ds/app"), or "" when it is not a
 * device path. */
static void own_dir(char* out, size_t n) {
    if (getcwd(out, n) == NULL) {
        out[0] = '\0';
        return;
    }
    size_t len = strlen(out);
    while (len > 0 && out[len - 1] == '/') {
        out[--len] = '\0';
    }
    if (len == 0 || strchr(out, ':') == NULL) {
        out[0] = '\0';
    }
}

/* Rewrites CTRDK_SV_CONFIG with game= (and port= when port is not 0, dir= when dir is not "")
 * first and every other line kept. Writes only when the text changes. */
static void update_config(uint64_t game, uint16_t port, const char* dir, bool enable) {
    static char old[CFG_MAX], out[CFG_MAX + 256];
    size_t n = 0;
    FILE* f = fopen(CTRDK_SV_CONFIG, "r");
    if (f != NULL) {
        n = fread(old, 1, sizeof(old) - 1, f);
        fclose(f);
    }
    old[n] = '\0';
    size_t o = 0;
    if (enable) {
        o += (size_t)snprintf(out, sizeof(out), "enabled=1\n"); /* the opt-in: the module ends at once without it */
    }
    o += (size_t)snprintf(out + o, sizeof(out) - o, "game=%016llx\n", (unsigned long long)game);
    if (port != 0) {
        o += (size_t)snprintf(out + o, sizeof(out) - o, "port=%u\n", (unsigned)port);
    }
    if (dir[0] != '\0') {
        o += (size_t)snprintf(out + o, sizeof(out) - o, "dir=%s\n", dir);
    }
    for (char* line = old; *line != '\0';) {
        char* end = strchr(line, '\n');
        size_t len = end != NULL ? (size_t)(end - line) : strlen(line);
        bool drop = len == 0 || strncmp(line, "game=", 5) == 0 || (enable && strncmp(line, "enabled=", 8) == 0) || (port != 0 && strncmp(line, "port=", 5) == 0) ||
                    (dir[0] != '\0' && strncmp(line, "dir=", 4) == 0);
        if (!drop && o + len + 2 < sizeof(out)) {
            memcpy(out + o, line, len);
            o += len;
            out[o++] = '\n';
        }
        line += len + (end != NULL ? 1 : 0);
    }
    out[o] = '\0';
    if (strcmp(old, out) == 0) {
        return; /* the order written is stable: no SD write once it is right */
    }
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/ctrdk", 0777);
    f = fopen(CTRDK_SV_CONFIG, "w");
    if (f != NULL) {
        fwrite(out, 1, o, f);
        fclose(f);
    }
}

static void write_config(uint64_t game, uint16_t port) {
    char dir[128];
    own_dir(dir, sizeof(dir));
    update_config(game, port ? port : CTRDK_SV_PORT, dir, false); /* keeps an enabled= line, never adds one */
}


static Result nand_install(FILE* f, u8* buf, CtrdkSvResult* out) {
    Result r = amInit();
    if (R_FAILED(r)) {
        fail(out, "am-start", r);
        return r;
    }
    Handle h = 0;
    r = AM_StartCiaInstall(MEDIATYPE_NAND, &h);
    if (R_FAILED(r)) {
        fail(out, "am-start", r);
    } else {
        fseek(f, 0, SEEK_SET);
        u64 off = 0;
        size_t n;
        while ((n = fread(buf, 1, CHUNK, f)) > 0) {
            u32 w = 0;
            r = FSFILE_Write(h, &w, off, buf, (u32)n, 0);
            if (R_FAILED(r) || w != n) {
                fail(out, "am-write", R_FAILED(r) ? r : -4);
                break;
            }
            off += n;
        }
        if (out->stage == NULL && ferror(f)) {
            fail(out, "am-write", -5);
        }
        if (out->stage != NULL) {
            AM_CancelCIAInstall(h);
        } else {
            r = AM_FinishCiaInstall(h);
            if (R_FAILED(r)) {
                fail(out, "am-finish", r);
            }
        }
    }
    amExit();
    return out->stage != NULL ? out->result : 0;
}

int32_t ctrdk_supervisor_install(const char* cia_path, uint64_t game_title_id, uint16_t port, CtrdkSvResult* out) {
    memset(out, 0, sizeof(*out));
    bool use_nand = file_exists(CTRDK_SV_ALLOW_NAND);
    if (!use_nand && !luma_ext_modules()) {
        /* Without the option loader never looks at the SD file: an install would do nothing. */
        fail(out, "luma-option", CTRDK_SV_ERR_LUMA_OPTION);
        return out->result;
    }
    FILE* f = fopen(cia_path, "rb");
    if (f == NULL) {
        fail(out, "open", -1);
        return out->result;
    }
    if (cia_title_id(f) != CTRDK_SV_TITLE_ID) {
        fclose(f);
        fail(out, "open", -2); /* not the supervisor: never install anything else from here */
        return out->result;
    }
    bool known;
    if (is_running(&known) || !known) {
        pm_end(); /* the update path: the old one ends before its file or title is replaced */
    }
    u8* buf = malloc(CHUNK);
    if (buf == NULL) {
        fclose(f);
        fail(out, "open", -3);
        return out->result;
    }
    if (use_nand) {
        nand_install(f, buf, out);
    } else {
        Result r = cia_to_sd_cxi(f, buf);
        if (r != 0) {
            fail(out, "sd-write", r);
        }
    }
    free(buf);
    fclose(f);
    if (out->stage != NULL) {
        return out->result;
    }
    write_config(game_title_id, port);
    ctrdk_supervisor_clear_block(); /* a new module: it gets one guarded try */
    /* Installed only (2026-12-03 start path): install never starts the module. The one start is ensure(), which an
     * opted-in app calls once, after its first frames. */
    return 0;
}

int32_t ctrdk_supervisor_uninstall(CtrdkSvResult* out) {
    memset(out, 0, sizeof(*out));
    pm_end(); /* not running is fine */
    remove(CTRDK_SV_SD_CXI);
    uint16_t v;
    Result r = 0;
    if (nand_installed(&v)) {
        r = amInit();
        if (R_SUCCEEDED(r)) {
            r = AM_DeleteTitle(MEDIATYPE_NAND, CTRDK_SV_TITLE_ID);
            amExit();
        }
    }
    remove(CTRDK_SV_CONFIG);
    ctrdk_supervisor_clear_block();
    if (R_FAILED(r)) {
        fail(out, "delete", r);
    }
    return out->result;
}

static volatile int s_installed = -1; /* the last ensure()'s view: -1 not looked, 0 no (or blocked), 1 yes */

int32_t ctrdk_supervisor_ensure(void) {
    CtrdkSvStatus st;
    ctrdk_supervisor_status(&st);
    s_installed = st.installed && st.blocked == CTRDK_SV_BLOCK_NONE ? 1 : 0;
    if (!st.installed) {
        return 0;
    }
    uint64_t me = own_title_id();
    if (me != 0 && me != CTRDK_SV_TITLE_ID) {
        char dir[128];
        own_dir(dir, sizeof(dir));
        update_config(me, 0, dir, true);
    }
    if (st.running_known && st.running) {
        return 0;
    }
    return guarded_start(&st); /* PM returns at once for a title that already runs (Luma3DS pm, launch.c) */
}

/* ---- Power-on start and the debugger link ---- */

int ctrdk_supervisor_autostart(int on, char* why, size_t n) {
    bool known;
    bool running = is_running(&known);
    return ctrdk_sv_autostart_apply(on, running, why, n);
}

int32_t ctrdk_supervisor_snapshot(CtrdkSvThread* out, int max, uint32_t* snap_index) {
    Handle h = 0;
    bool reg = false;
    if (R_FAILED(srvIsServiceRegistered(&reg, CTRDK_SV_SERVICE)) || !reg) {
        return -1;
    }
    Result r = srvGetServiceHandle(&h, CTRDK_SV_SERVICE);
    if (R_FAILED(r)) {
        return r;
    }
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(2, 0, 2);
    c[1] = IPC_Desc_CurProcessId();
    c[2] = 0; /* the kernel writes this process's ID here */
    r = svcSendSyncRequest(h);
    int n = 0;
    if (R_SUCCEEDED(r)) {
        r = (Result)c[1];
        if (snap_index != NULL) {
            *snap_index = c[2];
        }
        n = (int)c[3];
        if (n > 14) {
            n = 14;
        }
        for (int i = 0; i < n && i < max; i++) {
            out[i] = (CtrdkSvThread){c[4 + 4 * i], c[5 + 4 * i], c[6 + 4 * i], c[7 + 4 * i]};
        }
    }
    svcCloseHandle(h);
    return R_FAILED(r) ? r : n;
}

int32_t ctrdk_supervisor_stage(char* out, size_t n) {
    if (n == 0) {
        return -2;
    }
    out[0] = '\0';
    Handle h = 0;
    bool reg = false;
    if (R_FAILED(srvIsServiceRegistered(&reg, CTRDK_SV_SERVICE)) || !reg) {
        return -1;
    }
    Result r = srvGetServiceHandle(&h, CTRDK_SV_SERVICE);
    if (R_FAILED(r)) {
        return r;
    }
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(3, 0, 0);
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) {
        r = (Result)c[1];
        u32 len = c[2];
        if (R_SUCCEEDED(r)) {
            if (len > 160) {
                len = 160;
            }
            if (len > n - 1) {
                len = (u32)(n - 1);
            }
            memcpy(out, &c[3], len);
            out[len] = '\0';
        }
    }
    svcCloseHandle(h);
    return r;
}

/* ---- Heartbeat ---- */

/* devupdate, when linked: an update in progress holds the app; recovery mode is the crash screen. */
extern bool devupdate_busy(void) __attribute__((weak));
extern bool devupdate_in_recovery(void) __attribute__((weak));

#define HB_PERIOD_NS 1000000000LL
#define HB_RETRY_S 10
#define HB_RETRY_NOT_INSTALLED_S 60 /* not installed (the usual case): look rarely, AM is not free */

static volatile uint32_t s_hb_frame, s_hb_flags, s_hb_sent;
static volatile int s_hb_open;
static int s_hb_started;
static volatile int s_quit; /* ctrdk_supervisor_stop */
static LightEvent s_hb_wake;
static Thread s_hb_thread, s_ens_thread;

/* HOME, sleep and the power menu stop the game's frame counter on purpose: the heartbeat then carries
 * CTRDK_SV_HB_PAUSED (the supervisor never calls that a hang). Three independent sources, each cleared only by its own
 * end, so a wake into a still-open HOME menu keeps the flag:
 *   bit 0: libctru's APT hook (registered by the first ctrdk_supervisor_heartbeat call, so no game code is needed):
 *          APTHOOK_ONSUSPEND .. APTHOOK_ONRESTORE
 *   bit 1: the same hook: APTHOOK_ONSLEEP .. APTHOOK_ONWAKEUP
 *   bit 2: ctrdk_supervisor_set_suspended(), for a game that handles APT itself and wants to be explicit. */
static volatile uint32_t s_hb_susp;
static aptHookCookie s_hb_apt_cookie;

static void hb_apt_hook(APT_HookType hook, void* param) {
    (void)param;
    switch (hook) {
    case APTHOOK_ONSUSPEND: __atomic_or_fetch(&s_hb_susp, 1u, __ATOMIC_SEQ_CST); break;
    case APTHOOK_ONRESTORE: __atomic_and_fetch(&s_hb_susp, ~1u, __ATOMIC_SEQ_CST); break;
    case APTHOOK_ONSLEEP: __atomic_or_fetch(&s_hb_susp, 2u, __ATOMIC_SEQ_CST); break;
    case APTHOOK_ONWAKEUP: __atomic_and_fetch(&s_hb_susp, ~2u, __ATOMIC_SEQ_CST); break;
    default: break;
    }
}

void ctrdk_supervisor_set_suspended(bool suspended) {
    if (suspended) {
        __atomic_or_fetch(&s_hb_susp, 4u, __ATOMIC_SEQ_CST);
    } else {
        __atomic_and_fetch(&s_hb_susp, ~4u, __ATOMIC_SEQ_CST);
    }
}

/* The client thread: the only place that talks to the service, so the app's frame loop never waits
 * for the supervisor. */
static void hb_main(void* arg) {
    (void)arg;
    ctrdk_thread_name_self_opt("sv-heartbeat");
    Handle session = 0;
    u64 next_try = 0; /* ticks; 0 = at once */
    while (!s_quit) {
        u64 now = svcGetSystemTick();
        if (session == 0 && now >= next_try) {
            next_try = now + (u64)HB_RETRY_S * SYSCLOCK_ARM11;
            bool reg = false;
            if (R_SUCCEEDED(srvIsServiceRegistered(&reg, CTRDK_SV_SERVICE)) && reg) {
                if (R_FAILED(srvGetServiceHandle(&session, CTRDK_SV_SERVICE))) {
                    session = 0;
                }
            }
            /* else: only a look (one srv call every HB_RETRY_S): no ensure(), no PM, no AM in this thread. The one
             * start is the app's own ensure() call after its first frames; a supervisor that ended later is not
             * started again by a loop (2026-12-03 incident). */
        }
        if (session != 0) {
            uint32_t flags = s_hb_flags;
            /* !aptIsActive(): libctru's own APT thread has seen HOME, an applet, the power menu or the lid. It is true at
             * once, while s_hb_susp is set by the hooks that run on the game thread only at its next aptMainLoop: a game
             * thread that is inside a load or a long wait when HOME is pressed would otherwise let the supervisor's
             * timer run for the whole stay. */
            if ((devupdate_busy != NULL && devupdate_busy()) || s_hb_susp != 0 || !aptIsActive()) {
                flags |= CTRDK_SV_HB_PAUSED;
            }
            if (devupdate_in_recovery != NULL && devupdate_in_recovery()) {
                flags |= CTRDK_SV_HB_RECOVERY;
            }
            u32* cmd = getThreadCommandBuffer();
            cmd[0] = IPC_MakeHeader(1, 2, 0);
            cmd[1] = s_hb_frame;
            cmd[2] = flags;
            Result r = svcSendSyncRequest(session);
            if (R_FAILED(r) || R_FAILED((Result)cmd[1])) {
                svcCloseHandle(session); /* the supervisor ended: look again in HB_RETRY_S */
                session = 0;
                s_hb_open = 0;
                next_try = svcGetSystemTick() + (u64)HB_RETRY_S * SYSCLOCK_ARM11;
            } else {
                s_hb_sent++;
                s_hb_open = 1;
            }
        }
        LightEvent_WaitTimeout(&s_hb_wake, HB_PERIOD_NS); /* ends early at ctrdk_supervisor_stop */
    }
    if (session != 0) {
        svcCloseHandle(session);
    }
}

/* ---- The one start, off the app's frame thread ---- */

/* PM's start of the module can take about 10 s (console 2026-12-03): a start made on the game thread stalled the
 * game. This runs ctrdk_supervisor_ensure() once on its own low-priority thread; the caller never waits. The PM rules
 * stay: one PM call at a time (one thread, one call), no repeated ensure (the second call returns at once), the
 * module's own 60 s back-off after a failure (guarded_start). */
static volatile int s_ens_started;
static void (*volatile s_ens_done)(int32_t result, uint32_t ms, void* user);
static void* volatile s_ens_user;

static void ensure_main(void* arg) {
    (void)arg;
    ctrdk_thread_name_self_opt("sv-ensure");
    u64 t0 = svcGetSystemTick();
    int32_t r = s_quit ? 0 : ctrdk_supervisor_ensure();
    uint32_t ms = (uint32_t)((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000u));
    if (s_ens_done != NULL) {
        s_ens_done(r, ms, s_ens_user);
    }
}

int ctrdk_supervisor_ensure_async(void (*done)(int32_t result, uint32_t ms, void* user), void* user) {
    if (__atomic_exchange_n(&s_ens_started, 1, __ATOMIC_ACQ_REL)) {
        return 0; /* once only */
    }
    s_ens_done = done;
    s_ens_user = user;
    s_ens_thread = threadCreate(ensure_main, NULL, 0x4000, 0x3F, -2, false);
    if (s_ens_thread == NULL) {
        if (done != NULL) {
            done((int32_t)0xFFFFFFFF, 0, user); /* no thread: nothing was started */
        }
        return -1;
    }
    return 1;
}

int ctrdk_supervisor_stop(unsigned timeout_ms) {
    int left = 0;
    s_quit = 1;
    LightEvent_Signal(&s_hb_wake);
    u64 ns = (u64)timeout_ms * 1000000ULL;
    if (s_hb_thread != NULL) {
        if (threadJoin(s_hb_thread, ns) == 0) {
            threadFree(s_hb_thread);
            s_hb_thread = NULL;
        } else {
            left++;
        }
    }
    if (s_ens_thread != NULL) {
        if (threadJoin(s_ens_thread, ns) == 0) {
            threadFree(s_ens_thread);
            s_ens_thread = NULL;
        } else {
            left++; /* still inside PM or AM */
        }
    }
    return left;
}

void ctrdk_supervisor_heartbeat(uint32_t frame, uint32_t flags) {
    s_hb_frame = frame;
    s_hb_flags = flags;
    if (!s_hb_started) {
        s_hb_started = 1;
        /* Lowest priority on the app's own core: it runs while the game thread waits (vblank). */
        /* 8 KiB: hb_main calls ctrdk_supervisor_ensure (file reads, snprintf with 64-bit values, the preflight's
         * 512-byte block): 2.4 KiB of frames measured, too near the old 4 KiB (a thread stack has no guard page) */
        LightEvent_Init(&s_hb_wake, RESET_ONESHOT);
        aptHook(&s_hb_apt_cookie, hb_apt_hook, NULL); /* libctru keeps a list of hooks: the game's own hooks stay */
        s_hb_thread = threadCreate(hb_main, NULL, 0x2000, 0x3F, -2, false);
    }
}

int ctrdk_supervisor_heartbeat_state(uint32_t* sent) {
    if (sent != NULL) {
        *sent = s_hb_sent;
    }
    return s_hb_open;
}
