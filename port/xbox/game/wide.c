/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The widescreen picture (xbox_wide.h): its row on the game's Camera Options page, and what the port's
 * shared code asks about the picture's shape.
 *
 * The page is a list of rows in the game's data (D_001D1DC0: a text, the byte with the choice, up to
 * four texts for it), which the game draws and steps through itself. The data has room for its three
 * rows alone, so the page is given a copy with a fourth; the row is the game's in every other way.
 * build_xbox.py names the translated functions wrapped here func_X__game, and has game_host.cpp's
 * answers (no window on the Xbox: 4:3) renamed in favour of these.
 */
#include <string.h>

#include "../../game/common/lib/ui_quad.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "openrac/xbox_wide.h"
#include "rac1.h"

int func_002222F8__game(gaddr screen); /* update_menu_choice_list */
int func_002224A8__game(gaddr screen); /* draw_menu_choice_list */

volatile int openrac_xbox_wide;

/* A row: its text's id, the byte that holds the choice, the choices' texts. */
enum { ROW = 24, ROWS = 3, SCREEN_LIST = 0x34 };
#define CAMERA_LEFT_RIGHT 0x4FA2 /* the page's first row */
#define TEXT_ON 0x4F5A
#define TEXT_OFF 0x4F5B
#define TEXT_WIDESCREEN 0x7A01 /* the port's (xbox_texts.c) */

static gaddr g_rows, g_choice;

static void add_row(gaddr screen) {
    const gaddr list = GREF(gaddr, screen + SCREEN_LIST);

    if (list == 0 || GREF(int, list) != CAMERA_LEFT_RIGHT) {
        return;
    }
    if (g_rows == 0) {
        g_rows = openrac_guest_static((ROWS + 2) * ROW);
        g_choice = openrac_guest_static(16);
    }
    if (list != g_rows) {
        /* This program's rows: the places of their bytes are its own. */
        const gaddr row = g_rows + ROWS * ROW;

        memcpy(G(g_rows), G(list), ROWS * ROW);
        memset(G(row), 0, 2 * ROW);
        GREF(int, row) = TEXT_WIDESCREEN;
        GREF(gaddr, row + 4u) = g_choice;
        GREF(int, row + 8u) = TEXT_OFF;
        GREF(int, row + 12u) = TEXT_ON;
        GREF(gaddr, screen + SCREEN_LIST) = g_rows;
    }
    GREF(uint8_t, g_choice) = openrac_xbox_wide != 0;
}

int func_002222F8(gaddr screen) {
    add_row(screen);

    const int result = func_002222F8__game(screen);

    if (GREF(gaddr, screen + SCREEN_LIST) == g_rows && g_rows != 0 && GREF(uint8_t, g_choice) != (openrac_xbox_wide != 0)) {
        openrac_xbox_wide = GREF(uint8_t, g_choice) != 0;
        openrac_xbox_wide_keep(openrac_xbox_wide);
    }

    return result;
}

int func_002224A8(gaddr screen) {
    add_row(screen);

    return func_002224A8__game(screen);
}

float openrac_game_picture_wider(void) { return openrac_xbox_wide ? OPENRAC_XBOX_WIDER : 1.0f; }

int openrac_game_hud_side(void) { return openrac_xbox_wide ? OPENRAC_XBOX_WIDE_SIDE : 0; }

/* A marker at the 2D list's end. */
static void mark(unsigned kind, unsigned value) {
    const gaddr cursor = OPENRAC_DATA(RAC1_ADDR(0x00161000u));
    const gaddr list = GREF(gaddr, cursor);
    const gaddr at = openrac_frame_ram_cursor(list);

    if (!openrac_xbox_wide || at == UINT32_MAX || openrac_guest_ram_size - at < 48u) {
        return;
    }
    GREF(gaddr, cursor) = list + (openrac_list_marker(at, (uint64_t)kind << 48 | value) - at);
}

void openrac_frame_hud_side(int side, unsigned how) {
    (void)how;
    mark(OPENRAC_WIDE_SIDE, side != 0);
}
void openrac_frame_wide(int on) { mark(OPENRAC_WIDE_WHOLE, on != 0); }
void openrac_frame_picture_band(int on) { mark(OPENRAC_WIDE_BAND, on != 0); }
