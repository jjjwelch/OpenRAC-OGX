/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * A texture's smaller levels, each half the last's size, made as a level is loaded.
 *
 * The console draws what is far away from smaller copies of its textures (TEX1's MXL, up to three
 * of them); the Xbox had each at its whole size only, and distant ground and buildings came out
 * harsh and crawled as the camera moved. The level files hold whole textures, DXT mostly: decoded
 * here, halved, and packed as DXT again. Four levels make a texture a third bigger, and the chip
 * reads less memory for a distant one.
 */
#include "openrac/xbox_textures.h"

int openrac_texture_levels(int w, int h) {
    int n = 1;
    while (n < 4 && w >= 16 && h >= 16) {
        w >>= 1;
        h >>= 1;
        ++n;
    }
    return n;
}

static uint32_t wide(unsigned c) { /* R5G6B5 as 0xFFRRGGBB */
    const unsigned r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    return 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

static uint32_t between(uint32_t x, uint32_t y) { /* two thirds of x, one of y */
    uint32_t out = 0xFF000000u;
    int s;
    for (s = 0; s < 24; s += 8)
        out |= ((2 * ((x >> s) & 255) + ((y >> s) & 255)) / 3) << s;
    return out;
}

void openrac_texture_unpack(const void *from, int dxt5, int w, int h, uint32_t *out) {
    const uint8_t *src = (const uint8_t *)from;
    int bx, by, x, y, k;
    for (by = 0; by < h; by += 4)
        for (bx = 0; bx < w; bx += 4, src += dxt5 ? 16 : 8) {
            const uint8_t *c = dxt5 ? src + 8 : src;
            uint32_t bits = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
            uint32_t colour[4];
            colour[0] = wide(c[0] | c[1] << 8);
            colour[1] = wide(c[2] | c[3] << 8);
            colour[2] = between(colour[0], colour[1]);
            colour[3] = between(colour[1], colour[0]);
            for (y = 0; y < 4; ++y) {
                uint32_t *o = out + (size_t)(by + y) * w + bx;
                for (x = 0; x < 4; ++x, bits >>= 2)
                    o[x] = colour[bits & 3];
            }
            if (dxt5) {
                uint32_t a[8];
                a[0] = src[0];
                a[1] = src[1];
                for (k = 2; k < 8; ++k)
                    a[k] = a[0] > a[1] ? ((8 - k) * a[0] + (k - 1) * a[1]) / 7
                           : k < 6     ? ((6 - k) * a[0] + (k - 1) * a[1]) / 5
                           : k == 6    ? 0
                                       : 255;
                for (y = 0; y < 4; ++y) {
                    uint32_t *o = out + (size_t)(by + y) * w + bx;
                    /* Twelve bits a row, from bit 12 * y of the six bytes. */
                    const uint8_t *at = src + 2 + (y * 3 >> 1);
                    const uint32_t row = (uint32_t)(at[0] | at[1] << 8) >> ((y & 1) * 4);
                    for (x = 0; x < 4; ++x)
                        o[x] = (o[x] & 0x00FFFFFFu) | a[(row >> (3 * x)) & 7] << 24;
                }
            }
        }
}

int openrac_texture_cut_out(const uint32_t *px, int count) {
    int i, some = 0, part = 0;
    for (i = 0; i < count; ++i) {
        const uint32_t a = px[i] >> 24;
        some += a < 32;
        part += a >= 32 && a < 224;
    }
    return some > count / 64 && part < count / 6;
}

void openrac_texture_halve(uint32_t *px, int w, int h, int cut) {
    uint32_t *out = px;
    int x, y;
    for (y = 0; y < h; y += 2) {
        const uint32_t *p = px + (size_t)y * w, *q = p + w;
        for (x = 0; x < w; x += 2, p += 2, q += 2) {
            const uint32_t t[4] = {p[0], p[1], q[0], q[1]};
            if ((t[0] & t[1] & t[2] & t[3]) >= 0xFF000000u) {
                const uint32_t rb = (t[0] & 0xFF00FFu) + (t[1] & 0xFF00FFu) + (t[2] & 0xFF00FFu) + (t[3] & 0xFF00FFu);
                const uint32_t g = (t[0] & 0xFF00u) + (t[1] & 0xFF00u) + (t[2] & 0xFF00u) + (t[3] & 0xFF00u);
                *out++ = 0xFF000000u | (((rb + 0x20002u) >> 2) & 0xFF00FFu) | (((g + 0x200u) >> 2) & 0xFF00u);
            } else {
                /* The colours by how much of each shows, or a leaf's edge takes the black behind it. */
                uint32_t sum = 0, c[3] = {0, 0, 0}, a, k;
                for (k = 0; k < 4; ++k)
                    sum += t[k] >> 24;
                for (k = 0; k < 4; ++k) {
                    const uint32_t by = sum ? t[k] >> 24 : 1;
                    c[0] += (t[k] & 255) * by;
                    c[1] += ((t[k] >> 8) & 255) * by;
                    c[2] += ((t[k] >> 16) & 255) * by;
                }
                a = (sum + 2) >> 2;
                /* A thing cut out by its texture keeps its size: half its edge lost each time, the
                 * leaves of a distant tree would thin away. */
                if (cut && a) {
                    a += a / 3;
                    a = a > 255 ? 255 : a;
                }
                sum = sum ? sum : 4;
                *out++ = a << 24 | (c[2] / sum) << 16 | (c[1] / sum) << 8 | c[0] / sum;
            }
        }
    }
}

static unsigned narrow(const int *c) {
    return (unsigned)((c[2] * 31 + 127) / 255) << 11 | (unsigned)((c[1] * 63 + 127) / 255) << 5 | (unsigned)((c[0] * 31 + 127) / 255);
}

static void pack_colours(const uint32_t *t, uint8_t *o) {
    int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0}, mean[3] = {0, 0, 0}, k, i, n = 0, rg = 0, bg = 0;
    unsigned c0, c1;
    uint32_t bits = 0;
    for (i = 0; i < 16; ++i) {
        if (t[i] >> 24 < 8)
            continue; /* not seen */
        ++n;
        for (k = 0; k < 3; ++k) {
            const int v = (int)((t[i] >> (8 * k)) & 255);
            lo[k] = v < lo[k] ? v : lo[k];
            hi[k] = v > hi[k] ? v : hi[k];
            mean[k] += v;
        }
    }
    if (n) {
        for (k = 0; k < 3; ++k)
            mean[k] /= n;
        for (i = 0; i < 16; ++i) {
            const int g = (int)((t[i] >> 8) & 255) - mean[1];
            if (t[i] >> 24 < 8)
                continue;
            rg += ((int)((t[i] >> 16) & 255) - mean[2]) * g;
            bg += ((int)(t[i] & 255) - mean[0]) * g;
        }
        /* From the box's corner to the opposite one, the pair of corners the colours lie along. */
        for (k = 0; k < 3; ++k) {
            const int in = (hi[k] - lo[k]) >> 4;
            lo[k] += in;
            hi[k] -= in;
        }
        if (rg < 0) {
            i = lo[2], lo[2] = hi[2], hi[2] = i;
        }
        if (bg < 0) {
            i = lo[0], lo[0] = hi[0], hi[0] = i;
        }
    } else {
        for (k = 0; k < 3; ++k)
            lo[k] = hi[k] = (int)((t[0] >> (8 * k)) & 255);
    }
    c0 = narrow(hi);
    c1 = narrow(lo);
    if (c0 < c1) {
        const unsigned c = c0;
        c0 = c1;
        c1 = c;
    }
    if (c0 != c1) {
        const uint32_t e0 = wide(c0), e1 = wide(c1);
        int d[3], at1 = 0, at0 = 0, span;
        for (k = 0; k < 3; ++k) {
            const int x = (int)((e0 >> (8 * k)) & 255), y = (int)((e1 >> (8 * k)) & 255);
            d[k] = x - y;
            at0 += x * d[k];
            at1 += y * d[k];
        }
        span = at0 - at1; /* above 0 */
        for (i = 0; i < 16; ++i) {
            const int v = (int)(t[i] & 255) * d[0] + (int)((t[i] >> 8) & 255) * d[1] + (int)((t[i] >> 16) & 255) * d[2] - at1;
            const uint32_t index = 6 * v >= 5 * span ? 0 : 2 * v >= span ? 2 : 6 * v >= span ? 3 : 1;
            bits |= index << (2 * i);
        }
    }
    o[0] = (uint8_t)c0;
    o[1] = (uint8_t)(c0 >> 8);
    o[2] = (uint8_t)c1;
    o[3] = (uint8_t)(c1 >> 8);
    for (i = 0; i < 4; ++i)
        o[4 + i] = (uint8_t)(bits >> (8 * i));
}

static void pack_alpha(const uint32_t *t, uint8_t *o) {
    uint32_t lo = 255, hi = 0, row, i;
    static const uint8_t index[8] = {1, 7, 6, 5, 4, 3, 2, 0}; /* by sevenths of the way up */
    for (i = 0; i < 16; ++i) {
        const uint32_t a = t[i] >> 24;
        lo = a < lo ? a : lo;
        hi = a > hi ? a : hi;
    }
    o[0] = (uint8_t)hi;
    o[1] = (uint8_t)lo;
    for (row = 0; row < 2; ++row) {
        uint32_t bits = 0;
        if (hi > lo)
            for (i = 0; i < 8; ++i)
                bits |= (uint32_t)index[(((t[row * 8 + i] >> 24) - lo) * 14 / (hi - lo) + 1) / 2] << (3 * i);
        o[2 + row * 3] = (uint8_t)bits;
        o[3 + row * 3] = (uint8_t)(bits >> 8);
        o[4 + row * 3] = (uint8_t)(bits >> 16);
    }
}

void openrac_texture_pack(const uint32_t *px, int dxt5, int w, int h, void *to) {
    uint8_t *o = (uint8_t *)to;
    int bx, by, y;
    for (by = 0; by < h; by += 4)
        for (bx = 0; bx < w; bx += 4) {
            uint32_t t[16];
            for (y = 0; y < 4; ++y) {
                const uint32_t *p = px + (size_t)(by + y) * w + bx;
                t[y * 4] = p[0];
                t[y * 4 + 1] = p[1];
                t[y * 4 + 2] = p[2];
                t[y * 4 + 3] = p[3];
            }
            if (dxt5) {
                pack_alpha(t, o);
                o += 8;
            }
            pack_colours(t, o);
            o += 8;
        }
}
