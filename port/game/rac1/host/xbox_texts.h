/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's own messages and menu buttons (xbox_texts.c). Elsewhere the game's stay. */
#ifndef OPENRAC_RAC1_XBOX_TEXTS_H
#define OPENRAC_RAC1_XBOX_TEXTS_H

#include <stdint.h>

#include "openrac/guest.h"

#if defined(OPENRAC_XBOX)
/* The Xbox's text of message `id` in the game's language, 0 when the game's own is right. */
gaddr rac1_xbox_text(int id);
/* The game's `text` of message `id`, with the Xbox's button when it is a menu's prompt. */
gaddr rac1_xbox_prompt(int id, gaddr text);
/* What the Sound page says for stereo (its message 0x521B): 5.1 is the game's stereo too. */
enum { RAC1_XBOX_STEREO = 0, RAC1_XBOX_5_1 = 0x7A04, RAC1_XBOX_5_1_OFF = 0x7A05 };
void rac1_xbox_stereo_says(int id);
/* A pad report on its way to the game: in the menus X is Circle and B Triangle. */
void rac1_xbox_menu_buttons(uint8_t* report);
#else
#define rac1_xbox_text(id) ((void)(id), (gaddr)0)
#define rac1_xbox_prompt(id, text) (text)
#define rac1_xbox_menu_buttons(report) ((void)(report))
#endif

#endif
