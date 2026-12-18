// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The Xbox port's 3D world: a level converted for the Xbox (xbox/tools/make_levels.py,
// level_NN.xlv) read whole into memory, the camera the game holds in its memory, and the
// instances that camera can see. A backend draws them: Direct3D 8 with the hardware's transform on
// the Xbox (xbox/platform/world_d3d.c), the software rasteriser's world half on the 32-bit Linux
// stand-in (render_world_soft), which is how the camera and the conversion are checked off the
// console. The layouts here are the file's (make_levels.py documents them).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace openrac::gsview {

#pragma pack(push, 1)
struct XlvHeader {
    char magic[4];  // "OXLV"
    std::uint32_t version, level, background;
    struct Section {
        std::uint32_t count, offset;
    } textures, vertices, indices, meshes, submeshes, instances, colours, moby_classes;
};
struct XlvTexture {
    std::uint16_t width, height;
    std::uint8_t format;  // 1 R5G6B5, 2 A4R4G4B4
    std::uint8_t flags;   // 1 clamp u, 2 clamp v
    std::uint16_t pad;
    std::uint32_t offset, bytes;
};
struct XlvVertex {
    float x, y, z;
    std::uint32_t colour;  // 0xAARRGGBB, the chip's units (0x80 is 1.0)
    float u, v;
};
struct XlvMesh {
    std::uint32_t first_submesh, submeshes;
    float centre[3], radius;
};
struct XlvSubmesh {
    std::uint32_t first_vertex, vertices, first_index, indices;
    std::int16_t texture;
    std::uint8_t alpha;  // 0 opaque, 1 cut out, 2 blended
    std::uint8_t pad;
};
struct XlvInstance {
    std::uint32_t mesh;
    std::uint8_t kind;  // 0 terrain, 1 tie, 2 shrub, 3 sky
    std::uint8_t pad[3];
    float matrix[16];  // column-major, game units, Z up
    float centre[3], radius;
    float draw_distance;
    std::uint32_t first_colour;  // 0xFFFFFFFF: the mesh's own colours
};
struct XlvMobyClass {
    std::uint32_t class_id, mesh;
    float scale;  // the mesh is drawn at the moby's matrix times this
};
#pragma pack(pop)
static_assert(sizeof(XlvMobyClass) == 12);
static_assert(sizeof(XlvVertex) == 24 && sizeof(XlvInstance) == 96 && sizeof(XlvSubmesh) == 20);

// A level file read whole; its tables point into the bytes.
struct Level {
    std::vector<std::uint8_t> bytes;
    const XlvHeader* header = nullptr;
    const XlvTexture* textures = nullptr;
    const XlvVertex* vertices = nullptr;
    const std::uint16_t* indices = nullptr;
    const XlvMesh* meshes = nullptr;
    const XlvSubmesh* submeshes = nullptr;
    const XlvInstance* instances = nullptr;
    const std::uint32_t* colours = nullptr;
    const XlvMobyClass* moby_classes = nullptr;
    int number = -1;

    // The class table's entry for a moby class, or null.
    const XlvMobyClass* moby_class(int class_id) const;

    // Reads `path`; false (and the level emptied) when it is missing or not a level of this
    // version.
    bool load(const std::string& path);
    bool loaded() const { return header != nullptr; }
};

// The game's camera, from its memory (game/rac1/game_state.cpp's read).
struct Camera {
    bool valid = false;
    float eye[3] = {0, 0, 0};
    float forward[3] = {1, 0, 0}, left[3] = {0, 1, 0}, up[3] = {0, 0, 1};
    float tan_x = 0.63f, tan_y = 0.48f;  // tangents of half the fields of view
    float near_plane = 0.1f, far_plane = 2000.0f;
};

// A moby the running game holds: its class, its matrix (column-major, game units, its scale
// included) and its bounding sphere (world centre and radius; radius 0: none).
struct MobyDraw {
    std::uint32_t address;  // the moby's record in game memory
    std::int32_t class_id;
    float matrix[16];
    float sphere[4];
};

// Reads the camera of `level` (the loaded overlay, -1 for the boot program's) from game memory,
// and into `mobys`, when it is given, the live mobys the game's moby renderer draws this frame.
Camera read_camera(const std::uint8_t* ram, std::size_t ram_size, int level,
                   std::vector<MobyDraw>* mobys = nullptr);

// The 4x4 row-vector matrices (D3D's convention: p' = p * M) of the camera's view (game space to
// the camera's: x right, y up, z forward) and of its projection to clip space (z 0..1 from the
// near plane to the far one).
void view_matrix(const Camera& c, float out[16]);
void projection_matrix(const Camera& c, float out[16]);

// The instances the camera can see: within the view's cone and their draw distance, the sky's
// shells first; their indices, into `out`.
void visible_instances(const Level& level, const Camera& c, std::vector<std::uint32_t>& out);

// The 32-bit Linux stand-in's check: the level drawn from the camera into `rgb` (`width` x
// `height`, R in the low byte, cleared to the level's background), nearest sampling, depth tested.
void render_world_soft(const Level& level, const Camera& c, int width, int height,
                       std::vector<std::uint32_t>& rgb, const std::vector<MobyDraw>* mobys = nullptr);


}  // namespace openrac::gsview
