/* ctr-devkit devupdate: the library's process-ending and system-transition primitives, in one file
 * (tools/port3ds/lint_sanity.py rule "exitprim" allows them here and in the app's exit controller only).
 * An app with an exit controller (DevUpdateConfig.on_exit_request, on_recovery_exit) calls the public ones from its
 * controller's last state (devupdate_prepare_relaunch, devupdate_reboot_own_title); the du_* fallbacks run only for
 * an app without one.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ctrdk/devupdate.h"
#include "internal.h"

static u64 s_pr_t0;
static void pr_step(const char* what) {
    du_log(2, "devupdate: prepare_relaunch %s %lu ms", what,
           (unsigned long)((svcGetSystemTick() - s_pr_t0) / (SYSCLOCK_ARM11 / 1000u)));
}

/* The next launch's argument file, written with the raw FS calls (no stdio: no libc lock, no devoptab state; one IPC
 * call each). It is the fallback when the deliver argument arrives empty (2026-12-03, New 3DS, Luma: after a self
 * chainload the new process received 0x300 zero bytes; devupdate_launch_args then reads this file and removes it).
 * An app with an exit controller calls it EARLY (before it stops the SD card, while the card is in use), because a
 * card write can take hundreds of ms: the controller's last state then only sets the chainloader (memory).
 * Returns the bytes written (positive: success), or a negative value: -1 no archive, -2 no file, -3 write failed.
 * Hardware check 2026-12-05: it returns 106 and the card write works; the deliver argument arrives too, so the
 * new process removes the file unread (devupdate_launch_args_file state -1). The file is only the fallback. */
int devupdate_write_args_file(void) {
    size_t size;
    const char* args = du_next_args(&size);
    const char* path = du_emu_args_path();
    if (strncmp(path, "sdmc:", 5) == 0) {
        path += 5;
    }
    /* "@<seconds>\n" first: the card's file times read 0 here, so the age comes from inside the file. */
    char buf[1024 + 40];
    int n = snprintf(buf, sizeof(buf), "@%lld\n", (long long)time(NULL));
    size_t al = strnlen(args, size);
    if (n < 0 || (size_t)n + al > sizeof(buf)) {
        return -3;
    }
    memcpy(buf + n, args, al);
    n += (int)al;
    FS_Archive ar;
    if (R_FAILED(FSUSER_OpenArchive(&ar, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        return -1;
    }
    int rc = -2;
    Handle fh;
    if (R_SUCCEEDED(FSUSER_OpenFile(&fh, ar, fsMakePath(PATH_ASCII, path), FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
        u32 written = 0;
        rc = -3;
        if (R_SUCCEEDED(FSFILE_SetSize(fh, (u64)n)) &&
            R_SUCCEEDED(FSFILE_Write(fh, &written, 0, buf, (u32)n, FS_WRITE_FLUSH)) && written == (u32)n) {
            rc = n;
        }
        FSFILE_Close(fh);
    }
    FSUSER_CloseArchive(ar);
    return rc;
}

/* Sets the chainloader and its arguments for the next launch (the target set by the request). Memory only: no I/O. */
void devupdate_set_chainloader(void) {
    size_t size;
    const char* args = du_next_args(&size);
    if (du_next_self()) {
        aptSetChainloaderToSelf();
    } else {
        aptSetChainloader(du_next_tid(), MEDIATYPE_SD);
    }
    aptSetChainloaderArgs(args, size, NULL);
}

/* The args file and the chainloader (an app without an exit controller; one with a controller calls the two parts). */
void devupdate_prepare_relaunch(void) {
    s_pr_t0 = svcGetSystemTick();
    int n = devupdate_write_args_file();
    du_log(2, "devupdate: prepare_relaunch args file %d bytes %lu ms", n,
           (unsigned long)((svcGetSystemTick() - s_pr_t0) / (SYSCLOCK_ARM11 / 1000u)));
    devupdate_set_chainloader();
    pr_step("chainloader set");
}

/* An app without an exit controller: the chainloader, then exit(0) (or the Homebrew Launcher's application jump). */
void devupdate_relaunch(void) {
    du_relaunch_clear();
    if (envIsHomebrew() && !du_next_self()) {
        /* Under the Homebrew Launcher: jump as FBI does; the system then closes this process (aptMainLoop returns
         * false). */
        u8 hmac[0x20];
        memset(hmac, 0, sizeof(hmac));
        size_t size;
        const char* args = du_next_args(&size);
        Result r = APT_PrepareToDoApplicationJump(0, du_next_tid(), MEDIATYPE_SD);
        if (R_SUCCEEDED(r)) {
            r = APT_DoApplicationJump(args, size, hmac);
        }
        du_log(R_SUCCEEDED(r) ? 2 : 0, "devupdate: application jump to %016llx: %08lx", (unsigned long long)du_next_tid(),
               (unsigned long)r);
        return;
    }
    devupdate_prepare_relaunch();
    devupdate_stop();
    exit(0);
}

/* Recovery mode without an app exit hook: aptExit when relaunching (the chainloader), then the end. */
void du_end_process(bool relaunch) {
    if (relaunch) {
        aptExit();
    }
    svcExitProcess();
    for (;;) {
    }
}

/* The controller's last state for DEVUPDATE_EXIT_REBOOT: NS_RebootToTitle(SD, own title). The caller has made the GPU
 * idle or reset and released it. Returns the result (the console is gone about 40 s after success). */
int32_t devupdate_reboot_own_title(uint64_t title_id) {
    /* The mark ("@<seconds>\n") tells the next process it was started by an NS reboot (no HOME Menu): see
     * devupdate_launched_by_ns_reboot. Raw FS calls, like the args file. */
    const char* mpath = du_nsboot_mark_path();
    if (strncmp(mpath, "sdmc:", 5) == 0) {
        mpath += 5;
    }
    FS_Archive ar;
    bool mark = false;
    if (R_SUCCEEDED(FSUSER_OpenArchive(&ar, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        Handle fh;
        if (R_SUCCEEDED(FSUSER_OpenFile(&fh, ar, fsMakePath(PATH_ASCII, mpath), FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
            char buf[40];
            int n = snprintf(buf, sizeof(buf), "@%lld\n", (long long)time(NULL));
            u32 written = 0;
            mark = R_SUCCEEDED(FSFILE_SetSize(fh, (u64)n)) &&
                   R_SUCCEEDED(FSFILE_Write(fh, &written, 0, buf, (u32)n, FS_WRITE_FLUSH));
            FSFILE_Close(fh);
        }
        if (!mark) {
            FSUSER_DeleteFile(ar, fsMakePath(PATH_ASCII, mpath));
        }
        FSUSER_CloseArchive(ar);
    }
    Result r = nsInit();
    if (R_SUCCEEDED(r)) {
        r = NS_RebootToTitle(MEDIATYPE_SD, title_id, 0);
        nsExit();
    }
    if (R_FAILED(r) && mark) {
        if (R_SUCCEEDED(FSUSER_OpenArchive(&ar, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
            FSUSER_DeleteFile(ar, fsMakePath(PATH_ASCII, mpath));
            FSUSER_CloseArchive(ar);
        }
    }
    return r;
}

/* The second step of the old reboot ladder, for the controller when the first failed. */
int32_t devupdate_hardware_reset(void) { return APT_HardwareResetAsync(); }

/* The library's own reboot sequence for an app without an exit controller: NS_RebootToTitle, then after 15 s
 * APT_HardwareResetAsync. Returns only on failure. */
void du_reboot_fallback(int fd, uint64_t title_id) {
    Result r = devupdate_reboot_own_title(title_id);
    du_log(0, "devupdate: NS_RebootToTitle: %08lx", (unsigned long)r);
    if (R_SUCCEEDED(r)) {
        svcSleepThread(15000000000LL);
        du_log(0, "devupdate: still alive 15 s after NS_RebootToTitle");
    }
    Result h = devupdate_hardware_reset(); /* comes back at the HOME Menu */
    du_log(0, "devupdate: APT_HardwareResetAsync: %08lx (back at HOME, not in the app)", (unsigned long)h);
    if (R_SUCCEEDED(h)) {
        svcSleepThread(15000000000LL);
    }
    du_send_line(fd, "error 31 reboot failed: ns=%08lx apt=%08lx", (unsigned long)r, (unsigned long)h);
}
