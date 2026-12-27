// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// shadows.h. The game works out where each shadow falls; the capsules are placed on the joints here, with
// the quick pose, and made into volumes on the drawing thread (openrac_xbox_shadow_volume).

#include "xbox/gfx/shadows.h"

#include <algorithm>
#include <cmath>
#include <span>

#include "assets/geometry/moby_shadow.h"
#include "renderer/effects/shadow_volume.h"
#include "scene/moby_pose_quick.h"
#include "scene/moby_shadow.h"

namespace openrac::gsview {
namespace {

constexpr int kJoints = 112;

std::uint32_t word(const std::uint8_t* ram, std::uint32_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, ram + at, 4);
    return v & 0x01FFFFFFu;
}

// A class's block, read once: the drawing asks for the same few classes every frame.
struct Block {
    std::uint32_t at = 0, size = 0;
    std::uint32_t mark = 0;  // its first bytes: another level's class at the same place is another
    std::vector<assets::rac1::ShadowPrimitive> parts;
};

const Block* block_of(const std::uint8_t* ram, std::size_t ram_size, std::uint32_t cls) {
    static Block kept[16];
    static unsigned next = 0;
    const std::uint32_t size = ram[cls + 0xF] * 16u, skeleton = word(ram, cls + 0x14);
    if (size == 0 || skeleton < size || skeleton > ram_size) {
        return nullptr;
    }
    const std::uint32_t at = skeleton - size;
    std::uint32_t mark = 0;
    for (std::uint32_t i = 0; i < size; i += 4) {
        std::uint32_t w = 0;
        std::memcpy(&w, ram + at + i, 4);
        mark = (mark ^ w) * 16777619u;
    }
    for (const Block& b : kept) {
        if (b.at == at && b.size == size && b.mark == mark) {
            return &b;
        }
    }
    Block& b = kept[next++ % 16];
    b.at = at;
    b.size = size;
    b.mark = mark;
    b.parts.clear();
    try {
        b.parts = assets::rac1::parse_shadow_block(
            assets::ByteView(std::span<const std::uint8_t>(ram, ram_size)).sub(at, size)
        ).primitives;
    } catch (const assets::AssetError&) {
        // Not a block (a class still being read): nothing to cast.
    }
    return &b;
}

// An end of a capsule: `p` (x, y, z, radius) on joint `j`, drawn towards the moby's middle by `size`.
bool place(const float* pose, int joints, int j, const std::array<float, 4>& p, const float* m, float size, float out[4]) {
    if (j < 0 || j >= joints) {
        return false;
    }
    const float* r = pose + 16 * j;
    float local[3], most = 0.0f;
    for (int k = 0; k < 3; ++k) {
        local[k] = (r[k] * p[0] + r[4 + k] * p[1] + r[8 + k] * p[2] + r[12 + k]) * (size / 1024.0f);
    }
    for (int k = 0; k < 3; ++k) {
        out[k] = m[k] * local[0] + m[4 + k] * local[1] + m[8 + k] * local[2] + m[12 + k];
    }
    for (int a = 0; a < 3; ++a) {
        const float* axis = r + 4 * a;
        float len = 0.0f;
        for (int k = 0; k < 3; ++k) {
            const float w = m[k] * axis[0] + m[4 + k] * axis[1] + m[8 + k] * axis[2];
            len += w * w;
        }
        most = std::max(most, len);
    }
    out[3] = p[3] * std::sqrt(most) * (size / 1024.0f);
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]) && std::isfinite(out[3]);
}

}  // namespace

void read_shadows(
    const std::uint8_t* ram, std::size_t ram_size, std::uint32_t directions, const std::vector<MobyDraw>& mobys,
    const Camera& cam, openrac_gs_world& world
) {
    const std::span<const std::uint8_t> span(ram, ram_size);
    renderer::Mat4 view{};  // the depth alone is asked of it, less than 0 ahead
    float eye = 0.0f;

    world.shadow_count = world.capsule_count = 0;
    for (std::size_t k = 0; k < 3; ++k) {
        view[4 * k + 2] = -cam.forward[k];
        eye += cam.forward[k] * cam.eye[k];
    }
    view[14] = eye;
    view[15] = 1.0f;

    for (const MobyDraw& m : mobys) {
        if (world.shadow_count == OPENRAC_GS_SHADOWS) {
            break;
        }
        const std::uint32_t cls = word(ram, m.address + 0x24);
        if (cls == 0 || cls + 0x48 > ram_size || ram[cls + 0xF] == 0) {
            continue;
        }
        const auto state = scene::moby_shadow_state(span, m.address, directions, view);
        if (!state.enabled) {
            continue;
        }
        const Block* block = block_of(ram, ram_size, cls);
        if (block == nullptr || block->parts.empty()) {
            continue;
        }
        static float pose[kJoints * 16];
        const int joints = scene::quick_moby_pose(ram, ram_size, m.address, false, pose, kJoints);
        if (joints <= 0) {
            continue;
        }
        openrac_gs_shadow& s = world.shadows[world.shadow_count];
        s.first = world.capsule_count;
        for (const auto& part : block->parts) {
            if (world.capsule_count == OPENRAC_GS_CAPSULES) {
                break;
            }
            openrac_gs_capsule& c = world.capsules[world.capsule_count];
            if (const auto* sphere = std::get_if<assets::rac1::ShadowSphere>(&part)) {
                if (!place(pose, joints, sphere->joint, sphere->centre, m.matrix, state.scale, c.a)) {
                    continue;
                }
                std::memcpy(c.b, c.a, sizeof c.b);
                c.segments[0] = c.segments[1] = sphere->segments;
            } else {
                const auto& capsule = std::get<assets::rac1::ShadowCapsule>(part);
                if (!place(pose, joints, capsule.joints[0], capsule.a, m.matrix, state.scale, c.a)
                    || !place(pose, joints, capsule.joints[1], capsule.b, m.matrix, state.scale, c.b)) {
                    continue;
                }
                c.segments[0] = capsule.segments[0];
                c.segments[1] = capsule.segments[1];
            }
            ++world.capsule_count;
        }
        s.count = world.capsule_count - s.first;
        if (s.count == 0) {
            continue;
        }
        for (std::size_t k = 0; k < 3; ++k) {
            s.direction[k] = state.extrusion[k];
        }
        s.low = state.heights[0];
        s.high = state.heights[1];
        ++world.shadow_count;
    }
}

}  // namespace openrac::gsview

// One shadow's closed volumes as triangles, 3 floats a corner; how many corners (0: none, or no memory).
// The corners stay until the next call; one thread's (the drawing's).
extern "C" std::uint32_t openrac_xbox_shadow_volume(const openrac_gs_world* w, const openrac_gs_shadow* s, const float** corners) {
    using namespace openrac;
    static std::vector<renderer::Vec3> made;
    static std::vector<renderer::ShadowCapsule> capsules;

    capsules.clear();
    for (std::uint32_t i = s->first; i < s->first + s->count && i < OPENRAC_GS_CAPSULES; ++i) {
        const openrac_gs_capsule& c = w->capsules[i];
        capsules.push_back({{c.a[0], c.a[1], c.a[2]}, {c.b[0], c.b[1], c.b[2]}, c.a[3], c.b[3], c.segments[0], c.segments[1]});
    }
    made = renderer::shadow_volumes(capsules, {s->direction[0], s->direction[1], s->direction[2]}, std::array<float, 2>{s->low, s->high});
    *corners = made.empty() ? nullptr : made.front().data();
    return static_cast<std::uint32_t>(made.size());
}
