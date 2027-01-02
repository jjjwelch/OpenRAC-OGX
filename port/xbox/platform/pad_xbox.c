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
#include "openrac/xbox_settings.h"
#include "openrac/xbox_wide.h"


#define PORTS 4

static HANDLE g_pads[PORTS];
static volatile int g_ready;

/* ---- The motors ----
 *
 * The game's thread says what the first controller's motors do and for how long (openrac_xbox_motors);
 * the sound's thread, which runs whatever the game is waiting for, sends it, and nothing once that
 * time is over: a level's load or a hang never leaves a controller shaking. */
static CRITICAL_SECTION g_lock; /* g_pads[0], opened and closed on the game's thread */
static volatile int g_large, g_small;
static volatile DWORD g_until;
static XINPUT_FEEDBACK g_feedback;
static DWORD g_sent = ~0u; /* what the controller was last told: the large motor's half, the small one's */

void openrac_xbox_motors(int large, int small, unsigned ms) {
    g_large = large < 0 ? 0 : large > 255 ? 255 : large;
    g_small = small != 0;
    g_until = (GetTickCount() + ms) | 1;
}

void openrac_xbox_motors_run(void) {
    const int on = openrac_xbox_vibration && g_until && (LONG)(g_until - GetTickCount()) > 0;
    const DWORD want = on ? (DWORD)(g_large * 257) << 16 | (g_small ? 0xFFFFu : 0u) : 0;
    DWORD r;
    if (!g_ready || want == g_sent)
        return;
    EnterCriticalSection(&g_lock);
    /* The one before has to be through first: the structure is the driver's until then. */
    if (g_pads[0] && g_feedback.Header.dwStatus != ERROR_IO_PENDING) {
        memset(&g_feedback, 0, sizeof g_feedback);
        g_feedback.Rumble.wLeftMotorSpeed = (WORD)(want >> 16);
        g_feedback.Rumble.wRightMotorSpeed = (WORD)want;
        r = XInputSetState(g_pads[0], &g_feedback);
        if (r == ERROR_IO_PENDING || r == ERROR_SUCCESS)
            g_sent = want;
    }
    LeaveCriticalSection(&g_lock);
}

static void update_devices(void) {
    DWORD inserted, removed;
    int i;

    if (!g_ready) {
        DWORD present = XGetDevices(XDEVICE_TYPE_GAMEPAD);
        const int kept = openrac_xbox_setting_load(OPENRAC_XBOX_VIBRATION);
        if (kept >= 0)
            openrac_xbox_vibration = kept;
        InitializeCriticalSection(&g_lock);
        for (i = 0; i < PORTS; ++i)
            if (present & (1u << i))
                g_pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);
        g_ready = 1;
    }
    if (XGetDeviceChanges(XDEVICE_TYPE_GAMEPAD, &inserted, &removed)) {
        EnterCriticalSection(&g_lock);
        for (i = 0; i < PORTS; ++i) {
            if ((removed & (1u << i)) && g_pads[i]) {
                XInputClose(g_pads[i]);
                g_pads[i] = NULL;
            }
            if ((inserted & (1u << i)) && !g_pads[i])
                g_pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);
        }
        if ((inserted | removed) & 1u)
            g_sent = ~0u;
        LeaveCriticalSection(&g_lock);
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
    /* Back, Black and White held for two seconds: back to the 4:3 picture, for a television that shows
     * nothing (or nonsense) of the widescreen one. */
    if (port == 0) {
        static DWORD since;
        if (!openrac_xbox_wide || !(g->wButtons & XINPUT_GAMEPAD_BACK) || !PRESSED(XINPUT_GAMEPAD_BLACK) || !PRESSED(XINPUT_GAMEPAD_WHITE))
            since = 0;
        else if (since == 0)
            since = GetTickCount() | 1;
        else if (GetTickCount() - since > 2000) {
            openrac_xbox_wide = 0;
            openrac_xbox_wide_keep(0);
        }
    }
    if (g->wButtons & XINPUT_GAMEPAD_BACK) held |= 1u << 0;        /* Select */
    if (g->wButtons & XINPUT_GAMEPAD_LEFT_THUMB) held |= 1u << 1;  /* L3 */
    if (g->wButtons & XINPUT_GAMEPAD_RIGHT_THUMB) held |= 1u << 2; /* R3 */
    if (g->wButtons & XINPUT_GAMEPAD_START) held |= 1u << 3;       /* Start */
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_UP) held |= 1u << 4;
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) held |= 1u << 5;
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_DOWN) held |= 1u << 6;
    if (g->wButtons & XINPUT_GAMEPAD_DPAD_LEFT) held |= 1u << 7;
    if (PRESSED(XINPUT_GAMEPAD_BLACK)) held |= 1u << 8;   /* L2 */
    if (PRESSED(XINPUT_GAMEPAD_WHITE)) held |= 1u << 9;   /* R2 */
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
