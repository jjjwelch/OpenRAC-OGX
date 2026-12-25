/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The game's blend of two pictures given as palette indices (func_L02_00250C78: an animated
 * texture faded from one of its pictures to the next, 4096 pixels at a time; VU0 code on the
 * console), four channels at once: 3.7% of the game thread's time on Novalis and Kerwan as the
 * translated C had it, a channel at a time. The same bytes. build_xbox.py names the translated one
 * func_L02_00250C78__game, for a weight outside 0..1.
 */
#include <xmmintrin.h>

#include "openrac/guest.h"
#include "rac1.h"

void func_L02_00250C78__game(gaddr dst, gaddr idx_a, gaddr pal, gaddr idx_b, gaddr unused, int size, float t);

void func_L02_00250C78(gaddr dst, gaddr idx_a, gaddr pal, gaddr idx_b, gaddr unused, int size, float t) {
    static __attribute__((aligned(16))) float a_part[256][4], b_part[256][4];
    const int count = (size >> 2) * 4;

    if (!(t >= 0.0f && t <= 1.0f) || (count & 1) != 0) {
        func_L02_00250C78__game(dst, idx_a, pal, idx_b, unused, size, t);
        return;
    }

    const uint8_t* colours = (const uint8_t*)G(pal);
    const uint8_t* a = (const uint8_t*)G(idx_a);
    const uint8_t* b = (const uint8_t*)G(idx_b);
    uint8_t* out = (uint8_t*)G(dst);
    const __m128 whole = _mm_set1_ps(1.0f - t), part = _mm_set1_ps(t);

    for (int i = 0; i < 256; ++i) {
        const __m128 colour = _mm_set_ps(colours[4 * i + 3], colours[4 * i + 2], colours[4 * i + 1], colours[4 * i]);
        _mm_store_ps(a_part[i], _mm_mul_ps(colour, whole));
        _mm_store_ps(b_part[i], _mm_mul_ps(colour, part));
    }

    /* Two pixels a turn. Each sum is in 0..255, so the packs' saturation changes nothing. */
    for (int k = 0; k < count; k += 2) {
        const __m128 one = _mm_add_ps(_mm_load_ps(a_part[a[k]]), _mm_load_ps(b_part[b[k]]));
        const __m128 two = _mm_add_ps(_mm_load_ps(a_part[a[k + 1]]), _mm_load_ps(b_part[b[k + 1]]));
        /* The compiler's own MMX needs the Pentium 4's SSE2: written out. */
        __asm__ __volatile__(
            "cvttps2pi %1, %%mm0\n\t"
            "movhlps %1, %%xmm7\n\t"
            "cvttps2pi %%xmm7, %%mm1\n\t"
            "packssdw %%mm1, %%mm0\n\t"
            "cvttps2pi %2, %%mm2\n\t"
            "movhlps %2, %%xmm7\n\t"
            "cvttps2pi %%xmm7, %%mm3\n\t"
            "packssdw %%mm3, %%mm2\n\t"
            "packuswb %%mm2, %%mm0\n\t"
            "movq %%mm0, %0"
            : "=m"(*(uint64_t*)(out + 4 * k))
            : "x"(one), "x"(two)
            : "xmm7", "mm0", "mm1", "mm2", "mm3"
        );
    }
    __asm__ __volatile__("emms");
}
