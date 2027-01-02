/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The game's sheets of water, rain, lava and light: strips whose places and colours stay as the level's
 * data has them and whose texture scrolls (draw_env_overlay_mesh, func_L00_001FDE48). Batalia shows four
 * thousand corners of them a picture, and until boot156 every one was written into the game's list, read
 * out of it again, and copied twice more on its way to the chip: a tenth of the processor's time in its
 * fights. Each is kept once now, in memory the chip reads, and a picture has only its number and how far it
 * has scrolled (xbox/game/sheets.c; drawn by platform/world_d3d.c, world_strips). */
#ifndef OPENRAC_XBOX_SHEETS_H
#define OPENRAC_XBOX_SHEETS_H

#include <stdint.h>

#include "openrac/xbox_gs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OPENRAC_XBOX_SHEETS 512

typedef struct openrac_xbox_sheet {
    uint32_t xyz, rgba, st, count; /* in the game's memory: what it is known by */
    openrac_gs_strip_vertex *v;    /* its own copy, for the processor; written once, before its first picture */
    float low[3], high[3], sphere[4];
    uint32_t uses;
    int changes; /* its data is not the same from tick to tick: sent the old way */
} openrac_xbox_sheet;
extern openrac_xbox_sheet openrac_xbox_sheets[OPENRAC_XBOX_SHEETS];

/* One drawn: in the game's list, a VIF word that names a place in a ring of these. */
typedef struct openrac_xbox_sheet_use {
    uint32_t sheet, prim;
    float du, dv;
} openrac_xbox_sheet_use;
#define OPENRAC_XBOX_SHEET_USES 2048 /* (a list waits a tick or two; 256 are drawn of one at most) */
extern openrac_xbox_sheet_use openrac_xbox_sheet_uses[OPENRAC_XBOX_SHEET_USES];
/* VIF's MARK, which the chip does nothing for, with a count, which the game's has not; the place in the low half. */
#define OPENRAC_XBOX_SHEET_MARK 0x075A0000u

/* The game's thread (water_surfaces.c): the sheet put in the list as above, or left out when it is not in
 * view; 0: to be sent the old way, its texture's places (`st`) as the game would have them. */
int openrac_xbox_sheet_draw(int count, uint32_t xyz, uint32_t rgba, uint32_t st, int mode);

/* Whether a box is wholly out of the game's view (xbox/gfx/gs_hooks.cpp). */
int openrac_gsview_unseen_box(const float low[3], const float high[3]);

#ifdef __cplusplus
}
#endif
#endif
