/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The game's sheets kept (openrac/xbox_sheets.h), on its thread.
 *
 * The game draws one in two steps: add_uv_scroll_offset writes its texture's places, each with the scroll
 * added, into a table, and draw_env_overlay_mesh copies that, the colours and the places into the list. The
 * first is put off here: when the second comes with that table, the sheet is its data as it lies there and
 * the scroll.
 *
 * Whether the data does stay the same is looked at, not taken for granted: every corner for a sheet's first
 * few times and then once in 32, and one that has changed goes the old way from then on (a ball of light
 * that pulses, a pool that ripples).
 * build_xbox.py names the function wrapped here func_X__game.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "openrac/xbox_sheets.h"
#include "rac1.h"

void func_L08_00259040__game(gaddr to, gaddr from, int count, gaddr scroll); /* add_uv_scroll_offset */
int openrac_game_loaded_overlay(void);

openrac_xbox_sheet openrac_xbox_sheets[OPENRAC_XBOX_SHEETS];
openrac_xbox_sheet_use openrac_xbox_sheet_uses[OPENRAC_XBOX_SHEET_USES];

/* For a debugger: 0, every sheet the old way; those kept, and of them the ones that change. */
volatile int openrac_xbox_sheets_on = 1;
volatile unsigned openrac_xbox_sheets_kept, openrac_xbox_sheets_changing;

#define PACKET OPENRAC_LDATA(0, RAC1_LADDR(00, 0x00161280u))
#define HEAD OPENRAC_LDATA(0, 0x001C4320u) /* the packet's first five quadwords; the second is the GIF tag */

static struct {
    gaddr to, from;
    int count;
    float du, dv;
    int written;
} g_scroll;

static void scroll_write(void) {
    if (g_scroll.to == 0 || g_scroll.written) {
        return;
    }
    const float *from = (const float *)G(g_scroll.from);
    float *to = (float *)G(g_scroll.to);

    for (int i = 0; i < g_scroll.count; ++i) {
        to[2 * i] = from[2 * i] + g_scroll.du;
        to[2 * i + 1] = from[2 * i + 1] + g_scroll.dv;
    }
    g_scroll.written = 1;
}

void func_L08_00259040(gaddr to, gaddr from, int count, gaddr scroll) {
    /* One after another into the same table: the last was for its own sheet alone. */
    if (g_scroll.to != to) {
        scroll_write();
    }
    if (!openrac_xbox_sheets_on || count <= 0 || to == from) {
        g_scroll.to = 0;
        func_L08_00259040__game(to, from, count, scroll);
        return;
    }
    g_scroll.to = to;
    g_scroll.from = from;
    g_scroll.count = count;
    g_scroll.du = GREF(float, scroll);
    g_scroll.dv = GREF(float, scroll + 4u);
    g_scroll.written = 0;
}

static uint32_t argb(uint32_t c) { return (c & 0xFF00FF00u) | (c & 0xFFu) << 16 | (c >> 16 & 0xFFu); }

static int same(const openrac_xbox_sheet *s) {
    const uint32_t *xyz = (const uint32_t *)G(s->xyz), *rgba = (const uint32_t *)G(s->rgba), *st = (const uint32_t *)G(s->st);
    uint32_t differ = 0;

    for (uint32_t i = 0; i < s->count; ++i, xyz += 3, st += 2) {
        uint32_t w[6];

        memcpy(w, &s->v[i], sizeof w);
        differ |= (w[0] ^ xyz[0]) | (w[1] ^ xyz[1]) | (w[2] ^ xyz[2]) | (w[3] ^ argb(rgba[i])) | (w[4] ^ st[0]) | (w[5] ^ st[1]);
    }

    return differ == 0;
}

static int keep(openrac_xbox_sheet *s) {
    const float *xyz = (const float *)G(s->xyz), *st = (const float *)G(s->st);
    const uint32_t *rgba = (const uint32_t *)G(s->rgba);
    float reach = 0.0f;

    s->v = (openrac_gs_strip_vertex *)malloc(s->count * sizeof *s->v);
    if (s->v == NULL) {
        return 0;
    }
    for (int k = 0; k < 3; ++k) {
        s->low[k] = 1.0e30f;
        s->high[k] = -1.0e30f;
    }
    for (uint32_t i = 0; i < s->count; ++i, xyz += 3, st += 2) {
        memcpy(&s->v[i].x, xyz, 12);
        memcpy(&s->v[i].u, st, 8);
        s->v[i].colour = argb(rgba[i]);
        for (int k = 0; k < 3; ++k) {
            s->low[k] = xyz[k] < s->low[k] ? xyz[k] : s->low[k];
            s->high[k] = xyz[k] > s->high[k] ? xyz[k] : s->high[k];
        }
    }
    for (int k = 0; k < 3; ++k) {
        const float half = (s->high[k] - s->low[k]) * 0.5f;

        s->sphere[k] = s->low[k] + half;
        reach += half * half;
    }
    s->sphere[3] = sqrtf(reach);

    return 1;
}

/* The sheet of these, kept now if it was not; NULL: no room. */
static openrac_xbox_sheet *find(uint32_t count, gaddr xyz, gaddr rgba, gaddr st) {
    static int of_level = -1000;
    const int level = openrac_game_loaded_overlay();
    unsigned at = (xyz >> 4 ^ st >> 7 ^ rgba >> 10) % OPENRAC_XBOX_SHEETS;

    /* Another level's: the last one's picture is over (openrac_xbox_gs_release_world). */
    if (level != of_level) {
        for (int i = 0; i < OPENRAC_XBOX_SHEETS; ++i) {
            free(openrac_xbox_sheets[i].v);
        }
        memset(openrac_xbox_sheets, 0, sizeof openrac_xbox_sheets);
        openrac_xbox_sheets_kept = openrac_xbox_sheets_changing = 0;
        of_level = level;
    }
    for (int tries = 0; tries < 24; ++tries, at = (at + 1) % OPENRAC_XBOX_SHEETS) {
        openrac_xbox_sheet *s = &openrac_xbox_sheets[at];

        if (s->count == 0) {
            s->xyz = xyz;
            s->rgba = rgba;
            s->st = st;
            s->count = count;
            if (!keep(s)) {
                s->count = 0;
                return NULL;
            }
            ++openrac_xbox_sheets_kept;
            return s;
        }
        if (s->xyz == xyz && s->st == st && s->rgba == rgba && s->count == count) {
            return s;
        }
    }

    return NULL;
}

int openrac_xbox_sheet_draw(int count, gaddr xyz, gaddr rgba, gaddr st, int mode) {
    static unsigned next;
    const int scrolled = g_scroll.to != 0 && st == g_scroll.to && count <= g_scroll.count;
    const gaddr at = GREF(gaddr, PACKET);
    const uint32_t tag = GREF(uint32_t, HEAD + 0x14u); /* PRE, PRIM */
    openrac_xbox_sheet *s = NULL;

    if (openrac_xbox_sheets_on && count >= 3 && count <= 256 && (at & 15u) == 0 && at != 0 && at < openrac_guest_ram_size - 64u
        && (tag >> 14 & 1u) != 0 && (tag >> 15 & 7u) == 4u) {
        s = find((uint32_t)count, xyz, rgba, scrolled ? g_scroll.from : st);
    }
    if (s != NULL && !s->changes && s->uses != 0 && (s->uses < 6 || (s->uses + (unsigned)(s - openrac_xbox_sheets)) % 32 == 0)
        && !same(s)) {
        s->changes = 1;
        ++openrac_xbox_sheets_changing;
    }
    if (s != NULL) {
        ++s->uses;
    }
    if (s == NULL || s->changes) {
        if (scrolled) {
            scroll_write();
        }
        return 0;
    }

    /* A program start, with the sheet named before it; or, out of view, with nothing. */
    GREF(uint32_t, at) = 0x10000001u;
    GREF(uint32_t, at + 4) = 0;
    GREF(uint32_t, at + 8) = 0;
    GREF(uint32_t, at + 12) = 0;
    GREF(uint32_t, at + 16) = 0;
    GREF(uint32_t, at + 20) = 0x15000000u | (((unsigned)mode & 1u) * 2u + 12u);
    GREF(uint32_t, at + 24) = 0x11000000u;
    GREF(uint32_t, at + 28) = 0;
    if (!openrac_gsview_unseen_box(s->low, s->high)) {
        openrac_xbox_sheet_use *u = &openrac_xbox_sheet_uses[next];

        u->sheet = (uint32_t)(s - openrac_xbox_sheets);
        u->prim = tag >> 15 & 0x7FFu;
        u->du = scrolled ? g_scroll.du : 0.0f;
        u->dv = scrolled ? g_scroll.dv : 0.0f;
        GREF(uint32_t, at + 16) = OPENRAC_XBOX_SHEET_MARK | next;
        next = (next + 1) % OPENRAC_XBOX_SHEET_USES;
    }
    GREF(gaddr, PACKET) = at + 32;

    return 1;
}
