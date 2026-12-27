/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's music: the game's VAG streams converted to Xbox ADPCM (xbox/tools/movies/
 * music_to_xbox.py, D:\data\xbox\music\<sector>.xad), each played on a hardware voice of its own
 * (a DirectSound stream the MCPX decodes) and read from its file a packet at a time. The sound
 * engine keeps the streams' books as before (queue, loops, position, volume, pause:
 * game/common/lib/sound_engine.cpp) and says each mix which tracks should be heard and how
 * (openrac_xbox_music_want between _begin and _end, on the sound engine's thread); a thread of the
 * music's own makes the voices follow. The files are read on that thread and never on the mix's:
 * a read waits for the DVD (a seek can take a tenth of a second or more, longer while another file
 * is being read), and the mix holds the engine's lock and keeps the software voices fed.
 */
#include <xtl.h>
#include <dsound.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_audio.h"

#ifndef WAVE_FORMAT_XBOX_ADPCM
#define WAVE_FORMAT_XBOX_ADPCM 0x0069
#endif

#define VOICES 4
#define SLOTS 4
#define SLOT_BYTES (36 * 512) /* 512 blocks: 32768 samples, about 0.75 s at 44.1 kHz */

typedef struct {
    const void *stream, *track; /* whose: the engine's stream and part */
    uint32_t sector;
    HANDLE file;
    uint32_t data_blocks, next_block;
    int loop, paused, seen, ended;
    LONG volume;
    LPDIRECTSOUNDSTREAM ds;
    XBOXADPCMWAVEFORMAT wfx;
    uint8_t *slot_data[SLOTS];
    DWORD slot_status[SLOTS];
} Voice;

static Voice g_voices[VOICES];

/* When a voice was last given back. The library hands the same one out again at once, while the chip
 * may still be writing the old sound's state over it (it does so at the end of each 5 ms frame): the
 * new sound's volume was lost with that, and it stayed silent. None is taken for LET_GO ms. */
static DWORD g_let_go_at;
#define LET_GO 15

int openrac_xbox_music_file(uint32_t sector, uint32_t *rate, uint32_t *frames) {
    char path[64];
    uint8_t head[16];
    DWORD got = 0;
    HANDLE f;
    _snprintf(path, sizeof path, "D:\\data\\xbox\\music\\%lu.xad", (unsigned long)sector);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    if (!ReadFile(f, head, 16, &got, NULL) || got != 16 || memcmp(head, "XADP", 4) != 0) {
        CloseHandle(f);
        return 0;
    }
    CloseHandle(f);
    *rate = (uint32_t)head[4] | ((uint32_t)head[5] << 8) | ((uint32_t)head[6] << 16) | ((uint32_t)head[7] << 24);
    *frames = (uint32_t)head[12] | ((uint32_t)head[13] << 8) | ((uint32_t)head[14] << 16) | ((uint32_t)head[15] << 24);
    return *rate != 0;
}

static void voice_stop(Voice *v) {
    int i;
    if (v->ds) {
        IDirectSoundStream_Flush(v->ds);
        DirectSoundDoWork();
        IDirectSoundStream_Release(v->ds);
        g_let_go_at = GetTickCount() | 1;
    }
    if (v->file && v->file != INVALID_HANDLE_VALUE)
        CloseHandle(v->file);
    for (i = 0; i < SLOTS; ++i)
        if (v->slot_data[i])
            XPhysicalFree(v->slot_data[i]);
    memset(v, 0, sizeof *v);
}

/* Keeps the voice's packets full from its file (from the start again when it loops). */
static void voice_pump(Voice *v) {
    int i;
    if (!v->ds || v->ended)
        return;
    for (i = 0; i < SLOTS; ++i) {
        XMEDIAPACKET xmp;
        DWORD want, got = 0;
        if (v->slot_data[i] && v->slot_status[i] == XMEDIAPACKET_STATUS_PENDING)
            continue;
        if (v->next_block >= v->data_blocks) {
            if (!v->loop) {
                v->ended = 1;
                return;
            }
            v->next_block = 0;
        }
        /* Physically contiguous, as ADPCM packets must be (xmv_movie.c). */
        if (!v->slot_data[i] && !(v->slot_data[i] = (uint8_t *)XPhysicalAlloc(SLOT_BYTES, MAXULONG_PTR, 0, PAGE_READWRITE)))
            return;
        want = (v->data_blocks - v->next_block) * 36;
        if (want > SLOT_BYTES)
            want = SLOT_BYTES;
        if (SetFilePointer(v->file, (LONG)(16 + v->next_block * 36), NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER
            || !ReadFile(v->file, v->slot_data[i], want, &got, NULL) || got < 36) {
            v->ended = 1;
            return;
        }
        got -= got % 36;
        v->next_block += got / 36;
        memset(&xmp, 0, sizeof xmp);
        xmp.pvBuffer = v->slot_data[i];
        xmp.dwMaxSize = got;
        xmp.pdwStatus = &v->slot_status[i];
        v->slot_status[i] = XMEDIAPACKET_STATUS_PENDING;
        if (FAILED(IDirectSoundStream_Process(v->ds, &xmp, NULL))) {
            v->slot_status[i] = 0;
            return;
        }
    }
}

/* Starts silent: paused, its volume set and its packets full, for the caller to let go. Played from the
 * first packet on, it was heard at full volume while the others were read, and then stopped again
 * when the game was waiting for a level's picture: a slip as each landing began (boot122). */
static int voice_start(Voice *v, const void *stream, const void *track, uint32_t sector, double position, int loop,
                       LONG volume) {
    char path[64];
    uint8_t head[16];
    DWORD got = 0;
    DSSTREAMDESC desc;
    uint32_t rate, frames;
    memset(v, 0, sizeof *v);
    _snprintf(path, sizeof path, "D:\\data\\xbox\\music\\%lu.xad", (unsigned long)sector);
    v->file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (v->file == INVALID_HANDLE_VALUE)
        return 0;
    if (!ReadFile(v->file, head, 16, &got, NULL) || got != 16 || memcmp(head, "XADP", 4) != 0) {
        CloseHandle(v->file);
        v->file = NULL;
        return 0;
    }
    rate = (uint32_t)head[4] | ((uint32_t)head[5] << 8) | ((uint32_t)head[6] << 16) | ((uint32_t)head[7] << 24);
    frames = (uint32_t)head[12] | ((uint32_t)head[13] << 8) | ((uint32_t)head[14] << 16) | ((uint32_t)head[15] << 24);
    v->data_blocks = (GetFileSize(v->file, NULL) - 16) / 36;
    v->next_block = position > 0 ? (uint32_t)(position / 64.0) : 0;
    if (v->next_block >= v->data_blocks)
        v->next_block = 0;
    (void)frames;
    memset(&v->wfx, 0, sizeof v->wfx);
    v->wfx.wfx.wFormatTag = WAVE_FORMAT_XBOX_ADPCM;
    v->wfx.wfx.nChannels = 1;
    v->wfx.wfx.nSamplesPerSec = rate;
    v->wfx.wfx.wBitsPerSample = 4;
    v->wfx.wfx.nBlockAlign = 36;
    v->wfx.wfx.nAvgBytesPerSec = rate / 64 * 36;
    v->wfx.wfx.cbSize = sizeof v->wfx - sizeof v->wfx.wfx;
    v->wfx.wSamplesPerBlock = 64;
    memset(&desc, 0, sizeof desc);
    desc.dwMaxAttachedPackets = SLOTS;
    desc.lpwfxFormat = (LPWAVEFORMATEX)&v->wfx;
    if (FAILED(DirectSoundCreateStream(&desc, &v->ds))) {
        v->ds = NULL;
        voice_stop(v);
        return 0;
    }
    IDirectSoundStream_SetHeadroom(v->ds, 0); /* audio_xbox.c, openrac_xbox_audio_levels */
    v->stream = stream;
    v->track = track;
    v->sector = sector;
    v->loop = loop;
    IDirectSoundStream_SetVolume(v->ds, volume);
    v->volume = volume;
    IDirectSoundStream_Pause(v->ds, DSSTREAMPAUSE_PAUSE);
    v->paused = 1;
    voice_pump(v);
    return 1;
}

/* What the mix last asked for, one entry a voice: the mix's thread fills g_asking, and _end hands it
 * to the music's thread as g_wanted (under g_want_lock, held only for the copy). */
typedef struct {
    const void *stream, *track; /* whose: names only, never read through */
    uint32_t sector;
    double position;
    int loop, paused;
    LONG volume;
} Want;

static Want g_asking[VOICES], g_wanted[VOICES];
static int g_asking_count, g_wanted_count;
static CRITICAL_SECTION g_want_lock;
static volatile LONG g_music_started;

void openrac_xbox_music_begin(void) {
    g_asking_count = 0;
}

void openrac_xbox_music_want(const void *stream, const void *track, uint32_t sector, double position, int loop,
                             double gain, int paused) {
    Want *w;
    LONG volume;
    if (g_asking_count >= VOICES)
        return;
    /* The engine's linear gain (1 full) in hundredths of a decibel. */
    volume = gain <= 0.00001 ? DSBVOLUME_MIN : (LONG)(2000.0 * log10(gain));
    if (volume < DSBVOLUME_MIN)
        volume = DSBVOLUME_MIN;
    if (volume > 0)
        volume = 0;
    w = &g_asking[g_asking_count++];
    w->stream = stream;
    w->track = track;
    w->sector = sector;
    w->position = position;
    w->loop = loop;
    w->paused = paused;
    w->volume = volume;
}

void openrac_xbox_music_end(void) {
    if (!g_music_started)
        return;
    EnterCriticalSection(&g_want_lock);
    memcpy(g_wanted, g_asking, sizeof g_wanted);
    g_wanted_count = g_asking_count;
    LeaveCriticalSection(&g_want_lock);
}

/* The music's thread: every 10 ms, the voices made to follow what the mix asked for last (started,
 * stopped, their volume and pause), and fed from their files. */
extern volatile LONG openrac_xbox_sound_hold; /* gs_d3d.c: the game waits for a level's picture */
static DWORD WINAPI music_thread(LPVOID unused) {
    Want wanted[VOICES];
    int count, i, k;
    (void)unused;
    for (;;) {
        Sleep(10);
        EnterCriticalSection(&g_want_lock);
        memcpy(wanted, g_wanted, sizeof wanted);
        count = g_wanted_count;
        LeaveCriticalSection(&g_want_lock);

        /* The voices no longer asked for stop. */
        for (i = 0; i < VOICES; ++i) {
            int asked = 0;
            if (!g_voices[i].ds)
                continue;
            for (k = 0; k < count && !asked; ++k)
                asked = wanted[k].stream == g_voices[i].stream && wanted[k].track == g_voices[i].track;
            if (!asked)
                voice_stop(&g_voices[i]);
        }
        /* Those asked for start if they have no voice yet, and take their volume and pause. */
        for (k = 0; k < count; ++k) {
            const Want *w = &wanted[k];
            Voice *v = NULL;
            int free_at = -1;
            for (i = 0; i < VOICES; ++i) {
                if (g_voices[i].ds && g_voices[i].stream == w->stream && g_voices[i].track == w->track) {
                    v = &g_voices[i];
                    break;
                }
                if (!g_voices[i].ds && free_at < 0)
                    free_at = i;
            }
            if (!v) {
                if (g_let_go_at && GetTickCount() - g_let_go_at < LET_GO)
                    continue; /* at the next pass, or the one after */
                if (free_at < 0 || !voice_start(&g_voices[free_at], w->stream, w->track, w->sector, w->position, w->loop, w->volume))
                    continue;
                v = &g_voices[free_at];
            }
            v->loop = w->loop;
            if (w->volume != v->volume) {
                IDirectSoundStream_SetVolume(v->ds, w->volume);
                v->volume = w->volume;
            }
            {
                const int paused = w->paused || openrac_xbox_sound_hold;
                if (paused != v->paused) {
                    IDirectSoundStream_Pause(v->ds, paused ? DSSTREAMPAUSE_PAUSE : DSSTREAMPAUSE_RESUME);
                    v->paused = paused;
                }
            }
        }
        for (i = 0; i < VOICES; ++i)
            if (g_voices[i].ds)
                voice_pump(&g_voices[i]);
        DirectSoundDoWork();
    }
}

void openrac_xbox_music_start(void) {
    HANDLE t;
    if (InterlockedExchange(&g_music_started, 1))
        return;
    InitializeCriticalSection(&g_want_lock);
    t = CreateThread(NULL, 32 * 1024, music_thread, NULL, 0, NULL);
    if (t) {
        /* Above the game, below the mix: its reads wait for the disc, not for the processor. */
        SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(t);
    }
}
