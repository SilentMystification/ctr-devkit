/* ctr-devkit supervisor: the TCP server (devupdate's CDU1 header and reply lines) and the watchdog.
 *
 * One client at a time, every receive bounded by a timeout, so a stalled PC never holds it.
 * Nothing here waits for the watched app: PM, NS and AM calls return within their own limits
 * (actions.c). The watchdog is not here any more: wd.c runs it on its own thread, which works without
 * the network and while this thread is stuck. Commands that act on the game hold sv_act_begin().
 *
 * Commands (docs/CTR_DEVKIT_PLAN.md "Supervisor"):
 *   1      ping                    one "pong supervisor ..." line
 *   0x101  status                  "status key=value" lines
 *   0x102  terminate [gpureset=N]  PM ends the game (then by force), then the GPU reset attempt
 *   0x103  launch <switches>       (terminate and GPU reset first if it runs) args file, then NS launch
 *   2      push (CIA payload)      terminate, AM install (64 KiB writes, CRC before the commit),
 *                                  GPU reset attempt, launch with the switches; the supervisor's own
 *                                  title: install to NAND, launch the game if it is not running, exit
 *   6      files get|ls <path>     read-only: the app's folder (dir=), "@sv/..." this module's folder,
 *                                  "@luma/..." Luma3DS's exception dumps (sdmc:/luma/dumps)
 *   0x104  watch N                 arm (N s) or disarm (0) the watchdog
 *   0x105  reboot [hard|dry]       NS_RebootToTitle(game), else APT_HardwareResetAsync
 *   0x106  exit                    the supervisor ends (its update, uninstall)
 *   0x107  title <tid> [switches]  ends the game (and the last other title), launches tid through NS
 *                                  (e.g. ftpd; `launch` or `title <game>` goes back)
 *   0x108  snap [stack=N]          the game's threads: registers and N stack bytes each (dbg.c)
 *   0x109  gdb [launch] [switches] "gdb rsp" line, then the GDB remote protocol on this socket:
 *                                  attached to the running game, or launched suspended at its entry
 *   0x10A  autostart on|off|status the power-on start switch file (docs: "Supervisor: autostart")
 *   0x10B  selftest                the module checks itself (network, heap, config, log, SD, service, process list)
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>

#include "../devupdate/proto.h"
#include "ctrdk/supervisor.h"
#include "policy.h"
#include "sv_internal.h"

static uint64_t s_other_tid; /* the last title launched with `title` */

#define MAX_ARGS 0x2F0
#define CHUNK 0x10000
#define RECV_TIMEOUT_MS 15000
#define LOG_MAX (256u << 10) /* supervisor.log is moved to supervisor.old.log past this */
#define SV_DIR "sdmc:/3ds/ctrdk"

volatile bool sv_exit_requested;

/* ---- Log ---- */

void (*sv_log_hook)(const char* line);
static bool s_log_file;
static LightLock s_log_lock = 1; /* LightLock_Init state */
static u64 s_start_tick;

void sv_log_enable_file(bool on) { s_log_file = on; }

static unsigned uptime_s(void) { return (unsigned)((svcGetSystemTick() - s_start_tick) / SYSCLOCK_ARM11); }

void sv_log(const char* fmt, ...) {
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    svcOutputDebugString(buf, (s32)strlen(buf));
    if (sv_log_hook != NULL) {
        sv_log_hook(buf);
    }
    if (!s_log_file) {
        return;
    }
    LightLock_Lock(&s_log_lock);
    struct stat st;
    if (stat(CTRDK_SV_LOG, &st) == 0 && (u32)st.st_size > LOG_MAX) {
        remove(SV_DIR "/supervisor.old.log");
        rename(CTRDK_SV_LOG, SV_DIR "/supervisor.old.log");
    }
    FILE* f = fopen(CTRDK_SV_LOG, "a");
    if (f == NULL) {
        mkdir("sdmc:/3ds", 0777);
        mkdir(SV_DIR, 0777);
        f = fopen(CTRDK_SV_LOG, "a");
    }
    if (f != NULL) {
        fprintf(f, "[%6u] %s\n", uptime_s(), buf);
        fclose(f);
    }
    LightLock_Unlock(&s_log_lock);
}

/* ---- Stage file (2026-12-03: the log was never readable after a silent stop) ----
 *
 * sv_stage() overwrites CTRDK_SV_STAGE with the last STAGE_KEEP steps ("step: result"), flushed and
 * synced and closed each time, so the file shows where the module stopped even when the append log
 * could not be written. The last step is also kept in memory (ctrdk:sv command 3, `status`, selftest). */
#define STAGE_KEEP 8
#define STAGE_LEN 120
static char s_stage[STAGE_KEEP][STAGE_LEN];
static unsigned s_stage_n;     /* steps so far */
static unsigned s_stage_fail;  /* file writes that failed */
static LightLock s_stage_lock = 1;

void sv_stage(const char* fmt, ...) {
    char line[STAGE_LEN - 12];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    LightLock_Lock(&s_stage_lock);
    snprintf(s_stage[s_stage_n % STAGE_KEEP], STAGE_LEN, "[%u] %s", uptime_s(), line);
    s_stage_n++;
    FILE* f = fopen(CTRDK_SV_STAGE, "w");
    if (f == NULL) {
        mkdir("sdmc:/3ds", 0777);
        mkdir(SV_DIR, 0777);
        f = fopen(CTRDK_SV_STAGE, "w");
    }
    bool ok = false;
    if (f != NULL) {
        unsigned first = s_stage_n > STAGE_KEEP ? s_stage_n - STAGE_KEEP : 0;
        ok = true;
        for (unsigned i = first; i < s_stage_n; i++) {
            ok = ok && fprintf(f, "%u %s\n", i + 1, s_stage[i % STAGE_KEEP]) > 0;
        }
        ok = fflush(f) == 0 && ok;
        fsync(fileno(f));
        ok = fclose(f) == 0 && ok; /* FSFILE_Close commits it */
    }
    if (!ok) {
        s_stage_fail++;
    }
    LightLock_Unlock(&s_stage_lock);
}

void sv_stage_last(char* out, size_t n) {
    LightLock_Lock(&s_stage_lock);
    if (s_stage_n == 0) {
        snprintf(out, n, "none");
    } else {
        snprintf(out, n, "%u %s%s", s_stage_n, s_stage[(s_stage_n - 1) % STAGE_KEEP], s_stage_fail ? " (file write failed)" : "");
    }
    LightLock_Unlock(&s_stage_lock);
}

/* ---- Configuration ---- */

void sv_config_defaults(SvConfig* cfg) {
    const char* kind = cfg->kind;
    const char* version = cfg->version;
    memset(cfg, 0, sizeof(*cfg));
    cfg->kind = kind;
    cfg->version = version;
    cfg->port = CTRDK_SV_PORT;
    cfg->max_relaunches = 2;
    cfg->terminate_ms = 3000;
    cfg->gpureset = 2;
    cfg->launch_flags = 1; /* PMLAUNCHFLAG_NORMAL_APPLICATION */
    cfg->log_file = true;
    cfg->debug = true;
    cfg->snap_on_hang = true;
    cfg->recover = true;
    cfg->reboot_max = 3;
    cfg->reboot_window_s = 1800;
    cfg->resume = true;
}

int sv_config_load(SvConfig* cfg, bool with_port) {
    errno = 0;
    FILE* f = fopen(CTRDK_SV_CONFIG, "r");
    if (f == NULL) {
        return errno == ENOENT ? SV_CONFIG_ABSENT : SV_CONFIG_ERROR;
    }
    char line[160];
    while (fgets(line, sizeof(line), f) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        char* v = strchr(line, '=');
        if (v == NULL) {
            continue;
        }
        *v++ = '\0';
        long x = strtol(v, NULL, 0);
        if (strcmp(line, "enabled") == 0) {
            cfg->enabled = x != 0;
        } else if (strcmp(line, "port") == 0) {
            if (with_port && x > 0 && x < 65536) {
                cfg->port = (uint16_t)x;
            }
        } else if (strcmp(line, "game") == 0) {
            cfg->game_title_id = strtoull(v, NULL, 16);
        } else if (strcmp(line, "token") == 0) {
            size_t n = strnlen(v, sizeof(cfg->token) - 1); /* the header carries at most 31 characters */
            memcpy(cfg->token, v, n);
            cfg->token[n] = '\0';
        } else if (strcmp(line, "dir") == 0) {
            snprintf(cfg->dir, sizeof(cfg->dir), "%s", v);
        } else if (strcmp(line, "watch") == 0 && x >= 0) {
            cfg->watch_s = (uint32_t)x;
        } else if (strcmp(line, "max_relaunches") == 0 && x >= 0) {
            cfg->max_relaunches = (uint32_t)x;
        } else if (strcmp(line, "terminate_ms") == 0 && x > 0 && x <= 30000) {
            cfg->terminate_ms = (uint32_t)x;
        } else if (strcmp(line, "gpureset") == 0 && x >= 0 && x <= 2) {
            cfg->gpureset = (int)x;
        } else if (strcmp(line, "launch") == 0) {
            cfg->launch_pm = strcmp(v, "pm") == 0;
        } else if (strcmp(line, "launch_flags") == 0 && x >= 0) {
            cfg->launch_flags = (uint32_t)x;
        } else if (strcmp(line, "ndm_hold") == 0) {
            cfg->ndm_hold = x != 0;
        } else if (strcmp(line, "log") == 0) {
            cfg->log_file = x != 0;
        } else if (strcmp(line, "debug") == 0) {
            cfg->debug = x != 0;
        } else if (strcmp(line, "snap_on_hang") == 0) {
            cfg->snap_on_hang = x != 0;
        } else if (strcmp(line, "recover") == 0) {
            cfg->recover = x != 0;
        } else if (strcmp(line, "reboot_max") == 0 && x >= 0 && x <= 15) {
            cfg->reboot_max = (uint32_t)x;
        } else if (strcmp(line, "reboot_window_s") == 0 && x > 0 && x <= 86400) {
            cfg->reboot_window_s = (uint32_t)x;
        } else if (strcmp(line, "relaunch_on_exit") == 0) {
            cfg->relaunch_on_exit = x != 0;
        } else if (strcmp(line, "resume") == 0) {
            cfg->resume = x != 0;
        }
    }
    bool bad = ferror(f) != 0;
    fclose(f);
    return bad ? SV_CONFIG_ERROR : SV_CONFIG_OK;
}

/* ---- Socket helpers ---- */

static void send_all(int fd, const void* data, size_t n) {
    const char* p = data;
    while (n > 0) {
        int r = send(fd, p, n, 0);
        if (r <= 0) {
            return;
        }
        p += r;
        n -= (size_t)r;
    }
}

static void send_line(int fd, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void send_line(int fd, const char* fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof(buf) - 2) {
        n = (int)sizeof(buf) - 2;
    }
    buf[n++] = '\n';
    send_all(fd, buf, (size_t)n);
}

/* Up to n bytes: >0 got, 0 closed, -1 timeout or error. */
static int recv_some(int fd, void* buf, size_t n, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 250) {
        struct pollfd p = {fd, POLLIN, 0};
        int r = poll(&p, 1, 250);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            continue;
        }
        int got = recv(fd, buf, n, 0);
        return got < 0 ? -1 : got;
    }
    return -1;
}

static int recv_all(int fd, void* buf, size_t n, int timeout_ms) {
    char* p = buf;
    while (n > 0) {
        int r = recv_some(fd, p, n, timeout_ms);
        if (r <= 0) {
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int open_listener(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 2) < 0) {
        sv_log("supervisor: bind/listen on %u failed, errno %d", (unsigned)port, errno);
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- CRC32 (zlib's polynomial) ---- */

static u32 s_crc_table[256];

static void crc_init(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        s_crc_table[i] = c;
    }
}

static u32 crc_update(u32 crc, const u8* p, u32 n) {
    for (u32 i = 0; i < n; i++) {
        crc = s_crc_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

/* ---- State ---- */

static u8 s_buf[CHUNK] __attribute__((aligned(64))); /* push and files: this thread only */
static LightLock s_sw_lock = 1;
static char s_switches[MAX_ARGS + 1]; /* the last launch's switches: the watchdog relaunches with them */
static char s_last[200] = "none";     /* the last action, for status */
static uint64_t s_game_override;      /* a push named the game when game= was 0 */

static u64 now_ms(void) { return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000u); }

static uint64_t game_tid(const SvConfig* cfg) { return cfg->game_title_id != 0 ? cfg->game_title_id : s_game_override; }
uint64_t sv_game_tid(const SvConfig* cfg) { return game_tid(cfg); }

static void set_switches(const char* sw) {
    LightLock_Lock(&s_sw_lock);
    snprintf(s_switches, sizeof(s_switches), "%s", sw);
    LightLock_Unlock(&s_sw_lock);
}

void sv_server_switches(char* out, size_t n) {
    LightLock_Lock(&s_sw_lock);
    snprintf(out, n, "%s", s_switches);
    LightLock_Unlock(&s_sw_lock);
}

static LightLock s_last_lock = 1;
static void set_last(const char* text) {
    LightLock_Lock(&s_last_lock);
    snprintf(s_last, sizeof(s_last), "[%u] %.180s", uptime_s(), text);
    LightLock_Unlock(&s_last_lock);
}
void sv_server_note(const char* text) { set_last(text); }

static const char* state_text(int s) { return s == SV_GAME_RUNNING ? "running" : s == SV_GAME_STOPPED ? "stopped" : "unknown"; }

/* terminate -> GPU reset -> launch, each line to fd when fd >= 0 */
static int32_t relaunch(int fd, const SvConfig* cfg, uint64_t tid, const char* switches, int gpureset) {
    char rep[200];
    sv_terminate(cfg, tid, rep, sizeof(rep));
    if (fd >= 0) {
        send_line(fd, "%s", rep);
    }
    sv_gpu_reset(gpureset, rep, sizeof(rep));
    if (fd >= 0) {
        send_line(fd, "%s", rep);
    }
    int32_t r = sv_launch(cfg, tid, switches, rep, sizeof(rep));
    if (fd >= 0) {
        send_line(fd, "%s", rep);
    }
    char sw[MAX_ARGS + 1];
    snprintf(sw, sizeof(sw), "%s", switches); /* switches may be s_switches itself */
    set_switches(sw);
    sv_wdg_launched();
    set_last(rep);
    return r;
}

/* The watchdog thread's calls (wd.c). The caller (wd.c) holds the action lock, like a PC command. */
int32_t sv_server_relaunch(const SvConfig* cfg) {
    char sw[MAX_ARGS + 1];
    sv_server_switches(sw, sizeof(sw));
    return relaunch(-1, cfg, game_tid(cfg), sw, cfg->gpureset);
}

int32_t sv_server_launch_only(const SvConfig* cfg, const char* sw) {
    char rep[200];
    char keep[MAX_ARGS + 1];
    snprintf(keep, sizeof(keep), "%s", sw);
    int32_t r = sv_launch(cfg, game_tid(cfg), keep, rep, sizeof(rep));
    set_switches(keep);
    sv_wdg_launched();
    set_last(rep);
    return r;
}

/* ---- Commands ---- */

static void do_ping(int fd, const SvConfig* cfg) {
    uint32_t pid = 0;
    int st = sv_game_state(game_tid(cfg), &pid);
    SvWatch wd;
    uint32_t beats_seen;
    sv_wdg_pull();
    sv_wdg_get(&wd, &beats_seen);
    send_line(fd, "pong supervisor version=%s kind=%s uptime=%u game=%016llx state=%s pid=%lu proto=%d hb=%lu watch=%lu",
              cfg->version, cfg->kind, uptime_s(), (unsigned long long)game_tid(cfg), state_text(st), (unsigned long)pid,
              DU_PROTO_VERSION, (unsigned long)beats_seen, (unsigned long)wd.watch_s);
    send_line(fd, "done");
}

static void do_status(int fd, const SvConfig* cfg) {
    uint32_t pid = 0;
    int st = sv_game_state(game_tid(cfg), &pid);
    SvWatch wd;
    uint32_t beats_seen;
    sv_wdg_pull();
    sv_wdg_get(&wd, &beats_seen);
    u64 now = now_ms();
    struct in_addr ip = {(u32)gethostid()};
    send_line(fd, "status kind=%s", cfg->kind);
    send_line(fd, "status version=%s", cfg->version);
    send_line(fd, "status uptime_s=%u", uptime_s());
    send_line(fd, "status ip=%s port=%u", inet_ntoa(ip), (unsigned)cfg->port);
    send_line(fd, "status game_title=%016llx", (unsigned long long)game_tid(cfg));
    send_line(fd, "status game_state=%s", state_text(st));
    send_line(fd, "status game_pid=%lu", (unsigned long)pid);
    send_line(fd, "status game_dir=%s", cfg->dir[0] ? cfg->dir : "none");
    if (beats_seen == 0) {
        send_line(fd, "status heartbeat=none");
    } else {
        send_line(fd, "status heartbeat=%lu frame=%lu flags=%lu age_ms=%llu stale_ms=%llu since_launch=%lu",
                  (unsigned long)beats_seen, (unsigned long)wd.frame, (unsigned long)wd.flags,
                  (unsigned long long)(now > wd.beat_ms ? now - wd.beat_ms : 0),
                  (unsigned long long)sv_wd_stale_ms(&wd, now), (unsigned long)wd.beats);
    }
    send_line(fd, "status service=%s rc=%08lx sessions=%lu", sv_hb_result() == 0 ? "registered" : "failed",
              (unsigned long)sv_hb_result(), (unsigned long)sv_hb_sessions());
    send_line(fd, "status watch=%lu relaunches=%lu max_relaunches=%lu", (unsigned long)wd.watch_s,
              (unsigned long)wd.relaunches, (unsigned long)wd.max_relaunches);
    {
        char wl[160];
        sv_wdg_status_line(wl, sizeof(wl));
        send_line(fd, "status %s", wl);
        send_line(fd, "status recover=%d reboot_max=%lu reboot_window_s=%lu relaunch_on_exit=%d resume=%d", cfg->recover ? 1 : 0,
                  (unsigned long)cfg->reboot_max, (unsigned long)cfg->reboot_window_s, cfg->relaunch_on_exit ? 1 : 0,
                  cfg->resume ? 1 : 0);
    }
    {
        char sw[MAX_ARGS + 1];
        sv_server_switches(sw, sizeof(sw));
        send_line(fd, "status switches=%s", sw);
    }
    send_line(fd, "status last=%s", s_last);
    send_line(fd, "status config gpureset=%d launch=%s launch_flags=%lx terminate_ms=%lu ndm_hold=%d log=%d", cfg->gpureset,
              cfg->launch_pm ? "pm" : "ns", (unsigned long)cfg->launch_flags, (unsigned long)cfg->terminate_ms,
              cfg->ndm_hold ? 1 : 0, cfg->log_file ? 1 : 0);
    send_line(fd, "status debug=%d snap_on_hang=%d", cfg->debug ? 1 : 0, cfg->snap_on_hang ? 1 : 0);
    {
        char sl[STAGE_LEN + 32];
        sv_stage_last(sl, sizeof(sl));
        send_line(fd, "status stage=%s", sl);
    }
    send_line(fd, "status commands=ping,status,terminate,launch,push,files,watch,reboot,exit,title,snap,gdb,autostart,selftest");
    send_line(fd, "done");
}

static bool need_game(int fd, const SvConfig* cfg) {
    if (game_tid(cfg) != 0) {
        return true;
    }
    send_line(fd, "error 22 no game title (game= in %s, or push the game once)", CTRDK_SV_CONFIG);
    return false;
}

static void do_terminate(int fd, const SvConfig* cfg, const char* args) {
    if (!need_game(fd, cfg)) {
        return;
    }
    char rep[200];
    sv_terminate(cfg, game_tid(cfg), rep, sizeof(rep));
    sv_wdg_expect_stopped(); /* its absence is wanted until the next launch */
    send_line(fd, "%s", rep);
    set_last(rep);
    sv_gpu_reset((int)sv_kv_int(args, "gpureset", cfg->gpureset), rep, sizeof(rep));
    send_line(fd, "%s", rep);
    send_line(fd, "done");
}

static void do_launch(int fd, const SvConfig* cfg, const char* switches) {
    if (!need_game(fd, cfg)) {
        return;
    }
    /* A launch of a running title does nothing (F3) and would leave the arguments file behind: end it first. */
    int32_t r = relaunch(fd, cfg, game_tid(cfg), switches, cfg->gpureset);
    sv_wdg_pushed(); /* a launch by the PC counts as a push: the relaunch budget is full again */
    if (R_FAILED(r)) {
        send_line(fd, "error 23 launch failed: rc=%08lx", (unsigned long)r);
        return;
    }
    send_line(fd, "done");
}

static void do_watch(int fd, const char* args) {
    long n = strtol(args, NULL, 0);
    if (n < 0 || n > 86400) {
        send_line(fd, "error 3 watch: seconds 0..86400");
        return;
    }
    sv_wdg_arm((uint32_t)n);
    char t[80];
    snprintf(t, sizeof(t), "watch %ld", n);
    set_last(t);
    sv_log("supervisor: %s", t);
    SvWatch wd;
    sv_wdg_get(&wd, NULL);
    send_line(fd, "watch armed=%lu relaunches=%lu max_relaunches=%lu", (unsigned long)wd.watch_s, (unsigned long)wd.relaunches,
              (unsigned long)wd.max_relaunches);
    send_line(fd, "done");
}

static void push_fail(int fd, int code, const char* what, const char* stage, u32 at, Result rc) {
    char t[200];
    snprintf(t, sizeof(t), "error %d %s: stage=%s at=%lu rc=%08lx (install cancelled, old install kept)", code, what, stage,
             (unsigned long)at, (unsigned long)rc);
    sv_log("supervisor: push %s", t);
    set_last(t);
    send_line(fd, "%s", t);
}

static bool sv_file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static u32 le32p(const u8* p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* The supervisor's own CIA on the SD route (docs/CTR_DEVKIT_PLAN.md "Supervisor: boot safety"): the
 * CIA's first content (the NCCH) streams to CTRDK_SV_SD_CXI.tmp, and only a whole, CRC-checked
 * transfer replaces CTRDK_SV_SD_CXI. Then this module exits; the app's guarded ensure() starts the
 * new one (the block files are removed: a new module gets one try). */
static void self_update_sd(int fd, const DuHeader* h) {
    static const char tmp[] = CTRDK_SV_SD_CXI ".tmp";
    mkdir("sdmc:/luma", 0777);
    mkdir("sdmc:/luma/sysmodules", 0777);
    FILE* o = fopen(tmp, "wb");
    if (o == NULL) {
        push_fail(fd, 13, "cannot write " CTRDK_SV_SD_CXI ".tmp", "sd-open", 0, errno);
        return;
    }
    send_line(fd, "ok receiving %lu (sd route: %s)", (unsigned long)h->size, CTRDK_SV_SD_CXI);
    u8 head[0x20];
    u32 have_head = 0, cstart = 0, cend = 0, done = 0, crc = 0xFFFFFFFFu, wrote = 0;
    bool bad = false;
    while (done < h->size) {
        u32 want = CHUNK;
        if (want > h->size - done) {
            want = h->size - done;
        }
        int r = recv_some(fd, s_buf, want, RECV_TIMEOUT_MS);
        if (r <= 0) {
            fclose(o);
            remove(tmp);
            push_fail(fd, r == 0 ? 14 : 15, r == 0 ? "connection closed" : "receive timeout", "receive", done, 0);
            return;
        }
        crc = crc_update(crc, s_buf, (u32)r);
        for (u32 i = 0; i < (u32)r && have_head < sizeof(head); i++) {
            head[have_head++] = s_buf[i];
            if (have_head == sizeof(head)) {
                cstart = ((le32p(head) + 63u) & ~63u) + ((le32p(head + 8) + 63u) & ~63u) +
                         ((le32p(head + 12) + 63u) & ~63u) + ((le32p(head + 16) + 63u) & ~63u);
                cend = cstart + le32p(head + 0x18);
                bad = le32p(head + 0x1C) != 0 || cend <= cstart || cend > h->size;
            }
        }
        if (have_head == sizeof(head) && !bad) {
            u32 lo = done, hi = done + (u32)r;
            u32 a = lo > cstart ? lo : cstart, b = hi < cend ? hi : cend;
            if (a < b) {
                if (fwrite(s_buf + (a - lo), 1, b - a, o) != b - a) {
                    bad = true;
                }
                wrote += b - a;
            }
        }
        done += (u32)r;
    }
    bool closed = fclose(o) == 0;
    crc = ~crc;
    if (crc != h->crc || bad || !closed || wrote != cend - cstart) {
        remove(tmp);
        push_fail(fd, crc != h->crc ? 5 : 17, crc != h->crc ? "crc mismatch" : "bad CIA or SD write", "sd-write", done,
                  (Result)crc);
        return;
    }
    remove(CTRDK_SV_SD_CXI);
    if (rename(tmp, CTRDK_SV_SD_CXI) != 0) {
        push_fail(fd, 17, "rename failed", "sd-rename", done, errno);
        return;
    }
    remove(CTRDK_SV_PENDING);
    remove(CTRDK_SV_FAILED);
    send_line(fd, "installed %016llx to %s (%lu bytes)", (unsigned long long)CTRDK_SV_TITLE_ID, CTRDK_SV_SD_CXI,
              (unsigned long)wrote);
    sv_log("supervisor: self-update written to %s (%lu bytes)", CTRDK_SV_SD_CXI, (unsigned long)wrote);
    send_line(fd, "exiting: the app's ensure() (at its start, or its heartbeat thread within 10 s) starts the new supervisor");
    set_last("self-update written (sd), exiting");
    send_line(fd, "done");
    sv_exit_requested = true;
}

static void do_push(int fd, const SvConfig* cfg, const DuHeader* h, const char* switches, const char* incoming) {
    uint64_t tid = h->title_id;
    bool self = tid == CTRDK_SV_TITLE_ID;
    if (!self) {
        if (game_tid(cfg) == 0) {
            s_game_override = tid;
        } else if (tid != game_tid(cfg)) {
            send_line(fd, "error 24 title %016llx is not the watched game %016llx", (unsigned long long)tid,
                      (unsigned long long)game_tid(cfg));
            return;
        }
    }
    sv_log("supervisor: push %016llx (%lu bytes, %s)%s", (unsigned long long)tid, (unsigned long)h->size,
           incoming[0] ? incoming : "no version text", self ? " = self-update" : "");
    char rep[200];
    if (!self) {
        sv_terminate(cfg, tid, rep, sizeof(rep)); /* always: whatever state the game is in */
        send_line(fd, "%s", rep);
    }
    if (self && !sv_file_exists(CTRDK_SV_ALLOW_NAND)) {
        self_update_sd(fd, h);
        return;
    }
    Result rc = amInit();
    if (R_FAILED(rc)) {
        push_fail(fd, 13, "amInit failed", "am-start", 0, rc);
        goto relaunch_old;
    }
    Handle cia = 0;
    rc = AM_StartCiaInstall(self ? MEDIATYPE_NAND : MEDIATYPE_SD, &cia);
    if (R_FAILED(rc)) {
        amExit();
        push_fail(fd, 13, "AM_StartCiaInstall failed", "am-start", 0, rc);
        goto relaunch_old;
    }
    send_line(fd, "ok receiving %lu", (unsigned long)h->size);
    u32 done = 0, fill = 0, woff = 0, crc = 0xFFFFFFFFu;
    while (done < h->size) {
        u32 want = CHUNK - fill;
        if (want > h->size - done) {
            want = h->size - done;
        }
        int r = recv_some(fd, s_buf + fill, want, RECV_TIMEOUT_MS);
        if (r <= 0) {
            AM_CancelCIAInstall(cia);
            amExit();
            push_fail(fd, r == 0 ? 14 : 15, r == 0 ? "connection closed" : "receive timeout", "receive", done, 0);
            goto relaunch_old;
        }
        crc = crc_update(crc, s_buf + fill, (u32)r);
        fill += (u32)r;
        done += (u32)r;
        if (fill == CHUNK || done == h->size) { /* whole 64 KiB writes at 64 KiB offsets (devupdate's finding) */
            u32 w = 0;
            rc = FSFILE_Write(cia, &w, woff, s_buf, fill, 0);
            if (R_FAILED(rc) || w != fill) {
                AM_CancelCIAInstall(cia);
                amExit();
                push_fail(fd, 17, "AM write failed", "am-write", woff, R_FAILED(rc) ? rc : (Result)(0xE0000000u | w));
                goto relaunch_old;
            }
            woff += fill;
            fill = 0;
        }
    }
    crc = ~crc;
    if (crc != h->crc) {
        AM_CancelCIAInstall(cia);
        amExit();
        push_fail(fd, 5, "crc mismatch", "crc", done, (Result)crc);
        goto relaunch_old;
    }
    send_line(fd, "installing");
    rc = AM_FinishCiaInstall(cia);
    amExit();
    if (R_FAILED(rc)) {
        push_fail(fd, 18, "AM_FinishCiaInstall failed", "am-commit", done, rc);
        goto relaunch_old;
    }
    send_line(fd, "installed %016llx", (unsigned long long)tid);
    sv_log("supervisor: installed %016llx", (unsigned long long)tid);
    if (self) {
        uint64_t g = game_tid(cfg);
        if (g != 0 && sv_game_state(g, NULL) == SV_GAME_STOPPED) {
            char sw[MAX_ARGS + 1];
            sv_server_switches(sw, sizeof(sw));
            sv_launch(cfg, g, sw, rep, sizeof(rep)); /* its ensure() starts the new supervisor */
            send_line(fd, "%s", rep);
        }
        send_line(fd, "exiting: the app's ensure() (at its start, or its heartbeat thread within 10 s) starts the new supervisor");
        set_last("self-update installed, exiting");
        send_line(fd, "done");
        sv_exit_requested = true;
        return;
    }
    sv_gpu_reset(cfg->gpureset, rep, sizeof(rep));
    send_line(fd, "%s", rep);
    rc = sv_launch(cfg, tid, switches, rep, sizeof(rep));
    send_line(fd, "%s", rep);
    set_switches(switches);
    sv_wdg_pushed();
    set_last(rep);
    if (R_FAILED(rc)) {
        send_line(fd, "error 23 installed, but the launch failed: rc=%08lx", (unsigned long)rc);
        return;
    }
    send_line(fd, "done");
    return;

relaunch_old:
    if (!self) {
        /* No rollback, but the old build runs again, so the PC can retry here or on devupdate's port. */
        sv_gpu_reset(cfg->gpureset, rep, sizeof(rep));
        char sw[MAX_ARGS + 1];
        sv_server_switches(sw, sizeof(sw));
        sv_launch(cfg, tid, sw, rep, sizeof(rep));
        sv_wdg_launched();
        sv_log("supervisor: after the failed push: %s", rep);
    }
}

/* ---- files (read-only) ---- */

/* "@sv/x" -> this module's folder, "@luma/x" -> Luma3DS's exception dumps (sdmc:/luma/dumps),
 * "@/x" or "x" -> the app's folder. false: bad path or no folder. */
static bool ro_path(const SvConfig* cfg, const char* rel, char* out, size_t n, int fd) {
    const char* root = cfg->dir;
    if (strncmp(rel, "@sv/", 4) == 0 || strcmp(rel, "@sv") == 0) {
        root = SV_DIR;
        rel += rel[3] == '/' ? 4 : 3;
    } else if (strncmp(rel, "@luma/", 6) == 0 || strcmp(rel, "@luma") == 0) {
        root = "sdmc:/luma/dumps";
        rel += rel[5] == '/' ? 6 : 5;
    } else if (strncmp(rel, "@/", 2) == 0) {
        rel += 2;
    } else if (strcmp(rel, "@") == 0) {
        rel += 1;
    }
    if (root[0] == '\0') {
        send_line(fd, "error 19 no app folder (dir= in %s; the app's ensure() writes it)", CTRDK_SV_CONFIG);
        return false;
    }
    if (rel[0] != '\0' && !sv_rel_ok(rel)) {
        send_line(fd, "error 20 bad path");
        return false;
    }
    int w = rel[0] ? snprintf(out, n, "%s/%s", root, rel) : snprintf(out, n, "%s", root);
    if (w <= 0 || (size_t)w >= n) {
        send_line(fd, "error 20 bad path");
        return false;
    }
    return true;
}

static void files_get(int fd, const SvConfig* cfg, const char* rel) {
    char path[200];
    if (!ro_path(cfg, rel, path, sizeof(path), fd)) {
        return;
    }
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        send_line(fd, "error 21 no such file %s", rel);
        return;
    }
    /* Two passes over the first n bytes: a log the game appends to keeps those bytes, so the CRC holds. */
    struct stat st;
    u32 n = fstat(fileno(f), &st) == 0 ? (u32)st.st_size : 0;
    u32 crc = 0xFFFFFFFFu, got = 0;
    while (got < n) {
        size_t want = n - got < CHUNK ? n - got : CHUNK;
        size_t r = fread(s_buf, 1, want, f);
        if (r == 0) {
            break;
        }
        crc = crc_update(crc, s_buf, (u32)r);
        got += (u32)r;
    }
    n = got;
    send_line(fd, "file %lu %08lx", (unsigned long)n, (unsigned long)~crc);
    fseek(f, 0, SEEK_SET);
    for (u32 sent = 0; sent < n;) {
        size_t want = n - sent < CHUNK ? n - sent : CHUNK;
        size_t r = fread(s_buf, 1, want, f);
        if (r == 0) {
            memset(s_buf, 0, want); /* the file shrank: the CRC on the PC fails, the framing holds */
            r = want;
        }
        send_all(fd, s_buf, r);
        sent += (u32)r;
    }
    fclose(f);
    send_line(fd, "%s", "");
    send_line(fd, "done");
}

static void files_ls(int fd, const SvConfig* cfg, const char* rel) {
    char path[200];
    if (!ro_path(cfg, rel, path, sizeof(path), fd)) {
        return;
    }
    DIR* d = opendir(path);
    if (d == NULL) {
        send_line(fd, "error 21 no such folder %s", rel);
        return;
    }
    struct dirent* e;
    int count = 0;
    while ((e = readdir(d)) != NULL && count < 500) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        char full[460];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        bool dir = false;
        long size = 0;
        if (stat(full, &st) == 0) {
            dir = S_ISDIR(st.st_mode);
            size = (long)st.st_size;
        }
        send_line(fd, "entry %c %ld %s", dir ? 'd' : 'f', size, e->d_name);
        count++;
    }
    closedir(d);
    send_line(fd, "done");
}

static void do_files(int fd, const SvConfig* cfg, const char* args) {
    const char* rel = strchr(args, ' ');
    rel = rel != NULL ? rel + 1 : "";
    if (strncmp(args, "get ", 4) == 0) {
        files_get(fd, cfg, rel);
    } else if (strncmp(args, "ls", 2) == 0 && (args[2] == '\0' || args[2] == ' ')) {
        files_ls(fd, cfg, rel);
    } else if (strncmp(args, "put", 3) == 0 || strncmp(args, "rm", 2) == 0) {
        send_line(fd, "error 20 read-only (the supervisor's files are get and ls only)");
    } else {
        send_line(fd, "error 3 unknown files command");
    }
}

/* ---- reboot, exit ---- */

static void do_reboot(int fd, const SvConfig* cfg, const char* args) {
    bool hard = sv_has_word(args, "hard");
    uint64_t tid = game_tid(cfg);
    if (sv_has_word(args, "dry")) {
        send_line(fd, "reboot dry: would call %s", hard || tid == 0 ? "APT_HardwareResetAsync" : "NS_RebootToTitle(SD, game), then APT_HardwareResetAsync");
        send_line(fd, "done");
        return;
    }
    send_line(fd, "rebooting via=%s game=%016llx", hard || tid == 0 ? "apt" : "ns", (unsigned long long)tid);
    send_line(fd, "done");
    shutdown(fd, SHUT_RDWR);
    set_last("reboot");
    char rep[160];
    sv_reboot(tid, hard, rep, sizeof(rep)); /* returns only if neither path rebooted */
    sv_log("supervisor: %s", rep);
    set_last(rep);
}

/* ---- Other titles, the debugger, autostart ---- */

static void do_title(int fd, const SvConfig* cfg, const char* args) {
    char* end = NULL;
    uint64_t tid = strtoull(args, &end, 16);
    if (tid == 0 || end == args) {
        send_line(fd, "error 3 title: <16 hex digits> [switches]");
        return;
    }
    while (*end == ' ') {
        end++;
    }
    char rep[200];
    uint64_t g = game_tid(cfg);
    if (g != 0 && sv_game_state(g, NULL) != SV_GAME_STOPPED) {
        sv_terminate(cfg, g, rep, sizeof(rep)); /* one application at a time */
        if (tid != g) {
            sv_wdg_expect_stopped();
        }
        send_line(fd, "%s", rep);
    }
    if (s_other_tid != 0 && s_other_tid != tid && sv_game_state(s_other_tid, NULL) != SV_GAME_STOPPED) {
        sv_terminate(cfg, s_other_tid, rep, sizeof(rep));
        send_line(fd, "%s", rep);
    }
    int32_t r;
    if (tid == g) {
        r = relaunch(fd, cfg, g, end, cfg->gpureset); /* the game: with its switches, the watchdog as for launch */
        s_other_tid = 0;
    } else {
        SvConfig c = *cfg;
        c.launch_pm = false;
        r = sv_launch(&c, tid, "", rep, sizeof(rep));
        remove(SV_LAUNCH_ARGS_FILE); /* the arguments file is the game's, not this title's */
        send_line(fd, "%s", rep);
        s_other_tid = tid;
        set_last(rep);
    }
    if (R_FAILED(r)) {
        send_line(fd, "error 23 launch of %016llx failed: rc=%08lx", (unsigned long long)tid, (unsigned long)r);
        return;
    }
    send_line(fd, "done");
}

static void snap_line(void* user, const char* line) { send_line(*(int*)user, "%s", line); }

static bool need_debug(int fd, const SvConfig* cfg) {
    if (cfg->debug) {
        return true;
    }
    send_line(fd, "error 25 the debugger is off (debug=0 in %s)", CTRDK_SV_CONFIG);
    return false;
}

static void do_snap(int fd, const SvConfig* cfg, const char* args) {
    if (!need_debug(fd, cfg) || !need_game(fd, cfg)) {
        return;
    }
    uint32_t pid = (uint32_t)sv_kv_int(args, "pid", 0);
    if (pid == 0 && sv_game_state(game_tid(cfg), &pid) != SV_GAME_RUNNING) {
        send_line(fd, "error 26 the game is not running");
        return;
    }
    char path[64];
    long stack = sv_kv_int(args, "stack", 256);
    int32_t r = sv_dbg_snapshot(pid, "pc", (uint32_t)(stack < 0 ? 0 : stack), !sv_has_word(args, "nosave"), snap_line,
                                &fd, NULL, NULL, 0, path, sizeof(path));
    if (path[0]) {
        send_line(fd, "saved %s", path);
    }
    if (R_FAILED(r)) {
        send_line(fd, "error 27 attach failed: rc=%08lx", (unsigned long)r);
        return;
    }
    send_line(fd, "done");
}

static void do_gdb(int fd, const SvConfig* cfg, const char* args) {
    if (!need_debug(fd, cfg) || !need_game(fd, cfg)) {
        return;
    }
    char rep[240];
    int32_t r;
    if (strncmp(args, "launch", 6) == 0) {
        const char* sw = args + 6;
        while (*sw == ' ') {
            sw++;
        }
        sv_terminate(cfg, game_tid(cfg), rep, sizeof(rep));
        send_line(fd, "%s", rep);
        sv_gpu_reset(cfg->gpureset, rep, sizeof(rep));
        send_line(fd, "%s", rep);
        r = sv_dbg_launch_attach(cfg, game_tid(cfg), sw, rep, sizeof(rep));
        set_switches(sw);
        send_line(fd, "%s", rep);
    } else {
        uint32_t pid = (uint32_t)sv_kv_int(args, "pid", 0);
        if (pid == 0 && sv_game_state(game_tid(cfg), &pid) != SV_GAME_RUNNING) {
            send_line(fd, "error 26 the game is not running (gdb launch starts it under the debugger)");
            return;
        }
        r = sv_dbg_attach_pid(pid);
        snprintf(rep, sizeof(rep), "gdb attach pid=%lu rc=%08lx", (unsigned long)pid, (unsigned long)r);
        send_line(fd, "%s", rep);
    }
    sv_log("supervisor: %s", rep);
    if (R_FAILED(r)) {
        sv_dbg_detach_all();
        send_line(fd, "error 27 the debugger could not attach (another debugger, e.g. Rosalina's, holds it?)");
        return;
    }
    set_last("gdb session");
    send_line(fd, "gdb rsp"); /* from here on the GDB remote protocol, until gdb detaches or the socket closes */
    int s = sv_dbg_gdb_serve(fd);
    sv_log("supervisor: gdb session ended (%d), game detached", s);
    set_last("gdb session ended");
    sv_wdg_launched(); /* a stopped game was not a hang */
}

/* selftest: what the module can check about itself without touching the game or PM: a line per check,
 * "selftest <name> ok|FAIL <detail>", then "selftest result=PASS|FAIL". The first thing to run on the console. */
void sv_heap_report(char* out, size_t n) __attribute__((weak)); /* main.c (the module); not in the app build */

static void do_selftest(int fd, const SvConfig* cfg) {
    int fails = 0;
#define CHECK(name, cond, ...)                                                      \
    do {                                                                            \
        bool ok_ = (cond);                                                          \
        fails += !ok_;                                                              \
        char d_[160];                                                               \
        snprintf(d_, sizeof(d_), __VA_ARGS__);                                      \
        send_line(fd, "selftest %s %s %s", name, ok_ ? "ok" : "FAIL", d_);          \
    } while (0)
    sv_log("supervisor: selftest start");
    const char* ver = cfg->version != NULL ? cfg->version : "";
    CHECK("version", ver[0] != '\0', "%s kind=%s uptime=%u", ver, cfg->kind != NULL ? cfg->kind : "?", uptime_s());
    struct in_addr ip = {(u32)gethostid()};
    CHECK("network", ip.s_addr != 0, "soc:U up, ip %s port %u (this answer came over it)", inet_ntoa(ip), (unsigned)cfg->port);
    if (sv_heap_report != NULL) {
        char hl[160];
        sv_heap_report(hl, sizeof(hl));
        CHECK("heap", strstr(hl, "soc buffer (nil)") == NULL && strstr(hl, "soc buffer 0x0") == NULL, "%s", hl);
    }
    CHECK("config", cfg->enabled, "enabled=%d game=%016llx gpureset=%d launch=%s", cfg->enabled ? 1 : 0,
          (unsigned long long)game_tid(cfg), cfg->gpureset, cfg->launch_pm ? "pm" : "ns");
    struct stat st;
    bool have_log = stat(CTRDK_SV_LOG, &st) == 0;
    CHECK("log", have_log, "%s %lu bytes", CTRDK_SV_LOG, have_log ? (unsigned long)st.st_size : 0ul);
    FILE* f = fopen(SV_DIR "/selftest.tmp", "w");
    bool sd_ok = f != NULL && fputs("x", f) >= 0;
    if (f != NULL) {
        fclose(f);
        remove(SV_DIR "/selftest.tmp");
    }
    CHECK("sd-write", sd_ok, "%s", SV_DIR);
    {
        char sl[STAGE_LEN + 32];
        sv_stage_last(sl, sizeof(sl));
        CHECK("stage", s_stage_fail == 0, "%.110s (file write failures %u)", sl, s_stage_fail);
    }
    CHECK("heartbeat-service", sv_hb_result() == 0, "%s rc %08lx sessions %lu", CTRDK_SV_SERVICE, (unsigned long)sv_hb_result(),
          (unsigned long)sv_hb_sessions());
    uint32_t pid = 0;
    int gs = sv_game_state(game_tid(cfg), &pid);
    CHECK("process-list", gs != SV_GAME_UNKNOWN, "game %s pid %lu", state_text(gs), (unsigned long)pid);
    send_line(fd, "selftest result=%s", fails == 0 ? "PASS" : "FAIL");
    sv_log("supervisor: selftest %s (%d failed)", fails == 0 ? "PASS" : "FAIL", fails);
#undef CHECK
    send_line(fd, "done");
}

static void do_autostart(int fd, const char* args) {
    char why[200];
    int on = sv_has_word(args, "on") ? 1 : sv_has_word(args, "off") ? 0 : -1;
    int r = ctrdk_sv_autostart_apply(on, true, why, sizeof(why));
    sv_log("supervisor: autostart %s: %d %s", on > 0 ? "on" : on == 0 ? "off" : "status", r, why);
    send_line(fd, "autostart %s", why);
    if (r < 0) {
        send_line(fd, "error 28 autostart refused (%d)", r);
        return;
    }
    send_line(fd, "done");
}

/* ---- Requests ---- */

static bool token_ok(const SvConfig* cfg, const char* got) {
    if (cfg->token[0] == '\0') {
        return true;
    }
    char t[33];
    memcpy(t, got, 32);
    t[32] = '\0';
    return strcmp(t, cfg->token) == 0;
}

static void handle_client(int fd, SvConfig* cfg) {
    DuHeader h;
    if (recv_all(fd, &h, sizeof(h), 10000) != 0) {
        return;
    }
    sv_config_load(cfg, false); /* game=, dir=, token= and the switches may have changed */
    sv_wdg_set_max(cfg->max_relaunches);
    sv_hb_set_debug(cfg->debug);
    int bad = du_proto_check_header(&h, MAX_ARGS);
    if (bad == 1) {
        send_line(fd, "error 1 bad header (protocol version %d expected)", DU_PROTO_VERSION);
        return;
    }
    if (!token_ok(cfg, h.token)) {
        send_line(fd, "error 2 bad token");
        return;
    }
    if (bad == 3) {
        send_line(fd, "error 3 arguments too long");
        return;
    }
    static char args[MAX_ARGS + 1];
    if (h.args_len && recv_all(fd, args, h.args_len, 10000) != 0) {
        return;
    }
    char incoming[DU_VERSION_MAX + 1];
    if (du_proto_split_args(args, h.args_len, h.flags, incoming, sizeof(incoming)) < 0) {
        incoming[0] = '\0'; /* malformed version area: the whole area is switch text */
    }
    bool act = h.cmd == CTRDK_SV_CMD_TERMINATE || h.cmd == CTRDK_SV_CMD_LAUNCH || h.cmd == CTRDK_SV_CMD_PUSH ||
               h.cmd == CTRDK_SV_CMD_REBOOT || h.cmd == CTRDK_SV_CMD_TITLE || h.cmd == CTRDK_SV_CMD_SNAP || h.cmd == CTRDK_SV_CMD_GDB;
    if (act && !sv_act_begin(60000, h.cmd == CTRDK_SV_CMD_GDB ? 4u * 3600u : 0)) {
        send_line(fd, "error 29 busy: the watchdog is recovering the game (see sv_state.txt)");
        return;
    }
    switch (h.cmd) {
    case CTRDK_SV_CMD_PING: do_ping(fd, cfg); break;
    case CTRDK_SV_CMD_STATUS: do_status(fd, cfg); break;
    case CTRDK_SV_CMD_TERMINATE: do_terminate(fd, cfg, args); break;
    case CTRDK_SV_CMD_LAUNCH: do_launch(fd, cfg, args); break;
    case CTRDK_SV_CMD_PUSH: do_push(fd, cfg, &h, args, incoming); break;
    case CTRDK_SV_CMD_FILES: do_files(fd, cfg, args); break;
    case CTRDK_SV_CMD_WATCH: do_watch(fd, args); break;
    case CTRDK_SV_CMD_REBOOT: do_reboot(fd, cfg, args); break;
    case CTRDK_SV_CMD_TITLE: do_title(fd, cfg, args); break;
    case CTRDK_SV_CMD_SNAP: do_snap(fd, cfg, args); break;
    case CTRDK_SV_CMD_GDB: do_gdb(fd, cfg, args); break;
    case CTRDK_SV_CMD_AUTOSTART: do_autostart(fd, args); break;
    case CTRDK_SV_CMD_SELFTEST: do_selftest(fd, cfg); break;
    case CTRDK_SV_CMD_EXIT:
        send_line(fd, "exiting");
        send_line(fd, "done");
        set_last("exit requested");
        sv_log("supervisor: exit requested by the PC");
        sv_exit_requested = true;
        break;
    default:
        send_line(fd, "error 4 unknown command %u (supervisor: ping status terminate launch push files watch reboot exit title snap gdb autostart)",
                  (unsigned)h.cmd);
        break;
    }
    if (act) {
        sv_act_end();
    }
}

void sv_serve(SvConfig* cfg, volatile bool* quit) {
    crc_init();
    sv_wdg_init(cfg); /* idempotent: the module's main() did it before the network */
    int listen_fd = -1;
    bool announced = false;
    while (!*quit && !sv_exit_requested) {
        if (listen_fd < 0) {
            listen_fd = open_listener(cfg->port);
            if (listen_fd < 0) {
                svcSleepThread(1000000000LL);
                continue;
            }
            announced = false;
        }
        if (!announced) {
            long ip = gethostid();
            if (ip != 0 && ip != -1) {
                sv_log("supervisor: listening on %s:%u", inet_ntoa((struct in_addr){(u32)ip}), (unsigned)cfg->port);
                announced = true;
            }
        }
        struct pollfd p = {listen_fd, POLLIN, 0};
        int r = poll(&p, 1, 500);
        if (r < 0) {
            /* The network went away (sleep, Wi-Fi lost): open the listener again. */
            close(listen_fd);
            listen_fd = -1;
            svcSleepThread(1000000000LL);
            continue;
        }
        if (r == 0 || !(p.revents & POLLIN)) {
            continue;
        }
        int fd = accept(listen_fd, NULL, NULL);
        if (fd < 0) {
            continue;
        }
        handle_client(fd, cfg);
        close(fd);
    }
    if (listen_fd >= 0) {
        close(listen_fd);
    }
}

void sv_server_init_clock(void) { s_start_tick = svcGetSystemTick(); }
