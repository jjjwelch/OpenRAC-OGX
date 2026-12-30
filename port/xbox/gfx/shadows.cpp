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

// The frame begin_shadows was given.
struct {
    const std::uint8_t* ram;
    std::size_t ram_size;
    std::uint32_t directions;
    renderer::Mat4 view;  // the depth alone is asked of it, less than 0 ahead
    openrac_gs_world* world;
} g_now;

}  // namespace

void begin_shadows(
    const std::uint8_t* ram, std::size_t ram_size, std::uint32_t directions, const Camera& cam, openrac_gs_world& world
) {
    renderer::Mat4 view{};
    float eye = 0.0f;

    world.shadow_count = world.capsule_count = 0;
    for (std::size_t k = 0; k < 3; ++k) {
        view[4 * k + 2] = -cam.forward[k];
        eye += cam.forward[k] * cam.eye[k];
    }
    view[14] = eye;
    view[15] = 1.0f;
    g_now = {ram, ram_size, directions, view, &world};
}

void add_shadow(const MobyDraw& m, const float* pose, int joints) {
    const auto& [ram, ram_size, directions, view, to] = g_now;
    openrac_gs_world& world = *to;
    const std::span<const std::uint8_t> span(ram, ram_size);

    if (world.shadow_count == OPENRAC_GS_SHADOWS) {
        return;
    }
    const std::uint32_t cls = word(ram, m.address + 0x24);
    if (cls == 0 || cls + 0x48 > ram_size || ram[cls + 0xF] == 0) {
        return;
    }
    const auto state = scene::moby_shadow_state(span, m.address, directions, view);
    if (!state.enabled) {
        return;
    }
    const Block* block = block_of(ram, ram_size, cls);
    if (block == nullptr || block->parts.empty()) {
        return;
    }
    if (pose == nullptr) {
        static float made[kJoints * 16];
        joints = scene::quick_moby_pose(ram, ram_size, m.address, false, made, kJoints);
        pose = made;
    }
    if (joints <= 0) {
        return;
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
        return;
    }
    for (std::size_t k = 0; k < 3; ++k) {
        s.direction[k] = state.extrusion[k];
    }
    s.low = state.heights[0];
    s.high = state.heights[1];
    ++world.shadow_count;
}

}  // namespace openrac::gsview

// ---- The volumes ----
//
// renderer/effects/shadow_volume.cpp's, made where they are drawn from: that makes some twenty lists on the
// heap for each capsule and its corners six times over, a tenth of the drawing thread (boot141). The same
// outlines, their surface as one strip.
namespace openrac::gsview {
namespace {

constexpr std::size_t kCorners = 2048, kStrip = 4608;  // of one shadow
constexpr int kMostSegments = 64;

struct P3 {
    float x, y, z;
};
struct P2 {
    float x, y;
};

P3 g_corners[kCorners];
P3 g_strip[kStrip];
std::size_t g_corner_count, g_strip_count;

float dot(const P3& a, const P3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

P3 cross(const P3& a, const P3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

P3 unit(const P3& a) {
    const float l = std::sqrt(dot(a, a));
    return l > 1.0e-12f ? P3{a.x / l, a.y / l, a.z / l} : P3{0, 0, 0};
}

// The corners of a ring of `n` points round a circle: worked out the first time a count is asked for.
const P2* ring(int n) {
    static P2 kept[8][16];
    static P2 large[kMostSegments];
    static int counts[8];
    static unsigned next = 0;
    if (n <= 16) {
        for (int i = 0; i < 8; ++i) {
            if (counts[i] == n) {
                return kept[i];
            }
        }
    }
    const unsigned slot = n <= 16 ? next++ % 8 : 0;
    P2* to = n <= 16 ? kept[slot] : large;
    for (int i = 0; i < n; ++i) {
        const float angle = 6.2831853f * static_cast<float>(i) / static_cast<float>(n);
        to[i] = {std::cos(angle), std::sin(angle)};
    }
    if (n <= 16) {
        counts[slot] = n;
    }
    return to;
}

float turn(const P2& a, const P2& b, const P2& c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

// The convex hull of the `n` points at `p` (which it puts in order), counter-clockwise, into `out`.
int hull(P2* p, int n, P2* out) {
    for (int i = 1; i < n; ++i) {
        const P2 v = p[i];
        int k = i;
        for (; k > 0 && (p[k - 1].x > v.x || (p[k - 1].x == v.x && p[k - 1].y > v.y)); --k) {
            p[k] = p[k - 1];
        }
        p[k] = v;
    }
    int m = 0;
    for (int i = 0; i < n; ++i) {
        if (i > 0 && p[i].x == p[i - 1].x && p[i].y == p[i - 1].y) {
            continue;
        }
        while (m >= 2 && turn(out[m - 2], out[m - 1], p[i]) <= 0) {
            --m;
        }
        out[m++] = p[i];
    }
    const int lower = m;
    for (int i = n - 1; i-- > 0;) {
        if (p[i].x == p[i + 1].x && p[i].y == p[i + 1].y) {
            continue;
        }
        while (m > lower && turn(out[m - 2], out[m - 1], p[i]) <= 0) {
            --m;
        }
        out[m++] = p[i];
    }
    return m - 1;  // (the first point came again at the end)
}

// The strip goes on elsewhere: over triangles of no area, on an even vertex, so that the next ones face
// the way they are written.
void strip_to(const P3& first) {
    if (g_strip_count == 0) {
        return;
    }
    g_strip[g_strip_count] = g_strip[g_strip_count - 1];
    ++g_strip_count;
    g_strip[g_strip_count++] = first;
    if (g_strip_count & 1) {
        g_strip[g_strip_count++] = first;
    }
}

// A closed prism's surface: the outline's `m` corners at `near`, wound backwards, those at `far`, and the
// sides between.
void strip_prism(const P3* near, const P3* far, int m) {
    strip_to(near[0]);
    g_strip[g_strip_count++] = near[0];
    for (int a = 1, b = m - 1; a <= b; ++a, --b) {
        g_strip[g_strip_count++] = near[b];
        if (a < b) {
            g_strip[g_strip_count++] = near[a];
        }
    }
    strip_to(far[0]);
    for (int i = 0; i <= m; ++i) {
        const int k = i < m ? i : 0;
        g_strip[g_strip_count++] = far[k];
        g_strip[g_strip_count++] = near[k];
    }
    strip_to(far[0]);
    g_strip[g_strip_count++] = far[0];
    for (int a = 1, b = m - 1; a <= b; ++a, --b) {
        g_strip[g_strip_count++] = far[a];
        if (a < b) {
            g_strip[g_strip_count++] = far[b];
        }
    }
}

void cast(const openrac_gs_capsule& c, const P3& d, const P3& u, const P3& v, float low, float high) {
    P3 ends[2] = {{c.a[0], c.a[1], c.a[2]}, {c.b[0], c.b[1], c.b[2]}};
    const float radius[2] = {c.a[3], c.b[3]};
    const P3 delta = {ends[1].x - ends[0].x, ends[1].y - ends[0].y, ends[1].z - ends[0].z};
    if (!std::isfinite(dot(ends[0], ends[0]) + dot(ends[1], ends[1]) + radius[0] + radius[1]) || radius[0] < 0 || radius[1] < 0
        || std::max(radius[0], radius[1]) <= 0) {
        return;
    }
    // A count below zero moves that end along the capsule by so many 256ths of its length.
    for (int e = 0; e < 2; ++e) {
        if (c.segments[e] < 0) {
            const float by = static_cast<float>(e == 0 ? c.segments[e] : -c.segments[e]) / 256.0f;
            ends[e] = {ends[e].x + delta.x * by, ends[e].y + delta.y * by, ends[e].z + delta.z * by};
        }
    }
    // Across the light, square to the capsule: the sides of a flat end.
    P3 side = unit(cross(d, delta));
    if (dot(side, side) < 0.5f) {
        side = u;
    }
    const P2 flat = {dot(side, u), dot(side, v)};
    P2 points[2 * kMostSegments], outline[2 * kMostSegments + 2];
    int n = 0;
    for (int e = 0; e < 2; ++e) {
        const P2 at = {dot(ends[e], u), dot(ends[e], v)};
        const float r = radius[e];
        if (c.segments[e] <= 0) {
            points[n++] = {at.x + flat.x * r, at.y + flat.y * r};
            points[n++] = {at.x - flat.x * r, at.y - flat.y * r};
            continue;
        }
        const int count = std::clamp(static_cast<int>(c.segments[e]), 3, kMostSegments);
        const P2* round = ring(count);
        for (int i = 0; i < count; ++i) {
            points[n++] = {at.x + round[i].x * r, at.y + round[i].y * r};
        }
    }
    const int m = hull(points, n, outline);
    if (m < 3 || g_corner_count + 2 * static_cast<std::size_t>(m) > kCorners || g_strip_count + 4 * static_cast<std::size_t>(m) + 12 > kStrip) {
        return;
    }
    // Each corner of the outline along the light to the two heights.
    P3 *const near = g_corners + g_corner_count, *const far = near + m;
    const float per = 1.0f / d.z;
    for (int i = 0; i < m; ++i) {
        const P3 q = {u.x * outline[i].x + v.x * outline[i].y, u.y * outline[i].x + v.y * outline[i].y,
                      u.z * outline[i].x + v.z * outline[i].y};
        const float up = (high - q.z) * per, down = (low - q.z) * per;
        near[i] = {q.x + d.x * up, q.y + d.y * up, high};
        far[i] = {q.x + d.x * down, q.y + d.y * down, low};
    }
    g_corner_count += 2 * static_cast<std::size_t>(m);
    strip_prism(near, far, m);
}

}  // namespace
}  // namespace openrac::gsview

// The corners and the strip stay until the next call; one thread's (the drawing's).
extern "C" std::uint32_t openrac_xbox_shadow_volume(
    const openrac_gs_world* w, const openrac_gs_shadow* s, const float** corners, const float** strip, std::uint32_t* length
) {
    using namespace openrac::gsview;
    const P3 light = {s->direction[0], s->direction[1], s->direction[2]};

    g_corner_count = g_strip_count = 0;
    *corners = &g_corners[0].x;
    *strip = &g_strip[0].x;
    *length = 0;
    // The light has to point down to reach the heights, and these be in order.
    if (!std::isfinite(dot(light, light)) || dot(light, light) < 1.0e-8f || !(s->low < s->high) || !(light.z < -1.0e-5f)
        || !std::isfinite(s->low) || !std::isfinite(s->high)) {
        return 0;
    }
    const P3 d = unit(light);
    const P3 u = unit(cross(std::fabs(d.z) < 0.9f ? P3{0, 0, 1} : P3{1, 0, 0}, d)), v = cross(d, u);
    for (std::uint32_t i = s->first; i < s->first + s->count && i < OPENRAC_GS_CAPSULES; ++i) {
        cast(w->capsules[i], d, u, v, s->low, s->high);
    }
    *length = static_cast<std::uint32_t>(g_strip_count);
    return static_cast<std::uint32_t>(g_corner_count);
}
