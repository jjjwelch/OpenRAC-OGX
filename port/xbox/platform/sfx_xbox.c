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
#include "openrac/xbox_settings.h"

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

/* ---- Samples upside down ----
 *
 * A sound behind the player has one side upside down (audio/sound_player.cpp, place_on_curve), and
 * the chip's volumes only make a voice quieter. The side is played by a second voice, from a copy of
 * the sample with every step's sign turned over: exactly the sample times -1. Copies are made when
 * first asked for and kept while they fit. */
#define TURNED 32
#define TURNED_BYTES (256u * 1024u)
typedef struct {
    const void *of;
    uint8_t *data;
    uint32_t bytes, at;
    int uses;
} Turned;
static Turned g_turned[TURNED];
static uint32_t g_turned_bytes, g_turned_clock;

static void turned_drop(Turned *t) {
    XPhysicalFree(t->data);
    g_turned_bytes -= t->bytes;
    memset(t, 0, sizeof *t);
}

/* The copy of a sample, held until turned_let_go; NULL when there is no room for it. */
static Turned *turned_take(const void *of, uint32_t bytes) {
    Turned *t = NULL;
    uint32_t i;
    if (bytes > TURNED_BYTES)
        return NULL;
    chunk_lock();
    for (i = 0; i < TURNED; ++i)
        if (g_turned[i].of == of) {
            t = &g_turned[i];
            break;
        }
    while (!t) {
        Turned *empty = NULL, *oldest = NULL;
        for (i = 0; i < TURNED; ++i) {
            Turned *k = &g_turned[i];
            if (!k->of)
                empty = k;
            else if (!k->uses && (!oldest || k->at < oldest->at))
                oldest = k;
        }
        if (empty && g_turned_bytes + bytes <= TURNED_BYTES) {
            const uint32_t *from = (const uint32_t *)of;
            uint32_t *to = (uint32_t *)XPhysicalAlloc(bytes, MAXULONG_PTR, 0, PAGE_READWRITE);
            if (!to)
                break;
            for (i = 0; i < bytes / 4; ++i) /* blocks of 36 bytes: a header of 4, then steps */
                if (i % 9)
                    to[i] = from[i] ^ 0x88888888u;
                else {
                    const int first = -(int)(int16_t)(from[i] & 0xFFFF);
                    to[i] = (from[i] & 0xFFFF0000u) | (uint16_t)(first > 32767 ? 32767 : first);
                }
            t = empty;
            t->of = of;
            t->data = (uint8_t *)to;
            t->bytes = bytes;
            g_turned_bytes += bytes;
        } else if (oldest) {
            turned_drop(oldest);
        } else {
            break;
        }
    }
    if (t) {
        ++t->uses;
        t->at = ++g_turned_clock;
    }
    LeaveCriticalSection(&g_chunk_lock);
    return t;
}

static void turned_let_go(Turned *t) {
    chunk_lock();
    --t->uses;
    LeaveCriticalSection(&g_chunk_lock);
}

void openrac_xbox_sfx_free(void *data) {
    int i;
    if (!data)
        return;
    chunk_lock();
    for (i = 0; i < TURNED; ++i)
        if (g_turned[i].of == data) {
            if (g_turned[i].uses)
                g_turned[i].of = &g_turned[i]; /* still played: no other sample's */
            else
                turned_drop(&g_turned[i]);
        }
    LeaveCriticalSection(&g_chunk_lock);
    chunk_free(data);
}

/* The bins a voice goes to: the two speakers in front, and the two behind, which are silent but in
 * 5.1 (place_around). */
enum { LEFT, RIGHT, BACK_LEFT, BACK_RIGHT, BINS };

/* Each voice of the mixer has two buffers, taken in turn: Stop only asks the chip to end a voice,
 * and a sample started on it before it has ended may be ended with it (a menu scrolled quickly
 * plays its click again and again on one voice). */
typedef struct {
    LPDIRECTSOUNDBUFFER buf;   /* the one playing, or last played */
    LPDIRECTSOUNDBUFFER other; /* the next to play */
    DWORD freq;
    LONG bins[BINS];
    int playing;
    /* The voice for a side upside down (turned_take), and which sides are on it: 1 left, 2 right. */
    struct Second *second;
    int sides;
    int going; /* the second voice plays */
    const void *data;
    uint32_t bytes, loop_start, loop_bytes;
    int looped;
    DWORD none_at; /* when no second voice was to be had: not asked for again at once */
} Slot;

/* The second voices, few: at most this many sounds behind the player at a time, the others with
 * both sides the right way up. The one stopped longest ago is taken next (see Slot, two buffers). */
#define SECONDS 14
typedef struct Second {
    LPDIRECTSOUNDBUFFER buf;
    Turned *sample; /* NULL: free */
    LONG bins[BINS];
    uint32_t stopped;
} Second;
static Second g_seconds[SECONDS];
static uint32_t g_second_clock;
volatile uint32_t g_second_starts[3]; /* begun with the sound, begun in it, none to be had */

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

static const DWORD k_bins[BINS] = {DSMIXBIN_FRONT_LEFT, DSMIXBIN_FRONT_RIGHT, DSMIXBIN_BACK_LEFT, DSMIXBIN_BACK_RIGHT};

static void set_bins(LPDIRECTSOUNDBUFFER buf, LONG was[BINS], LONG left, LONG right, LONG back_left, LONG back_right) {
    const LONG now[BINS] = {left, right, back_left, back_right};
    DSMIXBINVOLUMEPAIR pairs[BINS];
    DSMIXBINS bins;
    int i, n = 0;
    for (i = 0; i < BINS; ++i) {
        if (now[i] == was[i])
            continue;
        pairs[n].dwMixBin = k_bins[i];
        pairs[n++].lVolume = was[i] = now[i];
    }
    if (!n)
        return;
    bins.dwMixBinCount = (DWORD)n;
    bins.lpMixBinVolumePairs = pairs;
    IDirectSoundBuffer_SetMixBinVolumes(buf, &bins);
}

/* As no volume is: the next set_bins sends all of them. */
static void unset_bins(LONG was[BINS]) {
    int i;
    for (i = 0; i < BINS; ++i)
        was[i] = 1;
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
    DSMIXBINVOLUMEPAIR pairs[BINS] = {{DSMIXBIN_FRONT_LEFT, DSBVOLUME_MIN}, {DSMIXBIN_FRONT_RIGHT, DSBVOLUME_MIN},
                                      {DSMIXBIN_BACK_LEFT, DSBVOLUME_MIN}, {DSMIXBIN_BACK_RIGHT, DSBVOLUME_MIN}};
    DSMIXBINS bins = {BINS, pairs};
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
        unset_bins(s->bins);
        s->freq = 0;
    }
    return s;
}

static void second_stop(Slot *s) {
    Second *b = s->second;
    if (!b)
        return;
    IDirectSoundBuffer_Stop(b->buf);
    IDirectSoundBuffer_SetBufferData(b->buf, NULL, 0);
    b->stopped = ++g_second_clock;
    turned_let_go(b->sample);
    b->sample = NULL;
    s->second = NULL;
    s->sides = 0;
}

/* A second voice made ready for the slot's sample, silent and not yet playing. */
static int second_ready(Slot *s) {
    Second *b = NULL;
    Turned *t;
    int i;
    for (i = 0; i < SECONDS; ++i)
        if (!g_seconds[i].sample && (!b || g_seconds[i].stopped < b->stopped))
            b = &g_seconds[i];
    if (s->none_at && GetTickCount() - s->none_at < 500)
        return 0;
    if (!b || (!b->buf && !(b->buf = make_buffer())) || !(t = turned_take(s->data, s->bytes))) {
        s->none_at = GetTickCount() | 1;
        ++g_second_starts[2];
        return 0;
    }
    b->sample = t;
    IDirectSoundBuffer_SetBufferData(b->buf, t->data, t->bytes);
    if (s->looped && s->loop_bytes)
        IDirectSoundBuffer_SetLoopRegion(b->buf, s->loop_start, s->loop_bytes);
    IDirectSoundBuffer_SetFrequency(b->buf, s->freq);
    unset_bins(b->bins);
    set_bins(b->buf, b->bins, DSBVOLUME_MIN, DSBVOLUME_MIN, DSBVOLUME_MIN, DSBVOLUME_MIN);
    s->second = b;
    s->sides = s->going = 0;
    return 1;
}

/* The second voice set going where the first is. The library tells and takes a place in blocks of 64
 * samples: the moment the first goes on to its next is watched for, and that one begun. At most
 * about a millisecond at a time; 0: not this time. */
static int second_join(Slot *s) {
    DWORD at = 0, was = 0, tries;
    LARGE_INTEGER t0, t, hz;
    if (FAILED(IDirectSoundBuffer_GetCurrentPosition(s->buf, &was, NULL)))
        return 0;
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&t0);
    for (tries = 0; tries < 20000; ++tries) {
        if (FAILED(IDirectSoundBuffer_GetCurrentPosition(s->buf, &at, NULL)))
            return 0;
        if (at != was)
            break;
        QueryPerformanceCounter(&t);
        if ((t.QuadPart - t0.QuadPart) * 800 > hz.QuadPart)
            return 0;
    }
    if (at == was || at >= s->bytes)
        return 0;
    IDirectSoundBuffer_SetCurrentPosition(s->second->buf, at);
    IDirectSoundBuffer_Play(s->second->buf, 0, 0, s->looped ? DSBPLAY_LOOPING : 0);
    return 1;
}

/* A side quieter than this share of the other is not worth a voice: which way up it is, is not
 * heard. */
#define SIDE_HEARD 0.08f

/* ---- 5.1 ----
 *
 * The game places a sound on the whole circle about the player, and the two sides say where: their
 * shares how far to the left or right, and being apart (one upside down) that it is behind. With
 * speakers behind, it goes to the two nearest of the four, each by the cosine of its angle from the
 * sound (they stand at 45 degrees between the axes), as loud together as the two sides are. One
 * straight ahead is as in stereo, and none is upside down. */
static void place_around(Slot *s, float l, float r, int behind) {
    const float power = l * l + r * r;
    float across, ahead, k;
    if (!(power > 0.0f)) {
        set_bins(s->buf, s->bins, DSBVOLUME_MIN, DSBVOLUME_MIN, DSBVOLUME_MIN, DSBVOLUME_MIN);
        return;
    }
    k = 0.70710678f / sqrtf(power);
    across = (r * r - l * l) * k;
    ahead = (behind ? -2.0f : 2.0f) * l * r * k;
    set_bins(s->buf, s->bins, to_db(ahead - across), to_db(ahead + across), to_db(-ahead - across), to_db(across - ahead));
}

/* The sides given to the two voices. Only whether the sides agree is heard, not which of them is
 * upside down: when that changes, it is the quieter one that goes to the other voice. */
static void set_sides(Slot *s, float left, float right, int starting) {
    const float l = left < 0.0f ? -left : left, r = right < 0.0f ? -right : right;
    const int apart = (left < 0.0f) != (right < 0.0f);
    const float quiet = l < r ? l : r, loud = l < r ? r : l;
    if (openrac_xbox_surround_plays()) {
        if (s->second)
            second_stop(s);
        place_around(s, l, r, apart);
        return;
    }
    if (loud > 0.0f && apart != (s->sides == 1 || s->sides == 2)) {
        /* Ready and not yet going (second_join found no moment for it): not to be used so. */
        if (apart && (s->second ? !s->going : quiet > SIDE_HEARD * loud && quiet > 0.0005f && second_ready(s))) {
            s->going = starting || second_join(s);
            if (s->going)
                ++g_second_starts[starting ? 0 : 1];
        }
        if (s->second && s->going)
            s->sides ^= l < r ? 1 : 2;
        else if (s->second && !apart)
            second_stop(s);
    }
    if (s->second && !starting && ((s->going ? !s->sides : !apart) || loud < 0.0002f)) /* out of hearing: given back */
        second_stop(s);
    set_bins(s->buf, s->bins, to_db(s->sides & 1 ? 0.0f : l), to_db(s->sides & 2 ? 0.0f : r), DSBVOLUME_MIN,
             DSBVOLUME_MIN);
    if (s->second)
        set_bins(s->second->buf, s->second->bins, to_db(s->sides & 1 ? l : 0.0f), to_db(s->sides & 2 ? r : 0.0f),
                 DSBVOLUME_MIN, DSBVOLUME_MIN);
}

void openrac_xbox_sfx_play(int slot, const void *data, uint32_t bytes, uint32_t loop_start_bytes, uint32_t loop_bytes,
                           int looped, float speed, float left, float right) {
    Slot *s = slot_at(slot);
    if (!s || !data || !bytes)
        return;
    second_stop(s);
    if (s->playing)
        IDirectSoundBuffer_Stop(s->buf);
    if (s->other) {
        LPDIRECTSOUNDBUFFER was = s->buf;
        s->buf = s->other;
        s->other = was;
    }
    s->data = data;
    s->none_at = 0;
    s->bytes = bytes;
    s->loop_start = loop_start_bytes;
    s->loop_bytes = loop_bytes;
    s->looped = looped;
    IDirectSoundBuffer_SetBufferData(s->buf, (LPVOID)data, bytes);
    if (looped && loop_bytes)
        IDirectSoundBuffer_SetLoopRegion(s->buf, loop_start_bytes, loop_bytes);
    s->freq = to_freq(speed);
    IDirectSoundBuffer_SetFrequency(s->buf, s->freq);
    unset_bins(s->bins); /* forces the volumes out */
    set_sides(s, left, right, 1);
    IDirectSoundBuffer_SetCurrentPosition(s->buf, 0);
    if (s->second)
        IDirectSoundBuffer_SetCurrentPosition(s->second->buf, 0);
    IDirectSoundBuffer_Play(s->buf, 0, 0, looped ? DSBPLAY_LOOPING : 0);
    if (s->second)
        IDirectSoundBuffer_Play(s->second->buf, 0, 0, looped ? DSBPLAY_LOOPING : 0);
    s->playing = 1;
    note(slot, looped ? 2 : 1, bytes, speed, fabsf(left) > fabsf(right) ? fabsf(left) : fabsf(right));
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
        if (s->second)
            IDirectSoundBuffer_SetFrequency(s->second->buf, f);
        s->freq = f;
    }
    set_sides(s, left, right, 0);
}

void openrac_xbox_sfx_stop(int slot) {
    Slot *s;
    if (slot < 0 || slot >= SLOTS || !g_slots[slot].buf || !g_slots[slot].playing)
        return;
    s = &g_slots[slot];
    second_stop(s);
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
        if (g_slots[i].buf && g_slots[i].playing) {
            IDirectSoundBuffer_Pause(g_slots[i].buf, held ? DSBPAUSE_PAUSE : DSBPAUSE_RESUME);
            if (g_slots[i].second)
                IDirectSoundBuffer_Pause(g_slots[i].second->buf, held ? DSBPAUSE_PAUSE : DSBPAUSE_RESUME);
        }
}

void openrac_xbox_sfx_commit(void) {
    DirectSoundDoWork();
}
