// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// gs_view's software rasteriser, for checking frames off the console (gs_soft.cpp).

#pragma once

#include <cstdint>
#include <vector>

#include "xbox/gfx/gs_view.h"

namespace openrac::gsview {

// Draws `f` (its textures from `t`) into `rgb`: f.width x f.height, R in the low byte.
// With `under` (the world, drawn first), the frame's draws before its world marker (the clear) are
// left out and the rest go over it.
void render_soft(const Frame& f, const Translator& t, std::vector<std::uint32_t>& rgb,
                 const std::vector<std::uint32_t>* under = nullptr);

// Writes `rgb` as a binary PPM. False when the file cannot be written.
bool write_ppm(const char* path, const std::vector<std::uint32_t>& rgb, int w, int h);

}  // namespace openrac::gsview
