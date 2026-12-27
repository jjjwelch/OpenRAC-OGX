/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * When each picture is shown.
 *
 * The world moves on 60 times a second, and with two or three of its ticks to a picture the pictures
 * went up as soon as each was done: one two blanks after its tick, the next three or four, and what
 * moves evenly in the game moved in fits on the TV. Here
 *  - the game's ticks keep step with the TV's blanks (59.94 a second, not 60: they slid past each
 *    other, and every few seconds a tick came just before a blank instead of just after);
 *  - a picture goes up a set number of blanks after the tick it shows, the same for all, as many as
 *    the pictures of late have taken (openrac_xbox_pace_present, before the swap), waiting in the
 *    queue for it while the next is drawn;
 *  - in the scenes, which nobody steers, every picture shows as many ticks as the last
 *    (openrac_xbox_pace_every, for xbox/game/level_ticks.c).
 */
#include <xtl.h>
#include <stdint.h>
#include <stdio.h>

#include "openrac/xbox_gs.h"

#define CYCLES 733333333.0 /* a second, of the processor's counter */
#define PHASE 0.0012       /* a tick is due this long after its blank */

void openrac_xbox_log_info(const char *text); /* xbox_main.cpp */

static volatile LONG g_blanks;
static volatile uint64_t g_blank_at;
static double g_period; /* seconds from blank to blank; 0: not known yet */
static uint64_t g_from_at;
static LONG g_from;

/* For a debugger: 0, pictures go up as soon as they are done, as they did. */
volatile int openrac_xbox_paced = 1;

static __inline uint64_t cycles(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static void __cdecl on_blank(D3DVBLANKDATA *data) {
    g_blank_at = cycles();
    g_blanks = (LONG)data->VBlank;
}

/* The pictures queued for the TV. The screen has three buffers (console.c): one on the TV, one done
 * and waiting for its blank, one being drawn, so that nothing waits for a picture to go up. With
 * two, the picture's thread waited here for the blank and the next picture began only then: 3 of
 * Kerwan's 23 pictures a second went that way (boot133). Direct3D puts each picture up a number of
 * blanks after the one before; it takes that number from the device as it was made and has no call
 * to change it, so it is set where it is kept. */
extern uint8_t *g_device __asm__("__ZN3D3D9g_pDeviceE");
#define DEVICE_INTERVAL 0x20E4      /* as asked for: D3DPRESENT_INTERVAL_ONE */
#define DEVICE_BLANKS_BETWEEN 0x24F0 /* what D3DDevice_Swap sends along with the picture */
static volatile uint32_t *g_between; /* NULL: not where it is thought to be; pictures wait here, as they did */
static volatile LONG g_swaps_done, g_swap_blank; /* pictures the chip has finished, and the last one's blank */
static LONG g_swaps, g_queued;                   /* pictures handed over, and the last one's blank */

static void __cdecl on_swap(D3DSWAPDATA *data) {
    g_swap_blank = (LONG)data->SwapVBlank;
    ++g_swaps_done;
}

/* On the picture's thread, once the device is made. */
void openrac_xbox_pace_start(void) {
    if (g_device && *(uint32_t *)(g_device + DEVICE_INTERVAL) == D3DPRESENT_INTERVAL_ONE
        && *(uint32_t *)(g_device + DEVICE_BLANKS_BETWEEN) == 1)
        g_between = (volatile uint32_t *)(g_device + DEVICE_BLANKS_BETWEEN);
    openrac_xbox_log_info(g_between ? "pace: three buffers, pictures queued for their blanks"
                                    : "pace: pictures wait for their blanks");
    D3DDevice_SetVerticalBlankCallback(on_blank);
    D3DDevice_SetSwapCallback(on_swap);
}

/* The next swap's picture is to go up at blank `due` (0: as soon as it is done). Returns the blank it
 * should be at. */
static LONG queue(LONG due) {
    /* The last one's own blank, once the chip has done it; else where it was sent. */
    const LONG last = g_swaps_done >= g_swaps && g_swaps ? g_swap_blank : g_queued;
    const LONG soonest = g_blanks + 1 > last + 1 ? g_blanks + 1 : last + 1;
    LONG at = due > soonest ? due : soonest, between = at - last;
    if (between > 7) { /* as many as it can be told: wait for the rest */
        int i;
        for (i = 0; i < 90 && g_blanks + 7 < at; ++i)
            Sleep(1);
        between = 1; /* (past by then: the chip's own next blank) */
        for (i = 0; i < 90 && g_blanks + 1 < at; ++i)
            Sleep(1);
    }
    if (between < 1)
        between = 1;
    *g_between = (uint32_t)between;
    g_queued = at;
    ++g_swaps;
    return at;
}

static void blank_now(LONG *count, uint64_t *at) {
    do {
        *count = g_blanks;
        *at = g_blank_at;
    } while (*count != g_blanks);
}

/* The blank the running tick belongs to. */
static volatile LONG g_tick_blank;

/* The game's next tick is due in `due` seconds, one tick lasting `tick`: how much later it should be
 * to keep step with the blanks (a little at a time; 0 for a TV with another rate). */
double openrac_xbox_pace_tick(double due, double tick) {
    LONG count, ahead;
    uint64_t at;
    double since, turns, off;

    blank_now(&count, &at);
    if (count < 2)
        return 0.0;
    /* The period, over the last ten seconds or so. */
    if (g_from == 0 || count < g_from || count - g_from > 900) {
        g_from = count;
        g_from_at = at;
    } else if (count - g_from >= 120) {
        const double p = (double)(at - g_from_at) / CYCLES / (double)(count - g_from);
        if (p > 0.01 && p < 0.03)
            g_period = p;
    }
    if (g_period == 0.0)
        return 0.0;
    since = (double)(cycles() - at) / CYCLES + due - PHASE; /* from the last blank to the due time */
    turns = since / g_period;
    ahead = (LONG)(turns + (turns < 0.0 ? -0.5 : 0.5));
    InterlockedExchange(&g_tick_blank, count + ahead);
    if (!openrac_xbox_paced || g_period / tick > 1.01 || g_period / tick < 0.99)
        return 0.0;
    off = ((double)ahead - turns) * g_period * 0.1;
    return off > 0.0003 ? 0.0003 : off < -0.0003 ? -0.0003 : off;
}

long openrac_xbox_pace_blank(void) {
    return g_tick_blank;
}

/* A movie's: its frame, `step` seconds after the last, is to be seen in `in` seconds; the blank for that
 * (0: not known). As many blanks after the last frame's as the step has, one more or fewer only when
 * that is well off the time: a movie's 30 a second against the TV's 59.94 would else fall now on one
 * side of a blank, now on the other. */
long openrac_xbox_pace_movie(double in, double step) {
    static LONG last;
    LONG count, next;
    uint64_t at;
    double when;
    blank_now(&count, &at);
    if (g_period == 0.0 && g_from && count - g_from >= 30) {
        const double p = (double)(at - g_from_at) / CYCLES / (double)(count - g_from);
        if (p > 0.01 && p < 0.03)
            g_period = p;
    } else if (g_from == 0) { /* no tick has run yet: the logos */
        g_from = count;
        g_from_at = at;
    }
    if (g_period == 0.0 || !openrac_xbox_paced)
        return 0;
    when = (double)count + ((double)(cycles() - at) / CYCLES + in) / g_period;
    next = last + (LONG)(step / g_period + 0.5);
    if ((double)next - when > 0.8 || when - (double)next > 0.8)
        next = (LONG)(when + 0.5);
    last = next;
    return next;
}

/* How long after its tick each of the last pictures could be shown, in blanks. */
#define RECENT 48
static uint8_t g_took[RECENT];
static unsigned g_took_at;
static volatile LONG g_after = 2;

static void took(LONG blanks) {
    int n[16] = {0}, i, over = 0, after;
    g_took[g_took_at++ % RECENT] = (uint8_t)(blanks < 1 ? 1 : blanks > 15 ? 15 : blanks);
    if (g_took_at % 8 != 0)
        return;
    for (i = 0; i < RECENT; ++i)
        ++n[g_took[i]];
    /* As many as all but a few needed. */
    for (after = 15; after > 1; --after) {
        over += n[after];
        if (over > RECENT / 10)
            break;
    }
    if (after > 5)
        after = 5;
    /* Fewer only once it is clear: each change is a jolt. */
    if (after > g_after || g_took_at % RECENT == 0)
        InterlockedExchange(&g_after, after);
}

/* A picture of blank `blank`'s tick is ready to be swapped in: waits until the swap's own blank is
 * the one it should be seen at. */
void openrac_xbox_pace_present(long blank, long show) {
    static LONG shown_blank, shown_tick;
    static unsigned shown, even, late, apart[8];
    LONG at, due;
    int i;

    if (show != 0) { /* a movie's */
        if (g_between && show - g_blanks < 12) {
            queue(show);
            return;
        }
        for (i = 0; i < 90 && g_blanks + 1 < show && show - g_blanks < 12; ++i)
            Sleep(1);
        return;
    }
    at = g_blanks + 1;
    /* Not the play's (a load, a movie's end): shown at once. */
    if (g_period == 0.0 || blank == 0 || at - blank > 30 || at - blank < 0) {
        if (g_between)
            queue(0);
        return;
    }
    took(at - blank);
    due = blank + g_after;
    if (g_between) {
        at = queue(openrac_xbox_paced ? due : 0);
    } else {
        if (openrac_xbox_paced)
            for (i = 0; i < 90 && g_blanks + 1 < due; ++i)
                Sleep(1);
        at = g_blanks + 1;
    }

    /* For the log: how far apart, and whether the ticks shown moved on by as much. */
    ++shown;
    if (at > due)
        ++late;
    if (at - shown_blank == blank - shown_tick)
        ++even;
    ++apart[at - shown_blank > 7 || at - shown_blank < 0 ? 7 : at - shown_blank];
    shown_blank = at;
    shown_tick = blank;
    if (shown == 300) {
        char line[200];
        _snprintf(line, sizeof line,
                  "pace: 300 pictures, %u in step with the game, %u late; shown %ld blanks after their tick; apart 1:%u 2:%u 3:%u 4:%u more:%u; the TV %.2f a second",
                  even, late, (long)g_after, apart[1], apart[2], apart[3], apart[4], apart[5] + apart[6] + apart[7] + apart[0],
                  1.0 / g_period);
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        shown = even = late = 0;
        for (i = 0; i < 8; ++i)
            apart[i] = 0;
    }
}

int openrac_xbox_pace_every(void) {
    return openrac_xbox_paced ? (int)g_after : 0;
}
