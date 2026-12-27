/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox controllers as the game's DualShock 2s (openrac_game_pad, game_host.cpp): ports 1 and 2
 * of the console are the game's two pads. The buttons go in the console's order, active low
 * (platform/pad.h); the sticks as the pad sends them, 0..255 with 128 at rest and up as 0.
 *
 *   A Cross    B Circle    X Square    Y Triangle
 *   left trigger L1        right trigger R1
 *   Black L2               White R2
 *   Back Select            Start Start
 *   D-pad, stick clicks (L3, R3) as they are
 *
 * The triggers are L1/R1 because the game uses those all the time; the analog buttons count as
 * pressed past a third of their travel. Called on the game's thread once a frame per port.
 */
#include <xtl.h>

#include "openrac/xbox_pad.h"
#include "openrac/xbox_console.h"

void openrac_xbox_world_toggle(void); /* world_d3d.c */
const char *openrac_xbox_world_look(int by);

#define PORTS 4

static HANDLE g_pads[PORTS];
static int g_ready;

static void update_devices(void) {
    DWORD inserted, removed;
    int i;

    if (!g_ready) {
        DWORD present = XGetDevices(XDEVICE_TYPE_GAMEPAD);
        for (i = 0; i < PORTS; ++i)
            if (present & (1u << i))
                g_pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);
        g_ready = 1;
    }
    if (XGetDeviceChanges(XDEVICE_TYPE_GAMEPAD, &inserted, &removed)) {
        for (i = 0; i < PORTS; ++i) {
            if ((removed & (1u << i)) && g_pads[i]) {
                XInputClose(g_pads[i]);
                g_pads[i] = NULL;
            }
            if ((inserted & (1u << i)) && !g_pads[i])
                g_pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);
        }
    }
}

/* A stick axis (-32768..32767, up positive) as the pad's byte (0..255, 128 at rest). */
static unsigned char axis(SHORT value, int flip) {
    int v = flip ? -(int)value - 1 : (int)value;
    int b = 128 + (v >> 8);
    return (unsigned char)(b < 0 ? 0 : b > 255 ? 255 : b);
}

int openrac_xbox_pad(int port, unsigned short *buttons, unsigned char analog[4]) {
    XINPUT_STATE s;
    unsigned short held = 0;
    const XINPUT_GAMEPAD *g;

    /* Port 0 updates the devices once a frame. */
    if (port == 0)
        update_devices();
    if (port < 0 || port >= PORTS || !g_pads[port] || XInputGetState(g_pads[port], &s) != ERROR_SUCCESS)
        return 0;
    g = &s.Gamepad;

#define PRESSED(i) (g->bAnalogButtons[i] > 0x50)
    /* Both thumbsticks clicked together turn the log over the picture on or off. */
    {
        static int both_before;
        const int both = (g->wButtons & XINPUT_GAMEPAD_LEFT_THUMB) && (g->wButtons & XINPUT_GAMEPAD_RIGHT_THUMB);
        if (both && !both_before)
            openrac_xbox_console_toggle();
        both_before = both;
    }
    /* Black and White together: the world's recorded cells or its direct drawing (to compare). */
    {
        static int pair_before;
        const int pair = PRESSED(XINPUT_GAMEPAD_WHITE) && PRESSED(XINPUT_GAMEPAD_BLACK);
        if (pair && !pair_before)
            openrac_xbox_world_toggle();
        pair_before = pair;
    }
    /* Back and White together: the next way of smoothing the textures (world_d3d.c); Back and Black: the
     * one before. Told on the screen; the game sees none of them. */
    const int by = !(g->wButtons & XINPUT_GAMEPAD_BACK) ? 0 : PRESSED(XINPUT_GAMEPAD_WHITE) ? 1
                   : PRESSED(XINPUT_GAMEPAD_BLACK) ? -1 : 0, look = by != 0;
    {
        static int look_before;
        if (look && !look_before)
            openrac_xbox_console_say(openrac_xbox_world_look(by));
        look_before = look;
    }
    /* Back opens the map as it is let go, for a moment, unless it was held for one of those: the map
     * opened each time before the other button came. */
    {
        static int down, spent, pulse;
        if (g->wButtons & XINPUT_GAMEPAD_BACK) {
            spent = look || (down && spent);
            down = 1;
        } else {
            if (down && !spent)
                pulse = 4;
            down = spent = 0;
        }
        if (pulse > 0) {
            --pulse;
            held |= 1u << 0; /* Select */
        }
    }
    if (g->wButtons & XINPUT_GAMEPAD_LEFT_THUMB) held |= 1u << 1;  /* L3 */
    if (g->wButtons & XINPUT_GAMEPAD_RIGHT_THUMB) held |= 1u << 2; /* R3 */
    if (g->wButtons & XINPUT_GAMEPAD_START) held |= 1u << 3;       /* Start */
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_UP) held |= 1u << 4;
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) held |= 1u << 5;
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_DOWN) held |= 1u << 6;
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_LEFT) held |= 1u << 7;
    if (!look && PRESSED(XINPUT_GAMEPAD_BLACK)) held |= 1u << 8;   /* L2 */
    if (!look && PRESSED(XINPUT_GAMEPAD_WHITE)) held |= 1u << 9;   /* R2 */
    if (PRESSED(XINPUT_GAMEPAD_LEFT_TRIGGER)) held |= 1u << 10;    /* L1 */
    if (PRESSED(XINPUT_GAMEPAD_RIGHT_TRIGGER)) held |= 1u << 11;   /* R1 */
    if (PRESSED(XINPUT_GAMEPAD_Y)) held |= 1u << 12;               /* Triangle */
    if (PRESSED(XINPUT_GAMEPAD_B)) held |= 1u << 13;               /* Circle */
    if (PRESSED(XINPUT_GAMEPAD_A)) held |= 1u << 14;               /* Cross */
    if (PRESSED(XINPUT_GAMEPAD_X)) held |= 1u << 15;               /* Square */
#undef PRESSED

    *buttons = (unsigned short)~held;
    analog[0] = axis(g->sThumbRX, 0);
    analog[1] = axis(g->sThumbRY, 1);
    analog[2] = axis(g->sThumbLX, 0);
    analog[3] = axis(g->sThumbLY, 1);
    return 1;
}
