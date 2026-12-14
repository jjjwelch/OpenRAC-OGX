// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// gs_view's entry points for the game host (game/common/program/game_host.cpp, OPENRAC_GS_VIEW):
// texture uploads, the port's pictures and each frame's display list go to one Translator. On the
// Xbox each translated frame, with the textures the render thread has not got yet, goes to the
// mailbox (openrac/xbox_gs.h). On the 32-bit Linux stand-in, OPENRAC_GSVIEW_DUMP=frame,frame,...
// writes those frames to /tmp/gsview_<frame>.ppm through the software rasteriser (gs_soft.h).
// Every 600 frames a line of the frame's figures goes to the log.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "common/log.h"
#include "xbox/gfx/gs_view.h"

#if defined(OPENRAC_XBOX)
#include "openrac/xbox_gs.h"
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
#if !defined(OPENRAC_XBOX)
    std::vector<long> dump;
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
std::vector<openrac_gs_target> g_targets;

void hand_over(State& s) {
    // The textures this frame draws with that the render thread has not got in this version.
    for (std::uint32_t id : s.translator.take_evicted()) {
        s.sent.erase(id);
        openrac_xbox_gs_evict(id);
    }
    for (const Draw& d : s.frame.draws) {
        const std::uint32_t id = d.state.texture;
        if (id == 0 || (id & kTargetTexture) != 0) {
            continue;
        }
        const Texture* t = s.translator.texture(id);
        if (t == nullptr || t->rgba.empty()) {
            continue;
        }
        auto it = s.sent.find(id);
        if (it == s.sent.end() || it->second != t->version) {
            openrac_xbox_gs_upload(id, t->width, t->height, t->rgba.data());
            s.sent[id] = t->version;
        }
    }
    g_draws.resize(s.frame.draws.size());
    for (std::size_t i = 0; i < s.frame.draws.size(); ++i) {
        const Draw& d = s.frame.draws[i];
        const DrawState& st = d.state;
        openrac_gs_draw& o = g_draws[i];
        o.target = d.target;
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
        o.lines = d.lines;
        o.fbmsk = st.fbmsk;
        o.sx0 = st.sx0;
        o.sy0 = st.sy0;
        o.sx1 = st.sx1;
        o.sy1 = st.sy1;
        o.first = d.first;
        o.count = d.count;
    }
    g_targets.resize(s.frame.targets.size());
    for (std::size_t i = 0; i < s.frame.targets.size(); ++i) {
        g_targets[i] = {s.frame.targets[i].fbp, s.frame.targets[i].width, s.frame.targets[i].height};
    }
    openrac_xbox_gs_submit(
        s.frame.width, s.frame.height,
        reinterpret_cast<const openrac_gs_vertex*>(s.frame.vertices.data()),
        static_cast<std::uint32_t>(s.frame.vertices.size()), g_draws.data(),
        static_cast<std::uint32_t>(g_draws.size()), g_targets.data(),
        static_cast<std::uint32_t>(g_targets.size())
    );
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

extern "C" void openrac_gsview_frame(
    const std::uint8_t* ram, std::uint32_t ram_size, std::uint32_t tag, long frame_number
) {
    State& s = state();
    s.translator.frame(ram, ram_size, tag, s.frame);
    ++s.frames;
    if (s.frames % 600 == 0) {
        const FrameStats& st = s.frame.stats;
        openrac::log::info(
            "picture: {} draws, {} primitives ({} off screen, {} frame copies left out), {} VU1 "
            "calls not drawn, {} textures{}",
            s.frame.draws.size(), st.primitives, st.offscreen, st.frame_copies, st.vu_calls,
            s.translator.texture_count(), st.chain_broken ? ", chain cut short" : ""
        );
    }
#if defined(OPENRAC_XBOX)
    (void)frame_number;
    hand_over(s);
#else
    for (long f : s.dump) {
        if (f == frame_number) {
            std::vector<std::uint32_t> rgb;
            render_soft(s.frame, s.translator, rgb);
            char path[64];
            std::snprintf(path, sizeof(path), "/tmp/gsview_%ld.ppm", frame_number);
            write_ppm(path, rgb, s.frame.width, s.frame.height);
        }
    }
#endif
}
