/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The particles' updates, and two walks through the game's tables, as the Pentium III likes them: the
 * rain of Batalia and Oltanis is a thousand drops a tick, a sixth of the game thread there (boot144).
 * The same operations in the same order as the game's own C, so the same results to the bit.
 * build_xbox.py names the translated ones <symbol>__game.
 */
#include <string.h>
#include <xmmintrin.h>

#include "openrac/guest.h"
#include "rac1.h"

void func_L00_002688A8(gaddr particle); /* KillPart */
float func_L00_002644E0(gaddr place);   /* the height of the ground there, from the level's map */
unsigned long long func_001FA8A8__game(unsigned from, unsigned to, float t);
void func_L00_002EAF50__game(int a);
void func_L00_002EA3F0(int a);
void func_L00_002E9E60(gaddr a, gaddr x, gaddr y);
void func_L00_002EA068(int a, float x, float y);
void func_L00_002E91D0(int a);
void func_L00_002EABD0(int a);
void func_L00_002E9828(int a);
void func_L00_002EA4C0(int a);
/* Where the levels have what the retail game left of its profiler: a function that does nothing. */
extern const uint32_t openrac_places_6cac78d6e925541e[];

/* UpdateParts: each live particle's own update, by its type. Their records come into the cache a few
 * ahead (64 bytes each, 128 KB in all, and nothing else keeps them there). */
void func_00218A80(void) {
    gaddr next = GREF(gaddr, OPENRAC_DATA(0x001601ACu));
    gaddr end = next + (gaddr)((GREF(int, OPENRAC_DATA(0x001601B4u)) + 1) * 64);

    GREF(gaddr, OPENRAC_DATA(0x001601D4u)) = end;
    while (next != end) {
        const gaddr particle = next;
        const signed char* p = (const signed char*)G(particle);

        next += 64;
        __builtin_prefetch(p + 4 * 64);
        __builtin_prefetch(p + 4 * 64 + 32);
        if (p[1] < 0) {
            continue;
        }
        GREF(gaddr, OPENRAC_DATA(0x001601D0u)) = next;
        /* (A second word of nothing: some take a register's 64 bits.) */
        GFN(void (*)(gaddr, uint32_t), GREF(gaddr, OPENRAC_DATA(0x001CE100u) + (gaddr)(p[0] * 4)))(particle, 0);
        next = GREF(gaddr, OPENRAC_DATA(0x001601D0u));
        end = GREF(gaddr, OPENRAC_DATA(0x001601D4u));
    }
}

/* Two colours mixed, byte by byte: from * (1 - t) + to * t, cut to a whole number. */
unsigned long long func_001FA8A8(unsigned from, unsigned to, float t) {
    /* A byte as a float. */
    static float whole[256];
    float a[4], b[4], sum[4];
    unsigned mixed = 0;

    if (!(t > -1.0e6f && t < 1.0e6f)) {
        return func_001FA8A8__game(from, to, t);
    }
    if (whole[1] == 0.0f) {
        for (int i = 0; i < 256; ++i) {
            whole[i] = (float)i;
        }
    }
    for (int i = 0; i < 4; ++i) {
        a[i] = whole[(from >> (8 * i)) & 0xFF];
        b[i] = whole[(to >> (8 * i)) & 0xFF];
    }
    _mm_storeu_ps(
        sum, _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(a), _mm_set1_ps(1.0f - t)), _mm_mul_ps(_mm_loadu_ps(b), _mm_set1_ps(t)))
    );
    for (int i = 0; i < 4; ++i) {
        mixed |= ((unsigned)_mm_cvttss_si32(_mm_load_ss(sum + i)) & 0xFF) << (8 * i);
    }
    return mixed;
}

/* A falling drop: +0x0A 2 for one with no ground to look for, its place at +0x10, where the ground is
 * looked for at +0x20, its speed at +0x30 and with it, fourth, the height it ends at. */
void func_L00_00269BE8(gaddr particle) {
    float* pos = (float*)G(particle + 0x10);
    float* probe = pos + 4;
    float* vel = pos + 8;
    const float* wind = (const float*)G(OPENRAC_LDATA(0, 0x00160310u));
    float ground = vel[3];

    if (pos[2] < ground || pos[0] < 0.0f || pos[1] < 0.0f || 512.0f < pos[0] || 512.0f < pos[1]) {
        func_L00_002688A8(particle);
        return;
    }

    const int32_t cell_x = openrac_f2i(probe[0]), cell_y = openrac_f2i(probe[1]);
    const float step[3] = {vel[0] + wind[0], vel[1] + wind[1], vel[2] + wind[2]};

    for (int i = 0; i < 3; ++i) {
        probe[i] = probe[i] + step[i];
    }
    for (int i = 0; i < 3; ++i) {
        pos[i] = pos[i] + step[i];
    }
    if (GREF(int16_t, particle + 0xA) != 2 && (cell_x != openrac_f2i(probe[0]) || cell_y != openrac_f2i(probe[1]))) {
        const float least = GREF(float, OPENRAC_LDATA(0, 0x00160320u));
        const float here = func_L00_002644E0(particle + 0x20);

        ground = here < least ? least : here;
        if (probe[2] < ground) {
            func_L00_002688A8(particle);
            return;
        }
    }
    vel[2] = vel[2] - GREF(float, 0x0015EE70u) * 9.80000019f;
    vel[3] = ground + GREF(float, OPENRAC_LDATA(0, 0x00160318u));
}

/* Each tick, what of kind 5 there is in the level's 64 x 64 cells, to call a function that does nothing:
 * left out where that is the function. */
void func_L00_002EAF50(int a) {
    const gaddr called =
        openrac_folded_call(openrac_places_6cac78d6e925541e, 882, OPENRAC_LCODE(0, 0x002EAF50u), 272u, 0);

    /* (The level's own code there: "jr ra; nop". The function found for it can be the port's stand-in for
     * any such, so it is no help to compare that.) */
    if (called != 0 && GREF(uint32_t, called) == 0x03E00008u && GREF(uint32_t, called + 4) == 0) {
        return;
    }

    const gaddr table = GREF(gaddr, OPENRAC_LDATA(0, 0x0015F080u));
    const gaddr* cells = (const gaddr*)G(table);

    for (int i = 0; i < 4096; ++i) {
        if ((i & 7) == 0) {
            __builtin_prefetch(cells + i + 24);
        }
        if (cells[i] == 0) {
            continue;
        }
        const gaddr e = cells[i] + table;
        const int count = GREF(int, e);

        for (int k = 0; k < count; ++k) {
            if (GREF(int, e + 16 + (gaddr)k * 48 + 16) == 5) {
                func_L00_002EAF50__game(a);
                return;
            }
        }
    }
}

/* The follow camera's tick, as the game has it: here for the first call, which its own file makes to the
 * walk above under the name the build gives that one. */
void func_L00_002EB060(int a) {
    GFRAME(frame, 16);

    func_L00_002EAF50(a);
    func_L00_002EA3F0(a);
    func_L00_002E9E60((gaddr)a, frame, frame + 4);
    func_L00_002EA068(a, GREF(float, frame), GREF(float, frame + 4));
    func_L00_002E91D0(a);
    func_L00_002EABD0(a);
    func_L00_002E9828(a);
    func_L00_002EA4C0(a);
}

/* How many mobys are gone and their time up: those of state 0xFE and 0xFF whose tick (+0x38) has come, and
 * from the list's end (0xFF, counted) on, all. Records of 0x100 bytes, of which it reads two words. */
void func_L00_0024F7E0(void) {
    const gaddr first = GREF(gaddr, OPENRAC_LDATA(0, 0x0016009Cu)), end = GREF(gaddr, OPENRAC_LDATA(0, 0x001600A0u));
    const uint64_t now = GREF(uint32_t, OPENRAC_LDATA(0, 0x0015F6B0u));
    int count = 0, past = 0;

    for (gaddr p = first; p < end; p += 0x100) {
        const uint8_t* m = (const uint8_t*)G(p);

        __builtin_prefetch(m + 4 * 0x100 + 0x20);
        if ((m[0x20] >= 254 && now >= GREF(uint64_t, p + 0x38)) || past) {
            ++count;
            if (m[0x20] == 255) {
                past = 1;
            }
        }
    }
    GREF(int32_t, OPENRAC_LDATA(0, 0x0016007Cu)) = count;
}
