/* ctr-devkit fbtext: see include/ctrdk/fbtext.h.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 *
 * The frame buffer is the screen turned 90 degrees: pixel (x, y) is fb[x * 240 + (239 - y)]. A cell (col, row)
 * covers x = col*8 .. col*8+7 and y = row*8 .. row*8+7, so its lowest pixel row starts at index 232 - 8*row of
 * each column. The font has 8 bytes per glyph, top row first, bit 7 the leftmost pixel (libctru's
 * consoleDrawChar does the same).
 */
#include <string.h>

#include <3ds.h>

#include "ctrdk/fbtext.h"

static const u16 k_fg[FBTEXT_KIND_COUNT] = {
    0xC618, /* normal: light grey */
    0x6B4D, /* dim: dark grey */
    0xFFFF, /* title: white */
    0xFFE0, /* active: yellow */
    0x07E0, /* done: green */
    0xF800, /* error: red */
};

bool fbtext_begin(int screen, FbText* t) {
    gfxScreen_t s = screen == CTRDK_FB_TOP ? GFX_TOP : GFX_BOTTOM;
    memset(t, 0, sizeof(*t));
    if (gfxGetScreenFormat(s) != GSP_RGB565_OES) {
        return false;
    }
    u16 w = 0, h = 0;
    u8* fb = gfxGetFramebuffer(s, GFX_LEFT, &w, &h); /* w = 240 (the screen's height), h = its width */
    if (fb == NULL || w != 240 || h < 8) {
        return false;
    }
    t->fb = (uint16_t*)fb;
    t->cols = h / 8;
    t->rows = 30;
    return true;
}

static void put_char(const FbText* t, int col, int row, u8 ch, u16 fg) {
    const ConsoleFont* f = &consoleGetDefault()->font;
    int g = (int)ch - (int)f->asciiOffset;
    if (g < 0 || g >= (int)f->numChars || f->gfx == NULL) {
        g = (int)'?' - (int)f->asciiOffset;
    }
    const u8* glyph = f->gfx + 8 * g;
    u16* p = t->fb + (size_t)(col * 8) * 240 + (size_t)(232 - 8 * row);
    for (unsigned m = 0x80; m != 0; m >>= 1, p += 240) {
        for (int k = 0; k < 8; k++) {
            p[k] = (glyph[7 - k] & m) ? fg : 0; /* p[0] is the cell's lowest pixel row: glyph row 7 */
        }
    }
}

void fbtext_line(const FbText* t, int row, const char* text, int kind) {
    if (t->fb == NULL || row < 0 || row >= t->rows) {
        return;
    }
    u16 fg = k_fg[(unsigned)kind < FBTEXT_KIND_COUNT ? kind : 0];
    int c = 0;
    for (; c < t->cols && text != NULL && text[c] != '\0'; c++) {
        u8 ch = (u8)text[c];
        put_char(t, c, row, ch >= 32 && ch < 127 ? ch : '?', fg);
    }
    for (; c < t->cols; c++) {
        put_char(t, c, row, ' ', fg);
    }
}

void fbtext_clear(const FbText* t) {
    if (t->fb != NULL) {
        memset(t->fb, 0, (size_t)t->cols * 8 * 240 * 2);
    }
}

void fbtext_flush(const FbText* t) {
    if (t->fb != NULL) {
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)t->fb, (u32)t->cols * 8 * 240 * 2);
    }
}
