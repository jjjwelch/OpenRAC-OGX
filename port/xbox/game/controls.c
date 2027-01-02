/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The pause menu's Options, Controls: a page of the port's with one row, Vibration (the motors:
 * xbox/game/rumble.cpp).
 *
 * The game's Subtitles page is just such a page, a title over one switch that is on or off, and the
 * game draws and steps through it itself; this one is a copy of it with its own title and row. Its
 * entry goes into a copy of the Options page's list after Camera, with a hint and a picture of its
 * own (both are read by the list's index): the picture is that of the Help menu's own Controls entry,
 * whose text is the entry's and the title's too. The menus are each level's own data, at other places
 * in every level, so the lists are found by what is in them and made again for each level: the same
 * way as the PC port's Video page (game/common/options_menu.cpp, namespace pause_page).
 * build_xbox.py names the one wrapped here (game/rac1/host/destinations.c's, which wraps the game's)
 * func_0021BB90__host.
 */
#include <string.h>

#include "openrac/guest.h"
#include "openrac/xbox_pad.h"
#include "openrac/xbox_settings.h"
#include "rac1.h"

int func_0021BB90__host(gaddr screen); /* update_menu_entry_actions */

volatile int openrac_xbox_vibration = 1;

/* A page: the one it goes back to, its state (the Options page's is 8), the part with the input, its
 * parts; its title is the part that follows it in the data. */
enum { PAGE = 0x88, PAGE_BACK = 0x38, PAGE_STATE = 0x3C, PAGE_FOCUS = 0x40, PAGE_PARTS = 0x44, PARTS = 14, OPTIONS = 8 };
/* A part: a picture box's entries {sector, sectors}; the text a title shows, a list's or a hint box's
 * list. How much of one is copied. */
enum { PART = 0x80, PART_PICTURES = 0x30, PART_LIST = 0x34 };
/* An entry of a list of pages: a text (the low half), the page, 0. A switch: a text, its byte, the
 * texts for it set and clear, flags. */
enum { ENTRY = 12, ENTRIES = 12, SWITCH = 0x14 };

#define TEXT_CAMERA 0x4F23
#define TEXT_SUBTITLES 0x4F24
#define TEXT_CONTROLS 0x4EF1 /* the Help menu's entry */
#define TEXT_ON 0x4F5A
#define TEXT_OFF 0x4F5B
#define TEXT_VIBRATION 0x7A02 /* the port's (xbox_texts.c) */
#define TEXT_HINT 0x7A03

static struct {
    gaddr list, hints, pictures;         /* the Options page's, with Controls in them */
    gaddr page, title, switches, choice; /* the page, its title, its part with the row; the row; its byte */
    gaddr part;
    int title_moves; /* the number of how the Options page's title comes to its place */
} g;

static int is_data(gaddr a) { return a >= 0x100000u && a < 0x2000000u && (a & 3u) == 0; }

static gaddr entry(gaddr list, int i) { return list + (gaddr)(i * ENTRY); }

/* The place of text `text` in a list of pages, or -1; the list's length. */
static int find(gaddr list, int text, int *count) {
    int at = -1, i;

    for (i = 0; i < ENTRIES && GREF(uint16_t, entry(list, i)) != 0; ++i) {
        if (GREF(uint16_t, entry(list, i)) == text) {
            at = i;
        }
    }
    if (count != NULL) {
        *count = i;
    }

    return i < ENTRIES ? at : -1;
}

/* A page's list of pages, 0 when its part with the input has none. */
static gaddr list_of(gaddr page) {
    const gaddr part = is_data(page) ? GREF(gaddr, page + PAGE_FOCUS) : 0;
    const gaddr list = is_data(part) ? GREF(gaddr, part + PART_LIST) : 0;

    return is_data(list) ? list : 0;
}

/* A page's part with a picture for each of `count` entries, 0 for none. */
static gaddr picture_part(gaddr page, int count) {
    for (int i = 0; i < PARTS; ++i) {
        const gaddr part = GREF(gaddr, page + PAGE_PARTS + (gaddr)(4 * i));
        const gaddr from = is_data(part) ? GREF(gaddr, part + PART_PICTURES) : 0;
        int n = 0;

        if (!is_data(from)) {
            continue;
        }
        while (n < count && GREF(int, from + (gaddr)(8 * n)) > 0 && GREF(unsigned, from + (gaddr)(8 * n + 4)) - 1u < 0x800u) {
            ++n;
        }
        if (n == count) {
            return part;
        }
    }

    return 0;
}

/* A page's part with a text for each of `count` entries, 0 for none. */
static gaddr hint_part(gaddr page, int count) {
    for (int i = 0; i < PARTS; ++i) {
        const gaddr part = GREF(gaddr, page + PAGE_PARTS + (gaddr)(4 * i));
        const gaddr from = is_data(part) ? GREF(gaddr, part + PART_LIST) : 0;
        int n = 0;

        if (!is_data(from)) {
            continue;
        }
        while (n < count && GREF(unsigned, from + (gaddr)(4 * n)) - 1u < 0x6FFFu) {
            ++n;
        }
        if (n == count && GREF(int, from + (gaddr)(4 * n)) == 0) {
            return part;
        }
    }

    return 0;
}

/* The picture of the Help menu's Controls entry: the Help page is another entry of the main page,
 * which the Options page goes back to. 0: not found. */
static gaddr controls_picture(gaddr options) {
    const gaddr main_page = GREF(gaddr, options + PAGE_BACK);

    for (int i = 0; is_data(main_page) && i < PARTS; ++i) {
        /* The main page has a part for each entry, with a list of that one. */
        const gaddr part = GREF(gaddr, main_page + PAGE_PARTS + (gaddr)(4 * i));
        const gaddr list = is_data(part) ? GREF(gaddr, part + PART_LIST) : 0;
        const gaddr page = is_data(list) ? GREF(gaddr, list + 4u) : 0;
        const gaddr entries = page != options ? list_of(page) : 0;
        int count = 0;
        const int at = entries != 0 ? find(entries, TEXT_CONTROLS, &count) : -1;
        const gaddr pictures = at >= 0 ? picture_part(page, count) : 0;

        if (pictures != 0) {
            return GREF(gaddr, pictures + PART_PICTURES) + (gaddr)(8 * at);
        }
    }

    return 0;
}

/* The page, from the game's Subtitles page; its title in the middle as the Options page's is (the first of a
 * page's numbers is how the box of its first part moves there), where the others have theirs to the left. */
static void make_page(gaddr subtitles, gaddr options) {
    const gaddr part = GREF(gaddr, subtitles + PAGE_FOCUS), title = subtitles + PAGE;

    memcpy(G(g.page), G(subtitles), PAGE);
    GREF(int, g.page) = g.title_moves = GREF(int, options);
    memcpy(G(g.part), G(part), PART);
    memcpy(G(g.title), G(title), PART);
    for (gaddr at = PAGE_FOCUS; at < PAGE_PARTS + 4u * PARTS; at += 4u) {
        if (GREF(gaddr, g.page + at) == part) {
            GREF(gaddr, g.page + at) = g.part;
        } else if (GREF(gaddr, g.page + at) == title) {
            GREF(gaddr, g.page + at) = g.title;
        }
    }
    GREF(int, g.title + PART_LIST) = TEXT_CONTROLS;
    GREF(gaddr, g.part + PART_LIST) = g.switches;
    memset(G(g.switches), 0, 2 * SWITCH);
    GREF(int, g.switches) = TEXT_VIBRATION;
    GREF(gaddr, g.switches + 4u) = g.choice;
    GREF(int, g.switches + 8u) = TEXT_ON;
    GREF(int, g.switches + 12u) = TEXT_OFF;
    GREF(uint8_t, g.choice) = openrac_xbox_vibration != 0;
}

/* `count` records of `size` bytes from `from` to `to`, and the end after them, with room for one at
 * `before`. */
static void with_room(gaddr to, gaddr from, int size, int count, int before, int end) {
    memcpy(G(to), G(from), (size_t)(size * before));
    memcpy(G(to + (gaddr)(size * (before + 1))), G(from + (gaddr)(size * before)), (size_t)(size * (count - before + end)));
}

/* The Options page given the entry, before it is entered: once for each level. */
static void options_page(gaddr page) {
    const gaddr list = is_data(page) && GREF(int, page + PAGE_STATE) == OPTIONS ? list_of(page) : 0;
    int count = 0;
    gaddr hints, pictures, picture, subtitles;
    int camera, from;

    if (list == 0 || list == g.list) {
        return;
    }
    camera = find(list, TEXT_CAMERA, &count);
    from = find(list, TEXT_SUBTITLES, NULL);
    hints = hint_part(page, count);
    pictures = picture_part(page, count);
    picture = controls_picture(page);
    subtitles = from >= 0 ? GREF(gaddr, entry(list, from) + 4u) : 0;
    /* All or nothing: an entry without its hint or picture would show its neighbours'. */
    if (camera < 0 || count + 2 > ENTRIES || hints == 0 || pictures == 0 || picture == 0 || list_of(subtitles) == 0
        || GREF(int, list_of(subtitles)) != TEXT_SUBTITLES) {
        return;
    }
    if (g.list == 0) {
        g.list = openrac_guest_static(ENTRIES * ENTRY);
        g.hints = openrac_guest_static(ENTRIES * 4);
        g.pictures = openrac_guest_static(ENTRIES * 8);
        g.page = openrac_guest_static(PAGE);
        g.title = openrac_guest_static(PART);
        g.part = openrac_guest_static(PART);
        g.switches = openrac_guest_static(2 * SWITCH);
        g.choice = openrac_guest_static(16);
    }
    make_page(subtitles, page);

    const int at = camera + 1;

    with_room(g.list, list, ENTRY, count, at, 1);
    memcpy(G(entry(g.list, at)), G(entry(list, from)), ENTRY);
    GREF(uint16_t, entry(g.list, at)) = TEXT_CONTROLS;
    GREF(gaddr, entry(g.list, at) + 4u) = g.page;
    with_room(g.hints, GREF(gaddr, hints + PART_LIST), 4, count, at, 1);
    GREF(int, g.hints + (gaddr)(4 * at)) = TEXT_HINT;
    with_room(g.pictures, GREF(gaddr, pictures + PART_PICTURES), 8, count, at, 0);
    memcpy(G(g.pictures + (gaddr)(8 * at)), G(picture), 8);

    GREF(gaddr, GREF(gaddr, page + PAGE_FOCUS) + PART_LIST) = g.list;
    GREF(gaddr, hints + PART_LIST) = g.hints;
    GREF(gaddr, pictures + PART_PICTURES) = g.pictures;
}

/* Every list of pages runs this each tick, so the Options page is come by before it is entered: in the
 * main page's entry for it, or as what the pages of its own entries go back to. */
int func_0021BB90(gaddr screen) {
    const gaddr list = GREF(gaddr, screen + PART_LIST);

    for (int i = 0; is_data(list) && i < ENTRIES && GREF(uint16_t, entry(list, i)) != 0; ++i) {
        const gaddr page = GREF(gaddr, entry(list, i) + 4u);

        if (is_data(page)) {
            options_page(page);
            options_page(GREF(gaddr, page + PAGE_BACK));
        }
    }

    return func_0021BB90__host(screen);
}

/* A menu's box given its movement as a page comes or goes, one call for each of a page's parts in turn
 * (pause_menu.c calls this for MobySetAnimation). Between the Options page and this one the title's box is to
 * stay where it is, and the game would have it come to its place again, or go back from it: it is put at the
 * movement's end, and, as the game says backwards only after the call, sent forwards again by the next. */
#define MENUS OPENRAC_LDATA(0, 0x001BA070u) /* +4 the page shown, +8 the one coming */
#define BOXES OPENRAC_LDATA(0, 0x001BA220u)
#define BOX_SPEED 0x58u
void func_00213D28(gaddr moby, int movement, int frame);
void openrac_xbox_menu_box(gaddr moby, int movement, int frame) {
    static int again;
    const gaddr first = GREF(gaddr, BOXES);

    if (again && is_data(first)) {
        GREF(float, first + BOX_SPEED) = 1.0f;
    }
    again = 0;
    if (g.page != 0 && moby == first && (GREF(gaddr, MENUS + 4u) == g.page || GREF(gaddr, MENUS + 8u) == g.page)) {
        movement = g.title_moves;
        frame = 0x7FFF; /* the last there is */
        again = 1;
    }
    func_00213D28(moby, movement, frame);
}

/* After the game's tick of a list of switches (wide.c): the row may have been switched. */
void openrac_xbox_controls_row(gaddr screen) {
    if (g.part == 0 || screen != g.part || GREF(uint8_t, g.choice) == (openrac_xbox_vibration != 0)) {
        return;
    }
    openrac_xbox_vibration = GREF(uint8_t, g.choice) != 0;
    openrac_xbox_setting_keep(OPENRAC_XBOX_VIBRATION, openrac_xbox_vibration);
    /* Turned on: felt at once. */
    if (openrac_xbox_vibration) {
        openrac_xbox_motors(160, 1, 300);
    }
}
