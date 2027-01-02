// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The Xbox port's picture: the game's own GS packets, translated. Each frame the game sends its
// display list to VIF1 (openrac_game_dma_send); this walks that DMA chain, takes the GIF data its
// DIRECT commands carry (the 2D path: menus, HUD, text, fades) and turns the chip's register writes
// into a list of draws with their state, in the frame buffer's pixels. A backend draws the list:
// Direct3D 8 on the Xbox (xbox/platform/gs_d3d.cpp), a small software rasteriser on the 32-bit
// Linux stand-in (gs_soft.cpp), which is how frames are checked off the console.
//
// It keeps a model of the chip's 4 MB of local memory: texture uploads (openrac_game_load_image and
// IMAGE transfers in the list) are written there in the chip's block layout
// (renderer/textures/texture.h, swizzle::nibble_address), and a texture is read back from it by its
// TEX0 as RGBA8, cached until a write touches its pages. A texture whose memory changes after a draw
// of the same frame used it gets a new id, so every draw sees what the chip would have sampled.
//
// Targets: every full-width frame buffer is the screen (the game's draw and display buffers, one
// picture here). A narrower one is an off-screen target (the menu's panels): its draws go to a
// render target of the backend's, and a texture at its address samples that target. Draws that
// sample a full-width frame buffer (the copy of the draw buffer into the display, full-screen
// distortions) are left out (counted in FrameStats).
//
// The 3D world goes through VU1 microcode, which this does not run: in a level only the 2D path is
// drawn so far.

#pragma once

#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>

namespace openrac::gsview {

// One vertex as a backend gets it.
struct Vertex {
    float x, y;          // In frame buffer pixels (512 x 448 for PAL R&C).
    float z;             // 0..1, bigger nearer (the chip's depth over its range).
    float u, v;          // Texture coordinates, 0..1 over the texture, already divided by q.
    float q;             // The chip's Q: 1 for UV coordinates; a backend's RHW.
    std::uint32_t rgba;  // The chip's colour, R in the low byte; 0x80 is 1.0 when modulating.
};

// Blend selectors as the chip's ALPHA register has them: (A - B) * C + D.
enum : std::uint8_t { kCs = 0, kCd = 1, kZero = 2 };  // A, B, D
enum : std::uint8_t { kAs = 0, kAd = 1, kFix = 2 };   // C

// Everything a draw's pixels depend on.
struct DrawState {
    // A texture of Translator::texture(), or an off-screen target (kTargetTexture | its FBP) whose
    // picture this frame's earlier draws made; 0 for none.
    std::uint32_t texture = 0;
    bool tcc = false;           // Alpha from the texture too (else the vertex's alone).
    std::uint8_t tfx = 0;       // 0 modulate, 1 decal, 2 highlight, 3 highlight2.
    bool linear = false;        // Bilinear magnification.
    bool clamp_u = false, clamp_v = false;
    bool blend = false;  // ABE: blended by `a`..`fix`.
    std::uint8_t a = 0, b = 1, c = 0, d = 1, fix = 0x80;
    bool alpha_test = false;   // Pixels failing `atst` against `aref` are dropped.
    std::uint8_t atst = 1;     // gs::AlphaTest's values.
    std::uint8_t aref = 0;     // In the chip's units (0x80 = 1.0).
    bool depth_test = false;   // Tested `ztst` (gs::DepthTest's values) against the buffer.
    std::uint8_t ztst = 1;
    bool depth_write = false;
    std::uint32_t fbmsk = 0;   // Colour bits not written (the chip's FRAME.FBMSK).
    std::uint16_t sx0 = 0, sy0 = 0, sx1 = 511, sy1 = 447;  // Scissor, inclusive.

    bool operator==(const DrawState&) const = default;
};

// A texture id that names an off-screen target's picture.
constexpr std::uint32_t kTargetTexture = 0x80000000u;
// The texture id of the picture the screen showed when the game read its frame buffer back (the
// backend keeps it: OPENRAC_GS_SNAPSHOT), sampled over u and v from 0 to 1.
constexpr std::uint32_t kSnapshotTexture = 0xFFFFFFFFu;

// An off-screen target: kTargetWidth x kTargetHeight pixels, whatever width the game gives its
// frame (one page holds panels of 128, 256 and 512 in the same frame: the save screen's).
struct Target {
    std::uint32_t fbp = 0;  // Its frame buffer page.
    int width = 0, height = 0;
};
constexpr int kTargetWidth = 512;
constexpr int kTargetHeight = 512;

// A run of triangles (or lines) drawn with one state.
struct Draw {
    std::uint32_t target = 0;  // 0: the screen; else the FBP of an off-screen target, plus 1.
    DrawState state;
    bool lines = false;        // Line list; else triangle list.
    std::uint32_t own = 0;     // Not 0: no vertices, the menu's moby Mark::id here (its own list).
    std::uint32_t first = 0;   // First vertex in Frame::vertices.
    std::uint32_t count = 0;   // Vertices: a multiple of 3 (2 for lines).
};

// A triangle strip in the game's world (func_L00_001FDE48's packets): Frame::strip_vertices from
// `first`, and the state the GS had for it.
struct StripVertex {
    float x, y, z;       // The game's units.
    std::uint32_t argb;  // The backend's order: B low; 0x80 whole.
    float s, t;
};
// The frame's strip vertices, malloc'd: the backend takes them whole and gives back an old frame's
// room (Batalia's sea is 100 KB a picture, copied twice more until boot143).
struct StripVertices {
    StripVertex* at = nullptr;
    std::uint32_t count = 0, room = 0;
    StripVertices() = default;
    StripVertices(const StripVertices&) = delete;
    StripVertices& operator=(const StripVertices&) = delete;
    ~StripVertices() { std::free(at); }
    // `n` more, not cleared; null with no memory for them.
    StripVertex* more(std::uint32_t n) {
        if (count + n > room) {
            const std::uint32_t to = (std::max(count + n, room + room / 2) + 1023u) & ~1023u;
            auto* grown = static_cast<StripVertex*>(std::realloc(at, to * sizeof(StripVertex)));
            if (grown == nullptr) {
                return nullptr;
            }
            at = grown;
            room = to;
        }
        count += n;
        return at + (count - n);
    }
};
constexpr std::size_t kStrips = 256, kStripVertices = 16384;  // at most, a frame
struct Strip {
    std::uint32_t first = 0, count = 0;
    DrawState state;
    bool fogged = false;  // PRIM.FGE
    float sphere[4] = {};  // Its middle and its reach round it.
    std::uint32_t sheet = 0;  // Not 0: no vertices here, the kept sheet (xbox_sheets.h) of this number less 1,
    float du = 0.0f, dv = 0.0f;  // its texture scrolled so far.
};

// What a frame left out or found, for the log.
struct FrameStats {
    std::uint32_t gif_qwords = 0;
    std::uint32_t primitives = 0;
    std::uint32_t offscreen = 0;     // Primitives drawn into a narrow off-screen target.
    std::uint32_t frame_copies = 0;  // Primitives sampling a frame buffer.
    std::uint32_t uploads = 0;       // IMAGE transfers in the list.
    std::uint32_t uploads_same = 0;  // ...of them the same as last time at their place (skipped).
    std::uint32_t upload_bytes = 0;
    std::uint32_t textures_read = 0;   // Textures read back from the chip's memory.
    std::uint32_t textures_known = 0;  // ...found the same as a version read before instead.
    std::uint32_t screen_pictures = 0; // Pictures put straight into the screen's memory, drawn.
    std::uint32_t chain_words = 0;   // Words of the DMA chain walked.  // Bytes the transfers wrote (the skipped ones not counted).
    std::uint32_t vu_calls = 0;      // MSCAL/MSCNT: VU1 work not drawn (the 3D world).
    bool chain_broken = false;       // The walk stopped on a bad tag.
};

// One frame's draws.
struct Frame {
    int width = 512, height = 448;  // The frame buffer's size.
    int usual_height = 0;  // The lines of the last frames, when this one does not show its own (0: not known).
    std::vector<Vertex> vertices;
    std::vector<Draw> draws;
    std::vector<Target> targets;  // The off-screen targets drawn into this frame.
    // Where the game drew its world (the port's world marker, kWorldMarker, in the 2D path): the
    // draws before this index go under the world (the frame's clear), the rest over it; -1 when
    // the frame has no world.
    int world_at = -1;
    // The draws before the first VU1 program the frame starts (-1: it starts none): the world is
    // drawn from there on, so what comes later, however plain, is over it.
    int first_vu = -1;
    // The strips the game sent its VU1 strip program (water, seas, lava, overlays with scrolling
    // textures, trails: docs/engine/systems/WORLD_ANIMATION.md), as they were at that moment.
    std::vector<Strip> strips;
    StripVertices strip_vertices;
    FrameStats stats;
};

// A texture read back from the chip's memory, RGBA8 with the chip's alpha doubled (0x80 -> 0xFF,
// so a backend's alpha is 1.0 where the chip's is), R in the low byte.
struct Texture {
    int width = 0, height = 0;         // Powers of two.
    std::vector<std::uint32_t> rgba;   // width * height texels.
    std::uint32_t version = 0;         // Changes when the texels do: a backend uploads again.
};

// A place in the display list (the address its next packet was to go at) where the game drew a moby
// with a list of its own, and the number a Draw names it by (Draw::own).
struct Mark {
    std::uint32_t at = 0, id = 0;
    std::uint32_t word = ~0u;  // The translator's: where the walk came by it.
};

class Translator {
public:
    Translator();
    ~Translator();

    // The marks to look for in the next frame's list, and after it: those it came by have `word` set.
    std::vector<Mark>& marks();

    // A texture upload the game made outside the list (openrac_game_load_image): `pixels` in raster
    // order of `psm`, a w x h rectangle at (x, y) of the buffer at block `bp`, `bw` 64-pixel units.
    void upload(
        std::uint32_t bp, std::uint32_t bw, std::uint8_t psm, int x, int y, int w, int h,
        const std::uint8_t* pixels
    );

    // A picture the port hands over as RGBA (openrac_game_load_picture), used for a texture at
    // block `bp` in place of what the memory holds; forget() drops it.
    void picture(std::uint32_t bp, int w, int h, const std::uint8_t* rgba);
    void forget(std::uint32_t bp);

    // Translates the display list whose DMA chain starts at `tag` in the game's main RAM (`ram`,
    // `ram_size` bytes; chain addresses are masked into it). `out` is replaced.
    // `unseen`: the frame will not be shown; its draws then name no textures, and what it uploads is
    // put in the memory when it is next looked at.
    void frame(const std::uint8_t* ram, std::uint32_t ram_size, std::uint32_t tag, Frame& out, bool unseen = false);

    // A texture a draw names, or null.
    const Texture* texture(std::uint32_t id) const;
    // The texture TEX0 `tex0` names in the chip's memory as the last frame left it (its id).
    std::uint32_t texture_at(std::uint64_t tex0);
    // The frame's lines, known better by the caller: what covers the whole of it goes with them (a
    // pause's first frame, sized for 448 lines and then shown as 416, had its picture too tall: it
    // dropped for a moment).
    void set_height(Frame& f, int lines);
    // The frame translated last goes to the picture: what it draws with stays as it is until two
    // more have gone.
    void handed_over();
    // What decides a texture's texels (TEX0's bits and TEXA's, as text), for traces.
    // Lets the texels of `id` go once they are sent: its hash still finds it again.
    void forget_texels(std::uint32_t id);
    std::string texture_key(std::uint32_t id) const;

    // How many textures are cached.
    std::size_t texture_count() const;

    // The ids of textures dropped since the last call (unused for a while): a backend releases its
    // copies of them.
    std::vector<std::uint32_t> take_evicted();

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

}  // namespace openrac::gsview
