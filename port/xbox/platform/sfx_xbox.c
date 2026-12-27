/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's sound effects on its hardware voices: each tone's sample, decoded at bank load as for
 * the software mixer, encoded again to Xbox ADPCM in physically contiguous memory (the MCPX reads
 * it itself), and each of the mixer's voices played on a DirectSound buffer of its own. The mixer
 * keeps the voices' books (key on, envelope, speed, gain: audio/mixer.cpp) and sets the buffers
 * from them; no sample is mixed by the processor.
 *
 * A loop must start on a 64-sample block: the sample is moved on by up to 63 samples of silence so
 * that it does, and the loop is repeated until it is whole blocks long (a loop of L samples, k
 * times, k*L a multiple of 64), so that it stays exactly as long as it was.
 */
#include <xtl.h>
#include <dsound.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_audio.h"

#ifndef WAVE_FORMAT_XBOX_ADPCM
#define WAVE_FORMAT_XBOX_ADPCM 0x0069
#endif

#define SLOTS 64
#define RATE 48000

static const int steps[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449,
    494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272,
    2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493,
    10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int index_step[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

/* The encoded samples are packed into shared physical chunks: XPhysicalAlloc rounds each allocation
 * up to a 4 KB page, and a few hundred small sounds a level, each on pages of its own, wasted a
 * megabyte or more and broke up the contiguous memory the level's command buffers need (boot71:
 * "recording the level stopped ... out of memory"). A chunk is freed when its last sample is. */
#define CHUNK_BYTES (256 * 1024)
#define CHUNKS 96
typedef struct {
    uint8_t *base;
    uint32_t size, used, live;
} Chunk;
static Chunk g_chunks[CHUNKS];
static CRITICAL_SECTION g_chunk_lock;
static volatile LONG g_chunk_lock_ready;

static void chunk_lock(void) {
    if (InterlockedCompareExchange(&g_chunk_lock_ready, 2, 0) == 0) {
        InitializeCriticalSection(&g_chunk_lock);
        InterlockedExchange(&g_chunk_lock_ready, 1);
    }
    while (g_chunk_lock_ready != 1)
        Sleep(1);
    EnterCriticalSection(&g_chunk_lock);
}

static void *chunk_alloc(uint32_t bytes) {
    int i, empty = -1;
    void *at = NULL;
    bytes = (bytes + 63) & ~63u;
    chunk_lock();
    for (i = 0; i < CHUNKS; ++i) {
        Chunk *c = &g_chunks[i];
        if (c->base && c->size - c->used >= bytes) {
            at = c->base + c->used;
            c->used += bytes;
            ++c->live;
            break;
        }
        if (!c->base && empty < 0)
            empty = i;
    }
    if (!at && empty >= 0) {
        Chunk *c = &g_chunks[empty];
        uint32_t size = bytes > CHUNK_BYTES ? bytes : CHUNK_BYTES;
        c->base = (uint8_t *)XPhysicalAlloc(size, MAXULONG_PTR, 0, PAGE_READWRITE);
        if (c->base) {
            c->size = size;
            c->used = bytes;
            c->live = 1;
            at = c->base;
        }
    }
    LeaveCriticalSection(&g_chunk_lock);
    return at;
}

static void chunk_free(void *p) {
    int i;
    chunk_lock();
    for (i = 0; i < CHUNKS; ++i) {
        Chunk *c = &g_chunks[i];
        if (c->base && (uint8_t *)p >= c->base && (uint8_t *)p < c->base + c->size) {
            if (--c->live == 0) {
                XPhysicalFree(c->base);
                memset(c, 0, sizeof *c);
            }
            break;
        }
    }
    LeaveCriticalSection(&g_chunk_lock);
}

static int encode_one(int *pred, int *index, int sample) {
    int step = steps[*index], diff = sample - *pred, nib = 0, delta = step >> 3;
    if (diff < 0) {
        nib = 8;
        diff = -diff;
    }
    if (diff >= step) { nib |= 4; diff -= step; delta += step; }
    step >>= 1;
    if (diff >= step) { nib |= 2; diff -= step; delta += step; }
    step >>= 1;
    if (diff >= step) { nib |= 1; delta += step; }
    *pred += (nib & 8) ? -delta : delta;
    if (*pred > 32767) *pred = 32767;
    if (*pred < -32768) *pred = -32768;
    *index += index_step[nib];
    if (*index < 0) *index = 0;
    if (*index > 88) *index = 88;
    return nib;
}

/* 64 samples (header sample + 63) into a 36-byte mono block; the state carries on. */
static void encode_block(const int16_t *s, uint8_t *o, int *pred, int *index) {
    int k;
    *pred = s[0];
    o[0] = (uint8_t)(s[0] & 0xFF);
    o[1] = (uint8_t)((uint16_t)s[0] >> 8);
    o[2] = (uint8_t)*index;
    o[3] = 0;
    for (k = 0; k < 32; ++k) {
        int lo = encode_one(pred, index, s[1 + 2 * k]);
        int hi = (2 * k + 2 < 64) ? encode_one(pred, index, s[2 + 2 * k]) : 0;
        o[4 + k] = (uint8_t)(lo | (hi << 4));
    }
}

/* The block's 64 samples again (openrac_xbox_sfx_encode's): for the reverb, which the processor mixes. */
void openrac_xbox_sfx_decode(const uint8_t *in, int16_t *out) {
    int pred = (int16_t)(in[0] | (in[1] << 8)), index = in[2] > 88 ? 88 : in[2], k;
    out[0] = (int16_t)pred;
    for (k = 1; k < 64; ++k) {
        const int nib = (in[4 + ((k - 1) >> 1)] >> (((k - 1) & 1) * 4)) & 15, step = steps[index];
        int delta = step >> 3;
        if (nib & 4)
            delta += step;
        if (nib & 2)
            delta += step >> 1;
        if (nib & 1)
            delta += step >> 2;
        pred += (nib & 8) ? -delta : delta;
        if (pred > 32767) pred = 32767;
        if (pred < -32768) pred = -32768;
        index += index_step[nib];
        if (index < 0) index = 0;
        if (index > 88) index = 88;
        out[k] = (int16_t)pred;
    }
}

int openrac_xbox_sfx_encode(const int16_t *pcm, uint32_t frames, uint32_t loop_start, int looped, void **data,
                            uint32_t *bytes, uint32_t *loop_start_bytes, uint32_t *loop_bytes) {
    uint32_t pad = 0, loop_len = 0, repeats = 1, total, blocks, b, i;
    int16_t *flat;
    uint8_t *out;
    int pred = 0, index = 0;
    *data = NULL;
    if (frames == 0)
        return 0;
    if (looped && loop_start < frames) {
        pad = (64 - loop_start % 64) % 64;
        loop_len = frames - loop_start;
        /* The loop whole blocks long: repeated, or, when that would be large, just rounded up. */
        while ((loop_len * repeats) % 64 != 0 && repeats < 64)
            ++repeats;
        if (loop_len * repeats > 65536)
            repeats = 1;
    } else {
        looped = 0;
    }
    total = pad + (looped ? loop_start + loop_len * repeats : frames);
    total = (total + 63) & ~63u;
    flat = (int16_t *)calloc(total + 64, 2);
    if (!flat)
        return 0;
    if (looped) {
        memcpy(flat + pad, pcm, (size_t)loop_start * 2);
        for (i = 0; i < loop_len * repeats; ++i)
            flat[pad + loop_start + i] = pcm[loop_start + i % loop_len];
        /* Rounded up rather than repeated: the gap filled from the loop's start. */
        for (i = pad + loop_start + loop_len * repeats; i < total; ++i)
            flat[i] = pcm[loop_start + (i - pad - loop_start) % loop_len];
    } else {
        memcpy(flat + pad, pcm, (size_t)frames * 2);
    }
    blocks = total / 64;
    out = (uint8_t *)chunk_alloc(blocks * 36);
    if (!out) {
        free(flat);
        return 0;
    }
    for (b = 0; b < blocks; ++b)
        encode_block(flat + b * 64, out + b * 36, &pred, &index);
    free(flat);
    *data = out;
    *bytes = blocks * 36;
    *loop_start_bytes = looped ? (pad + loop_start) / 64 * 36 : 0;
    *loop_bytes = looped ? blocks * 36 - *loop_start_bytes : 0;
    return 1;
}

void openrac_xbox_sfx_free(void *data) {
    if (data)
        chunk_free(data);
}

/* Each voice of the mixer has two buffers, taken in turn: Stop only asks the chip to end a voice,
 * and a sample started on it before it has ended may be ended with it (a menu scrolled quickly
 * plays its click again and again on one voice). */
typedef struct {
    LPDIRECTSOUNDBUFFER buf;   /* the one playing, or last played */
    LPDIRECTSOUNDBUFFER other; /* the next to play */
    DWORD freq;
    LONG left, right;
    int playing;
} Slot;

static Slot g_slots[SLOTS];

/* The last starts and ends of the voices, for the log: what was heard about a moment of the game's
 * (openrac_xbox_sfx_mark), told a few seconds after it, when nothing else is waiting for the log. */
#define EVENTS 512
typedef struct {
    DWORD at;       /* GetTickCount */
    uint32_t bytes; /* the sample's size, which tells one from another */
    float speed, gain;
    uint8_t slot, kind; /* 0 ended, 1 played once, 2 looped */
} Event;
static Event g_events[EVENTS];
static volatile LONG g_event_next;
static volatile DWORD g_mark;
#define MARK_BEFORE 4000
#define MARK_AFTER 4000

static void note(int slot, int kind, uint32_t bytes, float speed, float gain) {
    Event *e = &g_events[(InterlockedIncrement(&g_event_next) - 1) % EVENTS];
    e->at = GetTickCount();
    e->slot = (uint8_t)slot;
    e->kind = (uint8_t)kind;
    e->bytes = bytes;
    e->speed = speed;
    e->gain = gain;
}

void openrac_xbox_sfx_mark(void) {
    if (!g_mark)
        g_mark = GetTickCount() | 1;
}

/* On the watchdog's thread: a marked moment's events as lines through `out`, once it is over. Each
 * sound with a time in seconds from the mark, then ~ for a loop, its size and its speed; / and a voice's
 * number for its end. The loops begun before and still going are told by how long they have been. */
void openrac_xbox_sfx_told(void (*out)(const char *)) {
    char line[240];
    int n = 0, k;
    LONG i, end = g_event_next;
    const DWORD mark = g_mark;
    if (!mark || GetTickCount() - mark < MARK_AFTER)
        return;
    for (i = end > EVENTS ? end - EVENTS : 0; i < end; ++i) {
        const Event *e = &g_events[i % EVENTS];
        const int t = (int)(e->at - mark);
        if (t < -MARK_BEFORE || t > MARK_AFTER)
            continue;
        if (!n)
            n = _snprintf(line, sizeof line, "sounds about the save:");
        k = e->kind ? _snprintf(line + n, sizeof line - n, " %+.2f v%d%s%luB x%.2f g%.2f;", t / 1000.0, e->slot,
                                e->kind == 2 ? "~" : " ", (unsigned long)e->bytes, e->speed, e->gain)
                    : _snprintf(line + n, sizeof line - n, " %+.2f /v%d;", t / 1000.0, e->slot);
        n = k < 0 ? (int)sizeof line : n + k;
        if (n > (int)sizeof line - 48) {
            line[sizeof line - 1] = 0;
            out(line);
            n = 0;
        }
    }
    if (n) {
        line[sizeof line - 1] = 0;
        out(line);
    }
    g_mark = 0;
}
static XBOXADPCMWAVEFORMAT g_wfx;

static LONG to_db(float gain) {
    LONG v;
    if (!(gain > 0.00001f))
        return DSBVOLUME_MIN;
    v = (LONG)(2000.0f * log10f(gain));
    if (v < DSBVOLUME_MIN)
        v = DSBVOLUME_MIN;
    if (v > 0)
        v = 0;
    return v;
}

static void set_bins(Slot *s, LONG left, LONG right) {
    DSMIXBINVOLUMEPAIR pairs[2];
    DSMIXBINS bins;
    if (left == s->left && right == s->right)
        return;
    pairs[0].dwMixBin = DSMIXBIN_FRONT_LEFT;
    pairs[0].lVolume = left;
    pairs[1].dwMixBin = DSMIXBIN_FRONT_RIGHT;
    pairs[1].lVolume = right;
    bins.dwMixBinCount = 2;
    bins.lpMixBinVolumePairs = pairs;
    IDirectSoundBuffer_SetMixBinVolumes(s->buf, &bins);
    s->left = left;
    s->right = right;
}

static DWORD to_freq(float speed) {
    float hz = speed * RATE;
    if (!(hz >= DSBFREQUENCY_MIN))
        hz = DSBFREQUENCY_MIN;
    if (hz > DSBFREQUENCY_MAX)
        hz = DSBFREQUENCY_MAX;
    return (DWORD)hz;
}

static LPDIRECTSOUNDBUFFER make_buffer(void) {
    LPDIRECTSOUNDBUFFER buf = NULL;
    DSBUFFERDESC desc;
    DSMIXBINVOLUMEPAIR pairs[2] = {{DSMIXBIN_FRONT_LEFT, DSBVOLUME_MIN}, {DSMIXBIN_FRONT_RIGHT, DSBVOLUME_MIN}};
    DSMIXBINS bins = {2, pairs};
    if (!g_wfx.wfx.wFormatTag) {
        g_wfx.wfx.wFormatTag = WAVE_FORMAT_XBOX_ADPCM;
        g_wfx.wfx.nChannels = 1;
        g_wfx.wfx.nSamplesPerSec = RATE;
        g_wfx.wfx.wBitsPerSample = 4;
        g_wfx.wfx.nBlockAlign = 36;
        g_wfx.wfx.nAvgBytesPerSec = RATE / 64 * 36;
        g_wfx.wfx.cbSize = sizeof g_wfx - sizeof g_wfx.wfx;
        g_wfx.wSamplesPerBlock = 64;
    }
    memset(&desc, 0, sizeof desc);
    desc.dwSize = sizeof desc;
    desc.dwFlags = DSBCAPS_CTRLFREQUENCY | DSBCAPS_CTRLVOLUME;
    desc.dwBufferBytes = 0; /* the data comes from SetBufferData at each key on */
    desc.lpwfxFormat = (LPWAVEFORMATEX)&g_wfx;
    desc.lpMixBins = &bins;
    if (FAILED(DirectSoundCreateBuffer(&desc, &buf)))
        return NULL;
    IDirectSoundBuffer_SetHeadroom(buf, 0); /* audio_xbox.c, openrac_xbox_audio_levels */
    return buf;
}

static Slot *slot_at(int slot) {
    Slot *s;
    if (slot < 0 || slot >= SLOTS)
        return NULL;
    s = &g_slots[slot];
    if (!s->buf || !s->other) {
        if (!s->buf)
            s->buf = make_buffer();
        if (s->buf && !s->other)
            s->other = make_buffer();
        if (!s->buf)
            return NULL;
        s->left = s->right = DSBVOLUME_MIN;
        s->freq = 0;
    }
    return s;
}

void openrac_xbox_sfx_play(int slot, const void *data, uint32_t bytes, uint32_t loop_start_bytes, uint32_t loop_bytes,
                           int looped, float speed, float left, float right) {
    Slot *s = slot_at(slot);
    if (!s || !data || !bytes)
        return;
    if (s->playing)
        IDirectSoundBuffer_Stop(s->buf);
    if (s->other) {
        LPDIRECTSOUNDBUFFER was = s->buf;
        s->buf = s->other;
        s->other = was;
    }
    IDirectSoundBuffer_SetBufferData(s->buf, (LPVOID)data, bytes);
    if (looped && loop_bytes)
        IDirectSoundBuffer_SetLoopRegion(s->buf, loop_start_bytes, loop_bytes);
    s->freq = to_freq(speed);
    IDirectSoundBuffer_SetFrequency(s->buf, s->freq);
    s->left = s->right = 1; /* forces the volumes out */
    set_bins(s, to_db(left), to_db(right));
    IDirectSoundBuffer_SetCurrentPosition(s->buf, 0);
    IDirectSoundBuffer_Play(s->buf, 0, 0, looped ? DSBPLAY_LOOPING : 0);
    s->playing = 1;
    note(slot, looped ? 2 : 1, bytes, speed, left > right ? left : right);
}

void openrac_xbox_sfx_set(int slot, float speed, float left, float right) {
    Slot *s = slot_at(slot);
    DWORD f;
    if (!s || !s->playing)
        return;
    /* Speed 0 holds a paused sound: the slowest rate the chip has, silent. */
    if (speed <= 0.0f) {
        left = right = 0.0f;
        speed = 0.0f;
    }
    f = to_freq(speed);
    if (f != s->freq) {
        IDirectSoundBuffer_SetFrequency(s->buf, f);
        s->freq = f;
    }
    set_bins(s, to_db(left), to_db(right));
}

void openrac_xbox_sfx_stop(int slot) {
    Slot *s;
    if (slot < 0 || slot >= SLOTS || !g_slots[slot].buf || !g_slots[slot].playing)
        return;
    s = &g_slots[slot];
    IDirectSoundBuffer_Stop(s->buf);
    /* Let go of the sample, which its bank may free. */
    IDirectSoundBuffer_SetBufferData(s->buf, NULL, 0);
    if (s->other)
        IDirectSoundBuffer_SetBufferData(s->other, NULL, 0);
    s->playing = 0;
    note(slot, 0, 0, 0.0f, 0.0f);
}

int openrac_xbox_sfx_playing(int slot) {
    DWORD status = 0;
    if (slot < 0 || slot >= SLOTS || !g_slots[slot].buf || !g_slots[slot].playing)
        return 0;
    if (FAILED(IDirectSoundBuffer_GetStatus(g_slots[slot].buf, &status)))
        return 0;
    return (status & DSBSTATUS_PLAYING) != 0;
}

static int g_held;
void openrac_xbox_sfx_hold(int held) {
    int i;
    if (held == g_held)
        return;
    g_held = held;
    for (i = 0; i < SLOTS; ++i)
        if (g_slots[i].buf && g_slots[i].playing)
            IDirectSoundBuffer_Pause(g_slots[i].buf, held ? DSBPAUSE_PAUSE : DSBPAUSE_RESUME);
}

void openrac_xbox_sfx_commit(void) {
    DirectSoundDoWork();
}
