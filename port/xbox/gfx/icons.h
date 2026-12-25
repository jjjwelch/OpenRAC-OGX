// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The Xbox's pictures in place of the PlayStation's: the button cells of the game's three fonts,
// and the memory card icon it shows while it saves (a hard disk here; the arrow turning
// over it stays the game's), the controller of the Controls page, and the previews of the
// Controls, Save and Load entries.
// The pictures are the port's own (tools/make_icons.py).

#pragma once

#include <cstdint>
#include <vector>

namespace openrac::gsview {

// Puts the port's pictures into `texels` (w x h, 0xAABBGGRR) when they are one of the textures
// above, known by a hash of what the game had there; any other texture is left as it is.
void put_icons(std::vector<std::uint32_t>& texels, int w, int h);

}  // namespace openrac::gsview
