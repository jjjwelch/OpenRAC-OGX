/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The game's most called vector routines (game/math/fastfunc.c) four numbers at a time: on the console
 * they are vector unit programs, and their C (rac1-pal/hand/game_fastfunc.c, the decompilation's
 * nonmatching/game) works a lane at a time through the game's own stack, a tenth of the game thread in
 * Kerwan (boot141). The same operations in the same order, so the same results to the bit.
 * build_xbox.py names the translated ones <symbol>__game.
 */
#include <string.h>
#include <xmmintrin.h>

#include "openrac/guest.h"
#include "rac1.h"

static inline uint32_t bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static inline __m128 all(float f) {
    return _mm_set1_ps(f);
}

/* An exponent of 0 makes a product zero whatever the other factor is (game_fastfunc.c, vu_times). */
static float times(float a, float b) {
    if ((bits(a) & 0x7F800000u) == 0 || (bits(b) & 0x7F800000u) == 0) {
        const uint32_t u = (bits(a) ^ bits(b)) & 0x80000000u;
        float f;
        memcpy(&f, &u, 4);
        return f;
    }
    return a * b;
}

/* m0..m3: a matrix's columns; its product with v by lanes, for the numbers the chip has none like. */
static void by_lanes(float* out, const float* v, const float* m, const float* last) {
    float r[4];

    for (int i = 0; i < 4; ++i) {
        float sum = times(m[i], v[0]);
        sum = sum + times(m[4 + i], v[1]);
        sum = sum + times(m[8 + i], v[2]);
        r[i] = sum + times(last[i], v[3]);
    }
    memcpy(out, r, sizeof r);
}

static inline __m128 three(__m128 v, const float* m) {
    const __m128 x = _mm_mul_ps(_mm_loadu_ps(m), _mm_shuffle_ps(v, v, 0x00));
    const __m128 y = _mm_mul_ps(_mm_loadu_ps(m + 4), _mm_shuffle_ps(v, v, 0x55));
    const __m128 z = _mm_mul_ps(_mm_loadu_ps(m + 8), _mm_shuffle_ps(v, v, 0xAA));
    return _mm_add_ps(_mm_add_ps(x, y), z);
}

/* out = m * v, all four columns and fields. */
void func_001F9EE8(gaddr out, gaddr v_, gaddr m_) {
    const float* v = (const float*)G(v_);
    const float* m = (const float*)G(m_);
    float* o = (float*)G(out);
    const __m128 a = _mm_loadu_ps(v);
    const __m128 r = _mm_add_ps(three(a, m), _mm_mul_ps(_mm_loadu_ps(m + 12), _mm_shuffle_ps(a, a, 0xFF)));

    /* 0 * infinity or a not-a-number somewhere. */
    if (__builtin_expect(_mm_movemask_ps(_mm_cmpunord_ps(r, r)) != 0, 0)) {
        by_lanes(o, v, m, m + 12);
        return;
    }
    _mm_storeu_ps(o, r);
}

/* out = m's first three columns times v, plus (0, 0, 0, v's fourth). */
void func_001F9EC0(gaddr out, gaddr v_, gaddr m_) {
    static const float last[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float* v = (const float*)G(v_);
    const float* m = (const float*)G(m_);
    float* o = (float*)G(out);
    /* The fourth field: itself in the last lane, a zero of its sign in the others. */
    const uint32_t w = bits(v[3]), sign = w & 0x80000000u;
    const uint32_t f[4] = {sign, sign, sign, (w & 0x7F800000u) != 0 ? w : sign};
    const __m128 r = _mm_add_ps(three(_mm_loadu_ps(v), m), _mm_loadu_ps((const float*)f));

    if (__builtin_expect(_mm_movemask_ps(_mm_cmpunord_ps(r, r)) != 0, 0)) {
        by_lanes(o, v, m, last);
        return;
    }
    _mm_storeu_ps(o, r);
}

/* dst = m * src, column by column; dst may be either. (m is read whole first; a column of src just
 * before its own of dst is written, as there.) */
void func_001FA540(gaddr dst_, gaddr m_, gaddr src_) {
    const float* m = (const float*)G(m_);
    const float* src = (const float*)G(src_);
    float* dst = (float*)G(dst_);
    const __m128 c0 = _mm_loadu_ps(m), c1 = _mm_loadu_ps(m + 4), c2 = _mm_loadu_ps(m + 8), c3 = _mm_loadu_ps(m + 12);

    for (int i = 0; i < 16; i += 4) {
        const __m128 s = _mm_loadu_ps(src + i);
        __m128 a = _mm_mul_ps(c0, _mm_shuffle_ps(s, s, 0x00));
        a = _mm_add_ps(a, _mm_mul_ps(c1, _mm_shuffle_ps(s, s, 0x55)));
        a = _mm_add_ps(a, _mm_mul_ps(c2, _mm_shuffle_ps(s, s, 0xAA)));
        a = _mm_add_ps(a, _mm_mul_ps(c3, _mm_shuffle_ps(s, s, 0xFF)));
        _mm_storeu_ps(dst + i, a);
    }
}

/* x + x^3 k1 + x^5 k2 + x^7 k3 + x^9 k4 */
static inline __m128 series(__m128 x, float k1, float k2, float k3, float k4) {
    const __m128 x2 = _mm_mul_ps(x, x);
    const __m128 x3 = _mm_mul_ps(x, x2), x5 = _mm_mul_ps(x3, x2), x7 = _mm_mul_ps(x5, x2), x9 = _mm_mul_ps(x7, x2);
    __m128 a = _mm_add_ps(x, _mm_mul_ps(x3, all(k1)));
    a = _mm_add_ps(a, _mm_mul_ps(x5, all(k2)));
    a = _mm_add_ps(a, _mm_mul_ps(x7, all(k3)));
    return _mm_add_ps(a, _mm_mul_ps(x9, all(k4)));
}

/* The vector unit's sine of four angles (its microprogram 28259 at 0xD18). */
static inline __m128 sines(__m128 x) {
    const float pi = 0x1.921FB4p+1f; /* 0x40490FDA */
    __m128 t = _mm_min_ps(_mm_sub_ps(all(pi), x), x);

    x = _mm_max_ps(t, _mm_sub_ps(all(-pi), x));
    /* 0xBE2AAAA4, 0x3C08873E, 0xB94FB21D, 0x362E9C14 */
    return series(x, -0x1.555548p-3f, 0x1.110E7Cp-7f, -0x1.9F643Ap-13f, 0x1.5D3828p-19f);
}

/* The rows of the rotation by the angles at `in` (x, y, z). */
static inline void rotation(__m128 r[3], const float* in) {
    const float half = 0x1.921FB4p+0f; /* 0x3FC90FDA */
    const float a[4] = {in[0], in[1], in[2], 0.0f};
    const __m128 angles = _mm_loadu_ps(a);
    float s[4], c[4];

    /* (The console adds each to 0: a -0 becomes 0.) */
    _mm_storeu_ps(s, _mm_add_ps(_mm_setzero_ps(), sines(angles)));
    _mm_storeu_ps(c, _mm_add_ps(_mm_setzero_ps(), sines(_mm_add_ps(angles, all(half)))));

    r[0] = _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f);
    r[1] = _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f);
    r[2] = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);
    if ((bits(a[0]) & 0x7F800000u) != 0) {
        r[1] = _mm_setr_ps(0.0f, c[0], s[0], 0.0f);
        r[2] = _mm_setr_ps(0.0f, 0.0f - s[0], c[0], 0.0f);
    }
    for (int step = 1; step < 3; ++step) {
        __m128 m0, m1, m2;

        if ((bits(a[step]) & 0x7F800000u) == 0) {
            continue;
        }
        if (step == 1) {
            m0 = _mm_setr_ps(c[1], 0.0f, 0.0f - s[1], 0.0f);
            m1 = _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f);
            m2 = _mm_setr_ps(s[1], 0.0f, c[1], 0.0f);
        } else {
            m0 = _mm_setr_ps(c[2], s[2], 0.0f, 0.0f);
            m1 = _mm_setr_ps(0.0f - s[2], c[2], 0.0f, 0.0f);
            m2 = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);
        }
        for (int i = 0; i < 3; ++i) {
            const __m128 v = r[i];
            r[i] = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(m0, _mm_shuffle_ps(v, v, 0x00)), _mm_mul_ps(m1, _mm_shuffle_ps(v, v, 0x55))),
                _mm_mul_ps(m2, _mm_shuffle_ps(v, v, 0xAA))
            );
        }
    }
}

/* Rotation rows from Euler angles: three rows, and with the fourth (0, 0, 0, 1). */
void func_001FA1F8(gaddr out, gaddr in) {
    float* o = (float*)G(out);
    __m128 r[3];

    rotation(r, (const float*)G(in));
    _mm_storeu_ps(o, r[0]);
    _mm_storeu_ps(o + 4, r[1]);
    _mm_storeu_ps(o + 8, r[2]);
}

void func_001FA218(gaddr out, gaddr in) {
    float* o = (float*)G(out);

    func_001FA1F8(out, in);
    _mm_storeu_ps(o + 12, _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f));
}

/* The rotation about z, then y, then x, by columns. */
void func_001FA238(gaddr out, gaddr angles_) {
    const float pi = 3.14159274f, half = 1.57079637f;
    const float* in = (const float*)G(angles_);
    const float a[4] = {in[0], in[1], in[2], 0.0f};
    float s[4], c[4];

    for (int k = 0; k < 2; ++k) {
        __m128 x = _mm_loadu_ps(a);

        if (k == 1) {
            x = _mm_add_ps(x, all(half));
        }
        /* Brought into -pi/2..pi/2: pi - x from pi/2 up, -pi - x below -pi/2. */
        const __m128 inside = _mm_cmplt_ps(x, all(half)), under = _mm_cmplt_ps(x, all(-half));
        const __m128 high = _mm_sub_ps(all(pi), x), low = _mm_sub_ps(all(-pi), x);
        x = _mm_or_ps(
            _mm_andnot_ps(inside, high),
            _mm_and_ps(inside, _mm_or_ps(_mm_and_ps(under, low), _mm_andnot_ps(under, x)))
        );
        _mm_storeu_ps(k == 0 ? s : c, series(x, -0.166666567f, 0.0083330255f, -0.000198074136f, 2.60188699e-06f));
    }

    __m128 m[3] = {_mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f), _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f), _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f)};

    for (int k = 2; k >= 0; --k) {
        __m128 A, B, C;

        if (bits(a[k]) == 0) {
            continue;
        }
        if (k == 2) {
            A = _mm_setr_ps(c[2], s[2], 0.0f, 0.0f);
            B = _mm_setr_ps(0.0f - s[2], c[2], 0.0f, 0.0f);
            C = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);
        } else if (k == 1) {
            A = _mm_setr_ps(c[1], 0.0f, 0.0f - s[1], 0.0f);
            B = _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f);
            C = _mm_setr_ps(s[1], 0.0f, c[1], 0.0f);
        } else {
            A = _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f);
            B = _mm_setr_ps(0.0f, c[0], s[0], 0.0f);
            C = _mm_setr_ps(0.0f, 0.0f - s[0], c[0], 0.0f);
        }
        for (int i = 0; i < 3; ++i) {
            const __m128 v = m[i];
            m[i] = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(A, _mm_shuffle_ps(v, v, 0x00)), _mm_mul_ps(B, _mm_shuffle_ps(v, v, 0x55))),
                _mm_mul_ps(C, _mm_shuffle_ps(v, v, 0xAA))
            );
        }
    }

    float* o = (float*)G(out);

    _mm_storeu_ps(o, m[0]);
    _mm_storeu_ps(o + 4, m[1]);
    _mm_storeu_ps(o + 8, m[2]);
    _mm_storeu_ps(o + 12, _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f));
}

/* The place, rows and grid cells of a moby after its update (0x20ED48; the decompilation's
 * nonmatching/game/func_0020ED48.c has it told in full). */
void func_0020ED48(gaddr mp) {
    uint8_t* m = (uint8_t*)G(mp);
    float* f = (float*)m;
    __m128 r[3], cur;

    if ((int8_t)m[0x20] < 0) {
        return;
    }

    const unsigned flags = *(const uint16_t*)(m + 0x34);
    const gaddr cls = *(const gaddr*)(m + 0x24);
    const unsigned seq = m[0x52], prev = m[0x53];

    /* The rows as they are kept, or by the angles. */
    if (flags & 0x100) {
        for (int k = 0; k < 3; ++k) {
            r[k] = _mm_loadu_ps(f + 0x30 + 4 * k);
        }
    } else {
        rotation(r, f + 0x10);
    }

    /* The sequence's extent, on its way from the last sequence's while that changes. */
    if (seq != prev) {
        const gaddr s = seq == 0xFF ? OPENRAC_DATA(0x001B2F80u) + m[0x50] * 16u : GREF(gaddr, cls + 0x48 + seq * 4u);
        const __m128 to = _mm_loadu_ps((const float*)G(s));
        const __m128 from = _mm_loadu_ps((const float*)G(GREF(gaddr, cls + 0x48 + prev * 4u)));
        const __m128 t = all(f[0x15]);
        cur = _mm_sub_ps(_mm_add_ps(_mm_mul_ps(from, t), to), _mm_mul_ps(to, t));
    } else if (seq != m[0x71]) {
        cur = _mm_loadu_ps((const float*)G(GREF(gaddr, cls + 0x48 + seq * 4u)));
        m[0x71] = (uint8_t)seq;
        _mm_storeu_ps(f + 0x3C, cur);
    } else {
        cur = _mm_loadu_ps(f + 0x3C);
    }

    if (flags & 0x8000) {
        /* (The row's fourth stays as it is.) */
        float row[4];
        _mm_storeu_ps(row, r[1]);
        r[1] = _mm_setr_ps(0.0f - row[0], 0.0f - row[1], 0.0f - row[2], row[3]);
    }
    for (int k = 0; k < 3; ++k) {
        _mm_storeu_ps(f + 0x30 + 4 * k, r[k]);
    }

    const __m128 p = _mm_mul_ps(cur, all(f[0xB]));
    __m128 q = _mm_mul_ps(r[0], _mm_shuffle_ps(p, p, 0x00));
    q = _mm_add_ps(q, _mm_mul_ps(r[1], _mm_shuffle_ps(p, p, 0x55)));
    q = _mm_add_ps(q, _mm_mul_ps(r[2], _mm_shuffle_ps(p, p, 0xAA)));
    q = _mm_add_ps(q, _mm_mul_ps(_mm_setr_ps(f[4], f[5], f[6], 0.0f), all(1024.0f)));
    /* q's three and p's fourth. */
    q = _mm_shuffle_ps(q, _mm_shuffle_ps(q, p, _MM_SHUFFLE(3, 3, 2, 2)), _MM_SHUFFLE(2, 0, 1, 0));
    _mm_storeu_ps(f, q);

    ++*(uint16_t*)(m + 0xA8);
    if (*(const int32_t*)(m + 0x94) == 0) {
        return;
    }

    /* The grid cells its extent reaches over, a byte each. */
    const uint32_t x = (uint32_t)openrac_f2i(f[0]), y = (uint32_t)openrac_f2i(f[1]), w = (uint32_t)openrac_f2i(f[3]);
    const uint32_t cells = ((x - w) >> 14 & 0xFF) | ((y - w) >> 14 & 0xFF) << 8 | ((x + w) >> 14 & 0xFF) << 16
                           | ((y + w) >> 14 & 0xFF) << 24;

    if (*(const uint32_t*)(m + 0xA0) == cells || (cells & 0xC0C0) != 0) {
        return;
    }
    func_0020EA70(mp, cells);
}
