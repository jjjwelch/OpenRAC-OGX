/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The original Xbox build's on-screen console: the port's log on the TV, for a console with no
 * debugger attached. A thread of its own owns Direct3D and draws the latest lines a few times a
 * second; every line also goes to the debug channel. When the program ends (normally, through
 * std::exit, or a crash report) the screen stays up with the reason until BACK or START is
 * pressed, then the console goes back to the dashboard.
 *
 * Compiled with the SDK's own view of Windows (_WIN32 defined): port/xbox/tools/build_xbox.py.
 * Once the Direct3D 8 renderer exists, this becomes its overlay instead of owning the device.
 */
#include <stdint.h>
#include <xtl.h>
#include <xfont.h>
#include <stdio.h>
#include <string.h>

#include "openrac/xbox_video.h"
#include "openrac/xbox_wide.h"
#include "openrac/xbox_console.h"
#include "openrac/xbox_gs.h"

void openrac_xbox_log_info(const char *text); /* xbox_main.cpp */
void openrac_xbox_audio_report(void);         /* audio_xbox.c */

#define LINES 17
/* XFONT's default font is proportional: about 60 characters fill the 560 pixels a line has. */
#define WIDTH 60
#define CAPACITY 92

static CRITICAL_SECTION g_lock;
static char g_lines[LINES][CAPACITY + 1];
static int g_next;
static int g_count;
static char g_final[CAPACITY + 1];
static volatile LONG g_finished;
static volatile LONG g_started;
static DWORD g_start_ticks;
static volatile unsigned long g_frame;
static volatile LONG g_level = -2; /* -2: no frame yet */
static unsigned long g_fps_frame;
/* The log over the game's picture: shown while toggled on, or for 8 s after a warning or error. */
static volatile LONG g_overlay_on;
static volatile DWORD g_overlay_until;
static DWORD g_fps_ticks;
static unsigned g_fps_tenths;
/* When the frames stop: the frame they stopped at, since when, and when it was last reported. */
static unsigned long g_stall_frame = (unsigned long)-1;
static DWORD g_stall_since, g_stall_reported;

/* Frames that stop for 3 s are reported from the samples (sampler.c), again every 10 s, on the
 * screen and in data\logs\stall.txt. */
int openrac_xbox_copy_report(char *out, size_t size, unsigned frames); /* fastmem.c */

/* What the picture's thread is doing (set at each step), and how many times round its loop it has
 * been: the watchdog (its own thread) names the step when the loop stops coming round. */
volatile const char *openrac_xbox_render_phase = "starting";
static volatile LONG g_render_beat;

static void check_stall(void) {
    DWORD now = GetTickCount();
    unsigned long f = g_frame;
    char line[200];

    if (g_level == -2)
        return;
    if (f != g_stall_frame) {
        static DWORD profiled;
        g_stall_frame = f;
        g_stall_since = now;
        g_stall_reported = 0;
        /* Every 10 s of play: where the game's thread spent its last second (the sampler's
         * busiest addresses), to see what of its time could go. */
        if (g_level >= 0 && now - profiled >= 10000) {
            char prof[320];
            size_t at = (size_t)_snprintf(prof, sizeof(prof), "[profile] frame %lu, ", f);
            profiled = now;
            openrac_xbox_sampler_report(prof + at, sizeof(prof) - at);
            prof[sizeof(prof) - 1] = 0;
            openrac_xbox_log_info(prof);
            {
                static unsigned long copies_from;
                at = (size_t)_snprintf(prof, sizeof(prof), "[profile] ");
                openrac_xbox_copy_report(prof + at, sizeof(prof) - at, (unsigned)(f - copies_from));
                copies_from = f;
                prof[sizeof(prof) - 1] = 0;
                openrac_xbox_log_info(prof);
            }
            openrac_xbox_sampler_dump("T:\\openrac-profile.bin", f);
            openrac_xbox_sampler_dump_render("T:\\openrac-profile-render.bin", f);
        }
        return;
    }
    if (now - g_stall_since < 3000 || (g_stall_reported && now - g_stall_reported < 10000))
        return;
    g_stall_reported = now;
    {
        size_t at = (size_t)_snprintf(line, sizeof(line), "[stall] frame %lu for %lus, ", f,
                                      (unsigned long)((now - g_stall_since) / 1000));
        openrac_xbox_sampler_report(line + at, sizeof(line) - at);
    }
    line[sizeof(line) - 1] = 0;
    /* Into the session log (and so onto the screen too). */
    openrac_xbox_log_info(line);
}

void openrac_xbox_console_toggle(void) {
    InterlockedExchange((LONG *)&g_overlay_on, !g_overlay_on);
}

void openrac_xbox_console_status(unsigned long frame, int level) {
    g_frame = frame;
    g_level = level;
}

static void push_line(const char *text, size_t length) {
    size_t n = length < CAPACITY ? length : CAPACITY;

    /* A warning, an error or a fatal line shows the log over the picture for a while. */
    if (n > 2 && text[0] == '[' && (text[1] == 'w' || text[1] == 'e' || text[1] == 'f'))
        g_overlay_until = GetTickCount() + 8000;
    EnterCriticalSection(&g_lock);
    memcpy(g_lines[g_next], text, n);
    g_lines[g_next][n] = 0;
    g_next = (g_next + 1) % LINES;
    if (g_count < LINES)
        ++g_count;
    LeaveCriticalSection(&g_lock);
}

void openrac_xbox_console_line(const char *text, size_t length) {
    size_t start = 0, i;

    if (!g_started)
        return;
    /* Every line goes whole to the debug channel, and wrapped to the screen's width. */
    for (i = 0; i <= length; ++i) {
        if (i == length || text[i] == '\n') {
            size_t n = i - start, at = 0;
            char debug[512];
            size_t d = n < sizeof(debug) - 2 ? n : sizeof(debug) - 2;

            memcpy(debug, text + start, d);
            debug[d] = '\n';
            debug[d + 1] = 0;
            OutputDebugStringA(debug);
            while (at < n) {
                size_t piece = n - at < WIDTH ? n - at : WIDTH;
                /* A wrapped line breaks at its last space, when there is one. */
                if (n - at > WIDTH) {
                    size_t k = piece;
                    while (k > WIDTH / 2 && text[start + at + k] != ' ')
                        --k;
                    if (k > WIDTH / 2)
                        piece = k + 1;
                }
                push_line(text + start + at, piece);
                at += piece;
            }
            start = i + 1;
        }
    }
}

static void to_wide(WCHAR *out, const char *in, size_t cap) {
    size_t i;
    for (i = 0; i + 1 < cap && in[i]; ++i)
        out[i] = (WCHAR)(unsigned char)in[i];
    out[i] = 0;
}

static DWORD WINAPI watchdog_thread(LPVOID unused) {
    LONG seen = -1;
    DWORD since = GetTickCount(), told = 0;
    (void)unused;
    for (;;) {
        DWORD now;
        Sleep(250);
        check_stall();
        /* The sound's threads leave their reports here rather than wait on the log themselves. */
        openrac_xbox_audio_report();
        now = GetTickCount();
        if (g_render_beat != seen) {
            seen = g_render_beat;
            since = now;
            continue;
        }
        if (now - since >= 5000 && (!told || now - told >= 10000)) {
            char line[160];
            const char *phase = (const char *)openrac_xbox_render_phase;
            told = now;
            _snprintf(line, sizeof line, "[watchdog] the picture's thread has not come round for %lus, in: %s",
                      (unsigned long)((now - since) / 1000), phase ? phase : "?");
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
        }
    }
}

/* A line over the picture for a few seconds, for what a button has just changed. */
static const char *volatile g_said;
static volatile DWORD g_said_until;
void openrac_xbox_console_say(const char *text) {
    g_said = text;
    g_said_until = GetTickCount() + 4000;
}

static DWORD WINAPI render_thread(LPVOID unused) {
    D3DPRESENT_PARAMETERS pp;
    D3DDevice *dev = NULL;
    XFONT *font = NULL;
    WCHAR wide[CAPACITY + 1];
    char text[CAPACITY + 1];
    (void)unused;

    ZeroMemory(&pp, sizeof(pp));
    pp.BackBufferWidth = 640;
    pp.BackBufferHeight = 480;
    /* With alpha: the game's blends read the chip's alpha back (gs_d3d.c); and a depth buffer. */
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.BackBufferCount = 2; /* one waits for its blank while the next is drawn: pace.c */
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    /* 480p where the console has it on and its cable carries it (component, or HDMI inside it); boot146 and
     * before asked for nothing, which is 480i. */
    const int progressive = XGetAVPack() == XC_AV_PACK_HDTV && (XGetVideoFlags() & XC_VIDEO_FLAGS_HDTV_480p) != 0;
    if (progressive)
        pp.Flags = D3DPRESENTFLAG_PROGRESSIVE;
    /* Said with the signal (and in the log); the picture itself is made for it in xbox/game/wide.c. */
    {
        const int kept = openrac_xbox_wide_load();
        openrac_xbox_wide = kept >= 0 ? kept : (XGetVideoFlags() & XC_VIDEO_FLAGS_WIDESCREEN) != 0;
    }
    if (openrac_xbox_wide)
        pp.Flags |= D3DPRESENTFLAG_WIDESCREEN;
    openrac_xbox_d3d_wait_install();
    /* Room for more than a picture's commands. In 256 KB (until boot152) a busy one's did not fit: the drawing
     * thread waited for half of it to be drawn, the game's thread then had the processor for its 8 ms, and the
     * chip ran out of commands meanwhile: 5 ms or so of each of Batalia's pictures. */
    Direct3D_SetPushBufferSize(OPENRAC_XBOX_QUEUE, 16 * 1024);
    if (FAILED(Direct3D_CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, NULL,
                                     D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev))) {
        pp.Flags &= ~D3DPRESENTFLAG_PROGRESSIVE;
        if (!progressive
            || FAILED(Direct3D_CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, NULL,
                                            D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev)))
            return 1;
    }
    {
        char line[120];
        _snprintf(line, sizeof line, "display: 640x480 %s, %s (cable %lu, video flags 0x%lx)",
                  pp.Flags & D3DPRESENTFLAG_PROGRESSIVE ? "progressive (480p)" : "interlaced (480i)", openrac_xbox_wide ? "16:9" : "4:3",
                  (unsigned long)XGetAVPack(), (unsigned long)XGetVideoFlags());
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
    }
    if (FAILED(XFONT_OpenDefaultFont(&font)))
        font = NULL;

    openrac_xbox_pace_start();
    openrac_xbox_sampler_watch_render();
    for (;;) {
        D3DSurface *bb = NULL;
        MEMORYSTATUS ms;
        int i, k, y;

        int picture, text_on;

        InterlockedIncrement(&g_render_beat);
        openrac_xbox_render_phase = "the television's signal";
        openrac_xbox_video_signal();
        openrac_xbox_render_phase = "the picture";
        /* The game's picture while frames come; the log alone before them and after a stop. */
        picture = !g_finished && openrac_xbox_gs_render(dev);
        openrac_xbox_render_phase = "the text and the swap";
        text_on = !picture || g_overlay_on || (LONG)(g_overlay_until - GetTickCount()) > 0;
        if (!picture)
            D3DDevice_Clear(0, NULL, D3DCLEAR_TARGET,
                            g_finished ? D3DCOLOR_XRGB(40, 12, 12) : D3DCOLOR_XRGB(12, 16, 40), 1.0f, 0);
        D3DDevice_BeginScene();
        if (font && text_on) {
            D3DDevice_GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb);
            GlobalMemoryStatus(&ms);
            _snprintf(text, sizeof(text), "OpenRAC  R&C (PAL)  %lus  %lu MB free",
                      (unsigned long)((GetTickCount() - g_start_ticks) / 1000),
                      (unsigned long)(ms.dwAvailPhys >> 20));
            text[CAPACITY] = 0;
            to_wide(wide, text, CAPACITY + 1);
            XFONT_SetTextColor(font, 0xFFFFD060u);
            XFONT_TextOut(font, bb, wide, (unsigned)-1, 40, 30);

            /* Frames a second, over at least two seconds. */
            {
                DWORD now = GetTickCount();
                unsigned long f = g_frame;
                if (g_fps_ticks == 0) {
                    g_fps_ticks = now;
                    g_fps_frame = f;
                } else if (now - g_fps_ticks >= 2000) {
                    g_fps_tenths = (unsigned)(((f - g_fps_frame) * 10000ul) / (now - g_fps_ticks));
                    g_fps_ticks = now;
                    g_fps_frame = f;
                }
            }
            if (g_level == -2)
                _snprintf(text, sizeof(text), "game: no frame yet");
            else if (g_level < 0)
                _snprintf(text, sizeof(text), "game: frame %lu  %u.%u fps  menus", g_frame,
                          g_fps_tenths / 10, g_fps_tenths % 10);
            else
                _snprintf(text, sizeof(text), "game: frame %lu  %u.%u fps  level %ld", g_frame,
                          g_fps_tenths / 10, g_fps_tenths % 10, (long)g_level);
            text[CAPACITY] = 0;
            to_wide(wide, text, CAPACITY + 1);
            XFONT_SetTextColor(font, 0xFF80FF80u);
            XFONT_TextOut(font, bb, wide, (unsigned)-1, 40, 52);

            EnterCriticalSection(&g_lock);
            y = 82;
            for (k = 0; k < g_count; ++k) {
                i = (g_next - g_count + k + LINES) % LINES;
                to_wide(wide, g_lines[i], CAPACITY + 1);
                XFONT_SetTextColor(font, (g_lines[i][1] == 'e' || g_lines[i][1] == 'w' || g_lines[i][1] == 'f')
                                             ? 0xFFFF9080u : 0xFFD8D8D8u);
                XFONT_TextOut(font, bb, wide, (unsigned)-1, 40, y);
                y += 19;
            }
            if (g_finished) {
                to_wide(wide, g_final, CAPACITY + 1);
                XFONT_SetTextColor(font, 0xFFFFFFFFu);
                XFONT_TextOut(font, bb, wide, (unsigned)-1, 40, 418);
                XFONT_SetTextColor(font, 0xFFFFD060u);
                XFONT_TextOut(font, bb, L"Press BACK or START for the dashboard", (unsigned)-1, 40, 442);
            }
            LeaveCriticalSection(&g_lock);
            D3DSurface_Release(bb);
        }
        if (font && g_said && (LONG)(g_said_until - GetTickCount()) > 0) {
            D3DDevice_GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb);
            to_wide(wide, g_said, CAPACITY + 1);
            XFONT_SetTextColor(font, 0xFF000000u);
            XFONT_TextOut(font, bb, wide, (unsigned)-1, 62, 422);
            XFONT_SetTextColor(font, 0xFFFFD060u);
            XFONT_TextOut(font, bb, wide, (unsigned)-1, 60, 420);
            D3DSurface_Release(bb);
        }
        D3DDevice_EndScene();
        if (picture) {
            D3DDevice_KickPushBuffer(); /* the chip goes on with it meanwhile */
            long show;
            const long blank = openrac_xbox_gs_blank(&show);
            openrac_xbox_pace_present(blank, show);
        } else {
            openrac_xbox_pace_present(0, 0);
        }
        D3DDevice_Swap(0); /* queued for the blank pace.c chose */
        if (!picture)
            Sleep(g_finished ? 30 : 150);
    }
}

void openrac_xbox_console_start(void) {
    HANDLE thread;

    if (InterlockedExchange((LONG *)&g_started, 1))
        return;
    g_start_ticks = GetTickCount();
    InitializeCriticalSection(&g_lock);
    XInitDevices(0, NULL);
    thread = CreateThread(NULL, 64 * 1024, render_thread, NULL, 0, NULL);
    /* The watchdog: the stall and profile reports (which ran on the picture's thread, and so went
     * quiet when it stuck), and a line naming the picture's step when its loop stops. */
    {
        HANDLE dog = CreateThread(NULL, 16 * 1024, watchdog_thread, NULL, 0, NULL);
        if (dog) {
            SetThreadPriority(dog, THREAD_PRIORITY_ABOVE_NORMAL);
            CloseHandle(dog);
        }
    }
    /* Below the game: the game keeps its own pace (and the pad its feel) on the one CPU; the
     * picture takes what time the game leaves, between its frames. */
    if (thread)
        SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
    if (thread)
        CloseHandle(thread);
}

void openrac_xbox_console_hold(const char *why) {
    HANDLE pads[4] = {0};
    DWORD seen;
    int i;

    if (!g_started)
        openrac_xbox_console_start();
    if (InterlockedExchange((LONG *)&g_finished, 1) == 0) {
        EnterCriticalSection(&g_lock);
        _snprintf(g_final, WIDTH, "%s", why ? why : "the program ended");
        g_final[WIDTH] = 0;
        LeaveCriticalSection(&g_lock);
        if (why) {
            OutputDebugStringA(why);
            OutputDebugStringA("\n");
        }
    }

    /* Wait for a button on any controller, then go back to the dashboard. */
    seen = XGetDevices(XDEVICE_TYPE_GAMEPAD);
    for (i = 0; i < 4; ++i)
        if (seen & (1u << i))
            pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);
    for (;;) {
        DWORD in, out;
        if (XGetDeviceChanges(XDEVICE_TYPE_GAMEPAD, &in, &out))
            for (i = 0; i < 4; ++i) {
                if ((out & (1u << i)) && pads[i]) { XInputClose(pads[i]); pads[i] = NULL; }
                if ((in & (1u << i)) && !pads[i])
                    pads[i] = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);
            }
        for (i = 0; i < 4; ++i) {
            XINPUT_STATE s;
            if (pads[i] && XInputGetState(pads[i], &s) == ERROR_SUCCESS
                && (s.Gamepad.wButtons & (XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START)))
                XLaunchNewImage(NULL, NULL);
        }
        Sleep(30);
    }
}

/* ---- Hard faults ----------------------------------------------------------------------------
 * On the Xbox a title runs with the kernel's privileges: a fault with no handler (a bad pointer,
 * an instruction the Pentium III lacks) stops the whole console with nothing on screen. The port's
 * main runs inside an exception handler of its own, registered on the thread's handler list
 * (fs:[0], as Win32's structured exception handling does), which puts the fault on the screen and
 * keeps it there. */

typedef struct openrac_seh_record {
    struct openrac_seh_record *next;
    void *handler;
} openrac_seh_record;

static const char *exception_name(DWORD code) {
    switch (code) {
    case 0xC0000005u: return "access violation";
    case 0xC000001Du: return "illegal instruction";
    case 0xC0000096u: return "privileged instruction";
    case 0xC0000094u: return "integer divide by zero";
    case 0xC00000FDu: return "stack overflow";
    case 0x80000003u: return "breakpoint";
    case 0xC000008Eu: case 0xC000008Fu: case 0xC0000090u: case 0xC0000091u:
    case 0xC0000092u: case 0xC0000093u: case 0xC00002B4u: case 0xC00002B5u:
        return "floating-point exception";
    default: return "exception";
    }
}

/* runtime/memory.cpp: commits the page of game memory at a host address when its region is
 * committed on first touch; 1 when the access can be retried. */
int openrac_xbox_commit_guest_page(uintptr_t at);

/* The planets' own code, 200 KB each and 2.8 MB together, is in sections of the program that are not
 * read as it starts (build_xbox.py). The first call into one faults: it is read, and the one that was
 * in memory given back. Nothing of the last planet's runs once the next one's does; were a call of
 * its still to be returned to, it would come back the same way. */
static int level_code(uintptr_t at) {
    static char have[4];
    const BYTE *base = (const BYTE *)0x00010000; /* the XBE's header */
    const DWORD count = *(const DWORD *)(base + 0x11C);
    const DWORD *s = *(const DWORD *const *)(base + 0x120);
    DWORD i;
    for (i = 0; i < count; ++i, s += 14) {
        const char *name = (const char *)s[5];
        if (at < s[1] || at >= s[1] + s[2] || name[0] != 'L' || name[1] < '0' || name[1] > '9' || name[3])
            continue;
        if (have[0] && !strcmp(have, name))
            return 0; /* there, and still a fault */
        if (have[0])
            XFreeSectionA(have);
        have[0] = 0;
        if (!XLoadSectionA(name))
            return 0;
        memcpy(have, name, 4);
        {
            char line[80];
            _snprintf(line, sizeof line, "program: the code of planet %s read (%lu KB)", name + 1, (unsigned long)(s[2] / 1024));
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
        }
        return 1;
    }
    return 0;
}

static int __cdecl on_exception(EXCEPTION_RECORD *record, void *frame, CONTEXT *context, void *dispatcher) {
    char line[160];
    static volatile LONG inside;
    (void)frame;
    (void)dispatcher;

    /* The first touch of a page of game memory committed on demand: commit it and go on. */
    if (record->ExceptionCode == 0xC0000005u && record->NumberParameters >= 2
        && openrac_xbox_commit_guest_page((uintptr_t)record->ExceptionInformation[1]))
        return 0; /* ExceptionContinueExecution */
    if (record->ExceptionCode == 0xC0000005u && record->NumberParameters >= 2
        && level_code((uintptr_t)record->ExceptionInformation[1]))
        return 0;

    /* A fault inside this handler goes on to the system's. */
    if (InterlockedExchange((LONG *)&inside, 1))
        return 1; /* ExceptionContinueSearch */

    _snprintf(line, sizeof(line), "[fatal] %s %08lx at eip %08lx", exception_name(record->ExceptionCode),
              (unsigned long)record->ExceptionCode, (unsigned long)context->Eip);
    line[sizeof(line) - 1] = 0;
    openrac_xbox_console_line(line, strlen(line));
    if (record->ExceptionCode == 0xC0000005u && record->NumberParameters >= 2) {
        _snprintf(line, sizeof(line), "[fatal] %s address %08lx",
                  record->ExceptionInformation[0] ? "writing" : "reading",
                  (unsigned long)record->ExceptionInformation[1]);
        line[sizeof(line) - 1] = 0;
        openrac_xbox_console_line(line, strlen(line));
    }
    _snprintf(line, sizeof(line), "[fatal] eax %08lx ebx %08lx ecx %08lx edx %08lx",
              (unsigned long)context->Eax, (unsigned long)context->Ebx,
              (unsigned long)context->Ecx, (unsigned long)context->Edx);
    line[sizeof(line) - 1] = 0;
    openrac_xbox_console_line(line, strlen(line));
    _snprintf(line, sizeof(line), "[fatal] esi %08lx edi %08lx ebp %08lx esp %08lx",
              (unsigned long)context->Esi, (unsigned long)context->Edi,
              (unsigned long)context->Ebp, (unsigned long)context->Esp);
    line[sizeof(line) - 1] = 0;
    openrac_xbox_console_line(line, strlen(line));
    /* The return addresses on the stack: the callers, newest first (the map file names them). */
    {
        DWORD *sp = (DWORD *)context->Esp;
        int shown = 0, k;
        size_t at = 0;
        at += _snprintf(line, sizeof(line), "[fatal] stack:");
        for (k = 0; k < 256 && shown < 6; ++k) {
            DWORD v = sp[k];
            if (v >= 0x00011000u && v < 0x00930000u) { /* the code section */
                at += _snprintf(line + at, sizeof(line) - at, " %08lx", (unsigned long)v);
                ++shown;
            }
        }
        line[sizeof(line) - 1] = 0;
        openrac_xbox_console_line(line, strlen(line));
    }
    _snprintf(line, sizeof(line), "%s at %08lx", exception_name(record->ExceptionCode),
              (unsigned long)context->Eip);
    line[sizeof(line) - 1] = 0;
    openrac_xbox_console_hold(line);
    return 1;
}

int openrac_xbox_guarded_main(int (*body)(int, char **), int argc, char **argv) {
    openrac_seh_record record;
    int result;

    __asm__ __volatile__("movl %%fs:0, %0" : "=r"(record.next));
    record.handler = (void *)on_exception;
    __asm__ __volatile__("movl %0, %%fs:0" : : "r"(&record) : "memory");
    result = body(argc, argv);
    __asm__ __volatile__("movl %0, %%fs:0" : : "r"(record.next) : "memory");
    return result;
}
