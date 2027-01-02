/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The widescreen picture (xbox_wide.h): its row on the boot menu's Options, Video page, and what the port's
 * shared code asks about the picture's shape.
 *
 * The page is a list of rows in the game's data (D_001D4F18: a text, the byte with the choice, the
 * texts for it set and clear, flags), which the game draws and steps through itself; its one row is the
 * 50/60 Hz one. The data has room for that alone, so the page is given a copy with a second row, and
 * the Sound page's frames, which are tall enough and say Toggle where the Video page's says Select (as
 * the PC port gives it, game/common/options_menu.cpp). Done as the Options page is entered, which
 * comes before every visit to this one.
 * build_xbox.py names the translated functions wrapped here func_X__game, and has game_host.cpp's
 * answers (no window on the Xbox: 4:3) renamed in favour of these.
 */
#include <string.h>

#include "../../game/common/lib/ui_quad.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "openrac/xbox_wide.h"
#include "rac1.h"

int func_0021B108__game(gaddr screen); /* the Options page is entered: its list */
int func_00221E60__game(gaddr screen); /* a list of switches, each tick */
void openrac_xbox_controls_row(gaddr screen); /* controls.c: whose page's row is a switch too */

volatile int openrac_xbox_wide;

/* A page (MenuPage): its parts' frames and the parts. A list part's rows. */
enum { PAGE_LIST_FRAME = 0x0C, PAGE_HINT_FRAME = 0x10, PAGE_LIST = 0x40, PAGE_HINT = 0x54, SCREEN_LIST = 0x34 };
/* An item of a list of pages: a text, the page, 0. */
enum { ITEM = 12, ITEMS = 8 };
/* A row of switches: a text, its byte, the texts for it set and clear, flags (1: the game's video mode). */
enum { ROW = 0x14 };
#define TEXT_VIDEO_MODE 0x4F3B
#define TEXT_SOUND 0x4F22
#define TEXT_ON 0x4F5A
#define TEXT_OFF 0x4F5B
#define TEXT_WIDESCREEN 0x7A01 /* the port's (xbox_texts.c) */

static gaddr g_rows, g_choice;

static int is_video_page(gaddr page) {
    const gaddr list = page ? GREF(gaddr, page + PAGE_LIST) : 0;
    const gaddr rows = list ? GREF(gaddr, list + SCREEN_LIST) : 0;

    return rows != 0 && GREF(int, rows) == TEXT_VIDEO_MODE;
}

int func_0021B108(gaddr screen) {
    const int result = func_0021B108__game(screen);
    const gaddr items = GREF(gaddr, screen + SCREEN_LIST);
    gaddr video = 0, sound = 0;

    for (int i = 0; items != 0 && i < ITEMS && GREF(int, items + (gaddr)(i * ITEM)) != 0; ++i) {
        const gaddr item = items + (gaddr)(i * ITEM);
        const gaddr page = GREF(gaddr, item + 4u);

        if ((GREF(int, item) & 0xFFFF) == TEXT_SOUND) {
            sound = page;
        } else if (is_video_page(page)) {
            video = page;
        }
    }

    if (video == 0 || sound == 0) {
        return result;
    }
    if (g_rows == 0) {
        g_rows = openrac_guest_static(3 * ROW);
        g_choice = openrac_guest_static(16);
    }

    const gaddr list = GREF(gaddr, video + PAGE_LIST);

    if (GREF(gaddr, list + SCREEN_LIST) != g_rows) {
        const gaddr row = g_rows + ROW;

        memcpy(G(g_rows), G(GREF(gaddr, list + SCREEN_LIST)), ROW);
        memset(G(row), 0, 2 * ROW);
        GREF(int, row) = TEXT_WIDESCREEN;
        GREF(gaddr, row + 4u) = g_choice;
        GREF(int, row + 8u) = TEXT_ON;
        GREF(int, row + 12u) = TEXT_OFF;
        GREF(gaddr, list + SCREEN_LIST) = g_rows;
        GREF(int, video + PAGE_LIST_FRAME) = GREF(int, sound + PAGE_LIST_FRAME);
        GREF(int, video + PAGE_HINT_FRAME) = GREF(int, sound + PAGE_HINT_FRAME);
        GREF(gaddr, video + PAGE_HINT) = GREF(gaddr, sound + PAGE_HINT);
    }
    GREF(uint8_t, g_choice) = openrac_xbox_wide != 0;

    return result;
}

int func_00221E60(gaddr screen) {
    const int ours = g_rows != 0 && GREF(gaddr, screen + SCREEN_LIST) == g_rows;

    if (ours) {
        GREF(uint8_t, g_choice) = openrac_xbox_wide != 0;
    }

    const int result = func_00221E60__game(screen);

    if (ours && GREF(uint8_t, g_choice) != (openrac_xbox_wide != 0)) {
        openrac_xbox_wide = GREF(uint8_t, g_choice) != 0;
        openrac_xbox_wide_keep(openrac_xbox_wide);
    }
    openrac_xbox_controls_row(screen);

    return result;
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
