/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Ticks of a level that are run and not drawn.
 *
 * The level's main loop runs the world's update, builds the frame's display list and waits for the
 * blank. The console has a way out when a frame takes too long: it runs the update a second time
 * before the wait, for one display list (the test of the frame's timer at the loop's end; the port's
 * timer stays 0, so it never did). Here every tick built its list, and with the picture at 7 frames
 * a second in Aridia (boot129) seven lists of eight were built, translated and thrown away, in time
 * the picture then did not get.
 *
 * So: while the picture is still busy with an earlier frame and has another waiting, a tick is the
 * update alone, with its blank (the pads, the sound, the frame's count and the clocks as the loop
 * has them), at most openrac_xbox_undrawn_most in a row. They come before the drawn tick's update, not after its list as
 * on the console: the port reads the camera and the objects when the list is sent, at the start of
 * the next pass, and they must be the ones it was built from.
 *
 * build_xbox.py has the loop (level_runtime_and_menus.c, the one all the levels share) call these
 * in place of the game's functions.
 */
#include <stdio.h>

#include "openrac/guest.h"
#include "openrac/game_host.h"
#include "openrac/xbox_gs.h"
#include "rac1.h"

void func_L00_00299250(void); /* update_mode_gameplay */
void func_L00_0029A300(void); /* the scenes in play */
void func_L00_001F91B0(void); /* the gameplay's drawing */
void func_001F45F0(void);     /* the scenes' */
void func_00218908(void);     /* the pads */
int func_0012DDC0(void);      /* the sound library's commands */
int func_00122598(int);       /* sceGsSyncV */
void func_00228110(void);     /* the frame clock */
void openrac_xbox_log_info(const char* text);
void openrac_xbox_yield_ms(unsigned ms); /* gs_d3d.c */
void openrac_xbox_rumble_tick(uint64_t cycles); /* rumble.cpp */
void openrac_xbox_builtin_mods(void);           /* builtin_mods.c */

/* In a row, at most. A variable, for a debugger to compare with 0 (every tick drawn). */
volatile int openrac_xbox_undrawn_most = 3;

#define HERO_FALL_FADE_PENDING 0x20B1u

#define LEVEL_MODE OPENRAC_LDATA(0, 0x0015F6A8u)
#define MODE_FRAMES OPENRAC_LDATA(0, 0x0015F6ACu)
#define SKIP_FRAME OPENRAC_LDATA(0, 0x0015F6BCu)
#define LOOP_EXIT OPENRAC_LDATA(0, 0x0015F650u)
#define FRAMES OPENRAC_LDATA(0, 0x0015F4F8u)
#define CLOCK_PAUSED OPENRAC_LDATA(0, 0x0015F690u)
#define SCENE_HELD OPENRAC_LDATA(0, 0x0016C9B0u)
/* The texts the update leaves for after the drawing: their count, and where the next one's goes. */
#define TEXTS OPENRAC_LDATA(0, 0x0015F0C4u)
#define TEXTS_NEXT OPENRAC_LDATA(0, 0x0015F0C0u)
#define TEXTS_ROOM OPENRAC_LDATA(0, 0x0016A140u)

/* Since the start: the processor's cycles in each, the ticks and those drawn. */
volatile uint64_t openrac_xbox_lt_update, openrac_xbox_lt_draw;
volatile unsigned openrac_xbox_lt_ticks, openrac_xbox_lt_drawn;

static __inline uint64_t cycles(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static void update(void (*run)(void)) {
    static uint64_t update_told, draw_told;
    static unsigned drawn_told;
    const uint64_t t = cycles();

    openrac_xbox_builtin_mods();
    run();
    if (run == func_L00_00299250) {
        openrac_xbox_rumble_tick(t);
    }
    openrac_xbox_lt_update += cycles() - t;

    if (++openrac_xbox_lt_ticks % 600 == 0) {
        const unsigned drawn = openrac_xbox_lt_drawn - drawn_told;
        char line[160];

        snprintf(
            line, sizeof line, "ticks: %u of 600 drawn; %u us a tick for the world, %u us for each drawing", drawn,
            (unsigned)((openrac_xbox_lt_update - update_told) / 733 / 600),
            drawn ? (unsigned)((openrac_xbox_lt_draw - draw_told) / 733 / drawn) : 0u
        );
        openrac_xbox_log_info(line);
        update_told = openrac_xbox_lt_update;
        draw_told = openrac_xbox_lt_draw;
        drawn_told = openrac_xbox_lt_drawn;
    }
}

/* Whether the loop would run the same update again next: nothing in the last one asked for
 * anything else (a menu, a scene, a load, the hero's fall). */
static int goes_on(int mode) {
    return GREF(int, LEVEL_MODE) == mode && GREF(int, SKIP_FRAME) == 0 && GREF(int, LOOP_EXIT) == 0
           && GREF(uint8_t, 0x0013F450u + HERO_FALL_FADE_PENDING) == 0
           && (mode != 2 || GREF(int16_t, SCENE_HELD) == 0);
}

static void ticks(int mode, void (*run)(void)) {
    /* A scene's pictures show as many ticks each, for its movement to be even. */
    const int every = mode == 2 && openrac_xbox_undrawn_most > 0 ? openrac_xbox_pace_every() : 0;
    int n;

    for (n = 0; (every ? n < every - 1 : n < openrac_xbox_undrawn_most && openrac_xbox_gs_behind()) && goes_on(mode); ++n) {
        update(run);
        /* Something else comes next: this tick is drawn after all, by the loop. */
        if (!goes_on(mode)) {
            return;
        }
        /* The end of the pass and the start of the next, as the loop has them. */
        GREF(int, TEXTS) = 0;
        GREF(gaddr, TEXTS_NEXT) = TEXTS_ROOM;
        GREF(int, MODE_FRAMES) += 1;
        (void)func_00122598(0);
        GREF(int, FRAMES) += 1;
        func_00228110();
        GREF(int, CLOCK_PAUSED) = 0;
        (void)func_0012DDC0();
        func_00218908();
    }

    /* Too far behind: the picture has the processor until it takes its next frame, and the game
     * runs slower for it, as on the console. */
    for (n = 0; n < 40 && openrac_xbox_undrawn_most > 0 && openrac_xbox_gs_behind(); ++n) {
        openrac_xbox_yield_ms(1);
    }
    update(run);
}

static void draw(void (*run)(void)) {
    const uint64_t t = cycles();

    run();
    openrac_xbox_lt_draw += cycles() - t;
    ++openrac_xbox_lt_drawn;
}

void openrac_xbox_level_play(void) { ticks(0, func_L00_00299250); }
void openrac_xbox_level_scene(void) { ticks(2, func_L00_0029A300); }
void openrac_xbox_level_play_draw(void) { draw(func_L00_001F91B0); }
void openrac_xbox_level_scene_draw(void) { draw(func_001F45F0); }
