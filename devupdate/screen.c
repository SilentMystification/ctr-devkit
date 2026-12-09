/* ctr-devkit devupdate: the shared updater screen (DevUpdateScreen) on the bottom screen.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * The library draws the progress text (devupdate_format) with the CPU into the bottom frame buffer (fbtext). The
 * app supplies only the pause, the release and the footer (DevUpdateScreen). Shown while a request holds the app
 * (between begin and resume), and in recovery mode once the PC sends a request. No GPU, GSP or stdio call.
 */
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "ctrdk/devupdate.h"
#include "ctrdk/fbtext.h"
#include "internal.h"

#define SCREEN_ROWS 30
#define SCREEN_COLS 40

static bool s_on;          /* the bottom screen is claimed: between begin and resume */
static bool s_valid;       /* the rows below match the screen (false: redraw every row) */
static bool s_was_recovery;
static char s_lines[SCREEN_ROWS * (SCREEN_COLS + 1)];
static uint8_t s_kinds[SCREEN_ROWS];
static char s_shown[SCREEN_ROWS][SCREEN_COLS + 1]; /* what the bottom shows now, per row */
static uint8_t s_shown_kind[SCREEN_ROWS];

/* Claims (on) or releases the bottom screen for an update. Not called in recovery mode. */
void du_screen_claim(bool on) {
    const DevUpdateScreen* sc = du_cfg()->screen;
    if (sc == NULL) {
        return;
    }
    if (on) {
        s_on = true;
        s_valid = false;
        if (sc->claim_bottom != NULL) {
            sc->claim_bottom(true, du_cfg()->user);
        }
    } else if (s_on) {
        s_on = false;
        if (sc->claim_bottom != NULL) {
            sc->claim_bottom(false, du_cfg()->user); /* the app repaints its own bottom content */
        }
    }
}

/* The app's pause (before on_begin, with the screen claimed). Returns true when the app thread is parked. */
bool du_screen_pause(void) {
    const DevUpdateScreen* sc = du_cfg()->screen;
    return sc != NULL && sc->pause != NULL && sc->pause(du_cfg()->user);
}

/* The app's resume (after on_resume, before the claim is released). */
void du_screen_resume(void) {
    const DevUpdateScreen* sc = du_cfg()->screen;
    if (sc != NULL && s_on && sc->resume != NULL) {
        sc->resume(du_cfg()->user);
    }
}

/* Redraws the bottom screen from the progress model. Called on every status change (devupdate.c status()). */
void du_screen_status(void) {
    const DevUpdateScreen* sc = du_cfg()->screen;
    if (sc == NULL) {
        return;
    }
    if (sc->visible != NULL && !sc->visible(du_cfg()->user)) {
        return; /* the app does not want its bottom screen drawn now */
    }
    int recovery = devupdate_in_recovery();
    const DevUpdateProgress* p = devupdate_progress();
    if (recovery) {
        if (p->request == DEVUPDATE_REQ_RECOVERY || p->request == DEVUPDATE_REQ_NONE) {
            return; /* recovery mode starting: the crash screen keeps the bottom until the PC sends a request */
        }
        if (!s_was_recovery) {
            s_was_recovery = true;
            s_valid = false; /* the crash screen drew the bottom */
        }
    } else if (!s_on) {
        return;
    }
    char footer[48] = "";
    if (sc->footer != NULL) {
        sc->footer(footer, sizeof(footer), du_cfg()->user);
    }
    DevUpdateFormatInfo info = {sc->title != NULL ? sc->title : "Updater", sc->build,
                                footer[0] != '\0' ? footer : NULL};
    devupdate_format(p, &info, s_lines, s_kinds, SCREEN_COLS, SCREEN_ROWS);
    FbText t;
    if (!fbtext_begin(CTRDK_FB_BOTTOM, &t)) {
        return;
    }
    for (int r = 0; r < SCREEN_ROWS; r++) {
        const char* text = s_lines + r * (SCREEN_COLS + 1);
        if (s_valid && s_shown_kind[r] == s_kinds[r] && strcmp(s_shown[r], text) == 0) {
            continue;
        }
        snprintf(s_shown[r], sizeof(s_shown[r]), "%.*s", SCREEN_COLS, text);
        s_shown_kind[r] = s_kinds[r];
        fbtext_line(&t, r, text, s_kinds[r]);
    }
    s_valid = true;
    fbtext_flush(&t);
}
