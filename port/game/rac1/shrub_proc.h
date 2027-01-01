// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// ShrubProc's choice of what to draw of each shrub (NTSC-U boot 0x228BE8; each level program has
// the same code at other addresses), replayed from the game's memory: which instances it culls,
// the alpha it draws each mesh at, and the billboards it draws in place of the far ones, with the
// sprites' corners. Nothing here draws.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "game/common/profile.h"
#include "game/rac1/game_state.h"

namespace openrac::game::rac1 {

// The class pointer table ShrubProc walks (the decomp's shrub_class_table) in the program
// loaded: `level` 0..18, or the boot program's for any other.
std::uint32_t shrub_class_table(bool ntsc, int level);

// ShrubProc for the frame: one entry per shrub instance, in the game's instance order (the
// loader's, the export's), seen from the camera in `a`'s blocks. Empty when the shrub globals or
// `class_table` are not usable.
std::vector<host::ShrubDraw> shrub_proc(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table
);

// What the game has hidden of the level's shrubs (for the logs): the classes whose mode bit 0
// leaves them out and the instances they hold, and the instances of the other classes whose
// draw distance is 0. All zero when the shrub globals or `class_table` are not usable.
struct ShrubHiding {
    int classes = 0;          // classes left out by mode bit 0
    int class_instances = 0;  // the instances in those classes
    int no_distance = 0;      // instances of drawn classes with a draw distance of 0
};
ShrubHiding shrub_hiding(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table
);

// Which shrubs the game hides outright, by the same two switches as ShrubProc and without its
// view tests (a fraction of its cost): `out` gets one byte per shrub instance in the game's order,
// 1 for one in a class whose mode bit 0 is set or whose draw distance is 0. Empty when the shrub
// globals or `class_table` are not usable.
void shrub_hidden_flags(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table,
    std::vector<std::uint8_t>& out
);

// What stays the same of each shrub through a level, for a renderer that works ShrubProc's fades
// out itself (the Xbox's, xbox/platform/world_d3d.c): its draw distance as ShrubProc takes it
// (min with the cap; 0 hidden), its class's billboard fade distance F (trunc & 0xFF; 0 the
// billboard alone) and whether the class has a billboard, and the billboard's place and size in
// game units (billboard_matrix's: the sprite's foot, its width and height and its foot's height
// above the instance's origin).
struct ShrubStatic {
    float draw_distance = 0.0f;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float width = 0.0f, height = 0.0f, offset = 0.0f;
    std::uint8_t fade = 0;
    std::uint8_t billboard = 0;
};

// One entry per shrub instance, in the game's order; empty when the shrub globals or
// `class_table` are not usable.
void shrub_statics(
    std::span<const std::uint8_t> ram, const GameAddresses& a, std::uint32_t class_table,
    std::vector<ShrubStatic>& out
);

// The trees and shrubs the wind moves: TieProc and ShrubProc lean those of a class whose mode bits 1 and
// 2 are not both clear, each frame (assets/geometry/shrub.h's wind_sway, by the frame counter, a phase of
// the instance's own and its distance from the eye). What stays the same of each through a level: its
// number in the game's order, its phase and sway mode, and whether it is a tie.
struct SwayInstance {
    std::uint32_t index = 0;
    std::uint32_t phase = 0;
    std::uint8_t mode = 0;
    std::uint8_t tie = 0;
};

// Every one of the program's (PAL's addresses only): `level` 0..18, or the boot program's for any other.
// Empty when none sways or the globals are not usable.
void sway_instances(
    std::span<const std::uint8_t> ram, const GameAddresses& a, int level, std::vector<SwayInstance>& out
);

// The frame counter the wind goes by, in PAL's program for `level`.
std::uint32_t sway_frame_counter(int level);

}  // namespace openrac::game::rac1
