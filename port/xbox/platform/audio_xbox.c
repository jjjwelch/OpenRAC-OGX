/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's sound output: the sound engine's mix (the game's sounds and the streams it still
 * mixes itself), 48 kHz 16-bit stereo, handed to a DirectSound stream 20 ms at a time from a thread
 * of its own. The music plays on hardware voices beside it (music_xbox.c), kept in step by the
 * same mix calls. Every 10 s the log says what the mixing costs.
 */
#include <xtl.h>
#include <dsound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_audio.h"

void openrac_sound_render(int16_t *interleaved, size_t frames); /* lib/sound_engine.cpp */
void openrac_xbox_log_info(const char *text);                     /* xbox_main.cpp */

#define FRAMES 960 /* 20 ms at 48 kHz */
#define SLOTS 6

static int16_t g_buffers[SLOTS][FRAMES * 2];
static DWORD g_status[SLOTS];
static volatile LONG g_started;

static DWORD WINAPI audio_thread(LPVOID unused) {
    WAVEFORMATEX wfx;
    DSSTREAMDESC desc;
    LPDIRECTSOUNDSTREAM stream = NULL;
    LARGE_INTEGER freq, a, b;
    double spent = 0.0;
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
    QueryPerformanceFrequency(&freq);
    for (;;) {
        int fed = 0;
        DirectSoundDoWork();
        for (i = 0; i < SLOTS; ++i) {
            XMEDIAPACKET xmp;
            if (g_status[i] == XMEDIAPACKET_STATUS_PENDING)
                continue;
            QueryPerformanceCounter(&a);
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
            spent += (double)(b.QuadPart - a.QuadPart) / (double)freq.QuadPart;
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
        if (GetTickCount() - report_at >= 10000 && mixes) {
            char line[200];
            _snprintf(line, sizeof line,
                      "audio: %.2f ms a 20 ms mix on average (%lu mixes, %lu with sound in them, loudest %d of 32767, %lu refused)",
                      spent * 1000.0 / mixes, (unsigned long)mixes, loud, peak, refused);
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
            report_at = GetTickCount();
            spent = 0.0;
            mixes = 0;
            peak = 0;
            loud = 0;
            refused = 0;
        }
        Sleep(fed ? 2 : 5);
    }
}

void openrac_xbox_audio_start(void) {
    HANDLE t;
    if (InterlockedExchange(&g_started, 1))
        return;
    t = CreateThread(NULL, 64 * 1024, audio_thread, NULL, 0, NULL);
    if (t) {
        /* Above the game: a late mix is a gap heard, and the mix is short. */
        SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(t);
    }
}
