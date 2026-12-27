/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's movies as XMV (xbox/tools/movies/pss_to_xmv.py: WMV8 video, Xbox ADPCM sound, fixed
 * packets), streamed a packet at a time - RXDK's own player reads the whole file into memory first,
 * which a 10 MB movie does not fit beside a level. The picture is decoded by RXDK's libxmv kernel
 * (xbox/third_party/libxmv, the same calls as its xmvplay.c), the sound is handed to a DirectSound
 * stream as it is read (the MCPX decodes Xbox ADPCM itself).
 */
#include <xtl.h>
#include <dsound.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_audio.h"
#include "openrac/xbox_xmv.h"

#include "../third_party/libxmv/decoder/decoder.h"
#include "../third_party/libxmv/src/wmv2dec.h"
#include "../third_party/libxmv/src/wmv2_x8.h"
#include "../third_party/libxmv/src/xmvcore.h"

#ifndef WAVE_FORMAT_XBOX_ADPCM
#define WAVE_FORMAT_XBOX_ADPCM 0x0069
#endif

#define AUDIO_SLOTS 48 /* packets' sound in flight (each about 0.4 s) */

struct XmvMovie {
    HANDLE file;
    uint32_t width, height, fps_ms, tracks;
    /* The packet being played: read whole into `packet`. */
    uint8_t *packet;
    uint32_t packet_cap;
    uint32_t next_size;   /* the next packet's size; 0 after the last */
    uint32_t frames_left; /* frames still to take from this packet */
    uint32_t at;          /* the next frame's offset in `packet` */
    uint32_t video_end;
    int first;
    /* The decoder (RXDK libxmv). */
    XmvVideoCore *core;
    Wmv2 wmv2;
    Wmv2X8 x8;
    int wmv2_ok, x8_ok, have_key;
    uint8_t extradata[4];
    uint8_t *frame; /* the frame body, dword order reversed for the bit walker */
    uint32_t frame_cap;
    /* The sound. */
    int16_t audio_format, audio_channels;
    uint32_t audio_rate;
    LPDIRECTSOUNDSTREAM stream;
    XBOXADPCMWAVEFORMAT wfx;
    LONG volume;
    void *slot_data[AUDIO_SLOTS];
    uint32_t slot_bytes[AUDIO_SLOTS], slot_from[AUDIO_SLOTS]; /* bytes of sound, and those before it */
    DWORD slot_status[AUDIO_SLOTS];
    uint32_t next_slot;
    uint32_t handed;      /* bytes of sound given to the stream */
    DWORD began, heard_at; /* milliseconds() as the sound began, and when the chip last put any out */
    float loudest;        /* by the chip's meter, from two seconds in */
    int again;            /* times the sound was begun again */
};

/* The movies' own stream, made with the first one and kept: a stream made for each took the voice the
 * level's music had given back a moment before, which the chip may still be writing to (music_xbox.c,
 * g_let_go_at). */
static LPDIRECTSOUNDSTREAM g_stream;
static uint32_t g_stream_rate, g_stream_channels;

static uint32_t rl32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_exact(HANDLE f, void *to, uint32_t bytes) {
    DWORD got = 0;
    uint8_t *o = (uint8_t *)to;
    while (bytes) {
        if (!ReadFile(f, o, bytes, &got, NULL) || got == 0)
            return 0;
        o += got;
        bytes -= got;
    }
    return 1;
}

float openrac_sound_movie_gain(void); /* lib/sound_engine.cpp */

/* By the clock the picture goes by (movie.cpp). */
static DWORD milliseconds(void) {
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (DWORD)(now.QuadPart / (freq.QuadPart / 1000));
}

static void audio_volume(XmvMovie *m) {
    IDirectSoundStream_SetHeadroom(m->stream, 0);
    IDirectSoundStream_SetVolume(m->stream, m->volume);
}

static void audio_open(XmvMovie *m) {
    DSSTREAMDESC desc;
    if (m->tracks == 0 || m->audio_format != WAVE_FORMAT_XBOX_ADPCM)
        return;
    memset(&m->wfx, 0, sizeof m->wfx);
    m->wfx.wfx.wFormatTag = WAVE_FORMAT_XBOX_ADPCM;
    m->wfx.wfx.nChannels = (WORD)m->audio_channels;
    m->wfx.wfx.nSamplesPerSec = m->audio_rate;
    m->wfx.wfx.wBitsPerSample = 4;
    m->wfx.wfx.nBlockAlign = (WORD)(m->audio_channels * 36);
    m->wfx.wfx.nAvgBytesPerSec = m->audio_rate / 64 * 36 * m->audio_channels;
    m->wfx.wfx.cbSize = sizeof m->wfx - sizeof m->wfx.wfx;
    m->wfx.wSamplesPerBlock = 64;
    if (g_stream && (g_stream_rate != m->audio_rate || g_stream_channels != (uint32_t)m->audio_channels)) {
        IDirectSoundStream_Release(g_stream);
        g_stream = NULL;
        Sleep(20);
    }
    if (!g_stream) {
        memset(&desc, 0, sizeof desc);
        desc.dwMaxAttachedPackets = AUDIO_SLOTS;
        desc.lpwfxFormat = (LPWAVEFORMATEX)&m->wfx;
        if (FAILED(DirectSoundCreateStream(&desc, &g_stream))) {
            g_stream = NULL;
            return;
        }
        g_stream_rate = m->audio_rate;
        g_stream_channels = (uint32_t)m->audio_channels;
    }
    m->stream = g_stream;
    /* As loud as on the PS2 (audio_xbox.c), where the sound effects' volume option acts on it. */
    {
        float gain;
        /* On an empty x87 stack: a full one gave no number, and the lowest volume there is, for
         * Drek's first movie (boot132 to boot135; runtime/guest.cpp, openrac_guest_function). */
        __asm__ __volatile__("emms");
        gain = openrac_sound_movie_gain();
        m->volume = gain > 0.00001f ? (LONG)(2000.0f * log10f(gain)) : DSBVOLUME_MIN;
        if (m->volume < DSBVOLUME_MIN)
            m->volume = DSBVOLUME_MIN;
        if (m->volume > 0)
            m->volume = 0;
        audio_volume(m);
    }
    m->began = m->heard_at = milliseconds();
}

/* Frees the sound of packets the stream has finished with. */
static void audio_reclaim(XmvMovie *m) {
    uint32_t i;
    for (i = 0; i < AUDIO_SLOTS; ++i) {
        if (m->slot_data[i] && m->slot_status[i] != XMEDIAPACKET_STATUS_PENDING) {
            XPhysicalFree(m->slot_data[i]);
            m->slot_data[i] = NULL;
        }
    }
}

static int audio_process(XmvMovie *m, uint32_t slot, uint32_t skip) {
    XMEDIAPACKET xmp;
    memset(&xmp, 0, sizeof xmp);
    xmp.pvBuffer = (uint8_t *)m->slot_data[slot] + skip;
    xmp.dwMaxSize = m->slot_bytes[slot] - skip;
    xmp.pdwStatus = &m->slot_status[slot];
    m->slot_status[slot] = XMEDIAPACKET_STATUS_PENDING;
    if (FAILED(IDirectSoundStream_Process(m->stream, &xmp, NULL))) {
        XPhysicalFree(m->slot_data[slot]);
        m->slot_data[slot] = NULL;
        m->slot_status[slot] = 0;
        return 0;
    }
    return 1;
}

static void audio_submit(XmvMovie *m, const uint8_t *data, uint32_t bytes) {
    uint32_t i, slot = AUDIO_SLOTS;
    void *copy;
    if (!m->stream || bytes == 0)
        return;
    audio_reclaim(m);
    for (i = 0; i < AUDIO_SLOTS; ++i) {
        uint32_t s = (m->next_slot + i) % AUDIO_SLOTS;
        if (!m->slot_data[s]) {
            slot = s;
            break;
        }
    }
    if (slot == AUDIO_SLOTS)
        return;
    /* ADPCM packets must be physically contiguous: the MCPX reads them itself (RXDK libdsound
     * mcpstrm.cpp: "must be allocated using XPhysicalAlloc"); malloc's played as noise or not at all. */
    copy = XPhysicalAlloc(bytes, MAXULONG_PTR, 0, PAGE_READWRITE);
    if (!copy)
        return;
    memcpy(copy, data, bytes);
    m->slot_data[slot] = copy;
    m->slot_bytes[slot] = bytes;
    m->slot_from[slot] = m->handed;
    m->handed += bytes;
    if (audio_process(m, slot, 0))
        m->next_slot = (slot + 1) % AUDIO_SLOTS;
}

/* Every frame: listens at the chip's meter. When nothing has come out for QUIET ms though the movie's
 * sound is being played, the stream is emptied and given what is left of it again, from where the
 * picture is; once a movie at most, as a movie may simply be quiet. */
#define QUIET 1200
static void audio_watch(XmvMovie *m) {
    static int metered; /* the meter has shown something since the console was started */
    const DWORD now = milliseconds();
    uint32_t i, k, at, order[AUDIO_SLOTS], count = 0;
    float heard;
    if (!m->stream)
        return;
    heard = openrac_xbox_audio_heard();
    if (heard > 0.0002f) {
        metered = 1;
        m->heard_at = now;
    }
    if (now - m->began > 2000 && heard > m->loudest)
        m->loudest = heard;
    if (!metered || m->again || now - m->heard_at < QUIET || m->volume <= DSBVOLUME_MIN)
        return;
    m->again = 1;
    /* Bytes of sound that should have been played by now, to a whole block. */
    at = (uint32_t)((double)(now - m->began) * m->audio_rate / 1000.0 / 64.0) * m->wfx.wfx.nBlockAlign;
    for (i = 0; i < AUDIO_SLOTS; ++i) {
        const uint32_t s = (m->next_slot + i) % AUDIO_SLOTS; /* the oldest first */
        if (m->slot_data[s] && m->slot_status[s] == XMEDIAPACKET_STATUS_PENDING)
            order[count++] = s;
    }
    IDirectSoundStream_Flush(m->stream);
    DirectSoundDoWork();
    audio_volume(m);
    for (k = 0; k < count; ++k) {
        const uint32_t s = order[k];
        if (m->slot_from[s] + m->slot_bytes[s] > at)
            audio_process(m, s, at > m->slot_from[s] ? at - m->slot_from[s] : 0);
    }
}

/* What came of the sound, for the log. */
int openrac_xmv_sound_report(const XmvMovie *m, float *loudest, int *again, float *volume) {
    *volume = (float)m->volume / 100.0f;
    *loudest = m->loudest;
    *again = m->again;
    return m->stream != NULL;
}

/* Reads the next packet and takes its header: frames to play, its sound to the stream. */
static int next_packet(XmvMovie *m) {
    uint32_t size = m->next_size, vid, video_size, count, p, i;
    int extra;
    if (size == 0)
        return 0;
    if (size > m->packet_cap) {
        uint8_t *grown = (uint8_t *)realloc(m->packet, size);
        if (!grown)
            return -1;
        m->packet = grown;
        m->packet_cap = size;
    }
    if (!read_exact(m->file, m->packet, size))
        return 0; /* a short end: done */
    if (size < 12 + 4 * m->tracks)
        return -1;
    m->next_size = rl32(m->packet);
    vid = rl32(m->packet + 4);
    video_size = vid & 0x007FFFFF;
    count = (vid >> 23) & 0xFF;
    extra = (vid & 0x80000000u) != 0;
    if (video_size < 4 * m->tracks)
        return -1;
    video_size -= 4 * m->tracks;
    p = 12;
    {
        uint32_t audio_at = p + 4 * m->tracks + video_size;
        for (i = 0; i < m->tracks; ++i) {
            uint32_t asz = rl32(m->packet + p + 4 * i) & 0x007FFFFF;
            if (i == 0 && audio_at + asz <= size)
                audio_submit(m, m->packet + audio_at, asz);
            audio_at += asz;
        }
    }
    p += 4 * m->tracks;
    if (extra && video_size >= 4) {
        if (m->first) {
            uint32_t ext = rl32(m->packet + p);
            /* XMV keeps the WMV8 settings as a little-endian dword, flags in bits 0-8. The first
             * batch of converted movies (pss_to_xmv.py before the fix) kept ffmpeg's standard
             * layout instead (5 bits frame rate, 11 bits bit rate, the flags, read from the top),
             * which always sets bits above 8: those are converted here. */
            if (ext & ~0x1FFu) {
                uint32_t be = ((uint32_t)m->packet[p] << 24) | ((uint32_t)m->packet[p + 1] << 16)
                              | ((uint32_t)m->packet[p + 2] << 8) | m->packet[p + 3];
                uint32_t k, out = 0;
                for (k = 0; k < 6; ++k)
                    out |= ((be >> (31 - 16 - k)) & 1u) << k;
                out |= ((be >> (31 - 24)) & 7u) << 6;
                ext = out;
            }
            m->extradata[0] = (uint8_t)ext;
            m->extradata[1] = (uint8_t)(ext >> 8);
            m->extradata[2] = (uint8_t)(ext >> 16);
            m->extradata[3] = (uint8_t)(ext >> 24);
        }
        p += 4;
        video_size -= 4;
    }
    m->first = 0;
    m->at = p;
    m->video_end = p + video_size;
    m->frames_left = count ? count : 1;
    if (m->video_end > size)
        return -1;
    return 1;
}

XmvMovie *openrac_xmv_open(const char *path, int *width, int *height, double *fps) {
    uint8_t head[36 + 12 * 4];
    uint32_t this_size, header;
    XmvMovie *m = (XmvMovie *)calloc(1, sizeof(XmvMovie));
    if (!m)
        return NULL;
    m->file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (m->file == INVALID_HANDLE_VALUE) {
        free(m);
        return NULL;
    }
    if (!read_exact(m->file, head, 36) || memcmp(head + 12, "xobX", 4) != 0)
        goto fail;
    this_size = rl32(head + 4);
    m->width = rl32(head + 20);
    m->height = rl32(head + 24);
    m->tracks = head[32] | (head[33] << 8);
    if (m->tracks > 4 || m->width == 0 || m->height == 0 || m->width > 1024 || m->height > 1024)
        goto fail;
    if (m->tracks && !read_exact(m->file, head + 36, 12 * m->tracks))
        goto fail;
    if (m->tracks) {
        m->audio_format = (int16_t)(head[36] | (head[37] << 8));
        m->audio_channels = (int16_t)(head[38] | (head[39] << 8));
        m->audio_rate = rl32(head + 40);
    }
    header = 36 + 12 * m->tracks;
    if (this_size <= header)
        goto fail;
    m->next_size = this_size - header;
    m->first = 1;
    if (next_packet(m) != 1)
        goto fail;
    m->core = XmvCoreCreate(m->width, m->height, 0);
    if (!m->core)
        goto fail;
    if (Wmv2Init(&m->wmv2, m->core, m->extradata) == 0)
        m->wmv2_ok = 1;
    if (Wmv2X8Init(&m->x8, m->core) == 0)
        m->x8_ok = 1;
    /* The frame rate from the second frame's time (the first is 0). */
    {
        uint32_t fh = m->at + 4 <= m->video_end ? rl32(m->packet + m->at) : 0;
        uint32_t second = m->at + 4 + (fh & 0x1FFFF) * 4 + 4;
        uint32_t ms = second + 4 <= m->video_end ? rl32(m->packet + second) >> 17 : 33;
        m->fps_ms = ms ? ms : 33;
    }
    audio_open(m);
    /* The first packet's sound went before the stream was made: hand it over again. */
    {
        uint32_t vid = rl32(m->packet + 4), asz;
        uint32_t audio_at = 12 + ((vid & 0x007FFFFF));
        if (m->tracks) {
            asz = rl32(m->packet + 12) & 0x007FFFFF;
            if (audio_at + asz <= m->packet_cap)
                audio_submit(m, m->packet + audio_at, asz);
        }
    }
    *width = (int)m->width;
    *height = (int)m->height;
    /* 40 ms is 25 a second; 33/34 alternate at 30. */
    *fps = m->fps_ms >= 39 ? 1000.0 / m->fps_ms : 30.0;
    return m;
fail:
    openrac_xmv_close(m);
    return NULL;
}

/* Decodes the next frame into the core's displayed planes: 1, 0 at the end, -1 on a bad file. */
static int decode_next(XmvMovie *m) {
    uint32_t fh, size, i;
    const uint8_t *src;
    while (m->frames_left == 0) {
        int r = next_packet(m);
        if (r != 1)
            return r;
    }
    if (m->at + 4 > m->video_end)
        return -1;
    fh = rl32(m->packet + m->at);
    size = (fh & 0x1FFFF) * 4 + 4;
    if (m->at + 4 + size > m->video_end)
        return -1;
    if (size + 8 > m->frame_cap) {
        uint8_t *grown = (uint8_t *)realloc(m->frame, size + 8);
        if (!grown)
            return -1;
        m->frame = grown;
        m->frame_cap = size + 8;
    }
    src = m->packet + m->at + 4;
    for (i = 0; i + 4 <= size; i += 4) {
        m->frame[i + 0] = src[i + 3];
        m->frame[i + 1] = src[i + 2];
        m->frame[i + 2] = src[i + 1];
        m->frame[i + 3] = src[i + 0];
    }
    memset(m->frame + size, 0, 8);
    m->at += 4 + size;
    --m->frames_left;

    /* As RXDK's xmvplay.c (DecodeNextHeld): keyframes by the baseline or X8 kernel, P frames by
     * the WMV2 path, each promoted to the displayed planes with a swap. */
    if (!(m->frame[0] & 0x80)) {
        if (m->wmv2_ok && m->x8_ok) {
            XmvCoreSetupBits(m->core, m->frame);
            if (ReadOneBit(m->core) == 0) {
                DWORD qscale;
                SkipBits(m->core, 7);
                qscale = ReadBits(m->core, 5);
                if (m->wmv2.j_type_bit && ReadOneBit(m->core))
                    Wmv2X8DecodeFrame(&m->x8, (int)qscale, m->wmv2.loop_filter, m->frame + ((size + 3) & ~3u));
                else
                    DecodeBaselineIFrame(m->core, qscale);
                XmvCoreSwap(m->core);
            }
        } else {
            XmvCoreDecodeKeyframe(m->core, m->frame, size);
        }
        if (m->wmv2_ok) {
            m->wmv2.no_rounding = 1;
            Wmv2ResetMotion(&m->wmv2);
        }
        m->have_key = 1;
    } else if (m->have_key && m->wmv2_ok) {
        XmvCoreSetupBits(m->core, m->frame);
        if (Wmv2DecodePictureHeader(&m->wmv2) == WMV2_PICT_P && Wmv2DecodeSecondaryHeader(&m->wmv2) == 0) {
            Wmv2DecodePFrame(&m->wmv2);
            XmvCoreSwap(m->core);
        }
    }
    return 1;
}

int openrac_xmv_skip_frame(XmvMovie *m) {
    if (m->stream) {
        DirectSoundDoWork();
        audio_watch(m);
    }
    return decode_next(m);
}

int openrac_xmv_next_frame(XmvMovie *m, uint32_t *argb, int pitch) {
    /* The colours by table: luma's share, and 0..255 kept to that range (a byte a value, from -256). */
    static int16_t luma[256];
    static uint8_t keep[1024];
    const uint8_t *const in = keep + 256;
    uint32_t x, y, w, h, cw;
    int r = openrac_xmv_skip_frame(m);
    if (keep[1023] == 0) {
        int k;
        for (k = 0; k < 256; ++k)
            luma[k] = (int16_t)((298 * (k - 16) + 128) >> 8);
        for (k = 0; k < 1024; ++k)
            keep[k] = (uint8_t)(k < 256 ? 0 : k > 511 ? 255 : k - 256);
    }
    if (r != 1)
        return r;
    w = m->core->MBWidth * 16;
    h = m->core->MBHeight * 16;
    cw = m->core->MBWidth * 8;
    if (w > m->width)
        w = m->width;
    if (h > m->height)
        h = m->height;
    for (y = 0; y < h; y += 2) {
        const uint8_t *y0 = m->core->pYDisplayed + y * m->core->MBWidth * 16, *y1 = y0 + m->core->MBWidth * 16;
        const uint8_t *u = m->core->pUDisplayed + (y / 2) * cw, *v = m->core->pVDisplayed + (y / 2) * cw;
        uint32_t *o0 = argb + (size_t)y * (uint32_t)pitch, *o1 = o0 + pitch;
        for (x = 0; x < w; x += 2) {
            const int d = u[x / 2] - 128, e = v[x / 2] - 128;
            const uint8_t *const red = in + ((409 * e) >> 8), *const green = in + ((-100 * d - 208 * e) >> 8),
                          *const blue = in + ((516 * d) >> 8);
#define PIXEL(at) \
    (c = luma[at], 0xFF000000u | ((uint32_t)red[c] << 16) | ((uint32_t)green[c] << 8) | (uint32_t)blue[c])
            int c;
            o0[x] = PIXEL(y0[x]);
            o0[x + 1] = PIXEL(y0[x + 1]);
            if (y + 1 < h) {
                o1[x] = PIXEL(y1[x]);
                o1[x + 1] = PIXEL(y1[x + 1]);
            }
#undef PIXEL
        }
    }
    return 1;
}

int openrac_xmv_has_sound(const XmvMovie *m) {
    return m->stream != NULL;
}

void openrac_xmv_close(XmvMovie *m) {
    uint32_t i;
    if (!m)
        return;
    if (m->stream) {
        IDirectSoundStream_Flush(m->stream); /* kept for the next movie */
        DirectSoundDoWork();
        m->stream = NULL;
    }
    for (i = 0; i < AUDIO_SLOTS; ++i)
        if (m->slot_data[i])
            XPhysicalFree(m->slot_data[i]);
    if (m->x8_ok)
        Wmv2X8Free(&m->x8);
    if (m->wmv2_ok)
        Wmv2Free(&m->wmv2);
    if (m->core)
        XmvCoreDestroy(m->core);
    if (m->file && m->file != INVALID_HANDLE_VALUE)
        CloseHandle(m->file);
    free(m->packet);
    free(m->frame);
    free(m);
}
