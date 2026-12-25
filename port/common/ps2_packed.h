// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// ps2_native.h's arithmetic on four lanes at once, for the Xbox's Pentium III (SSE, no SSE2): the
// same results as its functions one lane at a time, for ordinary numbers. The game thread's SSE
// already flushes tiny results to 0; an operand or a result past the largest float shows in the
// answer as an infinity or a NaN, whatever is added after, so one look at the answer (ordinary())
// tells whether the steps have to be done again one by one, with the VU's rules for those.
// A 0's sign alone may differ. No operand may be an integer read as a float (a denormal).

#pragma once

#if defined(OPENRAC_XBOX)
#include <xmmintrin.h>

#include "common/ps2_float.h"

namespace openrac::ps2p {
using ps2::V4;

inline __m128 load(const V4& v) {
    return _mm_loadu_ps(reinterpret_cast<const float*>(v.data()));
}

inline void store(V4& to, __m128 v) {
    _mm_storeu_ps(reinterpret_cast<float*>(to.data()), v);
}

// The same number in every lane.
inline __m128 all(ps2::u32 bits) {
    return _mm_set1_ps(ps2::to_float(bits));
}

// All of a lane's bits set (x, y and z), and none of the fourth's.
inline __m128 xyz_mask() {
    alignas(16) static const ps2::u32 mask[4] = {~0u, ~0u, ~0u, 0};
    return _mm_load_ps(reinterpret_cast<const float*>(mask));
}

// |v| <= the largest float, lane by lane (false for a NaN).
inline __m128 within(__m128 v) {
    alignas(16) static const ps2::u32 magnitude[4] = {ps2::kMax, ps2::kMax, ps2::kMax, ps2::kMax};
    alignas(16) static const ps2::u32 largest[4] = {0x7f7f'ffff, 0x7f7f'ffff, 0x7f7f'ffff, 0x7f7f'ffff};
    return _mm_cmple_ps(_mm_and_ps(v, _mm_load_ps(reinterpret_cast<const float*>(magnitude))),
                        _mm_load_ps(reinterpret_cast<const float*>(largest)));
}

inline bool ordinary(__m128 v) {
    return _mm_movemask_ps(within(v)) == 0xF;
}

// m0 * v.x + m1 * v.y + m2 * v.z.
inline __m128 mat3(__m128 m0, __m128 m1, __m128 m2, __m128 v) {
    const __m128 x = _mm_mul_ps(m0, _mm_shuffle_ps(v, v, 0x00));
    const __m128 y = _mm_mul_ps(m1, _mm_shuffle_ps(v, v, 0x55));
    const __m128 z = _mm_mul_ps(m2, _mm_shuffle_ps(v, v, 0xAA));
    return _mm_add_ps(_mm_add_ps(x, y), z);
}
}  // namespace openrac::ps2p
#endif
