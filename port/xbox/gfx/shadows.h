// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The characters' shadows (docs/engine/systems/SHADOWS.md), read for the Xbox's picture.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "openrac/xbox_gs.h"
#include "xbox/gfx/world.h"

namespace openrac::gsview {

// The frame's shadows, one moby at a time, into `world`: none yet. `directions`: the game's four, their
// address.
void begin_shadows(
    const std::uint8_t* ram, std::size_t ram_size, std::uint32_t directions, const Camera& cam, openrac_gs_world& world
);
// The shadow of `m`, if it casts one this frame: its direction, the slab of ground it falls in and the
// capsules on its joints. `pose`: its `joints` poses, 16 floats each, or null for them to be worked out.
void add_shadow(const MobyDraw& m, const float* pose, int joints);

}  // namespace openrac::gsview
