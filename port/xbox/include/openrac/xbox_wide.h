/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The widescreen picture (xbox/game/wide.c): 16:9, 640 pixels
 * that the signal (xbox_video.h) or the television widens by a third. The world is seen a third wider; the game's own 2D drawing is made for 4:3 and is
 * drawn narrower by as much, in the middle, its HUD out at the sides. */
#ifndef OPENRAC_XBOX_WIDE_H
#define OPENRAC_XBOX_WIDE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPENRAC_XBOX_WIDER (4.0f / 3.0f)
/* What the picture gains at each side, in the game's pixels (512 across at 4:3). */
#define OPENRAC_XBOX_WIDE_SIDE 85

/* 1: 16:9. The Video page's row (Options on the boot menu), kept in T:\display.ini; the dashboard's setting until there is one. */
extern volatile int openrac_xbox_wide;
int openrac_xbox_wide_load(void);          /* storage.c: -1 none kept */
void openrac_xbox_wide_keep(int on);       /* storage.c */
/* 1 while a movie made 16:9 plays (D:\data\xbox\movies_wide): it fills the picture (gs_d3d.c). */
extern volatile int openrac_xbox_movie_wide;

/* Written into the game's 2D list (a NOP's value: the kind in the top 16 bits), read by gfx/gs_view.cpp. */
enum {
    OPENRAC_WIDE_BAND = 0x5842, /* 1: what follows is cut at the 4:3 picture's sides (the menus' parked panels) */
    OPENRAC_WIDE_SIDE = 0x5853, /* 1: what follows goes out to its side */
    OPENRAC_WIDE_WHOLE = 0x5857 /* 1: what follows covers the whole picture */
};

#ifdef __cplusplus
}
#endif
#endif
