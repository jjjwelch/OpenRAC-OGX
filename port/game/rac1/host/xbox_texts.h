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
/* The game's `text` of message `id`, with its Circle made Square when it is a menu's prompt. */
gaddr rac1_xbox_prompt(int id, gaddr text);
/* A pad report on its way to the game: in the menus Square and Circle change places. */
void rac1_xbox_menu_buttons(uint8_t* report);
#else
#define rac1_xbox_text(id) ((void)(id), (gaddr)0)
#define rac1_xbox_prompt(id, text) (text)
#define rac1_xbox_menu_buttons(report) ((void)(report))
#endif

#endif
