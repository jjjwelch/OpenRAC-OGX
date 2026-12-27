/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The glints that turn on the bolts lying about (func_001F9478: the game's table of 16). The console
 * draws each as a flat strip at its place on the screen, with the depth of its place in the world,
 * into the depth buffer the walls are in. The Xbox draws the game's flat pieces after the world, into
 * a depth buffer of their own, and the glints of bolts behind a wall or a pillar shone through it
 * (boot133, Kerwan). They go to the world's quads instead. build_xbox.py names the translated one
 * func_001F9478__game.
 */
#include <string.h>

#include "../../game/common/lib/effect_texture.h"
#include "openrac/guest.h"
#include "rac1.h"

void func_001F9478__game(void);
void openrac_gsview_glint(const float* place, int bright, float turn, float size, uint64_t tex0, uint32_t source,
                          uint32_t pixels, uint32_t clut); /* xbox/gfx/gs_hooks.cpp */

/* The display list's next word, and the size of what is in an entry of the table. */
#define LIST_POINTER 0x00161000u
#define GLINTS 0x0018EE00u
#define GLINT_BYTES 0x20
#define GLINT_TEXTURE 0x13

void func_001F9478(void) {
    const gaddr list = GREF(gaddr, OPENRAC_DATA(LIST_POINTER));
    uint32_t pixels = 0, clut = 0, source = 0;
    uint64_t tex0 = 0;

    /* The game's own: it also takes the glints off the screen out of the table. Its strips are
     * dropped, but for the blend it leaves behind. */
    func_001F9478__game();
    GREF(gaddr, OPENRAC_DATA(LIST_POINTER)) = list;
    func_00234C98(0x42, 0x8000000044LL);

    for (int i = 0; i < 16; ++i) {
        const uint8_t* r = (const uint8_t*)G(OPENRAC_DATA(GLINTS) + (gaddr)(i * GLINT_BYTES));
        int16_t left, bright;
        float place[3], turn, size;

        memcpy(&left, r + 0x10, 2);
        memcpy(&bright, r + 0x12, 2);

        if (left <= 0) {
            continue;
        }

        if (tex0 == 0) {
            tex0 = (uint64_t)func_001F4868(GLINT_TEXTURE);
            source = openrac_effect_texture(tex0, GREF(int, OPENRAC_DATA(0x0015F558u)), OPENRAC_DATA(0x0018D140u), &pixels,
                                            &clut);
        }

        memcpy(place, r, sizeof place);
        memcpy(&turn, r + 0x18, 4);
        memcpy(&size, r + 0x1C, 4);
        openrac_gsview_glint(place, bright, turn, size, tex0, source, pixels, clut);
    }
}
