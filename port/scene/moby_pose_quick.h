// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Ratchet & Clank's usual moby pose, worked out straight from the game's memory: the same steps as
// moby_pose.cpp and assets/geometry/moby_animation.cpp in plain floats, with nothing allocated. For the
// Xbox, whose processor took hundreds of microseconds a moby over those (they read each key into
// vectors of its own and keep the console's arithmetic to the bit).

#pragma once

#include <cstddef>
#include <cstdint>

namespace openrac::scene {

// Writes the joints of the moby at `moby` to `out`, 16 floats each (four rows; at most `room` joints):
// its palette (each pose times its inverse bind matrix) when `bind`, else the poses alone. Returns
// their count; -1 for what is not the usual case
// (data the full evaluator must judge), `out` then unfinished. `alone`, when asked for: the poses alone
// with a palette, 16 floats a joint, until the next call. `wanted`, a byte a joint: only those not 0 are
// worked out (and what they hang from), the rest of `out` left as it was.
int quick_moby_pose(
    const std::uint8_t* ram, std::size_t size, std::uint32_t moby, bool bind, float* out, int room,
    const float** alone = nullptr, const std::uint8_t* wanted = nullptr
);

}  // namespace openrac::scene
