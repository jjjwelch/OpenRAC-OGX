// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// A software rasteriser for gs_view's frames: how the Xbox's picture is checked on the 32-bit
// Linux stand-in (OPENRAC_GSVIEW_DUMP=frame,frame,... writes /tmp/gsview_<frame>.ppm). It follows
// the rules the Direct3D 8 backend follows (gs_d3d.cpp): texel x vertex x 2 for colour and alpha
// (the texture's alpha already doubled), the chip's blend (A - B) * C + D with As doubled, alpha
// test against AREF doubled, the scissor, depth bigger-nearer. Nearest sampling.

#include "xbox/gfx/gs_soft.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace openrac::gsview {
namespace {

struct Px {
    float r, g, b, a;  // 0..1; a is the backend's alpha (the chip's doubled)
};

Px unpack(std::uint32_t c) {
    return {(c & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, ((c >> 16) & 0xFF) / 255.0f,
            ((c >> 24) & 0xFF) / 255.0f};
}

bool test(std::uint8_t atst, float a, float ref) {
    switch (atst) {
        case 0: return false;
        case 1: return true;
        case 2: return a < ref;
        case 3: return a <= ref;
        case 4: return std::fabs(a - ref) < 0.5f / 255.0f;
        case 5: return a >= ref;
        case 6: return a > ref;
        default: return std::fabs(a - ref) >= 0.5f / 255.0f;
    }
}

}  // namespace

struct Buf {
    int w = 0, h = 0;
    std::vector<Px> px;
    std::vector<float> z;
    std::vector<std::uint32_t> as_texture;  // its picture as a texture's texels, when sampled
};

void render_soft(const Frame& f, const Translator& t, std::vector<std::uint32_t>& rgb,
                 const std::vector<std::uint32_t>* under) {
    Buf screen;
    screen.w = f.width;
    screen.h = f.height;
    screen.px.assign(static_cast<std::size_t>(screen.w) * screen.h, Px{0, 0, 0, 0});
    if (under != nullptr && under->size() == screen.px.size()) {
        for (std::size_t i = 0; i < screen.px.size(); ++i) {
            const std::uint32_t c = (*under)[i];
            screen.px[i] = Px{(c & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, ((c >> 16) & 0xFF) / 255.0f, 1.0f};
        }
    }
    screen.z.assign(screen.px.size(), 0.0f);
    std::vector<std::pair<std::uint32_t, Buf>> targets;
    for (const Target& tg : f.targets) {
        Buf b;
        b.w = tg.width;
        b.h = tg.height;
        b.px.assign(static_cast<std::size_t>(b.w) * b.h, Px{0, 0, 0, 0});
        b.z.assign(b.px.size(), 0.0f);
        targets.emplace_back(tg.fbp, std::move(b));
    }
    auto target_buf = [&](std::uint32_t fbp) -> Buf* {
        for (auto& [p, b] : targets) {
            if (p == fbp) {
                return &b;
            }
        }
        return nullptr;
    };

    for (std::size_t di = 0; di < f.draws.size(); ++di) {
        const Draw& d = f.draws[di];
        // Under a world: what the frame drew before it (its clear) is under the world already.
        if (under != nullptr && f.world_at >= 0 && di < static_cast<std::size_t>(f.world_at) && d.target == 0) {
            continue;
        }
        const DrawState& s = d.state;
        Buf& out_buf = d.target == 0 ? screen : *target_buf(d.target - 1);
        const int W = out_buf.w, H = out_buf.h;
        std::vector<Px>& fb = out_buf.px;
        std::vector<float>& zb = out_buf.z;
        Texture target_tex;
        const Texture* tex = nullptr;
        if (s.texture == kSnapshotTexture) {
            continue;  // the Xbox's copy of its screen: none here
        }
        if (s.texture & kTargetTexture) {
            if (Buf* b = target_buf(s.texture & ~kTargetTexture)) {
                target_tex.width = b->w;
                target_tex.height = b->h;
                target_tex.rgba.resize(b->px.size());
                for (std::size_t i = 0; i < b->px.size(); ++i) {
                    const Px& p = b->px[i];
                    target_tex.rgba[i] = static_cast<std::uint32_t>(p.r * 255.0f + 0.5f)
                                         | static_cast<std::uint32_t>(p.g * 255.0f + 0.5f) << 8
                                         | static_cast<std::uint32_t>(p.b * 255.0f + 0.5f) << 16
                                         | static_cast<std::uint32_t>(p.a * 255.0f + 0.5f) << 24;
                }
                tex = &target_tex;
            }
        } else if (s.texture != 0) {
            tex = t.texture(s.texture);
        }
        if (d.lines) {
            continue;  // lines: not drawn by this checker
        }
        for (std::uint32_t k = 0; k + 2 < d.count + 0; k += 3) {
            const Vertex& v0 = f.vertices[d.first + k];
            const Vertex& v1 = f.vertices[d.first + k + 1];
            const Vertex& v2 = f.vertices[d.first + k + 2];
            const float area = (v1.x - v0.x) * (v2.y - v0.y) - (v2.x - v0.x) * (v1.y - v0.y);
            if (std::fabs(area) < 1e-6f) {
                continue;
            }
            int x0 = static_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x})));
            int x1 = static_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x})));
            int y0 = static_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y})));
            int y1 = static_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y})));
            x0 = std::max<int>(x0, s.sx0);
            y0 = std::max<int>(y0, s.sy0);
            x1 = std::min<int>({x1, s.sx1, W - 1});
            y1 = std::min<int>({y1, s.sy1, H - 1});
            for (int y = std::max(y0, 0); y <= y1; ++y) {
                for (int x = std::max(x0, 0); x <= x1; ++x) {
                    // The pixel's sample point: its top-left corner, as the chip's.
                    const float px = static_cast<float>(x), py = static_cast<float>(y);
                    float w0 = ((v1.x - px) * (v2.y - py) - (v2.x - px) * (v1.y - py)) / area;
                    float w1 = ((v2.x - px) * (v0.y - py) - (v0.x - px) * (v2.y - py)) / area;
                    float w2 = 1.0f - w0 - w1;
                    if (w0 < 0 || w1 < 0 || w2 < 0) {
                        continue;
                    }
                    const float z = w0 * v0.z + w1 * v1.z + w2 * v2.z;
                    const std::size_t at = static_cast<std::size_t>(y) * W + x;
                    if (s.depth_test) {
                        const bool pass = s.ztst == 0 ? false : s.ztst == 2 ? z >= zb[at] : s.ztst == 3 ? z > zb[at] : true;
                        if (!pass) {
                            continue;
                        }
                    }
                    auto lerp_c = [&](int sh) {
                        return (w0 * ((v0.rgba >> sh) & 0xFF) + w1 * ((v1.rgba >> sh) & 0xFF)
                                + w2 * ((v2.rgba >> sh) & 0xFF)) / 255.0f;
                    };
                    Px c{lerp_c(0), lerp_c(8), lerp_c(16), lerp_c(24)};
                    Px out = c;
                    // Untextured: the vertex's alpha doubled, as the backend's TFACTOR stage does.
                    out.a = std::min(c.a * 2.0f, 1.0f);
                    if (tex != nullptr && !tex->rgba.empty()) {
                        // Perspective: u, v were divided by q; q interpolates linearly.
                        const float iq = w0 * v0.q + w1 * v1.q + w2 * v2.q;
                        float u = (w0 * v0.u * v0.q + w1 * v1.u * v1.q + w2 * v2.u * v2.q) / iq;
                        float v = (w0 * v0.v * v0.q + w1 * v1.v * v1.q + w2 * v2.v * v2.q) / iq;
                        int tx = static_cast<int>(std::floor(u * tex->width));
                        int ty = static_cast<int>(std::floor(v * tex->height));
                        tx = s.clamp_u ? std::clamp(tx, 0, tex->width - 1) : (tx % tex->width + tex->width) % tex->width;
                        ty = s.clamp_v ? std::clamp(ty, 0, tex->height - 1) : (ty % tex->height + tex->height) % tex->height;
                        const Px tc = unpack(tex->rgba[static_cast<std::size_t>(ty) * tex->width + tx]);
                        if (s.tfx == 1) {  // decal
                            out = Px{tc.r, tc.g, tc.b, s.tcc ? tc.a : out.a};
                        } else {
                            out.r = std::min(tc.r * c.r * 2.0f, 1.0f);
                            out.g = std::min(tc.g * c.g * 2.0f, 1.0f);
                            out.b = std::min(tc.b * c.b * 2.0f, 1.0f);
                            out.a = s.tcc ? std::min(tc.a * c.a * 2.0f, 1.0f) : out.a;
                        }
                    }
                    if (s.alpha_test && !test(s.atst, out.a, std::min(s.aref * 2, 255) / 255.0f)) {
                        continue;
                    }
                    Px& dst = fb[at];
                    if (s.blend) {
                        auto sel = [&](std::uint8_t which, float src, float dc) {
                            return which == 0 ? src : which == 1 ? dc : 0.0f;
                        };
                        const float C = s.c == 0 ? out.a : s.c == 1 ? dst.a : std::min(s.fix * 2, 255) / 255.0f;
                        out.r = std::clamp((sel(s.a, out.r, dst.r) - sel(s.b, out.r, dst.r)) * C + sel(s.d, out.r, dst.r), 0.0f, 1.0f);
                        out.g = std::clamp((sel(s.a, out.g, dst.g) - sel(s.b, out.g, dst.g)) * C + sel(s.d, out.g, dst.g), 0.0f, 1.0f);
                        out.b = std::clamp((sel(s.a, out.b, dst.b) - sel(s.b, out.b, dst.b)) * C + sel(s.d, out.b, dst.b), 0.0f, 1.0f);
                    }
                    if ((s.fbmsk & 0x00FFFFFF) != 0x00FFFFFF) {
                        dst.r = out.r;
                        dst.g = out.g;
                        dst.b = out.b;
                    }
                    if ((s.fbmsk & 0xFF000000) == 0) {
                        dst.a = out.a;
                    }
                    if (s.depth_write) {
                        zb[at] = z;
                    }
                }
            }
        }
    }
    rgb.assign(screen.px.size(), 0);
    for (std::size_t i = 0; i < screen.px.size(); ++i) {
        const auto r = static_cast<std::uint32_t>(screen.px[i].r * 255.0f + 0.5f);
        const auto g = static_cast<std::uint32_t>(screen.px[i].g * 255.0f + 0.5f);
        const auto b = static_cast<std::uint32_t>(screen.px[i].b * 255.0f + 0.5f);
        rgb[i] = r | (g << 8) | (b << 16);
    }
}

bool write_ppm(const char* path, const std::vector<std::uint32_t>& rgb, int w, int h) {
    std::FILE* out = std::fopen(path, "wb");
    if (out == nullptr) {
        return false;
    }
    std::fprintf(out, "P6\n%d %d\n255\n", w, h);
    for (std::uint32_t c : rgb) {
        const unsigned char px[3] = {static_cast<unsigned char>(c), static_cast<unsigned char>(c >> 8),
                                     static_cast<unsigned char>(c >> 16)};
        std::fwrite(px, 1, 3, out);
    }
    std::fclose(out);
    return true;
}

}  // namespace openrac::gsview
