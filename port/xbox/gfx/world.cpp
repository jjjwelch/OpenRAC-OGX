// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The Xbox port's 3D world (world.h): the level file, the camera and the instances it sees.

#include "openrac/xbox_wide.h"
#include "xbox/gfx/world.h"

#include <algorithm>
#include <initializer_list>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>

#include "game/common/moby_proc.h"
#include "game/rac1/game_state.h"
#if !defined(OPENRAC_XBOX) && defined(OPENRAC_MOBY_POSE)
#include "scene/moby_pose.h"
#endif

namespace openrac::gsview {

bool Level::load(const std::string& path) {
    *this = Level{};
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size < static_cast<long>(sizeof(XlvHeader))) {
        std::fclose(f);
        return false;
    }
    bytes.resize(static_cast<std::size_t>(size));
    const std::size_t got = std::fread(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    if (got != bytes.size()) {
        *this = Level{};
        return false;
    }
    const auto* h = reinterpret_cast<const XlvHeader*>(bytes.data());
    auto inside = [&](const XlvHeader::Section& s, std::size_t item) {
        return s.offset <= bytes.size() && static_cast<std::uint64_t>(s.count) * item <= bytes.size() - s.offset;
    };
    if (std::memcmp(h->magic, "OXLV", 4) != 0 || h->version != 2 || !inside(h->textures, sizeof(XlvTexture))
        || !inside(h->vertices, sizeof(XlvVertex)) || !inside(h->indices, 2) || !inside(h->meshes, sizeof(XlvMesh))
        || !inside(h->submeshes, sizeof(XlvSubmesh)) || !inside(h->instances, sizeof(XlvInstance))
        || !inside(h->colours, 4) || !inside(h->moby_classes, sizeof(XlvMobyClass))) {
        *this = Level{};
        return false;
    }
    header = h;
    const std::uint8_t* b = bytes.data();
    textures = reinterpret_cast<const XlvTexture*>(b + h->textures.offset);
    vertices = reinterpret_cast<const XlvVertex*>(b + h->vertices.offset);
    indices = reinterpret_cast<const std::uint16_t*>(b + h->indices.offset);
    meshes = reinterpret_cast<const XlvMesh*>(b + h->meshes.offset);
    submeshes = reinterpret_cast<const XlvSubmesh*>(b + h->submeshes.offset);
    instances = reinterpret_cast<const XlvInstance*>(b + h->instances.offset);
    colours = reinterpret_cast<const std::uint32_t*>(b + h->colours.offset);
    moby_classes = reinterpret_cast<const XlvMobyClass*>(b + h->moby_classes.offset);
    number = static_cast<int>(h->level);
    return true;
}

const XlvMobyClass* Level::moby_class(int class_id) const {
    if (!loaded()) {
        return nullptr;
    }
    for (std::uint32_t i = 0; i < header->moby_classes.count; ++i) {
        if (static_cast<int>(moby_classes[i].class_id) == class_id) {
            return &moby_classes[i];
        }
    }
    return nullptr;
}

#if !defined(OPENRAC_XBOX)
static long g_dump_frame = 0;  // OPENRAC_MOBY_DUMP: every 600th read
#endif

// Mobys the game drew that the reads below left out, by reason (flags 0x32 zero, not live, matrix
// not a number, rows of unequal length with no scale to put back), and the class of the last.
extern "C" {
volatile std::uint32_t g_moby_left_out[4];
volatile std::int32_t g_moby_left_out_class[4];
// How many reads before a drawn moby is kept (1: boot100's one; up to 6), set from a debugger.
volatile std::uint32_t g_moby_hold = 6;
}
Camera read_camera(const std::uint8_t* ram, std::size_t ram_size, int level, std::vector<MobyDraw>* mobys) {
    Camera c;
    const auto& a = game::rac1::rac1_addresses("rac1-pal", level);
    const std::span<const std::uint8_t> span(ram, ram_size);
    const auto s = game::rac1::read_game_view(span, a);
    for (int i = 0; i < 3; ++i) {
        c.eye[i] = s.camera_position[static_cast<std::size_t>(i)];
        c.forward[i] = s.forward[static_cast<std::size_t>(i)];
        c.left[i] = s.left[static_cast<std::size_t>(i)];
        c.up[i] = s.up[static_cast<std::size_t>(i)];
    }
    c.tan_x = s.tan_half_fov_x;
#if defined(OPENRAC_XBOX)
    if (openrac_xbox_wide) {
        c.tan_x *= OPENRAC_XBOX_WIDER;
    }
#endif
    c.tan_y = s.tan_half_fov_y;
    const float f2 = c.forward[0] * c.forward[0] + c.forward[1] * c.forward[1] + c.forward[2] * c.forward[2];
    if (mobys != nullptr) {
        mobys->clear();
        // The mobys the game's moby pass drew this frame, with its own culls (group, hidden, draw
        // distance, view); one whose draw distance is 0 (the levels' volumes and blockers) too.
#if !defined(OPENRAC_XBOX)
        ++g_dump_frame;
#endif
        static std::vector<std::uint32_t> drawn, both;
        static std::vector<std::uint32_t> older[6];
        static unsigned turn = 0;
        game::rac1::drawn_mobys(span, a, drawn);
        // With those the pass drew in the six reads before, while still alive: the game draws
        // some mobys every other frame only (Veldin's stones by the path, boot47's video), and the
        // drawn marks read at times leave a moby out for several reads running (boot100-101's
        // plants and flowers at Veldin's start, classes 500, 1781, 1782, 1905, gone for a frame
        // now and then). The view is culled again when drawn. One gone from memory meanwhile
        // fails the reads below.
        both = drawn;
        for (unsigned back = 1; back <= 6 && back <= g_moby_hold; ++back) {
            for (const std::uint32_t at : older[(turn - back) % 6]) {
                // One the game has hidden since (mode bits 0x81) goes at once: Ratchet, hidden as
                // the vendor opens, was still in the picture its screen keeps of the world.
                if (ram[at + 0x20] < 0x80 && (ram[at + 0x34] & 0x81) == 0
                    && std::find(both.begin(), both.end(), at) == both.end()) {
                    both.push_back(at);
                }
            }
        }
        older[turn++ % 6] = drawn;
        for (const std::uint32_t at : both) {
            const std::uint8_t* b = ram + at;
            const std::int32_t class_here = static_cast<std::int16_t>(b[0xA6] | (b[0xA7] << 8));
            if ((b[0x32] | b[0x33]) == 0) {
                ++g_moby_left_out[0];
                g_moby_left_out_class[0] = class_here;
                continue;
            }
            const auto live = game::rac1::read_live_moby(span, at);
            if (!live) {
                ++g_moby_left_out[1];
                g_moby_left_out_class[1] = class_here;
                continue;
            }
            const auto& m = *live;
#if !defined(OPENRAC_XBOX) && defined(OPENRAC_MOBY_POSE)
            if (m.class_id == 0 && std::getenv("OPENRAC_PALETTE_DUMP") != nullptr) {
                const auto pal = openrac::scene::moby_palette(span, at);
                if (FILE* f = std::fopen(std::getenv("OPENRAC_PALETTE_DUMP"), "wb")) {
                    for (const auto& j : pal) {
                        for (int r = 0; r < 4; ++r) {
                            std::fwrite(j[r].data(), 4, 3, f);
                        }
                    }
                    std::fclose(f);
                }
            }
#endif
            MobyDraw d;
            d.address = at;
            d.class_id = m.class_id;
            bool finite = true;
            for (int i = 0; i < 16; ++i) {
                d.matrix[i] = m.matrix[static_cast<std::size_t>(i)];
                finite = finite && std::isfinite(d.matrix[i]) && std::fabs(d.matrix[i]) < 1.0e6f;
            }
            // A moby the game marks drawn whose matrix is not a number (one of Veldin's small
            // class 1060 ones): the chip draws such vertices as long streaks across the screen.
            if (!finite) {
                ++g_moby_left_out[2];
                g_moby_left_out_class[2] = m.class_id;
                continue;
            }
            // Rows of unequal lengths (the wrench in Ratchet's hand keeps rows of its own, which
            // at times are not a rotation): drawn as they are, the mesh is a long needle from
            // the moby across the screen. Each row is put back to the moby's scale.
            {
                float len[3], lo = 1e30f, hi = 0.0f;
                for (int r = 0; r < 3; ++r) {
                    len[r] = std::sqrt(d.matrix[r * 4] * d.matrix[r * 4] + d.matrix[r * 4 + 1] * d.matrix[r * 4 + 1]
                                       + d.matrix[r * 4 + 2] * d.matrix[r * 4 + 2]);
                    lo = std::fmin(lo, len[r]);
                    hi = std::fmax(hi, len[r]);
                }
                if (hi > lo * 1.05f) {
                    float scale = 0.0f;
                    std::memcpy(&scale, b + 0x2C, 4);
                    if (!(lo > 1.0e-6f) || !(scale > 0.0f) || !(scale < 1000.0f)) {
                        ++g_moby_left_out[3];
                        g_moby_left_out_class[3] = m.class_id;
                        continue;
                    }
                    for (int r = 0; r < 3; ++r) {
                        for (int k = 0; k < 3; ++k) {
                            d.matrix[r * 4 + k] *= scale / len[r];
                        }
                    }
                }
            }
            for (int i = 0; i < 4; ++i) {
                d.sphere[i] = m.world_sphere[static_cast<std::size_t>(i)];
            }
            mobys->push_back(d);
#if !defined(OPENRAC_XBOX)
            static const char* dump = std::getenv("OPENRAC_MOBY_DUMP");
            auto axis = [&](int k) {
                return std::sqrt(d.matrix[k] * d.matrix[k] + d.matrix[k + 1] * d.matrix[k + 1] + d.matrix[k + 2] * d.matrix[k + 2]);
            };
            const float lo = std::fmin(axis(0), std::fmin(axis(4), axis(8))), hi = std::fmax(axis(0), std::fmax(axis(4), axis(8)));
            bool bitnan = false;
            for (int i = 0; i < 16; ++i) {
                std::uint32_t u;
                std::memcpy(&u, &d.matrix[i], 4);
                bitnan = bitnan || ((u >> 23) & 0xFF) == 0xFF;
            }
            if (dump != nullptr && dump[0] == 'o' && (bitnan || hi > 1.5f * lo || d.matrix[3] != 0 || d.matrix[7] != 0 || d.matrix[11] != 0)) {
                std::fprintf(stderr, "odd %ld moby %u at %08x m %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.1f %.1f %.1f %.3f\n",
                             g_dump_frame, d.class_id, at, d.matrix[0], d.matrix[1], d.matrix[2], d.matrix[3], d.matrix[4], d.matrix[5],
                             d.matrix[6], d.matrix[7], d.matrix[8], d.matrix[9], d.matrix[10], d.matrix[11], d.matrix[12],
                             d.matrix[13], d.matrix[14], d.matrix[15]);
            }
            if (dump != nullptr && dump[0] != 'o' && g_dump_frame % 600 == 1) {
                auto len = [&](int k) {
                    return std::sqrt(d.matrix[k] * d.matrix[k] + d.matrix[k + 1] * d.matrix[k + 1]
                                     + d.matrix[k + 2] * d.matrix[k + 2]);
                };
                std::fprintf(stderr, "moby %4u at %08x pos %.1f %.1f %.1f axes %.3f %.3f %.3f sphere %.1f\n",
                             d.class_id, at, d.matrix[12], d.matrix[13], d.matrix[14], len(0), len(4),
                             len(8), d.sphere[3]);
            }
#endif
        }

    }
#if !defined(OPENRAC_XBOX)
    if (mobys != nullptr) {
        static const char* count_dump = std::getenv("OPENRAC_MOBY_COUNT");
        if (count_dump != nullptr) {
            std::uint32_t sum = 0;
            for (const MobyDraw& m : *mobys) {
                sum = sum * 31 + m.class_id;
            }
            std::fprintf(stderr, "mobys %zu %08x\n", mobys->size(), sum);
        }
    }
#endif
    c.valid = std::isfinite(c.eye[0]) && std::isfinite(c.eye[1]) && std::isfinite(c.eye[2]) && f2 > 0.5f
              && f2 < 1.5f;
    return c;
}

namespace {

float dot(const float* a, const float* b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

}  // namespace

void view_matrix(const Camera& c, float m[16]) {
    const float r[3] = {-c.left[0], -c.left[1], -c.left[2]};
    const float* u = c.up;
    const float* f = c.forward;
    const float rows[16] = {
        r[0], u[0], f[0], 0,
        r[1], u[1], f[1], 0,
        r[2], u[2], f[2], 0,
        -dot(c.eye, r), -dot(c.eye, u), -dot(c.eye, f), 1,
    };
    std::memcpy(m, rows, sizeof rows);
}

void projection_matrix(const Camera& c, float m[16]) {
    const float q = c.far_plane / (c.far_plane - c.near_plane);
    const float rows[16] = {
        1.0f / c.tan_x, 0, 0, 0,
        0, 1.0f / c.tan_y, 0, 0,
        0, 0, q, 1,
        0, 0, -q * c.near_plane, 0,
    };
    std::memcpy(m, rows, sizeof rows);
}

void visible_instances(const Level& level, const Camera& c, std::vector<std::uint32_t>& out) {
    out.clear();
    if (!level.loaded()) {
        return;
    }
    const float r[3] = {-c.left[0], -c.left[1], -c.left[2]};
    // The cone's side planes, as the cosine and sine of the half angles.
    const float hx = std::sqrt(1.0f + c.tan_x * c.tan_x), hy = std::sqrt(1.0f + c.tan_y * c.tan_y);
    const std::uint32_t n = level.header->instances.count;
    // The sky first.
    for (std::uint32_t i = 0; i < n; ++i) {
        if (level.instances[i].kind == 3) {
            out.push_back(i);
        }
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        const XlvInstance& in = level.instances[i];
        if (in.kind == 3) {
            continue;
        }
        const float d[3] = {in.centre[0] - c.eye[0], in.centre[1] - c.eye[1], in.centre[2] - c.eye[2]};
        const float z = dot(d, c.forward);
        if (z < -in.radius || z > c.far_plane + in.radius) {
            continue;
        }
        // Past its draw distance the game leaves it out.
        if (in.draw_distance > 0.0f && std::sqrt(dot(d, d)) > in.draw_distance + in.radius) {
            continue;
        }
        const float x = dot(d, r), y = dot(d, c.up);
        if (std::fabs(x) - z * c.tan_x > in.radius * hx || std::fabs(y) - z * c.tan_y > in.radius * hy) {
            continue;
        }
        out.push_back(i);
    }
}

// ---- The software check ----

namespace {

struct ScreenVertex {
    float x, y, w;   // pixels, and the depth (camera z)
    float u, v;      // texture coordinates
    float r, g, b, a;  // the colour, the chip's units over 128 (1.0 = 0x80)
};

std::uint32_t texel(const Level& level, int t, float u, float v) {
    const XlvTexture& tx = level.textures[t];
    const int w = tx.width, h = tx.height;
    int x = static_cast<int>(std::floor(u * w)), y = static_cast<int>(std::floor(v * h));
    x = (tx.flags & 1) ? std::clamp(x, 0, w - 1) : ((x % w) + w) % w;
    y = (tx.flags & 2) ? std::clamp(y, 0, h - 1) : ((y % h) + h) % h;
    std::uint16_t p;
    std::memcpy(&p, level.bytes.data() + tx.offset + 2 * (static_cast<std::size_t>(y) * w + x), 2);
    if (tx.format == 1) {
        const std::uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
        return 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    }
    const std::uint32_t a = (p >> 12) & 15, r = (p >> 8) & 15, g = (p >> 4) & 15, b = p & 15;
    return (a * 17) << 24 | (r * 17) << 16 | (g * 17) << 8 | (b * 17);
}

}  // namespace

void render_world_soft(const Level& level, const Camera& c, int width, int height,
                       std::vector<std::uint32_t>& rgb, const std::vector<MobyDraw>* mobys) {
    const std::uint32_t bg = level.loaded() ? level.header->background : 0;
    rgb.assign(static_cast<std::size_t>(width) * height,
               ((bg >> 16) & 0xFF) | (bg & 0xFF00) | ((bg & 0xFF) << 16));
    if (!level.loaded() || !c.valid) {
        return;
    }
    std::vector<float> depth(rgb.size(), 1e30f);
    std::vector<std::uint32_t> vis;
    visible_instances(level, c, vis);
    float view[16];
    view_matrix(c, view);
    const float sx = width / 2.0f, sy = height / 2.0f;
    std::vector<ScreenVertex> sv;

    auto draw_mesh = [&](const XlvMesh& mesh, const float* matrix, std::uint32_t colour_at, bool sky) {
        for (std::uint32_t s = 0; s < mesh.submeshes; ++s) {
            const XlvSubmesh& sub = level.submeshes[mesh.first_submesh + s];
            sv.resize(sub.vertices);
            for (std::uint32_t k = 0; k < sub.vertices; ++k) {
                const XlvVertex& v = level.vertices[sub.first_vertex + k];
                const float* m = matrix;  // column-major
                float p[3] = {
                    m[0] * v.x + m[4] * v.y + m[8] * v.z + m[12],
                    m[1] * v.x + m[5] * v.y + m[9] * v.z + m[13],
                    m[2] * v.x + m[6] * v.y + m[10] * v.z + m[14],
                };
                if (sky) {  // around the eye
                    p[0] += c.eye[0];
                    p[1] += c.eye[1];
                    p[2] += c.eye[2];
                }
                const float cx = p[0] * view[0] + p[1] * view[4] + p[2] * view[8] + view[12];
                const float cy = p[0] * view[1] + p[1] * view[5] + p[2] * view[9] + view[13];
                const float cz = p[0] * view[2] + p[1] * view[6] + p[2] * view[10] + view[14];
                ScreenVertex& o = sv[k];
                o.w = cz;
                o.x = sx + sx * cx / (cz * c.tan_x);
                o.y = sy - sy * cy / (cz * c.tan_y);
                o.u = v.u;
                o.v = v.v;
                const std::uint32_t col =
                    colour_at != 0xFFFFFFFFu ? level.colours[colour_at + k] : v.colour;
                o.r = ((col >> 16) & 0xFF) / 128.0f;
                o.g = ((col >> 8) & 0xFF) / 128.0f;
                o.b = (col & 0xFF) / 128.0f;
                o.a = ((col >> 24) & 0xFF) / 128.0f;
            }
            if (colour_at != 0xFFFFFFFFu) {
                colour_at += sub.vertices;
            }
            for (std::uint32_t t = 0; t + 2 < sub.indices; t += 3) {
                const ScreenVertex* tri[3] = {&sv[level.indices[sub.first_index + t]],
                                              &sv[level.indices[sub.first_index + t + 1]],
                                              &sv[level.indices[sub.first_index + t + 2]]};
                if (tri[0]->w < c.near_plane || tri[1]->w < c.near_plane || tri[2]->w < c.near_plane) {
                    continue;  // across the near plane: left out by this check
                }
                const float area = (tri[1]->x - tri[0]->x) * (tri[2]->y - tri[0]->y)
                                   - (tri[2]->x - tri[0]->x) * (tri[1]->y - tri[0]->y);
                if (std::fabs(area) < 1e-6f) {
                    continue;
                }
                const int x0 = std::max(0, static_cast<int>(std::floor(std::min({tri[0]->x, tri[1]->x, tri[2]->x}))));
                const int x1 = std::min(width - 1, static_cast<int>(std::ceil(std::max({tri[0]->x, tri[1]->x, tri[2]->x}))));
                const int y0 = std::max(0, static_cast<int>(std::floor(std::min({tri[0]->y, tri[1]->y, tri[2]->y}))));
                const int y1 = std::min(height - 1, static_cast<int>(std::ceil(std::max({tri[0]->y, tri[1]->y, tri[2]->y}))));
                for (int y = y0; y <= y1; ++y) {
                    for (int x = x0; x <= x1; ++x) {
                        const float px = x + 0.5f, py = y + 0.5f;
                        const float b0 = ((tri[1]->x - px) * (tri[2]->y - py) - (tri[2]->x - px) * (tri[1]->y - py)) / area;
                        const float b1 = ((tri[2]->x - px) * (tri[0]->y - py) - (tri[0]->x - px) * (tri[2]->y - py)) / area;
                        const float b2 = 1.0f - b0 - b1;
                        if (b0 < 0 || b1 < 0 || b2 < 0) {
                            continue;
                        }
                        // Perspective-correct: interpolate over 1/w.
                        const float i0 = b0 / tri[0]->w, i1 = b1 / tri[1]->w, i2 = b2 / tri[2]->w;
                        const float iw = i0 + i1 + i2;
                        const float w = 1.0f / iw;
                        const std::size_t at = static_cast<std::size_t>(y) * width + x;
                        if (!sky && w >= depth[at]) {
                            continue;
                        }
                        auto lerp = [&](float ScreenVertex::*f) {
                            return (i0 * (tri[0]->*f) + i1 * (tri[1]->*f) + i2 * (tri[2]->*f)) * w;
                        };
                        float r = lerp(&ScreenVertex::r), g = lerp(&ScreenVertex::g), b = lerp(&ScreenVertex::b),
                              a = lerp(&ScreenVertex::a);
                        if (sub.texture >= 0) {
                            const std::uint32_t tc = texel(level, sub.texture, lerp(&ScreenVertex::u), lerp(&ScreenVertex::v));
                            r *= ((tc >> 16) & 0xFF) / 255.0f;
                            g *= ((tc >> 8) & 0xFF) / 255.0f;
                            b *= (tc & 0xFF) / 255.0f;
                            a *= (tc >> 24) / 255.0f;
                        }
                        if (sub.alpha == 1 && a < 0.5f) {
                            continue;
                        }
                        const std::uint32_t d = rgb[at];
                        float dr = (d & 0xFF) / 255.0f, dg = ((d >> 8) & 0xFF) / 255.0f, db = ((d >> 16) & 0xFF) / 255.0f;
                        const float k = (sub.alpha == 2 || sky) ? std::clamp(a, 0.0f, 1.0f) : 1.0f;
                        dr = std::min(r, 1.0f) * k + dr * (1 - k);
                        dg = std::min(g, 1.0f) * k + dg * (1 - k);
                        db = std::min(b, 1.0f) * k + db * (1 - k);
                        rgb[at] = static_cast<std::uint32_t>(dr * 255) | static_cast<std::uint32_t>(dg * 255) << 8
                                  | static_cast<std::uint32_t>(db * 255) << 16;
                        if (!sky && sub.alpha != 2) {
                            depth[at] = w;
                        }
                    }
                }
            }
        }
    };

    for (std::uint32_t i : vis) {
        const XlvInstance& in = level.instances[i];
        draw_mesh(level.meshes[in.mesh], in.matrix, in.first_colour, in.kind == 3);
    }

    // The live mobys, each class's mesh at the moby's matrix.
    if (mobys != nullptr) {
        for (const MobyDraw& m : *mobys) {
            const XlvMobyClass* cls = level.moby_class(m.class_id);
            if (cls == nullptr || cls->mesh >= level.header->meshes.count) {
                continue;
            }
            const float d[3] = {m.matrix[12] - c.eye[0], m.matrix[13] - c.eye[1], m.matrix[14] - c.eye[2]};
            if (dot(d, c.forward) < -5.0f) {
                continue;
            }
            // The live matrix carries the class's scale already (the game's, read from memory).
            draw_mesh(level.meshes[cls->mesh], m.matrix, 0xFFFFFFFFu, false);
        }
    }
}

}  // namespace openrac::gsview
