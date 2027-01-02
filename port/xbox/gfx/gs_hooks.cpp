// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// gs_view's entry points for the game host (game/common/program/game_host.cpp, OPENRAC_GS_VIEW):
// texture uploads, the port's pictures and each frame's display list go to one Translator. On the
// Xbox each translated frame, with the textures the render thread has not got yet, goes to the
// mailbox (openrac/xbox_gs.h). On the 32-bit Linux stand-in, OPENRAC_GSVIEW_DUMP=frame,frame,...
// writes those frames to /tmp/gsview_<frame>.ppm through the software rasteriser (gs_soft.h).
// Every 600 frames a line of the frame's figures goes to the log.

#include <xmmintrin.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <span>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "common/log.h"
#include "openrac/xbox_wide.h"
#include "openrac/game_host.h"
#include "openrac/guest.h"
#include "xbox/gfx/gs_view.h"
#include "xbox/gfx/world.h"
#include "xbox/gfx/shadows.h"
#include "game/rac1/game_state.h"
#include "game/rac1/shrub_proc.h"

#if defined(OPENRAC_XBOX)
#include "openrac/xbox_gs.h"
#include "openrac/xbox_sheets.h"
#if defined(OPENRAC_XBOX)
#include "scene/moby_pose.h"
#include "scene/moby_pose_quick.h"
#endif
#else
#include <cstdio>
#include "xbox/gfx/gs_soft.h"
#endif

namespace {

using namespace openrac::gsview;

struct State {
    Translator translator;
    Frame frame;
    std::unordered_map<std::uint32_t, std::uint32_t> sent;  // texture id -> version sent
    std::uint64_t frames = 0;
    long world_frame = -1000;  // the frame the game last drew its world in (openrac_frame_world)
#if !defined(OPENRAC_XBOX)
    std::vector<long> dump;
    Level level;  // the world's level file, for the dumps (OPENRAC_XLV_DIR)
#endif
};

State& state() {
    static State* s = [] {
        auto* st = new State();
#if !defined(OPENRAC_XBOX)
        if (const char* e = std::getenv("OPENRAC_GSVIEW_DUMP")) {
            for (char* p = const_cast<char*>(e); *p;) {
                st->dump.push_back(std::strtol(p, &p, 10));
                if (*p == ',') {
                    ++p;
                } else if (*p) {
                    break;
                }
            }
        }
#endif
        return st;
    }();
    return *s;
}

#if defined(OPENRAC_XBOX)
static_assert(sizeof(openrac_gs_vertex) == sizeof(Vertex), "the mailbox's vertex is gs_view's");
std::vector<openrac_gs_draw> g_draws;
void drop_evicted(State& s);
extern "C" int rac1_in_flight(void);  // game/rac1/host/boot.c
// The first of the quads and joints it hands over (swapped with the picture's each time).
openrac_gs_quad g_first_quads[OPENRAC_GS_QUADS];
float g_first_joints[OPENRAC_GS_JOINTS][12];
openrac_gs_world g_world;
std::vector<openrac_gs_target> g_targets;

// The joint palettes of the frame's mobys: every one's, each frame (scene/moby_pose_quick.h, a few
// microseconds each). What that does not know (Ratchet's arm with a weapon) goes through the full
// evaluator, a few hundred microseconds of the game's thread, so only a few of those are done each
// frame and the others keep their last until their turn comes: the hero always, then those with none
// yet, then the oldest, the near ones sooner. Up to boot130 all of them did, and with fifty in view on
// Kerwan each moved two or three times a second. One with none yet is not drawn: its class's own pose
// (arms out, facing as it was modelled) is never what the game shows (up to boot110 all but the
// nearest four stood in it).
constexpr int kPosed = 5;
#define OPENRAC_GS_POSE_JOINTS 112

struct Pose {
    int class_id = -1;
    std::uint64_t made = 0, seen = 0;  // frames
    std::vector<float> joints;         // 12 a joint, as openrac_gs_world's; none: nothing to pose with
};
std::unordered_map<std::uint32_t, Pose> g_poses;  // by the moby's address
std::uint64_t g_pose_frame = 0;

void pose_mobys(
    const std::uint8_t* ram, std::size_t ram_size, const std::vector<MobyDraw>& mobys, const Camera& cam, bool all
) {
    struct Pick {
        float order;
        std::uint32_t index;
    };
    static Pick picks[OPENRAC_GS_MOBYS];
    static Pose* poses[OPENRAC_GS_MOBYS];
    static bool shadowed[OPENRAC_GS_MOBYS];  // its shadow seen to, with its pose at hand
    std::uint32_t n = 0;
    const std::uint64_t now = ++g_pose_frame;
    const std::uint32_t count = std::min<std::uint32_t>(static_cast<std::uint32_t>(mobys.size()), OPENRAC_GS_MOBYS);
    for (std::uint32_t i = 0; i < count; ++i) {
        const MobyDraw& m = mobys[i];
        poses[i] = nullptr;
        shadowed[i] = false;
        // Only classes the level's file can pose (no use working a palette out for the rest).
        if (!openrac_xbox_world_skinned(g_world.level, m.class_id)) {
            continue;
        }
        Pose& p = g_poses[m.address];
        poses[i] = &p;
        if (p.class_id != m.class_id || p.seen + 60 < now) {
            p.class_id = m.class_id;
            p.made = 0;
            p.joints.clear();
        }
        p.seen = now;
        const float d[3] = {m.matrix[12] - cam.eye[0], m.matrix[13] - cam.eye[1], m.matrix[14] - cam.eye[2]};
        const float ahead = d[0] * cam.forward[0] + d[1] * cam.forward[1] + d[2] * cam.forward[2];
        const float distance = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        const float age = static_cast<float>(now - p.made);
        const float behind = ahead < -5.0f ? 1.0e6f : 0.0f;
        const float order = m.class_id == 0 ? -1.0e9f : p.made == 0 ? behind + distance - 1.0e8f
                                                                    : behind + (distance + 8.0f) / age;
        picks[n++] = Pick{order, i};
    }
    std::sort(picks, picks + n, [](const Pick& a, const Pick& b) { return a.order < b.order; });
    const std::span<const std::uint8_t> span(ram, ram_size);
    int slow = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t i = picks[k].index;
        Pose& p = *poses[i];
        static float quick[OPENRAC_GS_POSE_JOINTS * 16];
        const float* alone = nullptr;
        const int made = openrac::scene::quick_moby_pose(ram, ram_size, mobys[i].address, true, quick, OPENRAC_GS_POSE_JOINTS, &alone);
        if (made > 0) {
            if (!all) {
                add_shadow(mobys[i], alone, made);
                shadowed[i] = true;
            }
            p.made = now;
            p.joints.resize(static_cast<std::size_t>(made) * 12);
            for (int j = 0; j < made; ++j) {
                const float* from = quick + 16 * j;
                float* to = p.joints.data() + 12 * j;
                for (int r = 0; r < 4; ++r) {
                    const float unit = r == 3 ? 1.0f / 1024.0f : 1.0f;  // as below
                    to[3 * r] = from[4 * r] * unit;
                    to[3 * r + 1] = from[4 * r + 1] * unit;
                    to[3 * r + 2] = from[4 * r + 2] * unit;
                }
            }
            continue;
        }
        if (!all && slow == kPosed) {
            continue;
        }
        ++slow;
        const auto palette = openrac::scene::moby_palette(span, mobys[i].address);
        p.made = now;
        p.joints.clear();
        if (palette.empty() || palette.size() > 255) {
            continue;
        }
        // The palette is in packed model units, 1024 to the mesh's unit: the axes are the same,
        // the translation a 1024th (checked against Ratchet's mesh on the stand-in).
        p.joints.reserve(palette.size() * 12);
        for (const auto& j : palette) {
            for (int r = 0; r < 4; ++r) {
                const float unit = r == 3 ? 1.0f / 1024.0f : 1.0f;
                for (int c = 0; c < 3; ++c) {
                    p.joints.push_back(j[r][c] * unit);
                }
            }
        }
    }
    // (None in a flight.)
    for (std::uint32_t i = 0; !all && i < count; ++i) {
        if (!shadowed[i]) {
            add_shadow(mobys[i], nullptr, 0);
        }
    }
    // Into the frame, in the order of their turns (the hero first), as far as there is room.
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t i = picks[k].index;
        const Pose& p = *poses[i];
        const std::size_t joints = p.joints.size() / 12;
        if (p.made == 0) {
            g_world.mobys[i].fade = 0;  // its turn comes in a frame or two
            continue;
        }
        if (joints == 0 || g_world.joint_count + joints > OPENRAC_GS_JOINTS) {
            continue;
        }
        g_world.palette_first[i] = static_cast<std::uint16_t>(g_world.joint_count);
        g_world.palette_joints[i] = static_cast<std::uint16_t>(joints);
        std::memcpy(g_world.joints[g_world.joint_count], p.joints.data(), p.joints.size() * sizeof(float));
        g_world.joint_count += static_cast<std::uint32_t>(joints);
    }
    if (now % 128 == 0) {
        std::erase_if(g_poses, [&](const auto& e) { return e.second.seen + 120 < now; });
    }
}

// The pictures the game put in its world since the last frame (openrac_gsview_quad), and their
// textures. One with its pixels in the game's memory (the effect textures, paged through the chip a
// few at a time) is read from there, under an id of its own; any other is the chip's.
std::vector<openrac_game_quad> g_quads;
struct QuadTexture {
    std::uint32_t id = 0, hash = 0;
    std::uint64_t last_used = 0;
    bool checked = false;  // looked at this frame
};
std::unordered_map<std::uint64_t, QuadTexture> g_quad_textures;
constexpr std::uint32_t kQuadTexture = 0x60000000u;
// Let go, and for how many frames handed over since: a frame waiting to be drawn may show it yet.
struct QuadGone {
    std::uint32_t id = 0;
    int frames = 0;
};
std::vector<QuadGone> g_quad_gone;

std::uint32_t quad_texture(State& s, const std::uint8_t* ram, std::uint32_t ram_size, const openrac_game_quad& q) {
    const int lw = static_cast<int>((q.tex0 >> 26) & 0xF), lh = static_cast<int>((q.tex0 >> 30) & 0xF);
    const std::uint32_t pixels = q.pixels & (ram_size - 1), clut = q.clut & (ram_size - 1);
    if (q.source == 0 || q.pixels == 0 || q.clut == 0 || lw > 8 || lh > 8 || pixels + (1u << (lw + lh)) > ram_size
        || clut + 1024 > ram_size) {
        const std::uint32_t id = s.translator.texture_at(q.tex0);
        const Texture* t = id != 0 ? s.translator.texture(id) : nullptr;
        if (t == nullptr) {
            return 0;
        }
        auto it = s.sent.find(id);
        if (!t->rgba.empty() && (it == s.sent.end() || it->second != t->version)) {
            openrac_xbox_gs_upload(id, t->width, t->height, t->rgba.data());
            s.sent[id] = t->version;
            s.translator.forget_texels(id);
        }
        return id;
    }
    static std::uint32_t next = kQuadTexture;
    const std::uint64_t key = (std::uint64_t{pixels} << 32) ^ (std::uint64_t{clut} << 4) ^ static_cast<unsigned>(lw)
                              ^ (static_cast<unsigned>(lh) << 28);
    QuadTexture& t = g_quad_textures[key];
    const bool lately = t.id != 0 && t.last_used + 1 >= s.frames;
    t.last_used = s.frames;
    if (t.checked) {
        return t.id;
    }
    t.checked = true;
    // In use since the last frame: looked over once in four frames, each in its turn (the palettes and
    // pixels of thirty of them, read each frame, were 1.5% of the game's thread on Batalia).
    if (lately && ((s.frames + (pixels >> 6)) & 3) != 0) {
        return t.id;
    }
    const int w = 1 << lw, h = 1 << lh;
    std::uint32_t hash = 2166136261u, word;
    for (std::uint32_t k = 0; k < 1024; k += 4) {
        std::memcpy(&word, ram + clut + k, 4);
        hash = (hash ^ word) * 16777619u;
    }
    for (std::uint32_t k = 0; k + 4 <= static_cast<std::uint32_t>(w * h); k += 16) {
        std::memcpy(&word, ram + pixels + k, 4);
        hash = (hash ^ word) * 16777619u;
    }
    if (t.id != 0 && t.hash == hash) {
        return t.id;
    }
    if (t.id != 0) {
        g_quad_gone.push_back({t.id, 0});
    }
    t.id = ++next;
    t.hash = hash;
    static std::vector<std::uint32_t> rgba;
    rgba.resize(static_cast<std::size_t>(w) * h);
    for (int k = 0; k < w * h; ++k) {
        const std::uint32_t i = ram[pixels + static_cast<std::uint32_t>(k)];
        // The palette's rows 8 to 15 and 16 to 23 of each 32 are swapped (CSM1).
        std::memcpy(&word, ram + clut + 4 * ((i & 0xE7u) | ((i & 8u) << 1) | ((i & 16u) >> 1)), 4);
        rgba[static_cast<std::size_t>(k)] = (word & 0xFFFFFFu) | (std::min<std::uint32_t>((word >> 24) * 2, 255) << 24);
    }
    openrac_xbox_gs_upload(t.id, w, h, rgba.data());
    return t.id;
}

// Which of g_world's looks `state` is, added when it is none of them; -1 with no room.
int look_of(const openrac_gs_draw& state) {
    static std::uint32_t last = 0;
    if (last < g_world.look_count && std::memcmp(&g_world.looks[last], &state, sizeof state) == 0) {
        return static_cast<int>(last);
    }
    for (std::uint32_t k = 0; k < g_world.look_count; ++k) {
        if (std::memcmp(&g_world.looks[k], &state, sizeof state) == 0) {
            last = k;
            return static_cast<int>(k);
        }
    }
    if (g_world.look_count == OPENRAC_GS_LOOKS) {
        return -1;
    }
    last = g_world.look_count++;
    std::memcpy(&g_world.looks[last], &state, sizeof state);
    return static_cast<int>(last);
}

// The live particles the game's PartProc handed over since the last frame (openrac_gsview_particle).
struct Particle {
    const std::uint8_t* r;  // its record, 0x40 bytes, in the game's memory: as it is until the next tick
    std::uint32_t pixels, clut;
    int log2_side;
};
std::vector<Particle> g_particles;

float f32_at(const Particle& p, int at) {
    float v;
    std::memcpy(&v, p.r + at, 4);
    return v;
}
std::uint32_t u32_at(const Particle& p, int at) {
    std::uint32_t v;
    std::memcpy(&v, p.r + at, 4);
    return v;
}

// Whether g_world's camera sees particle `p`: how far ahead it is, for the order and its size, and how
// much of it shows at that distance (4096 whole).
struct Seen {
    float z;
    std::uint16_t index, fade;
};
bool particle_seen(const Particle& p, Seen& o) {
    const auto& w = g_world;
    const int kind = p.r[1] & 3;
    float at[3] = {f32_at(p, 0x10), f32_at(p, 0x14), f32_at(p, 0x18)}, half;
    if (kind < 2) {
        half = std::fabs(f32_at(p, 0xC)) * (1.0625f / 210000.0f);
    } else {
        const float b[3] = {f32_at(p, 0x20), f32_at(p, 0x24), f32_at(p, 0x28)};
        half = std::fabs(b[0] - at[0]) + std::fabs(b[1] - at[1]) + std::fabs(b[2] - at[2]);
        if (kind == 3) {
            for (int i = 0; i < 3; ++i) {
                at[i] = (at[i] + b[i]) * 0.5f;
            }
            half += std::fabs(f32_at(p, 0x1C)) * std::max(1.0f, std::fabs(f32_at(p, 0x2C)));
        }
    }
    const float d[3] = {at[0] - w.eye[0], at[1] - w.eye[1], at[2] - w.eye[2]};
    const float z = d[0] * w.forward[0] + d[1] * w.forward[1] + d[2] * w.forward[2];
    // (Written so that a place that is no number is not seen.)
    if (!(z > -half && z < 500.0f)) {
        return false;
    }
    const float x = std::fabs(d[0] * w.left[0] + d[1] * w.left[1] + d[2] * w.left[2]);
    const float y = std::fabs(d[0] * w.up[0] + d[1] * w.up[1] + d[2] * w.up[2]);
    if (!(x < z * w.tan_x + half * 2.0f && y < z * w.tan_y + half * 2.0f)) {
        return false;
    }
    const int z12 = static_cast<int>(z * 4096.0f), near12 = (p.r[9] & 0xF) << 10,
              far12 = std::min((p.r[9] >> 4) << 17, 0x1F4000);
    if (kind != 2 && (z12 <= near12 || z12 >= far12)) {
        return false;
    }
    o.z = z;
    o.fade = static_cast<std::uint16_t>(std::clamp(std::min((far12 - z12) >> 4, z12 - near12), 0, 0x1000));
    return true;
}

// Particle `p`, seen as `at` says, as a quad: the shapes the game's VU1 sprite program gives them
// (docs/engine/systems/PARTICLES.md 5; frontend/world.cpp's particle_quads, adapted from ReRAC, ISC
// License, Copyright (c) 2026 ReRAC contributors). False: nothing to draw.
bool particle_quad(const Particle& p, const Seen& at, openrac_gs_quad& o) {
    const auto& w = g_world;
    const int kind = p.r[1] & 3;
    const float z = at.z;
    const float a[3] = {f32_at(p, 0x10), f32_at(p, 0x14), f32_at(p, 0x18)};
    const auto colour = [&](std::uint32_t c) {  // RGBA to ARGB, the alpha faded
        return ((c >> 24) * static_cast<std::uint32_t>(at.fade) >> 12) << 24 | (c & 0xFFu) << 16 | (c & 0xFF00u)
               | ((c >> 16) & 0xFFu);
    };
    o.colour[0] = o.colour[1] = o.colour[2] = o.colour[3] = colour(u32_at(p, 4));
    if (kind < 2) {
        // A turn is a byte: 256 steps.
        static float sines[256 + 64];
        if (sines[64] == 0.0f) {
            for (int i = 0; i < 256 + 64; ++i) {
                sines[i] = std::sin(static_cast<float>(i) * 6.2831853f / 256.0f);
            }
        }
        const float c = sines[p.r[8] + 64], s = sines[p.r[8]];
        const float size = f32_at(p, 0xC) * (1.0f / 210000.0f), h = kind == 0 ? size * (z / (z + 0.5f)) : size * 0.5f;
        for (int i = 0; i < 3; ++i) {
            const float across = kind == 0 ? -w.left[i] : i == 0 ? 1.0f : 0.0f;
            const float down = kind == 0 ? -w.up[i] * 1.0625f : i == 1 ? 1.0f : 0.0f;
            const float p0 = (c * across + s * down) * h, p1 = (-s * across + c * down) * h;
            o.corner[0][i] = a[i] + p0;
            o.corner[1][i] = a[i] + p1;
            o.corner[2][i] = a[i] - p1;
            o.corner[3][i] = a[i] - p0;
        }
        // A big one leans: its depth, not its place, comes nearer by half its size, and its lower corners'
        // to where the level ground under its middle is, so that the wall behind it and the ground no
        // longer cut it in a straight line. (The PS2 has all of it at its middle's depth, and the cut.)
        const float above = w.eye[2] - a[2];
        for (int i = 0; i < 4; ++i) {
            float part = 1.0f;
            if (kind == 0 && h > 0.25f && z > 1.0f) {
                const float below = a[2] - o.corner[i][2];
                part = (z - h * 0.5f) / z;
                if (below > 0.0f && above > 0.0f) {
                    part = std::min(part, above / (above + below));
                }
                part = std::max(part, 0.4f);
            }
            o.lean[i] = 1.0f / part - 1.0f;
        }
    } else {
        o.lean[0] = o.lean[1] = o.lean[2] = o.lean[3] = 0.0f;
        // Across the view from one end to the other: a ribbon's own widths, a line's one pixel.
        const float b[3] = {f32_at(p, 0x20), f32_at(p, 0x24), f32_at(p, 0x28)};
        const float e[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const float m[3] = {(a[0] + b[0]) * 0.5f - w.eye[0], (a[1] + b[1]) * 0.5f - w.eye[1], (a[2] + b[2]) * 0.5f - w.eye[2]};
        const float n[3] = {e[1] * m[2] - e[2] * m[1], e[2] * m[0] - e[0] * m[2], e[0] * m[1] - e[1] * m[0]};
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (!(len > 0.0f)) {
            return false;
        }
        const float w0 = kind == 3 ? f32_at(p, 0x1C) : 0.5f * std::max(z, 0.0f) / 406.35f,
                    w1 = kind == 3 ? w0 * f32_at(p, 0x2C) : w0;
        const float by0 = w0 / len, by1 = w1 / len;
        for (int i = 0; i < 3; ++i) {
            o.corner[0][i] = a[i] + n[i] * by0;
            o.corner[1][i] = a[i] - n[i] * by0;
            o.corner[2][i] = b[i] + n[i] * by1;
            o.corner[3][i] = b[i] - n[i] * by1;
        }
        // (A line's second colour comes with no alpha: the first's.)
        const std::uint32_t c2 = kind == 3 ? u32_at(p, 0xC) : (u32_at(p, 4) & 0xFF000000u) | (u32_at(p, 0xC) & 0xFFFFFFu);
        o.colour[2] = o.colour[3] = colour(c2);
    }
    for (int k = 0; k < 4; ++k) {
        for (int i = 0; i < 3; ++i) {
            if (!(std::fabs(o.corner[k][i]) < 1.0e6f)) {
                return false;
            }
        }
        o.st[k][0] = static_cast<float>(k & 1);
        o.st[k][1] = static_cast<float>(k >> 1);
    }
    return true;
}

// A glint on a bolt (openrac_gsview_glint: xbox/game/glints.c), as the game's table has it.
struct Glint {
    float place[3], turn, size;
    int bright;
    openrac_game_quad q;
};
std::vector<Glint> g_glints;

// The glints as quads facing g_world's camera: as many pixels of the console's screen across as its
// strips had, which grow as they brighten and shrink with the distance up to 18 units.
void take_glints(State& s, const std::uint8_t* ram, std::uint32_t ram_size) {
    const auto& w = g_world;
    for (const Glint& g : g_glints) {
        if (g_world.quad_count == OPENRAC_GS_QUADS) {
            break;
        }
        const float d[3] = {g.place[0] - w.eye[0], g.place[1] - w.eye[1], g.place[2] - w.eye[2]};
        const float z = d[0] * w.forward[0] + d[1] * w.forward[1] + d[2] * w.forward[2];
        const float distance = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (!(z > 0.05f && z < 500.0f) || !std::isfinite(g.turn) || !std::isfinite(g.size)) {
            continue;
        }
        const float pixels = g.size * (static_cast<float>(g.bright + 16) / 64.0f)
                             * (24.0f - std::clamp(distance, 2.0f, 18.0f));
        // 256 pixels from the middle of the screen to its side; a line is 1.0625 times as high.
        const float half = pixels * z * (openrac_xbox_wide ? w.tan_x / OPENRAC_XBOX_WIDER : w.tan_x) / 256.0f;
        const float sine = std::sin(g.turn) * half, cosine = std::cos(g.turn) * half;
        const float across[4] = {sine, cosine, -cosine, -sine}, down[4] = {cosine, -sine, sine, -cosine};
        openrac_gs_quad& o = g_world.quads[g_world.quad_count];
        openrac_gs_draw state;
        std::memset(&state, 0, sizeof state);
        state.texture = quad_texture(s, ram, ram_size, g.q);
        if (state.texture == 0) {
            continue;
        }
        for (int k = 0; k < 4; ++k) {
            for (int i = 0; i < 3; ++i) {
                o.corner[k][i] = g.place[i] - w.left[i] * across[k] - w.up[i] * down[k] * 1.0625f;
            }
            o.colour[k] = (static_cast<std::uint32_t>(g.bright) & 0xFFu) << 24 | 0x808080u;
            o.st[k][0] = static_cast<float>(k & 1);
            o.st[k][1] = static_cast<float>(k >> 1);
        }
        state.tcc = (g.q.tex0 >> 34) & 1;
        state.tfx = (g.q.tex0 >> 35) & 3;
        state.linear = 1;
        state.clamp_u = state.clamp_v = 1;
        state.blend = 1;  // The colour times its alpha, added: 0x48.
        state.a = 0;
        state.b = 2;
        state.c = 0;
        state.d = 1;
        const int look = look_of(state);
        if (look < 0) {
            continue;
        }
        o.look = static_cast<std::uint32_t>(look);
        ++g_world.quad_count;
    }
}

// The particles seen, after the frame's other quads, back to front; with more than there is room
// for, the nearest.
void take_particles(State& s, const std::uint8_t* ram, std::uint32_t ram_size) {
    static std::vector<Seen> seen;
    seen.clear();
    for (std::size_t i = 0; i < g_particles.size(); ++i) {
        const Particle& p = g_particles[i];
        Seen o;
        if (i + 6 < g_particles.size()) {
            __builtin_prefetch(g_particles[i + 6].r);
            __builtin_prefetch(g_particles[i + 6].r + 32);
        }
        if (((p.r[1] & 3) != 2 && (p.pixels == 0 || p.clut == 0)) || !particle_seen(p, o)) {
            continue;
        }
        o.index = static_cast<std::uint16_t>(i);
        seen.push_back(o);
    }
    // (The higher index first where two are as far, as the game's buckets give them.)
    {
        // In its steps, a quarter of a unit each, far to near.
        static std::uint16_t first[2002];
        static std::vector<Seen> sorted;
        const auto step = [](const Seen& o) { return o.z > 0.0f ? 2000 - static_cast<int>(o.z * 4.0f) : 2000; };
        std::memset(first, 0, sizeof first);
        for (const Seen& o : seen) {
            ++first[step(o) + 1];
        }
        for (std::size_t k = 1; k < 2002; ++k) {
            first[k] = static_cast<std::uint16_t>(first[k] + first[k - 1]);
        }
        sorted.resize(seen.size());
        for (std::size_t k = seen.size(); k-- > 0;) {
            sorted[first[step(seen[k])]++] = seen[k];
        }
        seen.swap(sorted);
    }
    // A rain or a fire is hundreds of one look: those found this frame, by what makes them.
    struct Known {
        std::uint32_t pixels, clut, rest;
        int look;
    };
    static Known known[64];
    for (Known& k : known) {
        k.look = -2;
    }
    const std::size_t room = OPENRAC_GS_QUADS - g_world.quad_count;
    for (std::size_t k = seen.size() > room ? seen.size() - room : 0; k < seen.size(); ++k) {
        const Particle& p = g_particles[seen[k].index];
        if (k + 4 < seen.size()) {
            __builtin_prefetch(g_particles[seen[k + 4].index].r);
            __builtin_prefetch(g_particles[seen[k + 4].index].r + 32);
        }
        const bool plain = (p.r[1] & 3) == 2;
        const std::uint32_t pixels = plain ? 0 : p.pixels, clut = plain ? 0 : p.clut,
                            rest = p.r[3] | (plain ? 0x10000u : static_cast<std::uint32_t>(p.log2_side) << 8);
        Known& at = known[((pixels >> 6) ^ (pixels >> 12) ^ (clut >> 6) ^ rest) & 63];
        if (at.look == -2 || at.pixels != pixels || at.clut != clut || at.rest != rest) {
            openrac_gs_draw state;
            std::memset(&state, 0, sizeof state);
            if (!plain) {
                openrac_game_quad q{};
                q.tex0 = static_cast<std::uint64_t>(p.log2_side) << 26 | static_cast<std::uint64_t>(p.log2_side) << 30;
                q.pixels = p.pixels;
                q.clut = p.clut;
                q.source = 1;
                state.texture = quad_texture(s, ram, ram_size, q);
            }
            state.tcc = 1;
            state.linear = 1;
            state.clamp_u = state.clamp_v = 1;
            state.blend = 1;
            state.a = p.r[3] & 3;
            state.b = (p.r[3] >> 2) & 3;
            state.c = (p.r[3] >> 4) & 3;
            state.d = (p.r[3] >> 6) & 3;
            at = Known{pixels, clut, rest, !plain && state.texture == 0 ? -1 : look_of(state)};
        }
        openrac_gs_quad& o = g_world.quads[g_world.quad_count];
        if (at.look < 0 || !particle_quad(p, seen[k], o)) {
            continue;
        }
        o.look = static_cast<std::uint32_t>(at.look);
        ++g_world.quad_count;
    }
}

void take_quads(State& s, const std::uint8_t* ram, std::uint32_t ram_size, bool keep) {
    drop_evicted(s);
    if (keep) {
        g_world.quad_count = g_world.look_count = 0;
        for (auto& [key, t] : g_quad_textures) {
            t.checked = false;
        }
        for (const openrac_game_quad& q : g_quads) {
            if (g_world.quad_count == OPENRAC_GS_QUADS) {
                break;
            }
            openrac_gs_quad& o = g_world.quads[g_world.quad_count];
            bool finite = true;
            for (int k = 0; k < 4; ++k) {
                for (int i = 0; i < 3; ++i) {
                    o.corner[k][i] = q.corner[k][i];
                    finite = finite && std::isfinite(q.corner[k][i]) && std::fabs(q.corner[k][i]) < 1.0e6f;
                }
                const std::uint32_t c = q.rgba[k];
                o.colour[k] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
                o.st[k][0] = q.st[k][0];
                o.st[k][1] = q.st[k][1];
                o.lean[k] = 0.0f;
            }
            if (!finite) {
                continue;
            }
            openrac_gs_draw state;
            std::memset(&state, 0, sizeof state);
            state.texture = quad_texture(s, ram, ram_size, q);
            if (state.texture == 0) {
                continue;
            }
            state.tcc = (q.tex0 >> 34) & 1;
            state.tfx = (q.tex0 >> 35) & 3;
            state.linear = (q.tex1 >> 5) & 1;
            state.clamp_u = (q.clamp & 3) == 1 || (q.clamp & 3) == 2;
            state.clamp_v = ((q.clamp >> 2) & 3) == 1 || ((q.clamp >> 2) & 3) == 2;
            state.blend = 1;
            state.a = q.alpha & 3;
            state.b = (q.alpha >> 2) & 3;
            state.c = (q.alpha >> 4) & 3;
            state.d = (q.alpha >> 6) & 3;
            state.fix = (q.alpha >> 32) & 0xFF;
            const int look = look_of(state);
            if (look < 0) {
                continue;
            }
            o.look = static_cast<std::uint32_t>(look);
            ++g_world.quad_count;
        }
        if (g_world.valid != 0) {
            take_glints(s, ram, ram_size);
            take_particles(s, ram, ram_size);
        }
        std::erase_if(g_quad_textures, [&](const auto& e) {
            if (e.second.last_used + 60 >= s.frames) {
                return false;
            }
            openrac_xbox_gs_evict(e.second.id);
            return true;
        });
        std::erase_if(g_quad_gone, [](QuadGone& e) {
            if (++e.frames < 3) {
                return false;
            }
            openrac_xbox_gs_evict(e.id);
            return true;
        });
    }
    g_quads.clear();
    g_glints.clear();
    g_particles.clear();
}

// The menus' own mobys (openrac_gsview_mobys) not drawn yet: each with its place in the display list
// being built, as the game's moment had it, and its pose.
struct OwnMoby {
    std::uint32_t at = 0, address = 0;
    int age = 0;
    openrac_gs_own o{};
    std::vector<float> joints;  // 12 a joint, as openrac_gs_world's
};
std::vector<OwnMoby> g_own;
// By Mark::id: its place in g_world.own plus 1, or 0 (not in this frame).
std::vector<std::uint32_t> g_own_slot;

// The game's light bank (16 sets of 0x40 bytes, then 8 point lights of 0x20): the loaded program's copy.
std::uint32_t read_light_bank(const std::uint8_t* ram, std::uint32_t ram_size) {
    const std::uint32_t bank = openrac_game_front_end != nullptr && openrac_game_front_end->light_bank != 0
                                   ? openrac_relocate_data(openrac_game_front_end->light_bank) : 0;
    if (bank == 0 || bank + 0x500 > ram_size) {
        return 0;
    }
    std::memcpy(g_world.light_sets, ram + bank, sizeof g_world.light_sets);
    std::memcpy(g_world.points, ram + bank + 0x400, sizeof g_world.points);
    g_world.have_lights = 1;
    return bank;
}

// What MobyProc lights the moby at `m` with (LIGHTING.md, 4): its light word (+0x38), ambient
// (+0x3C), glow colour (+0x90, with mode bit 0x10) and the point lights that reach its centre,
// merged: each by 1 - distance / reach.
void read_light(const std::uint8_t* ram, std::uint32_t bank, std::uint32_t m, openrac_gs_light& o) {
    const std::uint8_t* b = ram + m;
    o = {};
    o.set0 = b[0x38];
    o.set1 = b[0x39];
    o.fade = b[0x3A];
    o.glows = (b[0x34] & 0x10) != 0 ? 1 : 0;
    std::memcpy(o.ambient, b + 0x3C, 3);
    std::memcpy(o.glow, b + 0x90, 3);
    float centre[3];
    std::memcpy(centre, b, sizeof centre);
    for (int i = 0; bank != 0 && i < 8; ++i) {
        float l[8];
        std::memcpy(l, ram + bank + 0x400 + i * 0x20, sizeof l);
        if (!(l[7] > 0.0f)) {
            continue;
        }
        float d[3], d2 = 0.0f;
        for (int k = 0; k < 3; ++k) {
            d[k] = centre[k] / 1024.0f - l[4 + k];
            d2 += d[k] * d[k];
        }
        if (!(d2 < l[7] * l[7]) || d2 <= 0.0f) {
            continue;
        }
        const float distance = std::sqrt(d2), weight = 1.0f - distance / l[7];
        for (int k = 0; k < 3; ++k) {
            o.point_colour[k] += l[k] * weight;
            o.point_direction[k] += d[k] / distance * weight;
        }
    }
    const float n2 = o.point_direction[0] * o.point_direction[0] + o.point_direction[1] * o.point_direction[1]
                     + o.point_direction[2] * o.point_direction[2];
    if (n2 > 0.0f) {
        for (float& v : o.point_direction) {
            v /= std::sqrt(n2);
        }
    }
}

// The boot picture (the copyright lines, the memory card's warning, a loading picture) this frame
// puts in the screen's memory: its rows, 0 when it puts none.
constexpr std::uint32_t kBootPicture = 0x7FFFFF02u;
int g_boot_rows = 0;
std::uint32_t g_boot_sent = 0;  // what the backend has of it (a hash), 0 nothing

// Pictures put in the screen's memory are drawn as the kept picture (a paused game puts back the
// one it read): in a frame with a boot picture they are that picture, 512 texels wide of 512 rows.
void place_boot_picture(Frame& f) {
    const int rows = std::exchange(g_boot_rows, 0);
    if (rows == 0) {
        // A world is up: the picture's megabyte goes back (the level's own memory is short).
        if (g_boot_sent != 0 && f.world_at >= 0) {
            g_boot_sent = 0;
            openrac_xbox_gs_evict(kBootPicture);
        }
        return;
    }
    bool placed = false;
    for (Draw& d : f.draws) {
        if (d.state.texture != kSnapshotTexture) {
            continue;
        }
        placed = true;
        d.state.texture = kBootPicture;
        for (std::uint32_t k = 0; k < d.count; ++k) {
            f.vertices[d.first + k].v *= static_cast<float>(rows) / 512.0f;
        }
    }
    if (placed) {
        return;
    }
    // Not seen among the frame's uploads (before the translator has learnt where the screens are):
    // over the fills the frame starts with.
    std::size_t at = 0;
    while (at < f.draws.size() && f.draws[at].target == 0 && f.draws[at].own == 0
           && f.draws[at].state.texture == 0 && !f.draws[at].state.blend) {
        ++at;
    }
    Draw d;
    d.state.texture = kBootPicture;
    d.state.tfx = 1;
    d.state.tcc = false;
    d.state.clamp_u = d.state.clamp_v = true;
    d.state.sx1 = static_cast<std::uint16_t>(f.width - 1);
    d.state.sy1 = static_cast<std::uint16_t>(f.height - 1);
    d.first = static_cast<std::uint32_t>(f.vertices.size());
    d.count = 6;
    const auto x1 = static_cast<float>(f.width), y1 = static_cast<float>(f.height);
    for (const auto& [x, y] : {std::pair{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}}) {
        Vertex v{};
        v.x = x1 * static_cast<float>(x);
        v.y = y1 * static_cast<float>(y);
        v.u = static_cast<float>(x);
        v.v = static_cast<float>(y) * static_cast<float>(rows) / 512.0f;
        v.q = 1.0f;
        v.rgba = 0x80808080u;
        f.vertices.push_back(v);
    }
    f.draws.insert(f.draws.begin() + static_cast<std::ptrdiff_t>(at), d);
}

// The textures the translator let go, before any is sent: one it finds again keeps its id, and let
// go after it was sent it was gone for good (the planet a flight goes to).
void drop_evicted(State& s) {
    for (std::uint32_t id : s.translator.take_evicted()) {
        s.sent.erase(id);
        openrac_xbox_gs_evict(id);
    }
}

void hand_over(State& s, bool submit) {
    place_boot_picture(s.frame);
    // The textures this frame draws with that the render thread has not got in this version.
    drop_evicted(s);
    const auto send = [&s](std::uint32_t id) {
        if (id == 0 || (id & kTargetTexture) != 0) {
            return;
        }
        const Texture* t = s.translator.texture(id);
        if (t == nullptr || t->rgba.empty()) {
            return;
        }
        auto it = s.sent.find(id);
        if (it == s.sent.end() || it->second != t->version) {
            openrac_xbox_gs_upload(id, t->width, t->height, t->rgba.data());
            s.sent[id] = t->version;
            s.translator.forget_texels(id);  // the picture has its own copy: 256 KB each for a font
        }
    };
    for (const Draw& d : s.frame.draws) {
        send(d.state.texture);
    }
    for (const Strip& d : s.frame.strips) {
        send(d.state.texture);
    }
    const auto state_of = [](openrac_gs_draw& o, const DrawState& st) {
        o.texture = st.texture;
        o.tcc = st.tcc;
        o.tfx = st.tfx;
        o.linear = st.linear;
        o.clamp_u = st.clamp_u;
        o.clamp_v = st.clamp_v;
        o.blend = st.blend;
        o.a = st.a;
        o.b = st.b;
        o.c = st.c;
        o.d = st.d;
        o.fix = st.fix;
        o.alpha_test = st.alpha_test;
        o.atst = st.atst;
        o.aref = st.aref;
        o.depth_test = st.depth_test;
        o.ztst = st.ztst;
        o.depth_write = st.depth_write;
        o.fbmsk = st.fbmsk;
        o.sx0 = st.sx0;
        o.sy0 = st.sy0;
        o.sx1 = st.sx1;
        o.sy1 = st.sy1;
    };
    g_draws.resize(s.frame.draws.size());
    for (std::size_t i = 0; i < s.frame.draws.size(); ++i) {
        const Draw& d = s.frame.draws[i];
        openrac_gs_draw& o = g_draws[i];
        state_of(o, d.state);
        o.target = d.target;
        o.lines = d.lines;
        o.first = d.first;
        o.count = d.count;
        o.own = d.own != 0 && d.own < g_own_slot.size() ? g_own_slot[d.own] : 0;
    }
    g_targets.resize(s.frame.targets.size());
    for (std::size_t i = 0; i < s.frame.targets.size(); ++i) {
        g_targets[i] = {s.frame.targets[i].fbp, s.frame.targets[i].width, s.frame.targets[i].height};
    }
    if (!submit) {
        return;  // the textures above still go; the frame itself would only replace a waiting one
    }
    // The world's strips, in the game's units and the render thread's colour order.
    g_world.strip_count = g_world.valid != 0 ? static_cast<std::uint32_t>(s.frame.strips.size()) : 0;
    g_world.strip_vertex_count = g_world.strip_count != 0 ? s.frame.strip_vertices.count : 0;
    static_assert(sizeof(StripVertex) == sizeof(openrac_gs_strip_vertex) && kStrips == OPENRAC_GS_STRIPS);
    if (g_world.strip_count != 0 && s.frame.strip_vertices.at == nullptr) {  // sheets alone (and none is taken for no strips)
        s.frame.strip_vertices.more(2);
        s.frame.strip_vertices.count = 0;
    }
    g_world.strip_vertices = reinterpret_cast<const openrac_gs_strip_vertex*>(s.frame.strip_vertices.at);
    for (std::uint32_t i = 0; i < g_world.strip_count; ++i) {
        const Strip& d = s.frame.strips[i];
        openrac_gs_draw& o = g_world.strips[i];
        o = {};
        state_of(o, d.state);
        o.first = d.first;
        o.count = d.count;
        o.own = d.fogged ? 1 : 0;
        std::memcpy(g_world.strip_spheres[i], d.sphere, sizeof d.sphere);
        g_world.strip_sheets[i] = {d.sheet, d.du, d.dv};
    }
    openrac_xbox_gs_submit(
        s.frame.width, s.frame.height,
        reinterpret_cast<const openrac_gs_vertex*>(s.frame.vertices.data()),
        static_cast<std::uint32_t>(s.frame.vertices.size()), g_draws.data(),
        static_cast<std::uint32_t>(g_draws.size()), g_targets.data(),
        static_cast<std::uint32_t>(g_targets.size()), &g_world,
        reinterpret_cast<openrac_gs_strip_vertex**>(&s.frame.strip_vertices.at), &s.frame.strip_vertices.room
    );
    s.translator.handed_over();
}
#endif

}  // namespace

extern "C" void openrac_gsview_upload(
    std::uint32_t bp, std::uint32_t bw, std::uint8_t psm, int x, int y, int w, int h,
    const std::uint8_t* pixels
) {
    state().translator.upload(bp, bw, psm, x, y, w, h, pixels);
}

extern "C" void openrac_gsview_picture(std::uint32_t bp, int w, int h, const std::uint8_t* rgba) {
    state().translator.picture(bp, w, h, rgba);
}

extern "C" void openrac_gsview_forget(std::uint32_t bp) {
    state().translator.forget(bp);
}

extern "C" void openrac_gsview_boot_picture(
    const std::uint8_t* ram, std::uint32_t ram_size, std::uint32_t at, int rows
) {
#if defined(OPENRAC_XBOX)
    if (rows <= 0 || rows > 512 || at >= ram_size || 512u * 4u * static_cast<std::uint32_t>(rows) > ram_size - at) {
        return;
    }
    g_boot_rows = rows;
    // Handed over once: the boot loop puts the same one up every frame. A pixel in 61 tells.
    const std::uint32_t pixels = 512u * static_cast<std::uint32_t>(rows);
    std::uint32_t hash = 2166136261u ^ pixels;
    for (std::uint32_t k = 0; k < pixels; k += 61) {
        std::uint32_t c;
        std::memcpy(&c, ram + at + k * 4, 4);
        hash = (hash ^ (c & 0xFFFFFFu)) * 16777619u;
    }
    if (hash == g_boot_sent) {
        return;
    }
    auto* argb = static_cast<std::uint32_t*>(std::calloc(512u * 512u, 4));
    if (argb == nullptr) {
        return;
    }
    for (std::uint32_t k = 0; k < pixels; ++k) {
        std::uint32_t c;
        std::memcpy(&c, ram + at + k * 4, 4);
        argb[k] = 0xFF000000u | ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
    }
    openrac_xbox_gs_upload_argb(kBootPicture, 512, 512, argb);
    g_boot_sent = hash;
#else
    (void)ram;
    (void)ram_size;
    (void)at;
    (void)rows;
#endif
}

extern "C" void openrac_gsview_world_drawn(long frame_number) {
    state().world_frame = frame_number;
}

// A frame of a level that drew its world: the world goes after the frame's clear, the untextured
// opaque fills its 2D path starts with on the screen (the port's world marker places it
// exactly when the frame carries one).
// For a debugger: frames of the world given the last frames' lines, and those left at the display's.
extern "C" {
volatile unsigned openrac_height_seen[2];
}
static void place_world(Frame& f) {
    if (f.world_at >= 0) {
        return;
    }
    // Not past the first VU1 program: a plain fill after it is over the world. The letterbox bars of
    // the scenes in play are such fills, and went under it in any frame with no picture drawn
    // before them (boot126: they came and went).
    const std::size_t end = f.first_vu >= 0 ? static_cast<std::size_t>(f.first_vu) : f.draws.size();
    std::size_t i = 0;
    while (i < end && f.draws[i].target == 0 && f.draws[i].own == 0 && f.draws[i].state.texture == 0
           && !f.draws[i].state.blend) {
        ++i;
    }
    f.world_at = static_cast<int>(i);
}

// Processor cycles, for the time each part of a frame's hand-over takes.
static std::uint64_t cycles() {
#if defined(__i386__) || defined(__x86_64__)
    std::uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (std::uint64_t{hi} << 32) | lo;
#else
    return 0;
#endif
}

// The cycles each part took over the frames since the last report.
static std::uint64_t g_spent_translate, g_spent_world, g_spent_hand;
// The shrubs the game's renderer drew and the level held, summed over the frames since the last
// report that had them, and those frames; the cycles the replay took.
static std::uint64_t g_shrubs_drawn, g_shrubs_held, g_shrub_frames, g_spent_shrubs;

#if defined(OPENRAC_XBOX)
// The game draws `count` mobys from `list` with a list of their own, at the place `at` of its
// display list: the pause and title menus' framed boxes (class 1138, posed to each box's shape), the
// Ratchet and the items the boxes show, the vendor's. Not the world's (one long list). Each is kept
// with its matrix, its pose and the game's camera of this moment (a menu sets one per picture) for
// the frame that sends the list.
extern "C" void openrac_gsview_mobys(
    const std::uint8_t* ram, std::uint32_t ram_size, std::uint32_t list, int count, std::uint32_t at
) {
    if (count <= 0 || count > 4 || at == 0 || at >= ram_size) {
        return;
    }
    list &= ram_size - 1;
    const int lv = openrac_game_loaded_overlay();
    const std::span<const std::uint8_t> span(ram, ram_size);
    const auto view = openrac::game::rac1::read_game_view(
        span, openrac::game::rac1::rac1_addresses("rac1-pal", lv >= 0 ? lv : 99)
    );
    // The picture the camera is set for, in pixels: its focal lengths and half fields of view. A
    // small picture's camera is set with a wider field than the screen's, but the zoom does not
    // reach the moby program's scales: its mobys are drawn with the screen's focal lengths.
    static float focal_x = 406.35f, focal_y = 426.0f;
    // The title's own scene (its Ratchet and what is about him, a list of their own too) is the
    // world's: only what the menu's camera, at its fixed place, looks at is the menu's.
    if (lv < 0 && !(view.camera_position[0] == 256.0f && view.camera_position[1] == 256.0f && view.camera_position[2] == 64.0f)) {
        return;
    }
    const float width = 2.0f * view.focal_x * view.tan_half_fov_x, height = 2.0f * view.focal_y * view.tan_half_fov_y;
    // (The vendor's monitors are 512 wide too, but 128 tall: boot109's tiny salesman.)
    if (width > 500.0f && width < 524.0f && height > 300.0f) {
        focal_x = view.focal_x;
        focal_y = view.focal_y;
    }
    const std::uint32_t bank = read_light_bank(ram, ram_size);
    for (int i = 0; i < count; ++i) {
        const std::uint32_t m = list + static_cast<std::uint32_t>(i) * 0x100u;
        if (m + 0x100 > ram_size || ram[m + 0x20] >= 0x80 || (ram[m + 0x34] & 0x81) != 0) {
            continue;
        }
        const auto live = openrac::game::rac1::read_live_moby(span, m);
        if (!live || g_own.size() >= 2 * OPENRAC_GS_OWN) {
            continue;
        }
        OwnMoby w;
        w.at = at;
        w.address = m;
        w.o.class_id = live->class_id;
        w.o.alpha = std::min<std::uint32_t>(ram[m + 0x23], 0x80u);
        read_light(ram, bank, m, w.o.light);
        for (int k = 0; k < 16; ++k) {
            w.o.matrix[k] = live->matrix[static_cast<std::size_t>(k)];
        }
        for (std::size_t k = 0; k < 3; ++k) {
            w.o.eye[k] = view.camera_position[k];
            w.o.forward[k] = view.forward[k];
            w.o.left[k] = view.left[k];
            w.o.up[k] = view.up[k];
        }
        w.o.focal_x = focal_x;
        w.o.focal_y = focal_y;
        w.o.width = width;
        w.o.height = height;
        for (const auto& j : openrac::scene::moby_palette(span, m)) {
            for (int r = 0; r < 4; ++r) {
                const float unit = r == 3 ? 1.0f / 1024.0f : 1.0f;
                for (int k = 0; k < 3; ++k) {
                    w.joints.push_back(j[r][k] * unit);
                }
            }
        }
        g_own.push_back(std::move(w));
    }
}

extern "C" void openrac_gsview_quad(const openrac_game_quad* quad) {
    if (g_quads.size() < 2 * OPENRAC_GS_QUADS) {
        g_quads.push_back(*quad);
    }
}

// Whether a box (the game's units) is wholly out of the view the game has now: its water, before it is put in
// its list. With room to spare for a list shown a tick later.
std::uint32_t g_unseen_strips, g_seen_strips;
extern "C" int openrac_gsview_unseen_box(const float low[3], const float high[3]) {
    static Camera cam;
    static int of = -2;
    static std::uint8_t was[0x3C];
    const int level = openrac_game_loaded_overlay();
    if (level < 0) {
        return 0;
    }
    const auto& a = openrac::game::rac1::rac1_addresses("rac1-pal", level);
    const std::uint8_t* ram = reinterpret_cast<const std::uint8_t*>(openrac_guest_base);
    std::uint8_t now[0x3C];
    std::memcpy(now, ram + a.camera_position, 12);
    std::memcpy(now + 12, ram + a.camera_rows, 0x30);
    if (of != level || std::memcmp(now, was, sizeof now) != 0) {
        cam = read_camera(ram, static_cast<std::uint32_t>(openrac_guest_ram_size), level, nullptr);
        std::memcpy(was, now, sizeof now);
        of = level;
    }
    if (!cam.valid) {
        return 0;
    }
    float d[3], half[3];
    for (int i = 0; i < 3; ++i) {
        half[i] = (high[i] - low[i]) * 0.5f;
        d[i] = low[i] + half[i] - cam.eye[i];
    }
    // The box against the view's sides, each turned a little outwards.
    const auto past = [&](const float* n) {
        const float at = d[0] * n[0] + d[1] * n[1] + d[2] * n[2];
        const float reach = half[0] * std::fabs(n[0]) + half[1] * std::fabs(n[1]) + half[2] * std::fabs(n[2]);
        return at + reach < -2.0f;
    };
    const float tx = cam.tan_x * 1.2f, ty = cam.tan_y * 1.2f;
    float n[5][3];
    for (int i = 0; i < 3; ++i) {
        n[0][i] = cam.forward[i];
        n[1][i] = cam.forward[i] * tx + cam.left[i];
        n[2][i] = cam.forward[i] * tx - cam.left[i];
        n[3][i] = cam.forward[i] * ty + cam.up[i];
        n[4][i] = cam.forward[i] * ty - cam.up[i];
    }
    for (const auto& side : n) {
        if (past(side)) {
            ++g_unseen_strips;
            return 1;
        }
    }
    ++g_seen_strips;
    return 0;
}

// The same of `count` places, three floats each.
extern "C" int openrac_gsview_unseen(const float* places, int count) {
    if (count <= 0) {
        return 0;
    }
    float low[4], high[4];
    // The last alone: four floats are read of each of the others.
    const float* end = places + 3 * (count - 1);
    __m128 l = _mm_setr_ps(end[0], end[1], end[2], 0.0f), h = l;
    for (const float* p = places; p < end; p += 3) {
        const __m128 at = _mm_loadu_ps(p);
        l = _mm_min_ps(at, l);
        h = _mm_max_ps(at, h);
    }
    _mm_storeu_ps(low, l);
    _mm_storeu_ps(high, h);
    return openrac_gsview_unseen_box(low, high);
}

extern "C" void openrac_gsview_particle(
    const std::uint8_t* record, std::uint32_t pixels, std::uint32_t clut, int log2_side
) {
    if (g_particles.size() < 2048) {
        Particle& p = g_particles.emplace_back();
        p.r = record;
        p.pixels = pixels;
        p.clut = clut;
        p.log2_side = log2_side;
    }
}

extern "C" void openrac_gsview_glint(
    const float* place, int bright, float turn, float size, std::uint64_t tex0, std::uint32_t source, std::uint32_t pixels,
    std::uint32_t clut
) {
    if (g_glints.size() < 16) {
        Glint& g = g_glints.emplace_back();
        std::memcpy(g.place, place, sizeof g.place);
        g.turn = turn;
        g.size = size;
        g.bright = bright;
        g.q = {};
        g.q.tex0 = tex0;
        g.q.source = source;
        g.q.pixels = pixels;
        g.q.clut = clut;
    }
}

// The marks the next frame's list is searched for: every moby waiting.
static void set_marks(State& s) {
    auto& marks = s.translator.marks();
    marks.clear();
    for (std::size_t i = 0; i < g_own.size(); ++i) {
        marks.push_back({g_own[i].at, static_cast<std::uint32_t>(i) + 1});
    }
}

// Those the frame's list held go with it (g_world.own, their joints after the world's), when it is
// handed over; the rest wait for theirs, a few frames at most.
static void take_own(State& s, bool keep) {
    g_own_slot.assign(g_own.size() + 1, 0);
    if (keep) {
        g_world.own_count = 0;
    }
    for (const Mark& mk : s.translator.marks()) {
        OwnMoby& w = g_own[mk.id - 1];
        if (mk.word == ~0u) {
            ++w.age;
            continue;
        }
        w.age = 1000;
        const std::size_t joints = w.joints.size() / 12;
        if (!keep || g_world.own_count == OPENRAC_GS_OWN || g_world.joint_count + joints > OPENRAC_GS_JOINTS) {
            continue;
        }
        openrac_gs_own& o = g_world.own[g_world.own_count++];
        o = w.o;
        o.palette_first = static_cast<std::uint16_t>(g_world.joint_count);
        o.palette_joints = static_cast<std::uint16_t>(joints);
        if (joints != 0) {
            std::memcpy(g_world.joints[g_world.joint_count], w.joints.data(), joints * 12 * sizeof(float));
        }
        g_world.joint_count += static_cast<std::uint32_t>(joints);
        g_own_slot[mk.id] = g_world.own_count;
    }
}
#endif

#if defined(OPENRAC_XBOX)
// How long a list waits for the picture to take the one before it, in milliseconds (for a debugger); the
// lists thrown away since the last report.
extern "C" {
volatile int openrac_xbox_list_patience = 5;
}
static unsigned g_lists_lost;
#endif

extern "C" void openrac_gsview_frame(
    const std::uint8_t* ram, std::uint32_t ram_size, std::uint32_t tag, long frame_number
) {
    State& s = state();
#if defined(OPENRAC_XBOX)
    // The picture has not taken the last frame yet (it is behind): reading the world, posing and
    // handing a new frame over would only replace that one, and the list's uploads can wait. The
    // time goes to the picture instead.
    // A boot picture comes in one frame, and the game then loads for seconds: it goes over a frame
    // still waiting, never dropped for it.
    bool behind = openrac_xbox_gs_waiting() != 0 && g_boot_rows == 0 && openrac_xbox_gs_snapshot_wanted() == 0;
    // The drawing thread is below the game's: where the game alone takes the whole processor (a
    // crowd of enemies: 19 ms of each 17 ms tick) it got a fifteenth of it, and the screen moved
    // once a second (boot106). A frame that has waited 80 ms is given up to 40 ms: the game runs
    // slower for it, as the PS2's does, and the picture keeps coming.
    {
        static std::chrono::steady_clock::time_point since;
        static bool waiting = false;
        const auto now = std::chrono::steady_clock::now();
        // The list is built: thrown away, its tenth of a tick was for nothing, and in a fight one in four was
        // (boot156: 550 lists for 410 pictures). The drawing thread is often about to take the one waiting: a
        // few milliseconds are given it, which are its own to finish in.
        for (int ms = 0; behind && !waiting && ms < openrac_xbox_list_patience; ++ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            behind = openrac_xbox_gs_waiting() != 0;
        }
        g_lists_lost += behind ? 1 : 0;
        if (!behind) {
            waiting = false;
        } else if (!waiting) {
            waiting = true;
            since = now;
        } else if (now - since > std::chrono::milliseconds(80)) {
            while (behind && std::chrono::steady_clock::now() - now < std::chrono::milliseconds(40)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                behind = openrac_xbox_gs_waiting() != 0;
            }
            if (!behind) {
                waiting = false;
            }
        }
    }
#endif
    const std::uint64_t t0 = cycles();
    if (g_world.quads == nullptr) {
        g_world.quads = g_first_quads;
        g_world.joints = g_first_joints;
    }
#if defined(OPENRAC_XBOX)
    set_marks(s);
    s.translator.frame(ram, ram_size, tag, s.frame, behind);
#else
    s.translator.frame(ram, ram_size, tag, s.frame);
#endif
    g_spent_translate += cycles() - t0;
    ++s.frames;
#if defined(OPENRAC_XBOX)
    // The flight between planets has a world with no terrain, whose draw would mark its place.
    const bool flight = rac1_in_flight() != 0;
    if (flight) {
        s.world_frame = frame_number;
    }
#endif
    if (frame_number - s.world_frame <= 3) {
        place_world(s.frame);
    }
    if (s.frame.world_at >= 0 && s.frame.usual_height >= 200 && s.frame.usual_height < s.frame.height) {
        s.translator.set_height(s.frame, s.frame.usual_height);
        openrac_height_seen[0] = openrac_height_seen[0] + 1;
    } else if (s.frame.world_at >= 0 && s.frame.height == 448) {
        openrac_height_seen[1] = openrac_height_seen[1] + 1;
    }
    if (s.frames % 600 == 0) {
        const FrameStats& st = s.frame.stats;
        openrac::log::info(
            "picture: {} draws, {} primitives ({} off screen, {} frame copies left out), {} VU1 "
            "calls not drawn, {} textures ({} read back, {} found again); {} uploads ({} the same as before, {} KB written, {} pictures put in the screen){}",
            s.frame.draws.size(), st.primitives, st.offscreen, st.frame_copies, st.vu_calls,
            s.translator.texture_count(), st.textures_read, st.textures_known, st.uploads, st.uploads_same, st.upload_bytes / 1024, st.screen_pictures,
            st.chain_broken ? ", chain cut short" : ""
        );
        // At 733 MHz (the Xbox's Pentium III): microseconds a frame for each part.
        openrac::log::info(
            "picture: {} us a frame translating ({} chain words), {} reading the world, {} handing over; {} lists of 600 never drawn",
            g_spent_translate / 733 / 600, s.frame.stats.chain_words, g_spent_world / 733 / 600, g_spent_hand / 733 / 600,
            g_lists_lost
        );
        g_lists_lost = 0;
        g_spent_translate = g_spent_world = g_spent_hand = 0;
#if defined(OPENRAC_XBOX)
        // The shrubs: what the game's own renderer drew of them, and what it has hidden.
        if (g_shrub_frames != 0) {
            const int lv = g_world.level;
            const auto hiding = openrac::game::rac1::shrub_hiding(
                std::span<const std::uint8_t>(ram, ram_size), openrac::game::rac1::rac1_addresses("rac1-pal", lv),
                openrac::game::rac1::shrub_class_table(false, lv)
            );
            openrac::log::info(
                "shrubs: the game shows {} of {} a frame ({} us working that out); it hides {} classes "
                "({} shrubs) and {} more shrubs with no draw distance",
                g_shrubs_drawn / g_shrub_frames, g_shrubs_held / g_shrub_frames,
                g_spent_shrubs / 733 / g_shrub_frames, hiding.classes, hiding.class_instances, hiding.no_distance
            );
        }
        g_shrubs_drawn = g_shrubs_held = g_shrub_frames = g_spent_shrubs = 0;
#endif
    }
#if defined(OPENRAC_XBOX)
    // The world: the level the game has loaded and its camera, when the frame has one.
    const std::uint64_t t1 = cycles();
    // The title screen draws a world with no level program loaded: its own scene, which the
    // level export numbers 99 (D:\data\xbox\level_99.xlv). Its mobys and camera are the boot
    // program's (rac1_addresses: a number outside the levels' table).
    // The boot program is back after Quit Game, and the title with it (boot.c, func_0012DA38):
    // until boot124 the scene was drawn before the first level only, and the menus had a black
    // ground from there on. Between a level and the next the last one's number stays.
    const bool title = openrac_game_loaded_overlay() < 0;
    g_world.level = openrac_game_loaded_overlay();
    if (flight) {
        g_world.level = 98;  // the ships and the stars (make_levels.py)
    }
    if (g_world.level < 0 && s.frame.world_at >= 0) {
        g_world.level = 99;
    }
    // Whose copy of the camera and the mobys: a flight's are where the level it left has its own.
    const int place = flight ? openrac_game_loaded_overlay() : g_world.level;
    if (!behind) {
    g_world.world_at = s.frame.world_at;
    g_world.valid = 0;
    g_world.moby_count = 0;
    g_world.joint_count = 0;
    g_world.shadow_count = g_world.capsule_count = 0;
    g_world.shrub_count = 0;
    g_world.shrub_static = nullptr;
    g_world.shrub_static_count = 0;
    }
    if (!behind && g_world.level >= 0 && s.frame.world_at >= 0) {
        static std::vector<MobyDraw> mobys;
        Camera cam = read_camera(ram, ram_size, place, &mobys);
        // Those a menu draws at places of their own in the frame are not the world's.
        std::erase_if(mobys, [](const MobyDraw& m) {
            return std::any_of(g_own.begin(), g_own.end(), [&](const OwnMoby& w) { return w.address == m.address; });
        });
        // The title's scene: past "press start" (the New/Load menus), the boot program's camera
        // block is put back to its starting state (the eye at 256, 256, 64, the axes the world's)
        // while the game still shows the scene as the title left it: that camera, kept.
        openrac::host::GameState view_state = openrac::game::rac1::read_game_view(
            std::span<const std::uint8_t>(ram, ram_size), openrac::game::rac1::rac1_addresses("rac1-pal", place)
        );
        if (g_world.level == 99) {
            static Camera title;
            static openrac::host::GameState title_view;  // the objects' distance fades are from it too
            static bool have_title = false;
            const bool reset = cam.forward[0] == 1.0f && cam.forward[1] == 0.0f && cam.forward[2] == 0.0f
                               && cam.left[1] == 1.0f && cam.up[2] == 1.0f;
            if (!reset) {
                title = cam;
                title_view = view_state;
                have_title = true;
            } else if (have_title) {
                cam = title;
                view_state = title_view;
            }
        }
        g_world.valid = cam.valid ? 1 : 0;
        {
            // The fog (game_state.cpp read_fog): colour words at +0x230, depths at +0x218 and
            // +0x21C, F at +0x228 and +0x22C of the view context.
            const std::uint32_t vc = openrac::game::rac1::rac1_addresses("rac1-pal", place).view_context;
            if (vc + 0x240 <= ram_size) {
                std::uint32_t w[3];
                std::memcpy(w, ram + vc + 0x230, sizeof w);
                g_world.fog_colour = ((w[0] & 0xFF) << 16) | ((w[1] & 0xFF) << 8) | (w[2] & 0xFF);
                std::memcpy(&g_world.fog_near, ram + vc + 0x218, 4);
                std::memcpy(&g_world.fog_far, ram + vc + 0x21C, 4);
                std::memcpy(&g_world.fog_near_f, ram + vc + 0x228, 4);
                std::memcpy(&g_world.fog_far_f, ram + vc + 0x22C, 4);
            } else {
                g_world.fog_far_f = g_world.fog_near_f = 255.0f;
            }
        }
        g_world.moby_count = 0;
        g_world.joint_count = 0;
        const std::uint32_t bank = read_light_bank(ram, ram_size);
        for (const MobyDraw& m : mobys) {
            if (g_world.moby_count == OPENRAC_GS_MOBYS) {
                break;
            }
            g_world.palette_first[g_world.moby_count] = 0;
            g_world.palette_joints[g_world.moby_count] = 0;
            openrac_gs_moby& o = g_world.mobys[g_world.moby_count++];
            o.class_id = m.class_id;
            o.address = m.address;
            std::memcpy(o.matrix, m.matrix, sizeof o.matrix);
            // MobyProc's own distance test and fade (game/common/moby_proc.cpp, from the game's
            // view block, near plane and draw-distance cap, bit for bit): 0x80 nearer than 16
            // units inside its reach, to 0 at it, times its alpha (+0x23) >> 7; none (0) when
            // MobyProc leaves it undrawn. The PS2 brings a far moby in gradually; boot101 faded
            // from the moby's own draw distance only, and the game's cap, nearer, cut Veldin's
            // plants off while they still showed whole.
            o.fade = 0x80;
            o.effect = 0;
            o.simpler = 0;
            if (m.address + 0x100 <= ram_size) {
                read_light(ram, bank, m.address, o.light);
                const std::uint8_t* b = ram + m.address;
                const auto fade = openrac::game::rac1::moby_distance_fade(b, view_state);
                o.fade = fade ? std::min<unsigned>((static_cast<unsigned>(*fade) * b[0x23]) >> 7, 0x80u) : 0u;
                // MobyProc's blending: mode bit 0x200 adds it; one whose alpha is under its alpha
                // test's reference (0x60; a fading one's is 0x08) blends over the picture and
                // writes no depth. A blast is five balls one in another: with depth, the
                // outermost, its smoke, hid the fire in it (seen up to boot142).
                const unsigned mode = b[0x34] | b[0x35] << 8;
                o.effect = (mode & 0x200) != 0 ? 2u : fade && *fade >= 0x80 && (mode & 8) == 0 && b[0x23] < 0x60 ? 1u : 0u;
                // Its level of detail (MobyProc, docs/engine/systems/MOBY_RENDERING.md, 3): the class's low
                // packets once the near side of its sphere is deeper than +0x72 units, 192 counting as
                // the furthest there is.
                float sphere[4];
                std::memcpy(sphere, b, sizeof sphere);
                float depth = -sphere[3];
                for (int i = 0; i < 3; ++i) depth += (sphere[i] - cam.eye[i] * 1024.0f) * cam.forward[i];
                o.simpler = std::min(depth, 196608.0f) > static_cast<float>(b[0x72]) * 1024.0f ? 1u : 0u;
            }
        }
        begin_shadows(ram, ram_size, OPENRAC_DATA(0x001CAE00u), cam, g_world);
        pose_mobys(ram, ram_size, mobys, cam, flight);
        // The shrubs the game hides: a class it leaves out, a shrub whose draw distance it
        // zeroes (ShrubProc's two switches). The level file draws every shrub it has otherwise;
        // the renderer culls by the view itself. boot84 replayed all of ShrubProc here: 3 ms of
        // this thread a frame in Veldin, for no shrub it hid.
        {
            const std::uint64_t s0 = cycles();
            static std::vector<std::uint8_t> hidden;
            // Looked at every fourth picture: a thousand of them lie all over the game's memory, and a
            // level's do not change but for the odd one, now a tenth of a second later at most.
            static int looked_level = -1000, looked_place = -1000;
            static unsigned looked = 0;
            static std::uint32_t looked_table = 0, drawn = 0;
            const std::uint32_t table = flight ? 0 : openrac::game::rac1::shrub_class_table(false, g_world.level);
            if (flight || looked_level != g_world.level || looked_place != place || looked_table != table || (++looked & 3) == 0) {
                // Not in a flight, whose level's shrubs are half unloaded (boot110: 0.4 s a frame of it).
                hidden.clear();
                if (!flight) openrac::game::rac1::shrub_hidden_flags(
                    std::span<const std::uint8_t>(ram, ram_size), openrac::game::rac1::rac1_addresses("rac1-pal", place),
                    table, hidden
                );
                looked_level = flight || hidden.empty() ? -1000 : g_world.level;
                looked_place = place;
                looked_table = table;
                drawn = 0;
                for (std::size_t i = 0; i < hidden.size() && i < OPENRAC_GS_SHRUBS; ++i) {
                    g_world.shrub_alpha[i] = hidden[i] != 0 ? 0 : 0x80;
                    drawn += hidden[i] != 0 ? 0 : 1;
                }
            }
            const std::size_t n = hidden.size();
            g_world.shrub_count = n <= OPENRAC_GS_SHRUBS ? static_cast<std::uint32_t>(n) : 0;
            if (n != 0) {
                g_shrubs_drawn += drawn;
                g_shrubs_held += n;
                ++g_shrub_frames;
            }
            // Once a level: what ShrubProc's fades and billboards are worked out from (the render
            // thread's own view and these). Two buffers, so the one a frame in flight reads is
            // never the one being filled.
            static std::vector<openrac::game::rac1::ShrubStatic> statics;
            static std::vector<openrac_gs_shrub_static> posted[2];
            static std::vector<openrac::game::rac1::SwayInstance> swaying;
            static std::vector<openrac_gs_sway> posted_sway[2];
            static int posted_level = -1000, posted_slot = 0;
            static std::size_t posted_count = 0;
            if (n != 0 && (posted_level != g_world.level || posted_count != n)) {
                openrac::game::rac1::shrub_statics(
                    std::span<const std::uint8_t>(ram, ram_size), openrac::game::rac1::rac1_addresses("rac1-pal", place),
                    openrac::game::rac1::shrub_class_table(false, g_world.level), statics
                );
                if (statics.size() == n) {
                    posted_slot ^= 1;
                    auto& out = posted[posted_slot];
                    out.resize(n);
                    for (std::size_t i = 0; i < n; ++i) {
                        const auto& in = statics[i];
                        out[i] = openrac_gs_shrub_static{in.draw_distance, in.x, in.y, in.z, in.width, in.height,
                                                         in.offset, in.fade, in.billboard, {0, 0}};
                    }
                    openrac::game::rac1::sway_instances(
                        std::span<const std::uint8_t>(ram, ram_size), openrac::game::rac1::rac1_addresses("rac1-pal", place),
                        g_world.level, swaying
                    );
                    auto& wind = posted_sway[posted_slot];
                    wind.clear();
                    for (const auto& s : swaying) wind.push_back(openrac_gs_sway{s.index, s.phase, s.mode, s.tie, {0, 0}});
                    posted_level = g_world.level;
                    posted_count = n;
                }
            }
            const bool posted_ok = posted_level == g_world.level && posted_count == n && n <= OPENRAC_GS_SHRUBS;
            g_world.shrub_static = posted_ok ? posted[posted_slot].data() : nullptr;
            g_world.shrub_static_count = posted_ok ? static_cast<std::uint32_t>(n) : 0;
            g_world.sway = posted_ok ? posted_sway[posted_slot].data() : nullptr;
            g_world.sway_count = posted_ok ? static_cast<std::uint32_t>(posted_sway[posted_slot].size()) : 0;
            {
                const std::uint32_t at = openrac::game::rac1::sway_frame_counter(g_world.level);
                if (at + 4 <= ram_size) std::memcpy(&g_world.wind, ram + at, 4);
            }
            g_spent_shrubs += cycles() - s0;
        }
        for (int i = 0; i < 3; ++i) {
            g_world.eye[i] = cam.eye[i];
            g_world.forward[i] = cam.forward[i];
            g_world.left[i] = cam.left[i];
            g_world.up[i] = cam.up[i];
        }
        g_world.tan_x = cam.tan_x;
        g_world.tan_y = cam.tan_y;
    }
    take_own(s, !behind);
    take_quads(s, ram, ram_size, !behind);
    const std::uint64_t t2 = cycles();
    g_spent_world += t2 - t1;
    // Setting up the title, the game clears its frame buffers to green, a frame the PS2 does not
    // show; here it stayed up while the title's scene loaded. At the title, a frame of
    // plain fills alone is black.
    if (title && s.frame.world_at < 0
        && std::all_of(s.frame.draws.begin(), s.frame.draws.end(), [](const Draw& d) {
               return d.target == 0 && d.own == 0 && d.state.texture == 0 && !d.state.blend;
           })) {
        for (Vertex& v : s.frame.vertices) {
            v.rgba &= 0xFF000000u;
        }
    }
    // In a level the game clears to the same green before its world. Where nothing of the level is, it
    // showed: a line between Rilgar's sea and sky as the ship lands. The fog's colour there instead.
    if (g_world.valid != 0 && s.frame.world_at > 0) {
        const std::uint32_t fog = (g_world.fog_colour >> 16 & 0xFF) | (g_world.fog_colour & 0xFF00) | (g_world.fog_colour & 0xFF) << 16;
        for (int k = 0; k < s.frame.world_at && k < static_cast<int>(s.frame.draws.size()); ++k) {
            const Draw& d = s.frame.draws[static_cast<std::size_t>(k)];
            for (std::uint32_t i = 0; d.target == 0 && d.own == 0 && d.state.texture == 0 && !d.state.blend && i < d.count; ++i) {
                Vertex& v = s.frame.vertices[d.first + i];
                if ((v.rgba & 0xFF00FF) == 0 && (v.rgba & 0xFF00) != 0) {
                    v.rgba = (v.rgba & 0xFF000000u) | fog;
                }
            }
        }
    }
    hand_over(s, !behind);
    if (!behind && g_world.valid != 0 && g_world.level >= 0) {
        openrac_xbox_gs_await_level(g_world.level);
    }
    g_own.erase(std::remove_if(g_own.begin(), g_own.end(), [](const OwnMoby& w) { return w.age > 3; }), g_own.end());
    g_spent_hand += cycles() - t2;
#else
    if (std::getenv("OPENRAC_MOBY_DUMP") != nullptr && openrac_game_loaded_overlay() >= 0 && s.frame.world_at >= 0) {
        std::vector<MobyDraw> mobys;
        (void)read_camera(ram, ram_size, openrac_game_loaded_overlay(), &mobys);
    }
    for (long f : s.dump) {
        if (f == frame_number) {
            std::vector<std::uint32_t> rgb, world;
            const std::vector<std::uint32_t>* under = nullptr;
            const int lv = openrac_game_loaded_overlay();
            const char* dir = std::getenv("OPENRAC_XLV_DIR");
            if (dir != nullptr && lv >= 0 && s.frame.world_at >= 0) {
                if (s.level.number != lv) {
                    char p[512];
                    std::snprintf(p, sizeof p, "%s/level_%02d.xlv", dir, lv);
                    s.level.load(p);
                }
                std::vector<MobyDraw> mobys;
                const Camera cam = read_camera(ram, ram_size, lv, &mobys);
                render_world_soft(s.level, cam, s.frame.width, s.frame.height, world, &mobys);
                under = &world;
                openrac::log::info(
                    "world: level {} loaded {}, camera {} at {:.1f} {:.1f} {:.1f} looking {:.2f} {:.2f} {:.2f}",
                    lv, s.level.loaded(), cam.valid, cam.eye[0], cam.eye[1], cam.eye[2], cam.forward[0],
                    cam.forward[1], cam.forward[2]
                );
            }
            if (std::getenv("OPENRAC_GSVIEW_TRACE") != nullptr) {
                std::fprintf(stderr, "dump %ld: %zu draws, %zu targets, world_at %d\n", frame_number, s.frame.draws.size(),
                             s.frame.targets.size(), s.frame.world_at);
                // Each texture the frame draws with, as /tmp/gstex_<frame>_<id>.ppm (colour) and _a.pgm (alpha).
                for (const auto& d : s.frame.draws) {
                    const std::uint32_t id = d.state.texture;
                    if (id == 0 || (id & kTargetTexture) != 0) {
                        continue;
                    }
                    if (const Texture* t = s.translator.texture(id)) {
                        char name[96];
                        std::snprintf(name, sizeof name, "/tmp/gstex_%ld_%u.ppm", frame_number, id);
                        if (std::FILE* f = std::fopen(name, "wb")) {
                            std::fprintf(f, "P6\n%d %d\n255\n", t->width, t->height);
                            for (std::uint32_t px : t->rgba) {
                                const unsigned char rgb[3] = {static_cast<unsigned char>(px), static_cast<unsigned char>(px >> 8),
                                                              static_cast<unsigned char>(px >> 16)};
                                std::fwrite(rgb, 1, 3, f);
                            }
                            std::fclose(f);
                        }
                        std::snprintf(name, sizeof name, "/tmp/gstex_%ld_%u_a.pgm", frame_number, id);
                        if (std::FILE* f = std::fopen(name, "wb")) {
                            std::fprintf(f, "P5\n%d %d\n255\n", t->width, t->height);
                            for (std::uint32_t px : t->rgba) {
                                const unsigned char a = static_cast<unsigned char>(px >> 24);
                                std::fwrite(&a, 1, 1, f);
                            }
                            std::fclose(f);
                        }
                    }
                }
                for (const auto& d : s.frame.draws) {
                    const auto& v0 = s.frame.vertices[d.first];
                    std::fprintf(stderr, "  [tfx %u tcc %d key %s]", d.state.tfx, d.state.tcc ? 1 : 0,
                                 s.translator.texture_key(d.state.texture).c_str());
                    std::fprintf(stderr, "  draw target %u tex %08x count %u blend %d a%u b%u c%u d%u fix %u sc %u,%u-%u,%u zt %d/%u at %d v0 %.1f,%.1f z%.4f q%.3f uv %.3f,%.3f rgba %08x\n", d.target,
                                 d.state.texture, d.count, d.state.blend ? 1 : 0, d.state.a, d.state.b, d.state.c, d.state.d,
                                 d.state.fix, d.state.sx0, d.state.sy0, d.state.sx1, d.state.sy1, d.state.depth_test ? 1 : 0,
                                 d.state.ztst, d.state.alpha_test ? 1 : 0, v0.x, v0.y, v0.z, v0.q, v0.u, v0.v, v0.rgba);
                    if (d.count == 6) {
                        for (std::uint32_t k = 0; k < 6; ++k) {
                            const auto& vk = s.frame.vertices[d.first + k];
                            std::fprintf(stderr, "     %.1f,%.1f uv %.3f,%.3f\n", vk.x, vk.y, vk.u, vk.v);
                        }
                    }
                }
            }
            render_soft(s.frame, s.translator, rgb, under);
            char path[64];
            std::snprintf(path, sizeof(path), "/tmp/gsview_%ld.ppm", frame_number);
            write_ppm(path, rgb, s.frame.width, s.frame.height);
        }
    }
#endif
}
