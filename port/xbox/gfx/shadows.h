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

// Puts into `world` the shadow of each of `mobys` that casts one this frame: its direction, the slab of
// ground it falls in and the capsules on its joints. `directions`: the game's four, its address.
void read_shadows(
    const std::uint8_t* ram, std::size_t ram_size, std::uint32_t directions, const std::vector<MobyDraw>& mobys,
    const Camera& cam, openrac_gs_world& world
);

}  // namespace openrac::gsview
