/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The television's signal for the widescreen picture (xbox_video.h).
 *
 * 480p has no way of saying that it is 16:9: the console's 4:3 and 16:9 480p are one and the same mode,
 * and what comes after it (an HDMI board, the television) takes it for 4:3, with black sides. 720p is always
 * 16:9. So where the dashboard allows 720p, the widescreen picture goes out as that: the kernel sets
 * the encoder and the output's timing for 720p, and the part of the chip that reads the picture from
 * memory is put back to 640x480, with the output's scaler between the two. The picture costs as
 * much to draw as before, and no memory: Direct3D knows nothing of it and keeps its 480p buffers.
 *
 * Which output registers the scaler needs, and their values, are as worked out by CrunchBite's
 * xbox-hd-video-upscaler (the same trick from outside a game); the names are nVidia's.
 */
#include <xtl.h>
#include <stdio.h>

#include "openrac/xbox_console.h"
#include "openrac/xbox_video.h"
#include "openrac/xbox_wide.h"

/* The kernel's (Direct3D sets its modes by the same calls). */
__declspec(dllimport) ULONG __stdcall AvSetDisplayMode(void *registers, ULONG step, ULONG mode, ULONG format, ULONG pitch, ULONG picture);
__declspec(dllimport) void __stdcall AvSendTVEncoderOption(void *registers, ULONG option, ULONG param, ULONG *result);

void openrac_xbox_log_info(const char *text); /* xbox/platform/xbox_main.cpp */

#define CHIP 0xFD000000u
#define REG(at) (*(volatile DWORD *)(CHIP + (at)))
#define REG8(at) (*(volatile BYTE *)(CHIP + (at)))

enum {
    MODE_480P = 0x88070701,
    MODE_720P = 0x880B0A02,
    BLANK_SCREEN = 9,
    QUERY_MODE = 13,
    QUERY_ENCODER = 16,
    LINEAR_8888 = 0x12,
    PITCH = 640 * 4
};

/* The output's registers that the scaler takes other values in than 720p itself. */
enum { SCALES = 7 };
static const struct {
    DWORD at, value;
} g_scale[SCALES] = {
    {0x680898, 0x10000000}, /* FP_DEBUG_6: no step of our own across */
    {0x68080C, 0x000002DA}, /* FP_VSYNC_START */
    {0x680814, 0x00000008}, /* FP_VVALID_START */
    {0x680834, 0x00000000}, /* FP_HVALID_START */
    {0x680838, 0x000004FF}, /* FP_HVALID_END: the whole width */
    {0x680848, 0x10103011}, /* FP_TG_CONTROL: scaled, not centred */
    {0x680880, 0x21101111}, /* FP_DEBUG_0: the scaler on, both ways, smoothed */
};
#define LAST (SCALES - 1)

/* The CRT controller's registers that hold the picture's size in memory and its timing. */
static const BYTE g_crtc[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x10, 0x11, 0x12, 0x13, 0x14,
                              0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x20, 0x25, 0x28, 0x2D, 0x33, 0x35, 0x39, 0x41};
#define CRTCS (sizeof g_crtc)
enum { CR_INDEX = 0x6013D4, CR_DATA = 0x6013D5, CR_STATUS = 0x6013DA, PCRTC_START = 0x600800 };

static BYTE g_small[CRTCS], g_full[CRTCS]; /* as 480p and 720p have them */
static DWORD g_plain[SCALES];              /* 720p's own */
static volatile int g_scaled;

static BYTE crtc_get(BYTE index) {
    REG8(CR_INDEX) = index;
    return REG8(CR_DATA);
}

static void crtc_set(BYTE index, BYTE value) {
    REG8(CR_INDEX) = index;
    REG8(CR_DATA) = value;
}

static void crtc_read(BYTE *out) {
    unsigned i;
    crtc_set(0x1F, 0x57); /* the extended ones unlocked */
    for (i = 0; i < CRTCS; ++i)
        out[i] = crtc_get(g_crtc[i]);
}

static void crtc_write(const BYTE *in) {
    unsigned i;
    crtc_set(0x1F, 0x57);
    crtc_set(0x11, crtc_get(0x11) & 0x7F); /* 0..7 can be written */
    for (i = 0; i < CRTCS; ++i)
        if (g_crtc[i] != 0x11)
            crtc_set(g_crtc[i], in[i]);
    for (i = 0; i < CRTCS; ++i)
        if (g_crtc[i] == 0x11)
            crtc_set(0x11, in[i]);
}

/* The console goes back to the dashboard, which may ask for 720p itself: left as the kernel set it. */
static void __stdcall going(HAL_SHUTDOWN_REGISTRATION *s) {
    int i;
    (void)s;
    if (!g_scaled)
        return;
    g_scaled = 0;
    for (i = LAST; i >= 0; --i)
        REG(g_scale[i].at) = g_plain[i];
    crtc_write(g_full);
}
static HAL_SHUTDOWN_REGISTRATION g_shutdown = {going, 0, {0, 0}};

static ULONG mode_now(void) {
    ULONG mode = 0;
    AvSendTVEncoderOption((void *)CHIP, QUERY_MODE, 0, &mode);
    return mode;
}

static void set_mode(ULONG mode) {
    const DWORD picture = REG(PCRTC_START);
    ULONG step = 0;
    int i;

    AvSendTVEncoderOption((void *)CHIP, BLANK_SCREEN, TRUE, NULL);
    for (i = 0; i < 64; ++i) {
        D3DDevice_BlockUntilVerticalBlank();
        step = AvSetDisplayMode((void *)CHIP, step, mode, LINEAR_8888, PITCH, picture);
        if (step == 0)
            break;
    }
}

static void unblank(void) { AvSendTVEncoderOption((void *)CHIP, BLANK_SCREEN, FALSE, NULL); }

/* The output's own vertical blanks, seen on its status bit; not for ever. */
static void blanks(int n) {
    const DWORD from = GetTickCount();
    while (n-- > 0) {
        while ((REG8(CR_STATUS) & 8) != 0 && GetTickCount() - from < 200) {
        }
        while ((REG8(CR_STATUS) & 8) == 0 && GetTickCount() - from < 200) {
        }
    }
}

/* What 720p changed in the CRT controller, for the log. */
static void say_crtc(void) {
    char line[240];
    int n = _snprintf(line, sizeof line, "display: the picture's registers, 480p>720p:");
    unsigned i;
    for (i = 0; i < CRTCS && n > 0 && n < 225; ++i)
        if (g_small[i] != g_full[i])
            n += _snprintf(line + n, sizeof line - n, " %02X:%02X>%02X", g_crtc[i], g_small[i], g_full[i]);
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
}

void openrac_xbox_video_signal(void) {
    static int pictures, asked = -1, registered;
    const int wide = openrac_xbox_wide != 0;
    char line[200];
    ULONG encoder = 99;
    DWORD from;
    int i;

    /* Direct3D sets its own mode with its first swap. */
    if (pictures < 4) {
        ++pictures;
        return;
    }
    if (wide == asked)
        return;
    asked = wide;
    if (!wide && !g_scaled)
        return;

    from = GetTickCount();
    if (!wide) {
        D3DDevice_BlockUntilIdle();
        g_scaled = 0;
        set_mode(MODE_480P);
        unblank();
        _snprintf(line, sizeof line, "display: back to 480p, mode 0x%lx, in %lu ms", (unsigned long)mode_now(),
                  (unsigned long)(GetTickCount() - from));
        openrac_xbox_log_info(line);
        return;
    }
    if (XGetAVPack() != XC_AV_PACK_HDTV || (XGetVideoFlags() & XC_VIDEO_FLAGS_HDTV_720p) == 0 || mode_now() != MODE_480P) {
        _snprintf(line, sizeof line, "display: 16:9 in the signal as it is (mode 0x%lx): 720p is off in the dashboard, or the cable has none",
                  (unsigned long)mode_now());
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        return;
    }

    if (!registered) {
        HalRegisterShutdownNotification(&g_shutdown, TRUE);
        registered = 1;
    }
    AvSendTVEncoderOption((void *)CHIP, QUERY_ENCODER, 0, &encoder);
    D3DDevice_BlockUntilIdle();
    crtc_read(g_small);
    set_mode(MODE_720P);
    crtc_read(g_full);
    for (i = 0; i < SCALES; ++i)
        g_plain[i] = REG(g_scale[i].at);
    g_scaled = 1;
    crtc_write(g_small);
    for (i = 0; i < LAST; ++i)
        REG(g_scale[i].at) = g_scale[i].value;
    blanks(3);
    REG(g_scale[LAST].at) = g_scale[LAST].value;
    unblank();

    _snprintf(line, sizeof line, "display: 720p from the 640x480 picture, mode 0x%lx, encoder %lu, in %lu ms",
              (unsigned long)mode_now(), (unsigned long)encoder, (unsigned long)(GetTickCount() - from));
    openrac_xbox_log_info(line);
    say_crtc();
    _snprintf(line, sizeof line, "display: the output's registers, 720p>scaled: %lx>%lx %lx>%lx %lx>%lx %lx>%lx %lx>%lx %lx>%lx %lx>%lx",
              g_plain[0], REG(g_scale[0].at), g_plain[1], REG(g_scale[1].at), g_plain[2], REG(g_scale[2].at), g_plain[3],
              REG(g_scale[3].at), g_plain[4], REG(g_scale[4].at), g_plain[5], REG(g_scale[5].at), g_plain[6], REG(g_scale[6].at));
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
}
