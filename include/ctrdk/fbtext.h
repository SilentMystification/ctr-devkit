/* ctr-devkit fbtext: 8x8 text written by the CPU straight into a libctru frame buffer.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * No stdio, no lock, no GSP and no GPU call: it works from any thread, after a crash, and with a hung GPU (the
 * libctru console takes the stdout lock, which a crashed thread can hold, and its newline calls gfxFlushBuffers,
 * a GSP request). The glyphs are libctru's default console font (consoleGetDefault). The screen must already
 * be RGB565 and single-buffered, as a libctru console leaves it (consoleInit); fbtext_begin returns false
 * otherwise. The bottom screen is 40x30 cells, the top 50x30.
 *
 * Usage:
 *     FbText t;
 *     if (fbtext_begin(CTRDK_FB_BOTTOM, &t)) {
 *         fbtext_line(&t, 0, "Updater", FBTEXT_TITLE);
 *         fbtext_flush(&t);  // svcFlushProcessDataCache: the display reads memory, not the CPU cache
 *     }
 */
#ifndef CTRDK_FBTEXT_H
#define CTRDK_FBTEXT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CTRDK_FB_TOP 0    /* GFX_TOP */
#define CTRDK_FB_BOTTOM 1 /* GFX_BOTTOM */

/* Line colours. The same order as DevUpdateLineKind (ctrdk/devupdate.h), so a formatted screen maps 1:1. */
typedef enum {
    FBTEXT_NORMAL = 0, /* light grey */
    FBTEXT_DIM,        /* dark grey: pending, separators */
    FBTEXT_TITLE,      /* white */
    FBTEXT_ACTIVE,     /* yellow: what runs now */
    FBTEXT_DONE,       /* green */
    FBTEXT_ERROR,      /* red */
    FBTEXT_KIND_COUNT
} FbTextKind;

typedef struct {
    uint16_t* fb; /* the frame buffer: column-major, 240 pixels per column, bottom pixel first */
    int cols, rows;
} FbText;

/* false if the screen is not RGB565 or has no frame buffer. */
bool fbtext_begin(int screen, FbText* t);
/* One row (0-based), padded with spaces to the full width; longer text is cut. */
void fbtext_line(const FbText* t, int row, const char* text, int kind);
void fbtext_clear(const FbText* t);
/* Writes the CPU cache back to memory for the whole frame buffer (a kernel call, no service). */
void fbtext_flush(const FbText* t);

#ifdef __cplusplus
}
#endif

#endif
