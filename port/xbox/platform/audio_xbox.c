/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's sound output: the sound engine's mix (the game's sounds and the streams it still
 * mixes itself), 48 kHz 16-bit stereo, handed to a DirectSound stream 20 ms at a time from a thread
 * of its own. The music plays on hardware voices beside it (music_xbox.c), kept in step by the
 * same mix calls. Every 10 s the log says what the mixing costs and how late the thread came round.
 *
 * The thread does nothing that can wait on a slower thread: no log line (the log takes a lock and
 * writes the disk, and the picture's thread, below the game, may hold it a long while: boot86's
 * help desk voice stuttered), no file. Its report is left for the watchdog to write
 * (openrac_xbox_audio_report).
 */
#include <xtl.h>
#include <dsound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_audio.h"
#include "openrac/xbox_pad.h"
#include "openrac/xbox_settings.h"

void openrac_sound_render(int16_t *interleaved, size_t frames); /* lib/sound_engine.cpp */
void openrac_sound_advance_hardware(size_t frames);              /* lib/sound_engine.cpp */
void openrac_sound_hold_hardware(int held);                      /* lib/sound_engine.cpp */
int openrac_sound_take_report(char *out, size_t size);           /* lib/sound_engine.cpp */
void openrac_xbox_log_info(const char *text);                     /* xbox_main.cpp */

void openrac_xbox_gs_expect_check(void); /* xbox_gs.h */
extern volatile LONG openrac_xbox_sound_hold; /* gs_d3d.c: the game waits for a level's picture */

#define FRAMES 960 /* 20 ms at 48 kHz */
#define SLOTS 8      /* 160 ms queued */

/* The report the thread leaves for the watchdog: written while g_report_ready is 0, read while 1. */
static char g_report[400];
static volatile LONG g_report_ready;

static int16_t g_buffers[SLOTS][FRAMES * 2];
static DWORD g_status[SLOTS];
static volatile LONG g_started;

/* The PS2's levels. Its chip adds its voices up at the volumes the game gives them, and stops at
 * full scale; the sound library here takes 6 dB off every voice (its headroom) and 6 dB more off
 * what the voices add up to (the mix bins'). Every buffer and stream gives up the first as it is
 * made; the second goes here, for the four bins the port plays into (the two behind in 5.1). */
static LPDIRECTSOUND g_sound;

volatile int openrac_xbox_surround, openrac_xbox_dolby_digital;

int openrac_xbox_surround_plays(void) { return openrac_xbox_surround && openrac_xbox_dolby_digital; }

void openrac_xbox_audio_levels(void) {
    static volatile LONG done;
    LPDIRECTSOUND ds = NULL;
    if (InterlockedExchange(&done, 1))
        return;
    if (FAILED(DirectSoundCreate(NULL, &ds, NULL)) || !ds) {
        openrac_xbox_log_info("audio: the mix bins' headroom stays (12 dB under the PS2)");
        return;
    }
    IDirectSound_SetMixBinHeadroom(ds, DSMIXBIN_FRONT_LEFT, 0);
    IDirectSound_SetMixBinHeadroom(ds, DSMIXBIN_FRONT_RIGHT, 0);
    IDirectSound_SetMixBinHeadroom(ds, DSMIXBIN_BACK_LEFT, 0);
    IDirectSound_SetMixBinHeadroom(ds, DSMIXBIN_BACK_RIGHT, 0);
    {
        const int kept = openrac_xbox_setting_load(OPENRAC_XBOX_SURROUND);
        openrac_xbox_dolby_digital = (XGetAudioFlags() & XC_AUDIO_FLAGS_ENABLE_AC3) != 0;
        openrac_xbox_surround = kept < 0 ? openrac_xbox_dolby_digital : kept;
        openrac_xbox_log_info(openrac_xbox_dolby_digital ? "audio: Dolby Digital is on in the dashboard"
                                                         : "audio: Dolby Digital is off in the dashboard: no 5.1");
    }
    /* Not released: the settings are the object's, which lives as long as someone holds it. */
    g_sound = ds;
}

/* The loudest the console's own output has been since the last call, 0 to 1, by the chip's meter:
 * everything it plays, added up. Below 0 when there is no telling. */
float openrac_xbox_audio_heard(void) {
    DSOUTPUTLEVELS levels;
    DWORD most;
    if (!g_sound)
        return -1.0f;
    memset(&levels, 0, sizeof levels);
    if (FAILED(IDirectSound_GetOutputLevels(g_sound, &levels, TRUE)))
        return -1.0f;
    most = levels.dwAnalogLeftTotalPeak > levels.dwAnalogRightTotalPeak ? levels.dwAnalogLeftTotalPeak
                                                                        : levels.dwAnalogRightTotalPeak;
    return (float)(most & 0x7FFFFF) / 8388608.0f;
}

static DWORD WINAPI audio_thread(LPVOID unused) {
    WAVEFORMATEX wfx;
    DSSTREAMDESC desc;
    LPDIRECTSOUNDSTREAM stream = NULL;
    LARGE_INTEGER freq, a, b, pass_at, last_pass;
    double spent = 0.0;
    double sfx_due = 0.0;          /* the sound effects' time not yet run, in 48 kHz frames */
    double longest_gap = 0.0;      /* the longest time between two passes of the loop */
    double longest_mix = 0.0;      /* the longest single mix (the engine's lock taken inside it) */
    unsigned long dry = 0;         /* passes that found every packet played: a gap heard */
    unsigned long low = 0;         /* passes with no more than one packet still queued */
    int primed = 0;                /* the queue has been full once */
    int held = 0;                  /* the effects paused with openrac_xbox_sound_hold */
    DWORD report_at = GetTickCount(), mixes = 0;
    int peak = 0;              /* the loudest sample since the last report */
    unsigned long loud = 0;    /* mixes with anything above a whisper in them */
    unsigned long refused = 0; /* packets the stream would not take */
    int i;
    (void)unused;
    /* Flush to zero on this thread: the Pentium III takes hundreds of cycles over each denormal (a
     * reverb tail or a voice faded to nothing), and the mix was 3-8 ms for five voices in Veldin.
     * Only FTZ (bit 15): DAZ (bit 6) faults on the Xbox's Pentium III. */
    {
        unsigned int csr;
        __asm__ __volatile__("stmxcsr %0" : "=m"(csr));
        csr |= 0x8000u;
        __asm__ __volatile__("ldmxcsr %0" : : "m"(csr));
    }
    memset(&wfx, 0, sizeof wfx);
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 48000;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = 48000 * 4;
    memset(&desc, 0, sizeof desc);
    desc.dwMaxAttachedPackets = SLOTS;
    desc.lpwfxFormat = &wfx;
    if (FAILED(DirectSoundCreateStream(&desc, &stream)) || !stream) {
        openrac_xbox_log_info("audio: no DirectSound stream; the Xbox stays silent");
        return 0;
    }
    IDirectSoundStream_SetHeadroom(stream, 0);
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&last_pass);
    for (;;) {
        int fed = 0, free_slots = 0;
        DirectSoundDoWork();
        openrac_xbox_motors_run();
        QueryPerformanceCounter(&pass_at);
        {
            double gap = (double)(pass_at.QuadPart - last_pass.QuadPart) / (double)freq.QuadPart;
            if (gap > longest_gap)
                longest_gap = gap;
            /* The sound effects' scripts and envelopes, moved on by the time passed since the last
             * pass (the part of a frame left over carried on; after a long stall no more than
             * 100 ms): the chip plays them now, not when a packet comes round. */
            sfx_due += gap * 48000.0;
            if (sfx_due > 4800.0)
                sfx_due = 4800.0;
            openrac_xbox_gs_expect_check();
            if (held != (openrac_xbox_sound_hold != 0)) {
                held = !held;
                openrac_sound_hold_hardware(held);
            }
            if (held)
                sfx_due = 0.0;
            if (sfx_due >= 1.0) {
                const size_t due = (size_t)sfx_due;
                sfx_due -= (double)due;
                openrac_sound_advance_hardware(due);
            }
            last_pass = pass_at;
        }
        for (i = 0; i < SLOTS; ++i)
            if (g_status[i] != XMEDIAPACKET_STATUS_PENDING)
                ++free_slots;
        /* Once the queue has been full: every packet played means the chip ran dry. */
        if (primed) {
            if (free_slots == SLOTS)
                ++dry;
            else if (free_slots >= SLOTS - 1)
                ++low;
        } else if (free_slots == 0) {
            primed = 1;
        }
        for (i = 0; i < SLOTS; ++i) {
            XMEDIAPACKET xmp;
            if (g_status[i] == XMEDIAPACKET_STATUS_PENDING)
                continue;
            QueryPerformanceCounter(&a);
            if (openrac_xbox_sound_hold)
                memset(g_buffers[i], 0, sizeof g_buffers[i]);
            else
                openrac_sound_render(g_buffers[i], FRAMES);
            QueryPerformanceCounter(&b);
            {
                int k, p = 0;
                for (k = 0; k < FRAMES * 2; ++k) {
                    int v = g_buffers[i][k] < 0 ? -g_buffers[i][k] : g_buffers[i][k];
                    if (v > p)
                        p = v;
                }
                if (p > peak)
                    peak = p;
                if (p > 64)
                    ++loud;
            }
            {
                double took = (double)(b.QuadPart - a.QuadPart) / (double)freq.QuadPart;
                spent += took;
                if (took > longest_mix)
                    longest_mix = took;
            }
            ++mixes;
            memset(&xmp, 0, sizeof xmp);
            xmp.pvBuffer = g_buffers[i];
            xmp.dwMaxSize = FRAMES * 4;
            xmp.pdwStatus = &g_status[i];
            g_status[i] = XMEDIAPACKET_STATUS_PENDING;
            if (FAILED(IDirectSoundStream_Process(stream, &xmp, NULL))) {
                g_status[i] = 0;
                ++refused;
            }
            fed = 1;
        }
        /* The report waits for the watchdog to take the last one. */
        if (GetTickCount() - report_at >= 10000 && mixes && !g_report_ready) {
            _snprintf(g_report, sizeof g_report,
                      "audio: %.2f ms a 20 ms mix on average, %.1f at most (%lu mixes, %lu with sound in them, loudest %d of 32767, %lu refused); came round %.1f ms apart at most; the queue ran dry %lu times, down to one packet %lu",
                      spent * 1000.0 / mixes, longest_mix * 1000.0, (unsigned long)mixes, loud, peak, refused,
                      longest_gap * 1000.0, dry, low);
            g_report[sizeof g_report - 1] = 0;
            InterlockedExchange(&g_report_ready, 1);
            report_at = GetTickCount();
            spent = 0.0;
            mixes = 0;
            peak = 0;
            loud = 0;
            refused = 0;
            longest_gap = longest_mix = 0.0;
            dry = low = 0;
        }
        Sleep(fed ? 2 : 5);
    }
}

/* On the watchdog's thread: writes the reports the sound's threads left (the mix's own and the
 * sound engine's levels), so that no line is written on them. */
void openrac_xbox_audio_report(void) {
    char line[400];
    if (g_report_ready) {
        memcpy(line, g_report, sizeof line);
        InterlockedExchange(&g_report_ready, 0);
        openrac_xbox_log_info(line);
    }
    openrac_xbox_sfx_told(openrac_xbox_log_info);
    if (openrac_sound_take_report(line, sizeof line))
        openrac_xbox_log_info(line);
}

void openrac_xbox_audio_start(void) {
    HANDLE t;
    if (InterlockedExchange(&g_started, 1))
        return;
    openrac_xbox_audio_levels();
    openrac_xbox_music_start();
    t = CreateThread(NULL, 64 * 1024, audio_thread, NULL, 0, NULL);
    if (t) {
        /* Above everything else: a late mix is a gap heard, and the mix is short (about 1 ms in
         * 20). */
        SetThreadPriority(t, THREAD_PRIORITY_HIGHEST);
        CloseHandle(t);
    }
}
