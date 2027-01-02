/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The port's own options on the game's menus: the picture's shape (xbox_wide.h), 5.1 sound
 * (xbox/game/sound_page.c) and the controller's vibration (xbox/game/controls.c). Each is kept in a file of
 * one line in the title's own place on the hard disk. */
#ifndef OPENRAC_XBOX_SETTINGS_H
#define OPENRAC_XBOX_SETTINGS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { OPENRAC_XBOX_WIDESCREEN, OPENRAC_XBOX_SURROUND, OPENRAC_XBOX_VIBRATION } openrac_xbox_setting;

int openrac_xbox_setting_load(openrac_xbox_setting which);          /* 0 or 1; -1: none kept (storage.c) */
void openrac_xbox_setting_keep(openrac_xbox_setting which, int on); /* storage.c */

/* 1: the effects on four speakers about the player. Chosen on the Sound page; until it has been, on
 * when the dashboard has Dolby Digital on. */
extern volatile int openrac_xbox_surround;
/* The dashboard's own setting, as the game starts. Without it nothing carries more than two channels
 * out of the console, and the effects stay in stereo whatever is chosen. */
extern volatile int openrac_xbox_dolby_digital;
int openrac_xbox_surround_plays(void); /* both of them */

/* 1: the controller's motors. On until it is turned off on the Controls page. */
extern volatile int openrac_xbox_vibration;

#ifdef __cplusplus
}
#endif
#endif
