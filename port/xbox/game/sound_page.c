/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * 5.1 on the game's Sound page, the boot menu's and the pause menu's. Its third row goes between
 * mono and stereo; here 5.1 comes after stereo. To the game it is stereo (its own setting, which its
 * saves keep), and whether the effects also go behind the player is the port's (xbox_settings.h).
 * build_xbox.py names the two functions wrapped here func_X__game.
 */
#include "openrac/guest.h"
#include "openrac/xbox_settings.h"
#include "rac1.h"
#include "xbox_texts.h"

int func_0021DB30__game(gaddr screen); /* sound_options_menu */
int func_0021DE08__game(gaddr screen); /* DrawSoundMenu */
void func_0012E380(int mode);          /* snd_SetPlaybackMode */

/* The game's setting: 0 mono. */
#define STEREO OPENRAC_DATA(RAC1_ADDR(0x0015EEE8u))

int func_0021DB30(gaddr screen) {
    const int before = GREF(int, STEREO);
    const int result = func_0021DB30__game(screen);

    if (GREF(int, STEREO) == before) {
        return result;
    }
    if (before != 0 && !openrac_xbox_surround) {
        /* From stereo on to 5.1, which the game goes on taking for stereo. */
        GREF(int, STEREO) = before;
        func_0012E380(0);
        openrac_xbox_surround = 1;
        openrac_xbox_setting_keep(OPENRAC_XBOX_SURROUND, 1);
    } else if (before != 0) {
        openrac_xbox_surround = 0;
        openrac_xbox_setting_keep(OPENRAC_XBOX_SURROUND, 0);
    }

    return result;
}

int func_0021DE08(gaddr screen) {
    rac1_xbox_stereo_says(!openrac_xbox_surround       ? RAC1_XBOX_STEREO
                          : openrac_xbox_dolby_digital ? RAC1_XBOX_5_1
                                                       : RAC1_XBOX_5_1_OFF);

    const int result = func_0021DE08__game(screen);

    rac1_xbox_stereo_says(RAC1_XBOX_STEREO);

    return result;
}
