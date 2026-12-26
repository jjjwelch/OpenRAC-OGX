/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * PS2 ADPCM (VAG) clips for helpdesk_voice.py.
 *
 *   vag_edit decode IN.bin OUT.raw           16-bit mono samples of every block
 *   vag_edit encode IN.bin NEW.raw FIRST OUT.bin
 *       IN.bin with its samples from FIRST on replaced by NEW.raw's (as many as IN has, silence past
 *       its end). Blocks before FIRST, the header, each block's flags and the size stay IN's.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HEADER 48
static const int kF[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

static int clamp(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

static void block_out(const uint8_t *b, int *h1, int *h2, int16_t *out) {
    const int shift = b[0] & 15, filter = (b[0] >> 4) > 4 ? 0 : b[0] >> 4;
    int i;
    for (i = 0; i < 28; ++i) {
        int n = b[2 + i / 2] >> (i & 1 ? 4 : 0) & 15, s;
        if (n > 7) n -= 16;
        s = shift <= 12 ? (n * 4096) >> shift : 0;
        s = clamp(s + ((*h1 * kF[filter][0] + *h2 * kF[filter][1] + 32) >> 6));
        *h2 = *h1;
        *h1 = s;
        out[i] = (int16_t)s;
    }
}

static void block_in(const int16_t *in, int *h1, int *h2, uint8_t *b) {
    double best = 1e30;
    uint8_t keep[16];
    int k1 = 0, k2 = 0, f, shift, i;
    for (f = 0; f < 5; ++f)
        for (shift = 0; shift <= 12; ++shift) {
            uint8_t t[16] = {0};
            int a = *h1, c = *h2;
            double e = 0;
            t[0] = (uint8_t)(f << 4 | shift);
            for (i = 0; i < 28 && e < best; ++i) {
                const int p = (a * kF[f][0] + c * kF[f][1] + 32) >> 6;
                int n = (int)lrint((double)(in[i] - p) * (1 << shift) / 4096.0), s;
                n = n < -8 ? -8 : n > 7 ? 7 : n;
                s = clamp(p + ((n * 4096) >> shift));
                e += (double)(in[i] - s) * (in[i] - s);
                t[2 + i / 2] |= (uint8_t)((n & 15) << (i & 1 ? 4 : 0));
                c = a;
                a = s;
            }
            if (i == 28 && e < best) {
                best = e;
                memcpy(keep, t, 16);
                k1 = a;
                k2 = c;
            }
        }
    keep[1] = b[1];
    memcpy(b, keep, 16);
    *h1 = k1;
    *h2 = k2;
}

static uint8_t *slurp(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *p;
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    *size = (size_t)ftell(f);
    rewind(f);
    p = malloc(*size + 1);
    if (fread(p, 1, *size, f) != *size) exit(1);
    fclose(f);
    return p;
}

int main(int argc, char **argv) {
    size_t size, n, i;
    uint8_t *in;
    int h1 = 0, h2 = 0;
    FILE *o;
    if (argc < 4) return 2;
    in = slurp(argv[2], &size);
    n = (size - HEADER) / 16;
    if (!strcmp(argv[1], "decode")) {
        o = fopen(argv[3], "wb");
        for (i = 0; i < n; ++i) {
            int16_t out[28];
            block_out(in + HEADER + 16 * i, &h1, &h2, out);
            fwrite(out, 2, 28, o);
        }
        return fclose(o);
    }
    if (argc < 6) return 2;
    {
        size_t bytes, first = (size_t)atol(argv[4]) / 28, end = n;
        const int16_t *raw = (const int16_t *)slurp(argv[3], &bytes);
        /* The clip's end marker stays a block of its own. */
        while (end > 0 && in[HEADER + 16 * (end - 1) + 1] == 0) --end;
        if (end == 0 || in[HEADER + 16 * (end - 1) + 1] != 7) end = n + 1;
        for (i = 0; i < n; ++i) {
            int16_t s[28] = {0};
            if (i < first) {
                block_out(in + HEADER + 16 * i, &h1, &h2, s);
                continue;
            }
            if (i + 1 >= end) break;
            if ((i + 1) * 56 <= bytes) memcpy(s, raw + 28 * i, 56);
            block_in(s, &h1, &h2, in + HEADER + 16 * i);
        }
        o = fopen(argv[5], "wb");
        fwrite(in, 1, size, o);
        return fclose(o);
    }
}
