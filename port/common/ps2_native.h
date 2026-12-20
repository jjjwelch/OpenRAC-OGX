// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// ps2_float.h's arithmetic on the host's own floats, for the Xbox's 733 MHz processor: the same
// results to within a unit in the last place (denormals flushed to 0 and the largest exponent
// read as +-FLT_MAX as the VU does, an overflow saturated to +-kMax), at a fraction of the exact
// model's cost. A file that wants it uses openrac::ps2n's functions in place of openrac::ps2's;
// what ps2n does not define falls through to the exact model.

#pragma once

#include <bit>
#include <cmath>

#include "common/ps2_float.h"

#if defined(OPENRAC_XBOX)
namespace openrac::ps2n {
using namespace openrac::ps2;

namespace native {
inline f32 in(u32 x) {
    const u32 e = x & 0x7f80'0000u;
    if (e == 0) {
        return 0.0f;
    }
    if (e == 0x7f80'0000u) {
        return (x & kSign) != 0 ? -3.4028235e38f : 3.4028235e38f;
    }
    return std::bit_cast<f32>(x);
}

inline u32 out(f32 f) {
    u32 x = std::bit_cast<u32>(f);
    const u32 e = x & 0x7f80'0000u;
    if (e == 0) {
        return x & kSign;
    }
    if (e == 0x7f80'0000u) {
        return (x & kSign) | kMax;
    }
    return x;
}
}  // namespace native

inline u32 mul(u32 a, u32 b) {
    return native::out(native::in(a) * native::in(b));
}

inline u32 add(u32 a, u32 b) {
    return native::out(native::in(a) + native::in(b));
}

inline u32 sub(u32 a, u32 b) {
    return native::out(native::in(a) - native::in(b));
}

inline u32 div(u32 a, u32 b) {
    const f32 d = native::in(b);
    if (d == 0.0f) {
        return ((a ^ b) & kSign) | kMax;
    }
    return native::out(native::in(a) / d);
}

inline u32 sqrt(u32 x) {
    return native::out(std::sqrt(std::fabs(native::in(x))));
}

inline u32 rsqrt(u32 a, u32 b) {
    return div(a, sqrt(b));
}

inline u32 dot3(const V4& a, const V4& b) {
    return add(add(mul(a[0], b[0]), mul(a[1], b[1])), mul(a[2], b[2]));
}

inline V4 scale(const V4& a, u32 s) {
    return {mul(a[0], s), mul(a[1], s), mul(a[2], s), mul(a[3], s)};
}

inline V4 add(const V4& a, const V4& b) {
    return {add(a[0], b[0]), add(a[1], b[1]), add(a[2], b[2]), add(a[3], b[3])};
}
}  // namespace openrac::ps2n
#endif
