/* ctr-devkit devupdate: see include/ctrdk/devupdate.h and README.md.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * Threads: the server (accepts one client at a time, blocks in poll) and
 * the recovery thread (dormant on an event until devupdate_enter_recovery),
 * both made at devupdate_start on the configured core. Nothing is
 * allocated after devupdate_start: the transfer buffer is static, the
 * socket buffer is reserved at start.
 *
 * Protocol v1 (little-endian), client to device:
 *   0  char magic[4] "CDU1"
 *   4  u16 version (1)
 *   6  u16 command: 1 ping, 2 push, 3 restart, 4 report, 5 launch, 6 files,
 *      7 queue (6 and 7: the argument text is "put <path>", "get <path>",
 *      "ls <dir>", "rm <path>" or "add", "list", "clear", "start", "status";
 *      put and add carry a payload with size and CRC32 as for push; see
 *      files.c and queue.c)
 *   8  u32 flags: bit 0 relaunch this title after a push, bit 1 jump to the
 *      pushed (or given) title after a push
 *      bit 2: the argument area starts with a version text for the incoming build
 *      (one length byte, then that many characters; args_len counts it; see proto.c)
 *      bit 3: push through the SD card: the CIA is written to files_dir/stage.cia first
 *      (through the app's store), read back and CRC-checked, then installed from there
 *  12  u32 payload size (the CIA)
 *  16  u32 payload CRC32 (zlib's)
 *  20  u32 argument length (switch text for the next launch)
 *  24  u64 title ID (push: the CIA's, from the PC tool; launch: the target)
 *  32  char token[32] (zero padded)
 *  then the arguments, then the payload.
 * Device to client: text lines; the last is "done" or "error <code> <text>".
 */
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/iosupport.h>
#include <sys/socket.h>

#include <3ds.h>

#include "ctrdk/devupdate.h"
#include "internal.h"
#include "proto.h"

/* Azahar cannot do an APT application jump. A test harness that wants to
 * emulate the relaunch creates EMU_MARKER; the library then also writes the
 * next launch's arguments to EMU_ARGS when it relaunches, and the harness
 * starts the title again, which reads (and deletes) that file when APT gave it
 * no arguments. On a console neither file exists. */
#define EMU_MARKER "sdmc:/3ds/ctrdk-emulate-relaunch"
#define EMU_ARGS "sdmc:/3ds/ctrdk-launch-args.txt"
#define NSBOOT_MARK "sdmc:/3ds/ctrdk-nsboot.txt" /* written by devupdate_reboot_own_title just before NS_RebootToTitle */
#define NSBOOT_WINDOW_S 300 /* reboot + boot takes about 60 s; a mark older than this is a failed reboot */

#define ARG_PREFIX "ctrdk:"
#define ARG_PREFIX_LEN 6
#define DELIVER_BYTES 0x300
#define CHUNK 0x10000
#define LOG_TAIL 8192
#define THREAD_STACK 0x6000
#define THREAD_PRIO 0x30

typedef DuHeader Header;
#define CMD_PING DU_CMD_PING
#define CMD_PUSH DU_CMD_PUSH
#define CMD_RESTART DU_CMD_RESTART
#define CMD_REPORT DU_CMD_REPORT
#define CMD_LAUNCH DU_CMD_LAUNCH
#define CMD_FILES DU_CMD_FILES
#define CMD_QUEUE DU_CMD_QUEUE
#define CMD_SET DU_CMD_SET
#define CMD_REBOOT DU_CMD_REBOOT
#define CMD_DUMP DU_CMD_DUMP
#define FLAG_RELAUNCH DU_FLAG_RELAUNCH
#define FLAG_LAUNCH DU_FLAG_LAUNCH
#define FLAG_VERSION DU_FLAG_VERSION
#define FLAG_STAGE DU_FLAG_STAGE

static DevUpdateConfig s_cfg;
static bool s_running;
static Thread s_server, s_recovery_thread;
static LightEvent s_recovery_ev;
static volatile int s_quit, s_recovery, s_paused, s_sleeping, s_reopen;
static int s_listen = -1;
static u32* s_soc_buf;
static bool s_own_soc;
static bool s_soc_buf_given; /* the app's own socket buffer (DevUpdateConfig.soc_buffer): never freed here */
static bool s_am_ok;
static Result s_am_rc;
static u64 s_title_id;
static aptHookCookie s_cookie;
static const char* s_report;
static char s_incoming[DU_VERSION_MAX + 1]; /* the PC tool's version text of the build being pushed ("" = none) */
static char s_from[48];     /* the build that relaunched us (deliver argument ctrdk_from=) */

static u8 s_buf[CHUNK] __attribute__((aligned(64)));
static u32 s_crc_table[256];

/* The next launch: target and deliver arguments ("ctrdk:" + switch text). */
static char s_next_args[DELIVER_BYTES];
static u64 s_jump_tid;
static bool s_jump_self = true;
static volatile bool s_pending, s_relaunch_req;

static void log_msg(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_msg(int level, const char* fmt, ...) {
    if (s_cfg.log == NULL) {
        return;
    }
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    s_cfg.log(level, buf, s_cfg.user);
}

/* ---- CRC32 (zlib's polynomial) ---- */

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

/* ---- Sockets ---- */

static void send_all(int fd, const char* s, size_t n) {
    while (n > 0) {
        int r = send(fd, s, n, 0);
        if (r <= 0) {
            return;
        }
        s += r;
        n -= (size_t)r;
    }
}

static void send_line(int fd, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void send_line(int fd, const char* fmt, ...) {
    char buf[256];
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
    du_view_error_line(buf, (size_t)n);
    send_all(fd, buf, (size_t)n);
}

/* Up to n bytes: >0 got, 0 closed, -1 timeout or error, -2 the console
 * went to sleep. */
static int recv_some(int fd, void* buf, size_t n, int timeout_ms) {
    for (int waited = 0; waited < timeout_ms; waited += 250) {
        if (s_sleeping) {
            return -2;
        }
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
    u8* p = buf;
    while (n > 0) {
        int r = recv_some(fd, p, n, timeout_ms);
        if (r <= 0) {
            return r == 0 ? -1 : r;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static bool open_listener(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(s_cfg.port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 2) < 0) {
        log_msg(0, "devupdate: bind/listen on port %u failed, errno %d", (unsigned)s_cfg.port, errno);
        close(fd);
        return false;
    }
    s_listen = fd;
    return true;
}

static void close_listener(void) {
    int fd = s_listen;
    s_listen = -1;
    if (fd >= 0) {
        close(fd);
    }
}

/* ---- The next launch ---- */

static void set_next(bool self, u64 tid, const char* args) {
    memset(s_next_args, 0, sizeof(s_next_args));
    memcpy(s_next_args, ARG_PREFIX, ARG_PREFIX_LEN);
    size_t cap = sizeof(s_next_args) - ARG_PREFIX_LEN - 1;
    size_t len = strnlen(args, cap + 1);
    if (len > cap) {
        len = cap;
        log_msg(1, "next-launch arguments truncated to %u bytes", (unsigned)cap);
    }
    memcpy(s_next_args + ARG_PREFIX_LEN, args, len); /* s_next_args was zeroed: the string stays terminated */
    s_jump_self = self;
    s_jump_tid = tid;
}

/* devupdate_prepare_relaunch and devupdate_relaunch (the chainloader, the args file, exit()) live in exitprims.c with
 * the library's other process-ending primitives; these accessors give them the next launch. */
const char* du_next_args(size_t* size) {
    *size = sizeof(s_next_args);
    return s_next_args;
}
bool du_next_self(void) { return s_jump_self; }
uint64_t du_next_tid(void) { return s_jump_tid; }
void du_relaunch_clear(void) { s_relaunch_req = false; }
const char* du_emu_args_path(void) { return EMU_ARGS; }
const char* du_nsboot_mark_path(void) { return NSBOOT_MARK; }

uint64_t devupdate_next_title(void) { return s_jump_self ? s_title_id : s_jump_tid; }

uint64_t devupdate_title_id(void) { return s_title_id; }
static volatile bool s_exiting;
/* The server finishes the request it is in (it only asks the app for an exit and returns), then its loop ends: it never
 * ends the process. devupdate_stop joins it. */
void devupdate_exit_begin(void) {
    s_exiting = true;
    s_quit = 1;
}
bool devupdate_pending(void) { return s_pending; }
bool devupdate_relaunch_requested(void) { return s_relaunch_req; }
bool devupdate_running(void) { return s_running; }
bool devupdate_in_recovery(void) { return s_recovery != 0; }

static bool s_launched;

const char* devupdate_incoming_version(void) { return s_incoming; }

const char* devupdate_launch_from(void) {
    const char* a = devupdate_launch_args();
    const char* p = strstr(a, "ctrdk_from=");
    s_from[0] = '\0';
    if (p != NULL) {
        size_t i = 0;
        for (p += 11; *p != '\0' && *p != ' ' && i + 1 < sizeof(s_from); p++) {
            s_from[i++] = *p == '_' ? ' ' : *p;
        }
        s_from[i] = '\0';
    }
    return s_from;
}

bool devupdate_launched(void) {
    devupdate_launch_args();
    return s_launched;
}

static Result s_recv_rc;
static bool s_recv_got, s_recv_prefix;
static u8 s_recv_head[16];
static u64 s_recv_sender;
static bool s_ns_boot;
bool devupdate_launched_by_ns_reboot(void) {
    devupdate_launch_args();
    return s_ns_boot;
}
static int s_file_state = -1; /* -1 not looked, 0 absent, 1 stale, 2 read with prefix, 3 read without prefix */
static long s_file_age;
void devupdate_launch_args_file(int* state, long* age) { *state = s_file_state; *age = s_file_age; }
const u8* devupdate_launch_args_head(uint64_t* sender) { *sender = s_recv_sender; return s_recv_head; }
/* Diagnostics of the one APT_ReceiveDeliverArg (why a relaunch came back without its switches). */
void devupdate_launch_args_diag(int32_t* rc, bool* received, bool* prefix) {
    devupdate_launch_args();
    *rc = s_recv_rc;
    *received = s_recv_got;
    *prefix = s_recv_prefix;
}

const char* devupdate_launch_args(void) {
    static char args[DELIVER_BYTES + 1];
    static bool read;
    if (read) {
        return args;
    }
    read = true;
    /* NS_RebootToTitle starts this process with no HOME Menu in the system: an application jump (aptExit chainload)
     * from it has no HOME Menu to run it and hangs the console. The mark says our own reboot started this process. */
    {
        FILE* mf = fopen(NSBOOT_MARK, "r");
        if (mf != NULL) {
            char mb[48];
            size_t mg = fread(mb, 1, sizeof(mb) - 1, mf);
            fclose(mf);
            remove(NSBOOT_MARK);
            mb[mg] = '\0';
            long long mt = mb[0] == '@' ? strtoll(mb + 1, NULL, 10) : 0;
            long age = (long)(time(NULL) - mt);
            s_ns_boot = mt != 0 && age >= -5 && age <= NSBOOT_WINDOW_S;
        }
    }
    static u8 buf[DELIVER_BYTES];
    u8 hmac[0x20];
    u64 sender = 0;
    bool received = false;
    memset(buf, 0, sizeof(buf));
    Result r = APT_ReceiveDeliverArg(buf, sizeof(buf), hmac, &sender, &received);
    s_recv_rc = r;
    s_recv_got = received;
    s_recv_prefix = received && memcmp(buf, ARG_PREFIX, ARG_PREFIX_LEN) == 0;
    memcpy(s_recv_head, buf, sizeof(s_recv_head));
    s_recv_sender = sender;
    if (R_SUCCEEDED(r) && received && memcmp(buf, ARG_PREFIX, ARG_PREFIX_LEN) == 0) {
        size_t n = strnlen((const char*)buf + ARG_PREFIX_LEN, sizeof(buf) - ARG_PREFIX_LEN);
        memcpy(args, buf + ARG_PREFIX_LEN, n);
        args[n] = '\0';
        s_launched = true;
        remove(EMU_ARGS); /* the deliver argument came through: the fallback file of this relaunch is not needed */
    } else {
        /* The Azahar harness's stand-in for deliver arguments, and the console fallback (emu_write_args). Only a
         * file written in the last 120 s counts: a start from the HOME Menu later must not take old switches. */
        /* The file is "@<seconds>\n" + "ctrdk:..." (written by emu_write_args; counts for 120 s, so a later start
         * from the HOME Menu does not take old switches), or plain "ctrdk:..." from the Azahar harness (EMU_MARKER). */
        FILE* f = fopen(EMU_ARGS, "r");
        s_file_state = f != NULL ? 3 : 0;
        if (f != NULL) {
            size_t got = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            remove(EMU_ARGS);
            buf[got] = '\0';
            const char* a = (const char*)buf;
            bool ok = false;
            if (buf[0] == '@') {
                long long t = strtoll(a + 1, NULL, 10);
                s_file_age = (long)(time(NULL) - t);
                ok = s_file_age >= -5 && s_file_age <= (s_ns_boot ? NSBOOT_WINDOW_S : 120);
                const char* nl = strchr(a, '\n');
                a = nl != NULL ? nl + 1 : a + got;
                if (!ok) {
                    s_file_state = 1;
                }
            } else {
                ok = access(EMU_MARKER, F_OK) == 0;
            }
            size_t n = strlen(a);
            if (ok && n >= ARG_PREFIX_LEN && memcmp(a, ARG_PREFIX, ARG_PREFIX_LEN) == 0) {
                s_file_state = 2;
                memcpy(args, a + ARG_PREFIX_LEN, n - ARG_PREFIX_LEN + 1);
                s_launched = true;
            }
        }
    }
    return args;
}

/* Recovery ends the process. The chainloader is set when relaunching. */
static void recovery_exit(bool relaunch) __attribute__((noreturn));
static void recovery_exit(bool relaunch) {
    if (relaunch && s_cfg.on_recovery_exit == NULL) {
        devupdate_prepare_relaunch(); /* an app with an exit controller sets the chainloader in its last step */
    }
    log_msg(1, "devupdate: recovery ends the process (%s)", relaunch ? "relaunch" : "exit");
    if (s_cfg.on_recovery_exit != NULL) {
        s_cfg.on_recovery_exit(relaunch, s_cfg.user);
        for (;;) {
            svcSleepThread(1000000000LL); /* the app's exit controller ends the process */
        }
    }
    du_end_process(relaunch); /* the library's fallback, for an app without an exit controller (exitprims.c) */
}

/* ---- Requests ---- */

static void status(DevUpdatePhase phase, u32 done, u32 total, const char* text) {
    if (s_cfg.on_status != NULL) {
        s_cfg.on_status(phase, done, total, text, s_cfg.user);
    }
    du_screen_status();
}

void du_notify(int phase, uint32_t done, uint32_t total, const char* text) {
    status((DevUpdatePhase)phase, done, total, text);
}

static volatile bool s_busy; /* between begin and resume: the update holds the app */

bool devupdate_busy(void) { return s_busy; }

static void begin(bool recovery) {
    s_busy = true;
    if (!recovery && s_cfg.screen != NULL) {
        du_screen_claim(true); /* the updater screen owns the bottom screen from here */
        du_screen_status();    /* drawn during the pause wait too (the pause may take seconds) */
        if (s_cfg.screen->pause != NULL) {
            devupdate_step_begin("pause game");
            bool parked = du_screen_pause();
            devupdate_step_end(true, parked ? "at frame boundary" : "still running");
        }
    }
    if (!recovery && s_cfg.on_begin != NULL) {
        s_cfg.on_begin(s_cfg.user); /* the app adds its own steps (pause, audio) from there */
    }
}

static void resume(bool recovery) {
    du_view_finish(); /* no-op after a failure: the failure stays on the screen */
    if (!recovery && s_cfg.on_resume != NULL) {
        s_cfg.on_resume(s_cfg.user);
    }
    if (!recovery) {
        du_screen_resume();
        du_screen_claim(false); /* released: the app repaints its bottom screen */
    }
    s_busy = false;
}

/* One log line per blocking call of the hand-over, with the ms since its start (docs/PORT_3DS_EXIT_ROOTCAUSE.md 12:
 * the server thread was blocked 12-13 s in here on the console and the logs did not say where). */
static u64 s_ho_t0;
static void ho_step(const char* step) {
    log_msg(2, "devupdate: hand-over %s done %lu ms", step,
            (unsigned long)((svcGetSystemTick() - s_ho_t0) / (SYSCLOCK_ARM11 / 1000u)));
}

/* After a push, a restart or a launch: hands over to the next launch. */
static void hand_over(int fd, bool self, u64 tid, const char* args, bool recovery) {
    s_ho_t0 = svcGetSystemTick();
    char with_from[DEVUPDATE_MAX_ARGS + 64];
    if (self && s_cfg.version != NULL && strlen(args) + strlen(s_cfg.version) + 16 < sizeof(with_from)) {
        /* the running build's stamp travels to the next launch, spaces as '_' */
        char* o = with_from + snprintf(with_from, sizeof(with_from), "%s%sctrdk_from=", args, args[0] ? " " : "");
        for (const char* c = s_cfg.version; *c != '\0'; c++) {
            *o++ = *c == ' ' ? '_' : *c;
        }
        *o = '\0';
        args = with_from;
    }
    set_next(self, tid, args);
    ho_step("set_next");
    /* A crash during the request moved the process into recovery mode: the app's exit path is gone (its game
     * thread crashed or hangs), so recovery's exit does the relaunch. */
    recovery = recovery || s_recovery;
    du_view_main(du_view()->nmain > 0 ? du_view()->nmain - 1 : 0); /* the last main stage is the hand-over */
    if (recovery) {
        if (self) {
            du_view_step("restart game (recovery exit)");
        } else {
            du_view_step("start title %016llx", (unsigned long long)tid);
        }
        if (fd >= 0) {
            send_line(fd, self ? "relaunching" : "launching %016llx", (unsigned long long)tid);
            send_line(fd, "done");
            shutdown(fd, SHUT_RDWR);
            close(fd);
        }
        recovery_exit(true);
    }
    bool now = s_cfg.on_ready != NULL ? s_cfg.on_ready(s_cfg.user) : true;
    ho_step("on_ready");
    if (!now) {
        du_view_event(true, "", "relaunch deferred by the app");
        du_view_finish();
        if (fd >= 0) {
            send_line(fd, "relaunch deferred");
            send_line(fd, "done");
        }
        return;
    }
    if (fd >= 0) {
        if (self) {
            send_line(fd, "relaunching");
        } else {
            send_line(fd, "launching %016llx", (unsigned long long)tid);
        }
        send_line(fd, "done");
        shutdown(fd, SHUT_RDWR);
    }
    ho_step("reply");
    /* No deadline here: a second thread that ends the process on a timer raced the app's own exit (docs/
     * PORT_3DS_EXIT_ROOTCAUSE.md). The app's one exit controller owns the bound, and its last-resort guard the rest. */
    log_msg(2, "devupdate: relaunch requested (%s, args \"%s\")", self ? "this title" : "another title",
            s_next_args + ARG_PREFIX_LEN);
    if (self) {
        du_view_step("restart game (app relaunch)"); /* the app ends and APT starts this title again */
    } else {
        du_view_step("start title %016llx", (unsigned long long)tid);
    }
    ho_step("log + view step");
    status(DEVUPDATE_PH_RELAUNCHING, 0, 0, s_next_args + ARG_PREFIX_LEN);
    ho_step("status (updater redraw)");
    s_relaunch_req = true;
    if (s_cfg.on_relaunch != NULL) {
        if (!(envIsHomebrew() && !s_jump_self) && s_cfg.on_exit_request == NULL) {
            devupdate_prepare_relaunch(); /* the app's exit() then runs aptExit, which chainloads */
            ho_step("prepare_relaunch (args file, chainloader)");
        } /* an app with on_exit_request sets the chainloader in its exit controller's last state */
        s_cfg.on_relaunch(s_cfg.user);
        ho_step("on_relaunch");
    }
}

/* Where a chunk of the CIA goes: AM's install handle, or the staging file on the card. */
typedef struct {
    Handle cia;       /* AM */
    const char* part; /* staging: the .part file (through the app's store) */
    Result rc;        /* the last AM or store result */
} Sink;

/* AM result 0xC8E083FC: level status, summary invalid argument, module AM, description "already exists". */
#define DU_AM_ALREADY_INSTALLED 0xC8E083FCu
#define DU_ERR_ALREADY_INSTALLED 26 /* the reply "error 26 already installed ...": the PC tool relaunches only */

static u64 s_push_t0; /* svcGetSystemTick at the start of do_push: the timing log lines count from here */

static u32 push_ms(void) { return (u32)((svcGetSystemTick() - s_push_t0) / (SYSCLOCK_ARM11 / 1000)); }

static bool sink_am(Sink* k, u32 off, const u8* p, u32 n) {
    u32 written = 0;
    k->rc = FSFILE_Write(k->cia, &written, off, p, n, 0);
    if (off == 0) {
        log_msg(2, "devupdate: timing: first write to AM done %lu ms after the request", (unsigned long)push_ms());
    }
    if (R_SUCCEEDED(k->rc) && written != n) {
        k->rc = 0xE0000000u | written; /* a short write: report the length that went in */
    }
    return R_SUCCEEDED(k->rc);
}

static bool sink_store(Sink* k, u32 off, const u8* p, u32 n) {
    k->rc = (Result)du_store_write(k->part, off, p, n);
    return k->rc == 0;
}

/* Exactly n bytes from the socket into buf: 0, or the failure of recv_some (0 = closed -> -4). */
static int recv_fill(int fd, u8* buf, u32 n) {
    u32 got = 0;
    while (got < n) {
        int r = recv_some(fd, buf + got, n - got, 15000);
        if (r <= 0) {
            return r == 0 ? -4 : r;
        }
        got += (u32)r;
    }
    return 0;
}

enum { PUMP_OK = 0, PUMP_SLEEP = -2, PUMP_CLOSED = -4, PUMP_TIMEOUT = -1, PUMP_SINK = -5 };

/* Receives the payload into the sink. Every write is a full CHUNK (64 KiB) except the last: AM sees a
 * fixed, aligned write pattern whatever the network's segments do. Returns a PUMP_ code; *done is the
 * offset reached, *crc the running CRC. */
static int pump_socket(int fd, u32 size, Sink* k, bool (*sink)(Sink*, u32, const u8*, u32), u32* done, u32* crc) {
    u32 next_report = 1u << 20;
    *done = 0;
    *crc = 0xFFFFFFFFu;
    du_view_bytes(0, size, DEVUPDATE_PH_RECEIVING);
    while (*done < size) {
        u32 want = size - *done < CHUNK ? size - *done : CHUNK;
        int r = recv_fill(fd, s_buf, want);
        if (r != 0) {
            return r;
        }
        *crc = crc_update(*crc, s_buf, want);
        if (!sink(k, *done, s_buf, want)) {
            return PUMP_SINK;
        }
        *done += want;
        if (*done >= next_report || *done == size) {
            send_line(fd, "progress %lu %lu", (unsigned long)*done, (unsigned long)size);
            next_report = *done + (1u << 20);
        }
        if (s_cfg.on_progress != NULL) {
            s_cfg.on_progress(*done, size, s_cfg.user);
        }
        du_view_bytes(*done, size, DEVUPDATE_PH_RECEIVING); /* each chunk; on_status at most ~8 times a second */
    }
    return PUMP_OK;
}

/* Staged CIA: reads the file in chunks, into the sink (AM) or just for the CRC (sink NULL). */
static int pump_file(FILE* f, u32 size, Sink* k, u32* done, u32* crc, DevUpdatePhase phase) {
    *done = 0;
    *crc = 0xFFFFFFFFu;
    du_view_bytes(0, size, phase);
    while (*done < size) {
        u32 want = size - *done < CHUNK ? size - *done : CHUNK;
        if (fread(s_buf, 1, want, f) != want) {
            return PUMP_CLOSED;
        }
        *crc = crc_update(*crc, s_buf, want);
        if (k != NULL && !sink_am(k, *done, s_buf, want)) {
            return PUMP_SINK;
        }
        *done += want;
        du_view_bytes(*done, size, phase);
    }
    return PUMP_OK;
}

/* One failed push: the status screen, the reply line (error code, what failed, the AM or store result
 * and the stage), and the log. The install is already cancelled and the old install is untouched. */
static void push_fail(int fd, int code, const char* stage, u32 at, Result rc, const char* what) {
    du_view_fail(code, stage, at, rc, what);
    send_line(fd, "error %d %s: stage=%s at=%lu rc=%08lx (install cancelled, old install kept)", code, what, stage,
              (unsigned long)at, (unsigned long)rc);
    log_msg(0, "devupdate: push failed: %s, stage %s, at %lu, rc %08lx", what, stage, (unsigned long)at,
            (unsigned long)rc);
}

static void crc_fail(int fd, const char* stage, u32 done, u32 got, u32 want) {
    char what[64];
    snprintf(what, sizeof(what), "crc mismatch, received %08lx header %08lx", (unsigned long)got, (unsigned long)want);
    push_fail(fd, 5, stage, done, 0, what);
}

/* The error for a PUMP_ code from the receiving stage. */
static void pump_fail(int fd, int pr, const char* stage, u32 done, Result rc) {
    switch (pr) {
    case PUMP_SLEEP: push_fail(fd, 16, stage, done, rc, "sleep"); break;
    case PUMP_CLOSED: push_fail(fd, 14, stage, done, rc, "connection closed"); break;
    case PUMP_TIMEOUT: push_fail(fd, 15, stage, done, rc, "receive timeout"); break;
    default: push_fail(fd, 17, stage, done, rc, "write failed"); break;
    }
}

static void stage_path(char* path, size_t n, const char* suffix) {
    char rel[24];
    snprintf(rel, sizeof(rel), "stage.cia%s", suffix);
    du_files_path(path, n, rel);
}

/* Stage: the CIA goes to files_dir/stage.cia on the card, is read back and CRC-checked, and only then
 * is AM fed from the file. A slow or broken network can then not break AM's stream. Returns the open
 * file (or NULL after an error reply). */
static FILE* stage_receive(int fd, const Header* h, char* path, size_t path_n) {
    char part[200];
    stage_path(path, path_n, "");
    stage_path(part, sizeof(part), ".part");
    du_files_mkdirs("stage.cia");
    Sink k = {0, part, 0};
    send_line(fd, "staging %lu", (unsigned long)h->size);
    du_view_step("SD: create staging file");
    if (!sink_store(&k, 0, s_buf, 0)) { /* creates or empties it */
        push_fail(fd, 17, "stage-create", 0, k.rc, "cannot create the staging file");
        return NULL;
    }
    du_view_end(true, NULL);
    u32 done, crc;
    du_view_step("receive CIA -> SD");
    int pr = pump_socket(fd, h->size, &k, sink_store, &done, &crc);
    if (pr != PUMP_OK) {
        du_store_remove(part);
        pump_fail(fd, pr, "stage-receive", done, k.rc);
        return NULL;
    }
    crc = ~crc;
    char size_note[DEVUPDATE_STEP_NOTE];
    devupdate_fmt_bytes(size_note, sizeof(size_note), h->size, 0);
    du_view_end(true, "%s", size_note);
    du_view_step("verify CRC (received)");
    if (crc != h->crc) {
        du_store_remove(part);
        crc_fail(fd, "stage-receive", done, crc, h->crc);
        return NULL;
    }
    du_view_end(true, "%08lx", (unsigned long)crc);
    du_view_step("SD: flush + rename");
    du_store_flush();
    if (du_store_rename(part, path) != 0) {
        du_store_remove(part);
        push_fail(fd, 17, "stage-rename", done, 0, "cannot rename the staging file");
        return NULL;
    }
    du_store_flush();
    du_view_end(true, NULL);
    du_view_step("SD: read back + verify CRC");
    status(DEVUPDATE_PH_CHECKING, 0, h->size, NULL);
    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        push_fail(fd, 17, "stage-open", 0, (Result)errno, "cannot read the staging file back");
        return NULL;
    }
    pr = pump_file(f, h->size, NULL, &done, &crc, DEVUPDATE_PH_CHECKING);
    crc = ~crc;
    if (pr != PUMP_OK || crc != h->crc) {
        fclose(f);
        du_store_remove(path);
        du_store_flush();
        crc_fail(fd, "stage-verify", done, crc, h->crc);
        return NULL;
    }
    du_view_end(true, "%08lx", (unsigned long)crc);
    fseek(f, 0, SEEK_SET);
    send_line(fd, "staged %lu crc %08lx", (unsigned long)h->size, (unsigned long)crc);
    log_msg(2, "devupdate: staged %lu bytes on the card, crc ok", (unsigned long)h->size);
    return f;
}

static void do_push(int fd, const Header* h, const char* args, bool recovery) {
    s_push_t0 = svcGetSystemTick();
    if (envIsHomebrew() && !s_cfg.allow_3dsx_install) {
        send_line(fd, "error 10 this app runs as a 3dsx: CIA installs are off (use 3dslink, or the bootstrap)");
        return;
    }
    if (!s_am_ok) {
        send_line(fd, "error 11 am:net is not available (amInit %08lx)", (unsigned long)s_am_rc);
        return;
    }
    if (h->size == 0) {
        send_line(fd, "error 12 empty payload");
        return;
    }
    if ((h->flags & FLAG_LAUNCH) && h->title_id == 0) {
        send_line(fd, "error 3 launch after push needs the title ID");
        return;
    }
    bool stage = (h->flags & FLAG_STAGE) != 0;
    if (stage && !du_files_enabled()) {
        send_line(fd, "error 19 this app has no files folder: --stage needs one");
        return;
    }
    send_line(fd, "ok receiving %lu", (unsigned long)h->size);
    log_msg(2, "devupdate: receiving %lu bytes for %016llx%s", (unsigned long)h->size, (unsigned long long)h->title_id,
            stage ? " (staged on the card)" : "");
    /* The main stages, as this request asks for them; the hand-over only if a relaunch or a launch follows. */
    const char* plan[3];
    int nplan = 0;
    plan[nplan++] = stage ? "Receive CIA to SD" : "Receive CIA";
    plan[nplan++] = stage ? "Install CIA from SD" : "Install CIA";
    if (h->flags & FLAG_LAUNCH) {
        plan[nplan++] = h->title_id == s_title_id ? "Restart game" : "Start title";
    } else if (h->flags & FLAG_RELAUNCH) {
        plan[nplan++] = "Restart game";
    }
    du_view()->staged = stage;
    du_view_plan(nplan, plan);
    begin(recovery);
    du_view_main(0);
    FILE* sf = NULL;
    char spath[200] = "";
    char size_note[DEVUPDATE_STEP_NOTE];
    devupdate_fmt_bytes(size_note, sizeof(size_note), h->size, 0);
    if (stage) {
        sf = stage_receive(fd, h, spath, sizeof(spath));
        if (sf == NULL) {
            resume(recovery);
            return;
        }
        du_view_main(1);
    }
    Handle cia = 0;
    Sink k = {0, NULL, 0};
    u32 done = 0, crc = 0;
    int pr;
    du_view_step("AM: start CIA install");
    Result rc = AM_StartCiaInstall(MEDIATYPE_SD, &cia);
    if (R_FAILED(rc)) {
        /* A slot left over from an earlier install may still be closing: AM gives no handle to cancel it with,
         * so wait a moment and ask once more. */
        svcSleepThread(500000000LL);
        rc = AM_StartCiaInstall(MEDIATYPE_SD, &cia);
    }
    if (R_FAILED(rc)) {
        push_fail(fd, 13, "am-start", 0, rc, "AM_StartCiaInstall failed");
        goto fail_cleanup;
    }
    log_msg(2, "devupdate: timing: AM_StartCiaInstall done %lu ms after the request", (unsigned long)push_ms());
    du_view_end(true, NULL);
    k.cia = cia;
    if (stage) {
        du_view_step("AM: write CIA from SD");
        status(DEVUPDATE_PH_INSTALLING, 0, h->size, NULL);
        pr = pump_file(sf, h->size, &k, &done, &crc, DEVUPDATE_PH_INSTALLING);
        fclose(sf);
        sf = NULL;
    } else {
        du_view_step("receive CIA -> AM");
        pr = pump_socket(fd, h->size, &k, sink_am, &done, &crc);
    }
    if (pr != PUMP_OK) {
        AM_CancelCIAInstall(cia);
        if (pr == PUMP_SINK && (u32)k.rc == DU_AM_ALREADY_INSTALLED) {
            /* AM refuses the first write when this title and version are already installed (and running). */
            push_fail(fd, DU_ERR_ALREADY_INSTALLED, stage ? "am-write-staged" : "am-write", done, k.rc,
                      "already installed");
            goto fail_cleanup;
        }
        pump_fail(fd, pr, stage ? "am-write-staged" : "am-write", done, k.rc);
        log_msg(0, "devupdate: transfer failed (%d) after %lu bytes, install cancelled", pr, (unsigned long)done);
        goto fail_cleanup;
    }
    du_view_end(true, "%s", size_note);
    du_view_main(1); /* the bytes are in AM: the install proper (check and commit) */
    crc = ~crc;
    du_view_step("verify CRC");
    status(DEVUPDATE_PH_CHECKING, done, h->size, NULL);
    if (crc != h->crc) {
        AM_CancelCIAInstall(cia);
        crc_fail(fd, "crc", done, crc, h->crc);
        goto fail_cleanup;
    }
    du_view_end(true, "%08lx", (unsigned long)crc);
    send_line(fd, "installing");
    du_view_step("AM: finish install + commit");
    status(DEVUPDATE_PH_INSTALLING, done, h->size, NULL);
    rc = AM_FinishCiaInstall(cia); /* moves the handle to AM: nothing to cancel after this, a failed commit leaves the old install */
    if (R_FAILED(rc)) {
        push_fail(fd, 18, "am-commit", done, rc, "AM_FinishCiaInstall failed");
        goto fail_cleanup;
    }
    du_view_end(true, NULL);
    if (stage) {
        du_view_step("SD: remove staged copy");
        du_store_remove(spath);
        du_store_flush();
        du_view_end(true, NULL);
    }
    send_line(fd, "installed %016llx", (unsigned long long)h->title_id);
    log_msg(2, "devupdate: installed %016llx", (unsigned long long)h->title_id);
    if (h->flags & FLAG_LAUNCH) {
        hand_over(fd, h->title_id == s_title_id, h->title_id, args, recovery);
    } else if (h->flags & FLAG_RELAUNCH) {
        s_pending = true;
        hand_over(fd, true, 0, args, recovery);
    } else {
        if (h->title_id == s_title_id) {
            s_pending = true;
        }
        resume(recovery);
        send_line(fd, "done");
    }
    return;

fail_cleanup:
    if (sf != NULL) {
        fclose(sf);
    }
    if (stage && spath[0] != '\0') {
        du_store_remove(spath);
        du_store_flush();
    }
    resume(recovery);
}

static void send_file_tail(int fd, const char* path) {
    if (path != NULL && s_cfg.virtual_read != NULL) {
        /* The app serves the log from memory (DevUpdateConfig.virtual_read): the last LOG_TAIL bytes of it. */
        uint64_t total = 0;
        if (s_cfg.virtual_read(path, 0, s_buf, 0, &total, s_cfg.user) != (size_t)-1) {
            uint64_t from = total > LOG_TAIL ? total - LOG_TAIL : 0;
            size_t n = s_cfg.virtual_read(path, from, s_buf, LOG_TAIL, &total, s_cfg.user);
            n = n == (size_t)-1 ? 0 : n;
            send_line(fd, "log %u", (unsigned)n);
            send_all(fd, (const char*)s_buf, n);
            send_line(fd, "%s", "");
            return;
        }
    }
    int lf = path != NULL ? open(path, O_RDONLY) : -1;
    if (lf < 0) {
        send_line(fd, "log 0");
        return;
    }
    off_t end = lseek(lf, 0, SEEK_END);
    off_t from = end > LOG_TAIL ? end - LOG_TAIL : 0;
    lseek(lf, from, SEEK_SET);
    int n = read(lf, s_buf, LOG_TAIL);
    close(lf);
    if (n < 0) {
        n = 0;
    }
    send_line(fd, "log %d", n);
    send_all(fd, (const char*)s_buf, (size_t)n);
    send_line(fd, "%s", "");
}

static void do_ping(int fd) {
    FS_ArchiveResource res;
    u64 free_bytes = 0;
    if (R_SUCCEEDED(FSUSER_GetArchiveResource(&res, SYSTEM_MEDIATYPE_SD))) {
        free_bytes = (u64)res.freeClusters * res.clusterSize;
    }
    send_line(fd, "pong title=%016llx version=%s kind=%s free=%llu recovery=%d pending=%d am=%s",
              (unsigned long long)s_title_id, s_cfg.version != NULL ? s_cfg.version : "?",
              envIsHomebrew() ? "3dsx" : "cia", (unsigned long long)free_bytes, s_recovery ? 1 : 0, s_pending ? 1 : 0,
              s_am_ok ? "ok" : "off");
    send_line(fd, "args %s", devupdate_launch_args());
    if (du_files_enabled()) {
        send_line(fd, "files %s", s_cfg.files_dir);
    }
    send_line(fd, "done");
}

static bool token_ok(const char* got) {
    char want[32];
    memset(want, 0, sizeof(want));
    if (s_cfg.token != NULL) {
        strncpy(want, s_cfg.token, sizeof(want) - 1);
    }
    u8 diff = 0;
    for (size_t i = 0; i < sizeof(want); i++) {
        diff |= (u8)(want[i] ^ got[i]);
    }
    return s_cfg.token == NULL || diff == 0;
}

static int request_of(u16 cmd) {
    switch (cmd) {
    case CMD_PING: return DEVUPDATE_REQ_PING;
    case CMD_PUSH: return DEVUPDATE_REQ_PUSH;
    case CMD_RESTART: return DEVUPDATE_REQ_RESTART;
    case CMD_REPORT: return DEVUPDATE_REQ_REPORT;
    case CMD_LAUNCH: return DEVUPDATE_REQ_LAUNCH;
    case CMD_FILES: return DEVUPDATE_REQ_FILES;
    case CMD_QUEUE: return DEVUPDATE_REQ_QUEUE;
    case CMD_SET: return DEVUPDATE_REQ_SET;
    case CMD_REBOOT: return DEVUPDATE_REQ_REBOOT;
    case CMD_DUMP: return DEVUPDATE_REQ_DUMP;
    default: return DEVUPDATE_REQ_NONE;
    }
}

/* set: "key=value" for the app's on_set callback (a live change; refused in recovery mode: the app is not running). */
static void do_set(int fd, char* args, bool recovery) {
    char* eq = strchr(args, '=');
    if (recovery || s_cfg.on_set == NULL || eq == NULL || eq == args) {
        send_line(fd, "error 30 %s", recovery ? "no live changes in recovery mode"
                                      : s_cfg.on_set == NULL ? "this app takes no live changes" : "set needs key=value");
        return;
    }
    *eq = '\0';
    char reply[96];
    reply[0] = '\0';
    static const char* const k_set[] = {"Live change"};
    du_view_plan(1, k_set);
    du_view_main(0);
    du_view_step("set %.23s", args);
    int rc = s_cfg.on_set(args, eq + 1, reply, sizeof(reply), s_cfg.user);
    if (rc == 0) {
        send_line(fd, "ok %s", reply);
        send_line(fd, "done");
    } else {
        send_line(fd, "error 30 %s", reply[0] != '\0' ? reply : "refused");
    }
}

/* reboot: dev recovery from a dead GPU. Server thread only, no GPU/gfx call: log, flush (on_reboot), reply, then
 * NS_RebootToTitle(SD, own title ID); if that fails or the process is still alive after 15 s,
 * APT_HardwareResetAsync (the console comes back at the HOME Menu, not in the app). Returns only on failure. */
static void do_reboot(int fd) {
    if (s_cfg.no_reboot) {
        send_line(fd, "error 31 reboot is turned off by the app (no_reboot)");
        return;
    }
    if (s_title_id == 0) {
        send_line(fd, "error 31 own title ID unknown");
        return;
    }
    static const char* const k_reboot[] = {"Reboot console"};
    du_view_plan(1, k_reboot);
    du_view_main(0);
    du_view_step("reboot");
    log_msg(1, "devupdate: reboot requested: NS_RebootToTitle(SD, %016llx)", (unsigned long long)s_title_id);
    if (s_cfg.on_reboot != NULL && s_cfg.on_reboot(s_cfg.user) != 0) {
        send_line(fd, "error 31 refused by the app");
        return;
    }
    send_line(fd, "ok rebooting into %016llx (NS_RebootToTitle; the console is gone for about 40 s)",
              (unsigned long long)s_title_id);
    if (s_cfg.on_exit_request != NULL) {
        /* The app's exit controller does it: GPU idle or reset and released first, then NS_RebootToTitle in its last
         * state (devupdate_reboot_own_title, exitprims.c). This thread only asks. */
        s_cfg.on_exit_request(DEVUPDATE_EXIT_REBOOT, false, s_cfg.user);
        for (;;) {
            svcSleepThread(1000000000LL);
        }
    }
    du_reboot_fallback(fd, s_title_id); /* the library's own sequence (exitprims.c): no app controller */
}

static void handle_client(int fd, bool recovery, const char* peer) {
    Header h;
    if (recv_all(fd, &h, sizeof(h), 10000) != 0) {
        return;
    }
    int bad = du_proto_check_header(&h, DEVUPDATE_MAX_ARGS);
    du_view_request(bad == 1 ? DEVUPDATE_REQ_NONE : request_of(h.cmd), recovery || s_recovery != 0, peer);
    du_view_event(true, "", "connection %s", peer);
    if (bad == 1) {
        send_line(fd, "error 1 bad header (protocol version %d expected)", DU_PROTO_VERSION);
        return;
    }
    if (!token_ok(h.token)) {
        send_line(fd, "error 2 bad token");
        log_msg(1, "devupdate: request with a bad token refused");
        return;
    }
    if (bad == 3) {
        send_line(fd, "error 3 arguments longer than %d bytes", DEVUPDATE_MAX_ARGS);
        return;
    }
    char args[DEVUPDATE_MAX_ARGS + 1];
    if (h.args_len && recv_all(fd, args, h.args_len, 10000) != 0) {
        return;
    }
    if (du_proto_split_args(args, h.args_len, h.flags, s_incoming, sizeof(s_incoming)) < 0) {
        log_msg(1, "devupdate: the version text is longer than the argument area (%lu bytes); ignored",
                (unsigned long)h.args_len);
    }
    du_view_incoming(s_incoming);
    static const char* const k_restart[] = {"Restart game"};
    static const char* const k_start[] = {"Start title"};
    static const char* const k_files[] = {"Files command"};
    static const char* const k_queue[] = {"Queue command"};
    static const char* const k_dump[] = {"Dump command"};
    switch (h.cmd) {
    case CMD_PING:
        du_view_step("ping");
        do_ping(fd);
        break;
    case CMD_REPORT:
        du_view_step("send crash report + log tail");
        if (s_report != NULL && s_report[0] != '\0') {
            size_t n = strlen(s_report);
            send_line(fd, "report %u", (unsigned)n);
            send_all(fd, s_report, n);
            send_line(fd, "%s", "");
        } else {
            /* no in-memory report (no crash in this run, or it never reached recovery): the report file's tail */
            int rf = s_cfg.report_path != NULL ? open(s_cfg.report_path, O_RDONLY) : -1;
            int n = 0;
            if (rf >= 0) {
                off_t end = lseek(rf, 0, SEEK_END);
                lseek(rf, end > LOG_TAIL ? end - LOG_TAIL : 0, SEEK_SET);
                n = read(rf, s_buf, LOG_TAIL);
                close(rf);
                if (n < 0) {
                    n = 0;
                }
            }
            send_line(fd, "report %d", n);
            send_all(fd, (const char*)s_buf, (size_t)n);
            send_line(fd, "%s", "");
        }
        send_file_tail(fd, s_cfg.log_path);
        send_line(fd, "done");
        break;
    case CMD_RESTART:
        send_line(fd, "ok restarting");
        du_view_plan(1, k_restart);
        begin(recovery);
        hand_over(fd, true, 0, args, recovery);
        break;
    case CMD_LAUNCH:
        if (h.title_id == 0) {
            send_line(fd, "error 3 launch needs a title ID");
            break;
        }
        send_line(fd, "ok launching");
        du_view_plan(1, h.title_id == s_title_id ? k_restart : k_start);
        begin(recovery);
        hand_over(fd, h.title_id == s_title_id, h.title_id, args, recovery);
        break;
    case CMD_PUSH: do_push(fd, &h, args, recovery); break;
    case CMD_SET: do_set(fd, args, recovery); break;
    case CMD_REBOOT: do_reboot(fd); break;
    case CMD_DUMP:
        du_view_plan(1, k_dump);
        du_view_main(0);
        du_view_step("dump %.23s", args);
        du_cmd_dump(fd, args);
        break;
    case CMD_FILES:
        du_view_plan(1, k_files);
        du_view_main(0);
        du_view_step("files %.23s", args);
        du_cmd_files(fd, args, h.size, h.crc);
        break;
    case CMD_QUEUE:
        du_view_plan(1, k_queue);
        du_view_main(0);
        du_view_step("queue %.23s", args);
        du_cmd_queue(fd, args, h.size, h.crc, recovery);
        break;
    default: send_line(fd, "error 4 unknown command %u", (unsigned)h.cmd); break;
    }
    if (!s_busy && !s_relaunch_req) {
        du_view_finish(); /* ping, report, files, queue: over (a relaunch under way keeps its step running) */
    }
}

/* ---- Threads ---- */

/* Where the server thread is, for the exit record when its join times out. */
static const char* volatile s_srv_stage = "-";

static void serve(bool recovery) {
    for (;;) {
        if (s_quit || (!recovery && s_recovery)) {
            return;
        }
        s_srv_stage = "queue tick";
        if (!recovery) {
            du_queue_tick();
        }
        if (s_reopen && !recovery) {
            s_reopen = 0;
            close_listener();
        }
        if (s_listen < 0 && !open_listener()) {
            for (int i = 0; i < 10 && !s_quit; i++) {
                svcSleepThread(100000000LL); /* slices: a stop does not wait a whole second */
            }
            continue;
        }
        if (s_paused && !recovery) {
            svcSleepThread(100000000LL); /* HOME Menu or sleep: no new requests */
            continue;
        }
        if (s_exiting) {
            svcSleepThread(50000000LL); /* the app's exit controller runs: no new request, and this thread never ends the process */
            continue;
        }
        struct pollfd p = {s_listen, POLLIN, 0};
        s_srv_stage = "poll";
        int r = poll(&p, 1, 200); /* short: the exit's stop is seen within 200 ms */
        s_srv_stage = "after poll";
        if (r < 0) {
            close_listener();
            for (int i = 0; i < 10 && !s_quit; i++) {
                svcSleepThread(100000000LL);
            }
            continue;
        }
        if (r == 0 || !(p.revents & POLLIN)) {
            continue;
        }
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        memset(&from, 0, sizeof(from));
        int fd = accept(s_listen, (struct sockaddr*)&from, &from_len);
        if (fd < 0) {
            continue;
        }
        char peer[20];
        u32 a = ntohl(from.sin_addr.s_addr);
        snprintf(peer, sizeof(peer), "%lu.%lu.%lu.%lu", (unsigned long)(a >> 24), (unsigned long)((a >> 16) & 255),
                 (unsigned long)((a >> 8) & 255), (unsigned long)(a & 255));
        handle_client(fd, recovery, peer);
        close(fd);
    }
}

static volatile int s_server_done;

static void server_main(void* arg) {
    (void)arg;
    if (s_cfg.on_thread != NULL) {
        s_cfg.on_thread("du-server", s_cfg.user);
    }
    serve(false);
    s_server_done = 1;
}

/* The crash module hands over before its slow steps, so the report text may still grow: a queue run
 * records it, so it waits until the text has not changed for 0.3 s (at most 3 s). */
static void wait_report_quiet(void) {
    if (s_report == NULL) {
        return;
    }
    size_t last = strlen(s_report);
    int quiet = 0;
    for (int i = 0; i < 30 && quiet < 3; i++) {
        svcSleepThread(100000000LL);
        size_t n = strlen(s_report);
        quiet = n == last ? quiet + 1 : 0;
        last = n;
    }
}

static void recovery_main(void* arg) {
    (void)arg;
    if (s_cfg.on_thread != NULL) {
        s_cfg.on_thread("du-recovery", s_cfg.user);
    }
    LightEvent_Wait(&s_recovery_ev);
    if (s_quit) {
        return;
    }
    log_msg(1, "devupdate: recovery mode");
    du_view_request(DEVUPDATE_REQ_RECOVERY, true, NULL);
    du_view_event(true, "", "recovery mode (crash)");
    du_files_use_direct(true); /* the app's SD layer may be what crashed */
    if (devupdate_queue_active()) {
        du_view_step("queue: record the crash");
        wait_report_quiet();
    }
    du_queue_recovery(s_report); /* a queue run records the crash and relaunches; no return then */
    /* The server thread sees s_recovery within 0.5 s and returns; its
     * listener is then reused (closing and binding again can find the port
     * still taken). A server thread that does not return (it crashed, or it
     * is stuck in a request) loses its listener. */
    du_view_step("server thread: hand over");
    for (int i = 0; i < 20 && !s_server_done; i++) {
        svcSleepThread(100000000LL);
    }
    if (!s_server_done) {
        close_listener();
        du_view_end(true, "stuck: new socket");
    } else {
        du_view_end(true, "listener kept");
    }
    int limit = s_cfg.recovery_net_seconds > 0 ? s_cfg.recovery_net_seconds : s_cfg.recovery_net_seconds < 0 ? -1 : 30;
    u64 start = svcGetSystemTick();
    du_view_step("network: wait for an address");
    for (;;) {
        if (FindDevice("soc:") < 0 && s_soc_buf != NULL) {
            close_listener();
            socInit(s_soc_buf, s_cfg.soc_buffer_size); /* sockets were closed: the reserved buffer */
        }
        long ip = gethostid();
        if (ip != 0 && ip != -1 && (s_listen >= 0 || open_listener())) {
            log_msg(1, "devupdate: recovery: waiting for the PC on %s:%u", inet_ntoa((struct in_addr){(u32)ip}),
                    (unsigned)s_cfg.port);
            du_view_end(true, "%s", inet_ntoa((struct in_addr){(u32)ip}));
            break;
        }
        if (limit > 0 && svcGetSystemTick() - start > (u64)limit * SYSCLOCK_ARM11) {
            log_msg(0, "devupdate: recovery: no network after %d s", limit);
            du_view_fail(21, "recovery-network", 0, 0, "no network address");
            recovery_exit(false);
        }
        svcSleepThread(1000000000LL);
    }
    du_view_finish(); /* the screen says "waiting for the PC" */
    serve(true);
}

bool devupdate_enter_recovery(const char* report) {
    if (!s_running || s_recovery_thread == NULL) {
        return false;
    }
    s_report = report;
    s_recovery = 1;
    LightEvent_Signal(&s_recovery_ev);
    return true;
}

static void apt_hook(APT_HookType type, void* param) {
    (void)param;
    switch (type) {
    case APTHOOK_ONSUSPEND: s_paused = 1; break;
    case APTHOOK_ONRESTORE: s_paused = 0; break;
    case APTHOOK_ONSLEEP:
        s_sleeping = 1;
        s_paused = 1;
        break;
    case APTHOOK_ONWAKEUP:
        s_sleeping = 0;
        s_paused = 0;
        s_reopen = 1; /* the network came back: a fresh listener */
        break;
    default: break;
    }
}

static Thread make_thread(ThreadFunc fn) {
    int core = s_cfg.core != 0 ? s_cfg.core : 1;
    Thread t = threadCreate(fn, NULL, THREAD_STACK, THREAD_PRIO, core, false);
    if (t == NULL && core != 0) {
        t = threadCreate(fn, NULL, THREAD_STACK, THREAD_PRIO, 0, false);
    }
    return t;
}

int32_t devupdate_start(const DevUpdateConfig* cfg) {
    if (s_running) {
        return 0;
    }
    s_cfg = *cfg;
    if (s_cfg.port == 0) {
        s_cfg.port = DEVUPDATE_DEFAULT_PORT;
    }
    if (s_cfg.soc_buffer_size == 0) {
        s_cfg.soc_buffer_size = 0x80000;
    }
    s_quit = s_recovery = s_paused = s_sleeping = s_reopen = s_server_done = 0;
    crc_init();
    devupdate_launch_args(); /* read once, before anything can relaunch */
    if (R_FAILED(APT_GetProgramID(&s_title_id))) {
        s_title_id = 0;
    }
    s_am_rc = amInit();
    s_am_ok = R_SUCCEEDED(s_am_rc);
    du_queue_init(devupdate_launch_args());

    s_soc_buf_given = s_cfg.soc_buffer != NULL;
    s_soc_buf = s_soc_buf_given ? (u32*)s_cfg.soc_buffer : memalign(0x1000, s_cfg.soc_buffer_size);
    if (FindDevice("soc:") < 0) {
        Result rc = s_soc_buf != NULL ? socInit(s_soc_buf, s_cfg.soc_buffer_size) : -1;
        if (R_FAILED(rc)) {
            log_msg(0, "devupdate: socInit %08lx", (unsigned long)rc);
            if (!s_soc_buf_given) {
                free(s_soc_buf);
            }
            s_soc_buf = NULL;
            return rc;
        }
        s_own_soc = true;
    }
    LightEvent_Init(&s_recovery_ev, RESET_ONESHOT);
    s_server = make_thread(server_main);
    s_recovery_thread = make_thread(recovery_main);
    if (s_server == NULL) {
        log_msg(0, "devupdate: no server thread");
        return -1;
    }
    aptHook(&s_cookie, apt_hook, NULL);
    s_running = true;
    struct in_addr ip = {(u32)gethostid()};
    log_msg(2, "devupdate: listening on %s:%u, title %016llx (%s), am:net %s, recovery %s", inet_ntoa(ip),
            (unsigned)s_cfg.port, (unsigned long long)s_title_id, envIsHomebrew() ? "3dsx" : "cia",
            s_am_ok ? "ok" : "off", s_recovery_thread != NULL ? "ready" : "OFF");
    return 0;
}

/* The call devupdate_stop is in (a console exit lost 15 s here, build #1248): read by the exit record. */
static const char* volatile s_stop_stage = "-";
const char* devupdate_stop_stage(void) {
    static char s_buf[96];
    snprintf(s_buf, sizeof(s_buf), "%s (server in \"%s\")", s_stop_stage, s_srv_stage);
    return s_buf;
}

void devupdate_stop(void) {
    if (!s_running) {
        return;
    }
    u64 t0 = svcGetSystemTick();
#define STOP_STEP(name)                                                                                              \
    do {                                                                                                             \
        s_stop_stage = "log after " name; /* a stall in the log call names this step, not the finished one */         \
        log_msg(2, "devupdate: stop %s done %lu ms", (name), (unsigned long)((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000u))); \
        s_stop_stage = (name);                                                                                       \
    } while (0)
    s_running = false;
    s_quit = 1;
    /* In the app's exit (s_exiting) the threads are not waited for: the server may sit in a soc poll that does not return
     * for seconds (a console exit lost 15 s here, build #1248), and it never touches the GPU or GSP. The listener is
     * closed first (that wakes a poll), then a short join; a thread that stays is left (the process ends in the next
     * state). Outside an exit the old bounds stay. */
    const u64 join_server = s_exiting ? 100000000ULL : 2000000000ULL;
    const u64 join_recovery = s_exiting ? 100000000ULL : 1000000000ULL;
    s_stop_stage = "close listener";
    if (s_exiting) {
        close_listener();
        STOP_STEP("close listener");
    }
    s_stop_stage = "join server";
    if (s_server != NULL && threadGetCurrent() != s_server) {
        threadJoin(s_server, join_server);
    }
    STOP_STEP("join server");
    s_stop_stage = "join recovery";
    LightEvent_Signal(&s_recovery_ev);
    if (s_recovery_thread != NULL && threadGetCurrent() != s_recovery_thread) {
        threadJoin(s_recovery_thread, join_recovery);
    }
    STOP_STEP("join recovery");
    s_stop_stage = "close listener";
    close_listener();
    STOP_STEP("close listener");
    aptUnhook(&s_cookie);
    s_stop_stage = "socExit";
    if (s_own_soc) {
        socExit();
        s_own_soc = false;
    }
    STOP_STEP("socExit");
    s_stop_stage = "amExit";
    if (s_am_ok) {
        amExit();
        s_am_ok = false;
    }
    STOP_STEP("amExit");
#undef STOP_STEP
}

/* ---- Shared with files.c and queue.c ---- */

const DevUpdateConfig* du_cfg(void) { return &s_cfg; }

void du_log(int level, const char* fmt, ...) {
    if (s_cfg.log == NULL) {
        return;
    }
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    s_cfg.log(level, buf, s_cfg.user);
}

void du_send_line(int fd, const char* fmt, ...) {
    char buf[512];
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
    du_view_error_line(buf, (size_t)n);
    send_all(fd, buf, (size_t)n);
}

void du_send_all(int fd, const char* s, size_t n) { send_all(fd, s, n); }
int du_recv_some(int fd, void* buf, size_t n, int timeout_ms) { return recv_some(fd, buf, n, timeout_ms); }
uint8_t* du_buf(void) { return s_buf; }
uint32_t du_crc_update(uint32_t crc, const uint8_t* p, uint32_t n) { return crc_update(crc, p, n); }
void devupdate_set_next_args(const char* args) { set_next(true, 0, args); }
size_t devupdate_next_args_len(void) { return strnlen(s_next_args + ARG_PREFIX_LEN, sizeof(s_next_args) - ARG_PREFIX_LEN); }
void du_set_next(bool self, uint64_t tid, const char* args) { set_next(self, tid, args); }
void du_begin(bool recovery) { begin(recovery); }
void du_hand_over(int fd, bool self, uint64_t tid, const char* args, bool recovery) {
    hand_over(fd, self, tid, args, recovery);
}
void du_recovery_exit(bool relaunch) { recovery_exit(relaunch); }
bool du_relaunch_requested(void) { return s_relaunch_req; }
