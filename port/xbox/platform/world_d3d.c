/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox's 3D world: a converted level (xbox/tools/make_levels.py, D:\data\xbox\level_NN.xlv)
 * drawn with Direct3D 8's fixed-function pipeline and the hardware's transform, from the camera
 * the game holds in its memory (xbox/gfx/world.h's read, handed over with each frame).
 *
 * The render thread loads a level when the game's loaded level changes, section by section with
 * ReadFile: textures straight into swizzled 16-bit textures, vertices and the instances' colours
 * into physically contiguous memory, which vertex buffer headers (XGSetVertexBufferHeader) view
 * at each submesh's and each instance's offset, so one draw reads a class's vertices from one
 * stream and an instance's own colours from a second; indices stay in ordinary memory
 * (DrawIndexedVertices reads them there). Each frame: the instances within the view's cone and
 * their draw distances, the sky's shells first around the eye; the chip's colour units throughout
 * (MODULATE2X), cut-outs alpha tested at 0.5, blended surfaces blended. The world's depth is its
 * own (cleared to 1, LESSEQUAL); the 2D path's (reversed) is cleared again after it. */

#include <xmmintrin.h>
#include <xtl.h>
#include <xgraphics.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_wide.h"
#include "openrac/xbox_console.h"
#include "openrac/xbox_gs.h"
#include "openrac/xbox_sheets.h"
#include "openrac/xbox_textures.h"

#pragma pack(push, 1)
typedef struct {
    char magic[4];
    uint32_t version, level, background;
    struct { uint32_t count, offset; } textures, vertices, indices, meshes, submeshes, instances, colours,
        moby_classes, skins, occlusion, pvs; /* occlusion and pvs: version 4 */
} XlvHeader;
#define PVS_ALWAYS 0x7F80u /* the visibility word every mask sets: always drawn */
typedef struct {
    uint16_t width, height;
    uint8_t format, flags;
    uint16_t pad;
    uint32_t offset, bytes;
} XlvTexture;
typedef struct {
    uint32_t first_submesh, submeshes;
    float centre[3], radius;
} XlvMesh;
typedef struct {
    uint32_t first_vertex, vertices, first_index, indices;
    int16_t texture;
    uint8_t alpha;
    uint8_t glass; /* not 0: the see-through triangles of the submesh this many before, whose vertices,
                    * joints and weights they use (glass_places); the file has 0 */
} XlvSubmesh;
typedef struct {
    uint32_t mesh;
    uint8_t kind, pad[3];
    float matrix[16];
    float centre[3], radius;
    float draw_distance;
    uint32_t first_colour;
} XlvInstance;
/* What the frame's loop over the directly drawn instances reads for each, packed (the instances
 * themselves are 96 bytes apart: boot95's profile had the loop mostly waiting on memory). */
struct WordCull { /* 32 bytes: a line of the processor's cache */
    float centre[3], radius, reach; /* reach: the draw distance plus the radius, squared; 0: none */
    uint32_t ii;
    uint32_t colours;               /* 1: it has its own colours (colour_stream_first) */
    uint32_t lod;                   /* its place in lods plus 1, 0 for none */
};
typedef struct {
    uint32_t class_id, mesh;
    float scale;
    uint32_t first_skin; /* 0xFFFFFFFF: not skinned */
} XlvMobyClass;
/* level_NN.lod (make_levels.py --lods): the ties' three levels of detail. Its meshes, submeshes and
 * vertices are as the level file's, numbered from its own start. */
typedef struct {
    char magic[4]; /* OXLD */
    uint32_t version, level, instances, textures; /* the last two the level file's, to tell they go together */
    struct { uint32_t count, offset; } classes, meshes, submeshes, vertices, deltas, blends, slots, indices, ties,
        palettes, normals, ground; /* the last two from version 2 on */
} LodHeader;
struct LodClass {
    uint32_t mesh, of[3]; /* the level file's mesh, and the three that stand for it (~0: nothing to draw) */
    float near_to, mid_to, far_to, move[2], centre[3];
};
/* level_NN.mob (make_levels.py --mobs): the moby classes' meshes again, in place of the level file's: each
 * with its equal vertices merged and its triangles in the chip's order, and the simpler one the PS2 draws
 * further off. Meshes, submeshes, vertices, skins (one a vertex) and indices numbered from its own start. */
typedef struct {
    char magic[4]; /* OXMB */
    uint32_t version, level, classes, textures; /* the last two the level file's */
    struct { uint32_t count, offset; } own, meshes, submeshes, vertices, skins, indices;
} MobHeader;
struct MobClass {
    uint32_t mesh, simpler, skinned; /* simpler: ~0 for none */
};
#pragma pack(pop)
#define LOD_COLOURS 0xFFFFFFFEu /* an instance's first_colour, and its colour_stream_first: its colours are made
                                 * from its palette when it is drawn (tie_colours) */
/* A tie with its levels of detail. */
struct TieLod {
    float centre[3]; /* its class's, in the world: the PS2 goes by this one's depth */
    uint32_t ii[2];  /* the instances that stand for it in the second and the third (~0: nothing) */
    uint32_t base;   /* its instance, the first */
    uint16_t cls;
    uint16_t towards_piece[2]; /* the colours its first two levels change to, and the piece of memory they are in */
    const uint8_t *towards[2]; /* (blend_colours); NULL: not made */
};

void openrac_xbox_log_info(const char *text); /* xbox/platform/xbox_main.cpp */
extern volatile const char *openrac_xbox_render_phase; /* console.c: the step, for the watchdog */
#define PHASE(text) (openrac_xbox_render_phase = (text))

/* The skinned classes of the loaded level, for the game thread (openrac_xbox_world_skinned): the
 * count is cleared before the level goes and set once the list is filled. */
static int32_t g_skinned_ids[512];
static volatile LONG g_skinned_count;
static volatile LONG g_skinned_level = -1; /* whose list it is: asked for another level, none */

static struct {
    int number;            /* the level loaded, -1 none */
    int failed;            /* the level asked for could not be loaded */
    XlvHeader h;
    D3DTexture **textures; /* per texture, NULL when it failed */
    uint8_t *tex_flags;
    D3DPalette **palettes; /* of the textures of 256 colours (format 6: the skies), else NULL */
    /* The ties' levels of detail (lods_open). The instances that stand for a tie further off come after
     * the level's h.instances.count, all_instances in all. */
    LodHeader lh;
    struct LodClass *lod_classes;
    struct TieLod *lods;
    uint32_t lod_first_mesh, lod_first_sub, all_instances;
    /* The moby classes' own file (mobs_open): its meshes come after the level's, before the ties' levels of
     * detail; per class of the level file's the class that stands for it further off (after them in
     * moby_classes), ~0 for none. */
    MobHeader mh;
    int mobs;
    uint32_t mob_first_mesh, mob_first_sub;
    uint32_t *simpler;
    uint8_t **sub_m;                /* per submesh: how far each vertex moves towards the next level (4 bytes) */
    D3DVertexBuffer *sub_morph;     /* their streams */
    /* What a tie's colours are made from: 64 of them per tie, each vertex's light slot, the two slots each
     * vertex of a mesh that changes goes towards (from mesh_blends on, ~0 for none), and a class's 64
     * normals for the point lights. What is made is kept beside the blocks (piece_room) while it is drawn. */
    uint32_t *palettes_of, *class_normals;
    uint8_t *lod_slots, *blends;
    uint32_t *mesh_blends;
    uint16_t *mesh_class, *inst_piece, *mesh_piece;
    const uint8_t **mesh_normals;
    uint8_t *plain;                 /* grey for the biggest mesh: when there is no memory to make colours in */
    /* For the point lights: a normal per vertex of the ground, a stream per submesh (Data 0 for none), in pieces
     * of memory; how many instances are the ground's (the first), and those and the ties. */
    D3DVertexBuffer *sub_normals;
    void *normal_mem[64];
    uint32_t normal_pieces, ground, ground_ties;
    uint8_t **sub_v;                /* per submesh: its vertices (24 bytes each), where the chip reads them */
    uint8_t **inst_c;               /* per instance: its colours (4 bytes a vertex), or NULL */
    void **chunks;                  /* the blocks both are in (chunks_load) */
    uint32_t chunk_count;
    uint32_t *chunk_size;
    uint16_t *indices;
    XlvMesh *meshes;
    XlvSubmesh *submeshes;
    XlvInstance *instances;
    D3DVertexBuffer *sub_streams;   /* per submesh: its vertices */
    uint16_t *occl;                 /* per instance: its visibility word (PVS_ALWAYS when none) */
    uint32_t *word_list, word_count; /* the static instances drawn directly: those with a word (when
                                      * visible) and the shrubs (when the game draws them) */
    uint32_t word_shrubs_from, word_glass_from;   /* word_list: the terrain and ties first, the shrubs from here */
    struct WordCull *wcull;      /* word_list's instances' culling data, in its order, packed */
    void *wcull_mem;             /* its memory (wcull starts on a line of the cache) */
    /* The first pass's part of word_list is in the order of the visibility words' bits: where each
     * bit's start, and in the last place those of no bit (always looked at). NULL: in no order. */
    uint32_t *word_bits;
    struct WordSeen { uint32_t ii, colours; float k, t; const uint8_t *to; } *word_seen; /* this frame's (words_seen) */
    uint32_t *sky_list, sky_list_count; /* the sky's instances */
    uint32_t *shrub_of;             /* per instance: its number among the level's shrubs, ~0 for none */
    uint32_t shrub_total;           /* the level's shrubs, in the game's order */
    uint8_t *pvs;                   /* the game's baked camera grid (scene/pvs.h), or NULL */
    uint32_t pvs_bytes;
    uint8_t mask[128];              /* this frame's visibility mask */
    uint8_t mask_kept;              /* a mask from inside the grid is kept in mask */
    float *bounds;                  /* per instance: its sphere (4 floats), radius -1 for none to clip
                                     * (the sky, no mesh): the clipping's scan reads 16 bytes, not 96 */
    float **sub_cpos;               /* per submesh: its place in cpos, NULL for a class only the chip poses */
    float *cpos;                    /* the vertices' positions in cached memory, for the clipping (the
                                     * GPU's copy is write-combined: uncached, slow to read) */
    uint8_t *skins;                 /* the skinned classes' vertices' joints and weights (8 bytes each) */
    void *skin_blocks[64];           /* the same where the chip reads them (skin_streams), unused joints'
                                     * weights 0, each submesh's whole in one of these blocks */
    uint32_t skin_block_count;
    uint16_t *sub_single;           /* per submesh: how many of its indices are of the triangles whose vertices
                                     * have one joint each (they come first) */
    D3DVertexBuffer *skin_streams;  /* per submesh of a skinned class: its vertices' joints and weights */
    uint8_t *class_joints;          /* per class: 1 when every submesh's joints fit the constants */
    uint32_t *sub_joint_first;      /* per submesh of a skinned class: its joints' place in sub_joints */
    uint8_t *sub_joint_count;       /* and how many (the palette sent for it, its vertices renumbered) */
    uint8_t *sub_joints;
    uint8_t **class_vertices;       /* per moby class: a skinned mesh's positions (12 bytes each) in cached memory */
    float *qbox;                    /* per mesh: the box's centre and step (4 floats) */
    float *groups;                  /* per 32 triangles of a submesh: a sphere round them (4 floats) */
    uint32_t *sub_groups;           /* per submesh: its first group */
    D3DVertexBuffer *colour_streams; /* per instance's submeshes, for instances with colours */
    uint32_t *colour_stream_first;   /* per instance: its first in colour_streams, or ~0 */
    D3DIndexBuffer index_header;
    /* The sky cut finer (sky_tessellate): per sky instance's submesh a piece, its vertices (the
     * instance's colours in them) in sky_mem; sky_first per instance, ~0 for none. */
    struct SkyPiece {
        D3DVertexBuffer stream;
        uint16_t *indices;
        uint32_t count, sub;
    } *sky;
    uint32_t *sky_first, sky_count;
    void *sky_mem;
    uint32_t *visible;
    XlvMobyClass *moby_classes;
    /* The static level (terrain, ties, shrubs) recorded at load into command buffers by area:
     * each cell's buffer sets each instance's matrix (vertex shader constants) and draws its
     * submeshes, indices and all; a frame runs the buffers of the cells in view. */
    struct Cell {
        float centre[3], radius;
        float reach;        /* the near buffer's: drawn while the eye is this close (draw distances) */
        uint16_t word;      /* the visibility word its instances share, or PVS_ALWAYS (by area) */
        D3DPushBuffer *far_pb, *near_pb;
    } *cells;
    uint32_t cell_count;
    uint32_t cell_bytes;    /* the buffers' total size */
    /* The static level's models as command blocks (block_run). */
    struct Block *blocks;
    uint32_t block_count, block_cap;
    uint32_t *block_last;    /* per model (block_key): the copy used last, ~0 for none */
    uint8_t *block_want;     /* per model: an instance draws it, and it can be recorded */
    uint32_t block_gone, block_next_key; /* some were let go (give_back); how far recording them again is */
    uint32_t block_asked[64], block_asked_count; /* those the last picture wanted */
    D3DPushBuffer inst_tmpl; /* an empty buffer's header */
    void *inst_mem[256];     /* the pieces of memory the blocks are in */
    uint32_t piece_used[256]; /* the picture each was last drawn from in */
    uint32_t inst_chunks, inst_bytes, first_pieces; /* the first of them have the models' first blocks: kept */
    uint32_t block_free, filling; /* the first free place in blocks (a list by next, ~0 its end); the piece being filled */
    uint8_t *inst_fill;      /* the piece being filled, how far, and its size */
    uint32_t inst_at, inst_room;
} g_w = {-1};

/* Off: the direct path (an instance a draw), as before the command buffers. */
static int g_use_cells = 1;
/* The debug view (openrac_xbox_world_debug, from a debugger): 0 normal; 1 each kind
 * tinted (terrain red, ties green, shrubs blue, clipped pieces magenta, mobys yellow); 2 no
 * terrain; 3 no clipped pieces. 1-3 draw directly (the recorded buffers cannot be tinted). */
static volatile int g_debug; /* volatile: views 5-7 are set from a debugger */

/* What reaches behind the camera or far aside is cut by the chip. It works out its pixels in homogeneous
 * coordinates, a corner behind the eye included, and with D3DDCC_CULLPRIMITIVE leaves out those behind the
 * eye or nearer than the near plane (its CULL_IGNORE_W is there to turn that off). From boot36 to boot137
 * the processor did (the shader dropped such triangles, clip_* drew what shows of them), half of Kerwan's
 * drawing time, and a button pair chose until boot146; what is left of that asks g_chip_now. */
enum { g_chip_now = 1 };
#define GUARD 3.0f        /* leaves_guard's: screens' halves aside, 1 being the screen's edge */
#define NEAR_NONE (-1.0e30f)

/* Set from a debugger only: an instance not drawn (-1 none), and 1 to draw every shrub triangle
 * through the CPU clipping (none through the shader). */
static volatile int g_debug_hide = -1, g_debug_shrub_cpu;
static DWORD g_tint; /* 0: none; else the colour the next draws are tinted with */

/* The vertex shader of the recorded path: the instance's matrix in c0-c2 (rows), the camera's
 * view and projection in c4-c7 (rows for column vectors), the fog's line in c10. Two handles: colours
 * from the vertices (stream 0), or an instance's own (stream 1). */
static DWORD g_shader_own, g_shader_inst, g_shader_posed;
static DWORD g_shader_morph; /* g_shader_inst, each vertex part of its way to the next level of detail */
static int g_shader_tried;
/* The shader for the level's meshes. Its length is the chip's time: the scenery and the mobys are 100,000s of
 * vertices a picture, few pixels each (boot146's timings: 8 to 20 ms of a picture's 15 to 28). Until then
 * it also dropped the triangles with a corner behind the camera or far aside, which the processor clipped;
 * the chip has cut those itself since boot138 (g_chip_now), and it was a third of the program. The sky's
 * depth, the same wherever its shells are, is in the camera's third row now (depth_row). */
static const char kShader[] =
    "xvs.1.1\n"
    "dp4 r0.x, v0, c0\n"
    "dp4 r0.y, v0, c1\n"
    "dp4 r0.z, v0, c2\n"
    "dph oPos.x, r0, c4\n"
    "dph oPos.y, r0, c5\n"
    "dph oPos.z, r0, c6\n"
    "dph oPos.w, r0, c7\n"
    "mad r4.x, r12.w, c10.x, c10.y\n"
    "max r4.x, r4.x, c10.z\n"
    "min oFog.x, r4.x, c10.w\n"
    "mov oD0, v3\n"
    "mov oT0, v9\n";
/* The same for a tie on its way to the next level of detail: each vertex moved by its own way there (v1)
 * times how far along the tie is (c3.x), its colour part of the way too, from its own to the one it
 * changes to (v2; c3.y, and c3.z what is left of its own). (In two steps: one step can read one of a vertex's inputs, and the
 * assembler says nothing of a second.) */
static const char kShaderMorph[] =
    "xvs.1.1\n"
    "mul r1.xyz, v1, c3.x\n"
    "add r1.xyz, r1, v0\n"
    "dph r0.x, r1, c0\n"
    "dph r0.y, r1, c1\n"
    "dph r0.z, r1, c2\n"
    "dph oPos.x, r0, c4\n"
    "dph oPos.y, r0, c5\n"
    "dph oPos.z, r0, c6\n"
    "dph oPos.w, r0, c7\n"
    "mad r4.x, r12.w, c10.x, c10.y\n"
    "max r4.x, r4.x, c10.z\n"
    "min oFog.x, r4.x, c10.w\n"
    "mul r2, v2, c3.y\n"
    "mad oD0, v3, c3.z, r2\n"
    "mov oT0, v9\n";
/* The glows and the other quads (world_quads), at their places in the world, without fog: as kShader, but a
 * corner's depth is as much nearer as it leans (v1.x; c3.x is the projection's -q * near). */
static const char kShaderLean[] =
    "xvs.1.1\n"
    "dph oPos.x, v0, c4\n"
    "dph oPos.y, v0, c5\n"
    "dph r1.z, v0, c6\n"
    "dph oPos.w, v0, c7\n"
    "mad oPos.z, v1.x, c3.x, r1.z\n"
    "mov oFog.x, c3.y\n"
    "mov oD0, v3\n"
    "mov oT0, v9\n";
static DWORD g_shader_lean;
/* kShader for the kept sheets (xbox_sheets.h): how far the texture has scrolled is in c3. */
static DWORD g_shader_sheet;
/* The point lights on the level (world_lights): the same places to the bit as kShader's and kShaderMorph's,
 * and for colour the light's (c13) as far as the vertex's normal (v2) is turned to it, up to what the PS2
 * clamps the sum at (c11.x) less what the surface has already (v3). The ground: from the light's place (c12),
 * less with the distance (c11.w: 1 / its reach). A tie: from one direction in its own space (c12). */
static DWORD g_shader_lit[3]; /* the ground; a tie; a tie whose vertices have moved */
static const char kLitPlace[] =
    "dp4 r0.x, v0, c0\n"
    "dp4 r0.y, v0, c1\n"
    "dp4 r0.z, v0, c2\n";
static const char kLitPlaceMoved[] =
    "mul r1.xyz, v1, c3.x\n"
    "add r1.xyz, r1, v0\n"
    "dph r0.x, r1, c0\n"
    "dph r0.y, r1, c1\n"
    "dph r0.z, r1, c2\n";
static const char kLitGround[] =
    "add r2.xyz, c12, -r0\n"
    "dp3 r3.x, r2, r2\n"
    "rsq r3.y, r3.x\n"
    "mul r3.z, r3.x, r3.y\n"
    "mad r3.w, -r3.z, c11.w, c11.z\n"
    "max r3.w, r3.w, c11.y\n"
    "dp3 r4.x, v2, r2\n"
    "mul r4.x, r4.x, r3.y\n"
    "max r4.x, r4.x, c11.y\n"
    "mul r4.x, r4.x, r3.w\n";
static const char kLitTie[] =
    "dp3 r4.x, v2, c12\n"
    "max r4.x, r4.x, c11.y\n";
static const char kLitRest[] =
    "dph oPos.x, r0, c4\n"
    "dph oPos.y, r0, c5\n"
    "dph oPos.z, r0, c6\n"
    "dph oPos.w, r0, c7\n"
    "mad r5.x, r12.w, c10.x, c10.y\n"
    "max r5.x, r5.x, c10.z\n"
    "min oFog.x, r5.x, c10.w\n"
    "mul r6.xyz, r4.x, c13\n"
    "add r7.xyz, c11.x, -v3\n"
    "min r6.xyz, r6, r7\n"
    "max r6.xyz, r6, c11.y\n"
    "mov oD0.xyz, r6\n"
    "mov oD0.w, v3.w\n"
    "mov oT0, v9\n";

/* Posed mobys on the chip (boot98; the processor posed them before, 6-17 ms a frame on Veldin):
 * each vertex's position moved by up to four of the palette's joints (stream 1: their numbers,
 * then their weights, a byte each, as D3DCOLORs, so .z .y .x .w in that order; the game's meshes
 * have three at most), then as kShader, and its normal by the same joints, then lit.
 * The palette from c-36, three rows a joint, places 0-39 to c83, places 40-56 from c-96 (c-38 and
 * c-37 are Direct3D's own, the viewport's; the device in its 192-constant mode). A vertex's joint number is
 * its first row's, 96 more (joint_row), so that c84 (255, -95.75) gives a0 (which takes the floor);
 * c90-c93 the camera's rows times the moby's.
 *
 * Two programs, one for vertices of one joint, which are five in six: a third of the work. A submesh's
 * triangles of such vertices only come first in its indices (sub_single). Both stay in the chip while
 * mobys are drawn (skin_vs), and two more like them for a moby that glows. */
#define SKIN_JOINTS 57
/* The number a vertex has for the joint at `place` of its submesh's list. */
static uint8_t joint_row(uint32_t place) {
    return (uint8_t)(place < 40 ? 60 + place * 3 : place < SKIN_JOINTS ? (place - 40) * 3 : 60);
}
/* A moby's light (LIGHTING.md, 4): the normal, in the model's space, in r9; the three lights'
 * directions to them c-45 to c-43, their colours c-42 to c-40, how much of each a back face takes
 * c-39 (its w 0.5), the ambient c86 (w the alpha), the glow colour c87 (w 1 when the moby glows).
 * A moby's vertex has its normal where the others have their colour (make_levels.py, version 6),
 * its alpha 0 on the glowing parts. */
#define VSH_LIGHT \
    "dp3 r4.w, r9, r9\n" \
    "rsq r4.w, r4.w\n" \
    "mul r9.xyz, r9, r4.w\n" \
    "dp3 r6.x, r9, c-45\n" \
    "dp3 r6.y, r9, c-44\n" \
    "dp3 r6.z, r9, c-43\n" \
    "mul r7.xyz, r6, c-39\n" \
    "max r6.xyz, r6, r7\n" \
    "mul r7.xyz, r6.x, c-42\n" \
    "mad r7.xyz, r6.y, c-41, r7\n" \
    "mad r7.xyz, r6.z, c-40, r7\n"
/* ...and of a moby that glows, the parts whose vertices have no alpha the glow's colour. */
#define VSH_LIT "add oD0.xyz, r7, c86\n" "mov oD0.w, c86.w\n"
#define VSH_LIT_GLOW \
    "add r7.xyz, r7, c86\n" \
    "mad r10.x, v3.w, -c87.w, c87.w\n" \
    "add r11.xyz, c87, -r7\n" \
    "mad oD0.xyz, r10.x, r11, r7\n" \
    "mov oD0.w, c86.w\n"
/* A posed vertex: its place out, its normal in the model's space in r9. */
#define VSH_POSED_OUT \
    "dph oPos.x, r8, c90\n" \
    "dph oPos.y, r8, c91\n" \
    "dph oPos.z, r8, c92\n" \
    "dph oPos.w, r8, c93\n" \
    "mad r4.x, r12.w, c85.x, c85.y\n" \
    "max r4.x, r4.x, c85.z\n" \
    "min oFog.x, r4.x, c85.w\n"
#define VSH_POSED \
    "mad r6, v1.zyxw, c84.x, c84.y\n" \
    "add r4.xyz, v3, -c-39.w\n" \
    "mov a0.x, r6.x\n" \
    "dp4 r7.x, v0, c[a0.x+0]\n" \
    "dp4 r7.y, v0, c[a0.x+1]\n" \
    "dp4 r7.z, v0, c[a0.x+2]\n" \
    "dp3 r10.x, r4, c[a0.x+0]\n" \
    "dp3 r10.y, r4, c[a0.x+1]\n" \
    "dp3 r10.z, r4, c[a0.x+2]\n" \
    "mul r8.xyz, r7.xyz, v2.z\n" \
    "mul r9.xyz, r10.xyz, v2.z\n" \
    "mov a0.x, r6.y\n" \
    "dp4 r7.x, v0, c[a0.x+0]\n" \
    "dp4 r7.y, v0, c[a0.x+1]\n" \
    "dp4 r7.z, v0, c[a0.x+2]\n" \
    "dp3 r10.x, r4, c[a0.x+0]\n" \
    "dp3 r10.y, r4, c[a0.x+1]\n" \
    "dp3 r10.z, r4, c[a0.x+2]\n" \
    "mad r8.xyz, r7.xyz, v2.y, r8.xyz\n" \
    "mad r9.xyz, r10.xyz, v2.y, r9.xyz\n" \
    "mov a0.x, r6.z\n" \
    "dp4 r7.x, v0, c[a0.x+0]\n" \
    "dp4 r7.y, v0, c[a0.x+1]\n" \
    "dp4 r7.z, v0, c[a0.x+2]\n" \
    "dp3 r10.x, r4, c[a0.x+0]\n" \
    "dp3 r10.y, r4, c[a0.x+1]\n" \
    "dp3 r10.z, r4, c[a0.x+2]\n" \
    "mad r8.xyz, r7.xyz, v2.x, r8.xyz\n" \
    "mad r9.xyz, r10.xyz, v2.x, r9.xyz\n" \
    VSH_POSED_OUT
/* The same of a vertex of one joint, its weight whole. */
#define VSH_POSED_ONE \
    "mad r6.x, v1.z, c84.x, c84.y\n" \
    "add r4.xyz, v3, -c-39.w\n" \
    "mov a0.x, r6.x\n" \
    "dp4 r8.x, v0, c[a0.x+0]\n" \
    "dp4 r8.y, v0, c[a0.x+1]\n" \
    "dp4 r8.z, v0, c[a0.x+2]\n" \
    "dp3 r9.x, r4, c[a0.x+0]\n" \
    "dp3 r9.y, r4, c[a0.x+1]\n" \
    "dp3 r9.z, r4, c[a0.x+2]\n" \
    VSH_POSED_OUT
/* By [glows][one joint]. */
static const char *const kShaderSkin[2][2] = {
    {"xvs.1.1\n" VSH_POSED VSH_LIGHT VSH_LIT "mov oT0, v9\n",
     "xvs.1.1\n" VSH_POSED_ONE VSH_LIGHT VSH_LIT "mov oT0, v9\n"},
    {"xvs.1.1\n" VSH_POSED VSH_LIGHT VSH_LIT_GLOW "mov oT0, v9\n",
     "xvs.1.1\n" VSH_POSED_ONE VSH_LIGHT VSH_LIT_GLOW "mov oT0, v9\n"}};
/* A moby's shine (draw_shine): posed as above, the normal as the camera sees it for the coordinates
 * (c-45 and c-44, half the camera's right and up in the model's space, and the half), one colour, c86. */
static const char kShaderShine[] =
    "xvs.1.1\n"
    VSH_POSED
    "dp3 r4.w, r9, r9\n"
    "rsq r4.w, r4.w\n"
    "mul r9.xyz, r9, r4.w\n"
    "mov r9.w, c94.x\n"
    "mov r10, r9.w\n"
    "dp4 r10.x, r9, c-45\n"
    "dp4 r10.y, r9, c-44\n"
    "mov oD0, c86\n"
    "mov oT0, r10\n";
static DWORD g_shader_shine;
static const DWORD kDeclShine[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_REG(1, D3DVSDT_D3DCOLOR), D3DVSD_REG(2, D3DVSDT_D3DCOLOR),
    D3DVSD_END()};
/* A moby in its bind pose: kShader, lit. */
static const char kShaderMoby[] =
    "xvs.1.1\n"
    "dp4 r0.x, v0, c0\n"
    "dp4 r0.y, v0, c1\n"
    "dp4 r0.z, v0, c2\n"
    "dph oPos.x, r0, c4\n"
    "dph oPos.y, r0, c5\n"
    "dph oPos.z, r0, c6\n"
    "dph oPos.w, r0, c7\n"
    "mad r4.x, r12.w, c10.x, c10.y\n"
    "max r4.x, r4.x, c10.z\n"
    "min oFog.x, r4.x, c10.w\n"
    "add r9.xyz, v3, -c-39.w\n"
    VSH_LIGHT
    VSH_LIT_GLOW
    "mov oT0, v9\n";
static DWORD g_shader_moby;
/* The camera's rows (c4-c7) as last set: the posing shader's c90-c93 are these times the moby's. */
static float g_cam_rows[16];
static const float g_skin_k[4] = {255.0f, -95.75f, 0.0f, 0.0f}; /* c84: joint_row's numbers to a0 */
/* The depths the sky is drawn at once the level is there: all of them behind it. The viewport does it, not
 * depth_row with a number near 1: a shell's far corners round past the end of the depths, and the chip drops
 * the whole triangle (black holes in Batalia's clouds). */
static void sky_depths(int sky) {
    D3DVIEWPORT8 vp;
    D3DDevice_GetViewport(&vp);
    vp.MinZ = sky ? 1.0f - 1.0f / 524288.0f : 0.0f;
    vp.MaxZ = sky ? 1.0f - 1.0f / 2097152.0f : 1.0f;
    D3DDevice_SetViewport(&vp);
}

/* The camera's third row, the depth's (c6): the sky's shells all half way, however far they are. */
static void depth_row(int sky) {
    float row[4];
    int i;
    for (i = 0; i < 4; ++i)
        row[i] = sky ? 0.5f * g_cam_rows[12 + i] : g_cam_rows[8 + i];
    D3DDevice_SetVertexShaderConstant(6, row, 1);
}
static DWORD g_shader_skin; /* g_skin_vs[0][0]: there is one */
static DWORD g_skin_vs[2][2];
static uint32_t g_skin_length[2][2]; /* in steps, of the chip's 136 */
static const DWORD kDeclSkin[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3),
    D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR), D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_STREAM(1), D3DVSD_REG(1, D3DVSDT_D3DCOLOR), D3DVSD_REG(2, D3DVSDT_D3DCOLOR),
    D3DVSD_END()};

static DWORD g_decl_colours; /* the vertex shader handle: positions and coordinates, colours apart */

static void log_line(const char *fmt, int a, int b, int c) {
    char line[200];
    _snprintf(line, sizeof line, fmt, a, b, c);
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
}

static void near_forget(void);
static void shine_unload(void);
static void lists_free(void);
static void shine_load(int number);
static void shine_reserve(void);
static void lit_forget(void);
static uint32_t *g_shrub_means, g_shrub_means_of; /* per shrub: its billboard's colour, once wanted */
static void sheets_free(void);
static void lean_free(void);
static void unload(void) {
    uint32_t i;
    lit_forget();
    near_forget();
    InterlockedExchange(&g_skinned_count, 0);
    InterlockedExchange(&g_skinned_level, -1);
    if (g_w.number < 0 && !g_w.textures)
        return;
    PHASE("world: letting a level go, waiting for the chip");
    D3DDevice_BlockUntilIdle();
    lists_free();
    /* Let go of everything the device still holds of the level before it is freed: the device
     * releases what was bound when the next thing is bound, and a freed vertex buffer header or
     * the index header (inside g_w, wiped below) released then wrote over freed memory and froze
     * the Xbox (boot58-64: a level loaded after another had been drawing). */
    {
        UINT k;
        for (k = 0; k < 4; ++k) {
            D3DDevice_SetStreamSource(k, NULL, 0);
            D3DDevice_SetTexture(k, NULL);
        }
        D3DDevice_SetIndices(NULL, 0);
    }
    PHASE("world: letting a level go, freeing");
    sheets_free();
    lean_free();
    shine_unload();
    if (g_w.textures) {
        for (i = 0; i < g_w.h.textures.count; ++i)
            if (g_w.textures[i])
                D3DResource_Release((D3DResource *)g_w.textures[i]);
    }
    free(g_w.textures);
    free(g_w.tex_flags);
    if (g_w.palettes)
        for (i = 0; i < g_w.h.textures.count; ++i)
            if (g_w.palettes[i])
                D3DResource_Release((D3DResource *)g_w.palettes[i]);
    free(g_w.palettes);
    for (i = 0; i < g_w.chunk_count; ++i)
        XPhysicalFree(g_w.chunks[i]);
    free(g_w.chunks);
    free(g_w.chunk_size);
    free(g_w.sub_v);
    free(g_w.sub_m);
    free(g_w.sub_morph);
    free(g_w.mesh_blends);
    free(g_w.blends);
    free(g_w.sub_normals);
    for (i = 0; i < g_w.normal_pieces; ++i)
        XPhysicalFree(g_w.normal_mem[i]);
    free(g_w.palettes_of);
    free(g_w.class_normals);
    free(g_w.lod_slots);
    free(g_w.mesh_class);
    free(g_w.inst_piece);
    free(g_w.mesh_piece);
    free(g_w.mesh_normals);
    if (g_w.plain)
        XPhysicalFree(g_w.plain);
    free(g_w.lods);
    free(g_w.lod_classes);
    free(g_w.inst_c);
    free(g_w.indices);
    free(g_w.meshes);
    free(g_w.submeshes);
    free(g_w.instances);
    free(g_w.sub_streams);
    free(g_w.cpos);
    free(g_w.sub_cpos);
    free(g_w.bounds);
    free(g_w.occl);
    free(g_w.pvs);
    free(g_w.word_list);
    free(g_w.wcull_mem);
    free(g_w.word_bits);
    free(g_w.word_seen);
    free(g_w.sky_list);
    free(g_w.shrub_of);
    free(g_shrub_means);
    g_shrub_means = NULL;
    g_w.shrub_of = NULL;
    g_w.shrub_total = 0;
    free(g_w.qbox);
    if (g_w.class_vertices) {
        uint32_t k;
        for (k = 0; k < g_w.h.moby_classes.count; ++k)
            free(g_w.class_vertices[k]);
        free(g_w.class_vertices);
    }
    free(g_w.skins);
    for (i = 0; i < g_w.skin_block_count; ++i)
        XPhysicalFree(g_w.skin_blocks[i]);
    free(g_w.sub_single);
    free(g_w.skin_streams);
    free(g_w.class_joints);
    free(g_w.sub_joint_first);
    free(g_w.sub_joint_count);
    free(g_w.sub_joints);
    free(g_w.groups);
    free(g_w.sub_groups);
    free(g_w.colour_streams);
    free(g_w.colour_stream_first);
    if (g_w.sky) {
        for (i = 0; i < g_w.sky_count; ++i)
            free(g_w.sky[i].indices);
        free(g_w.sky);
    }
    free(g_w.sky_first);
    if (g_w.sky_mem)
        XPhysicalFree(g_w.sky_mem);
    free(g_w.visible);
    free(g_w.moby_classes);
    free(g_w.simpler);
    for (i = 0; i < g_w.inst_chunks; ++i)
        XPhysicalFree(g_w.inst_mem[i]);
    free(g_w.blocks);
    free(g_w.block_last);
    free(g_w.block_want);
    if (g_w.cells) {
        for (i = 0; i < g_w.cell_count; ++i) {
            if (g_w.cells[i].far_pb)
                D3DResource_Release((D3DResource *)g_w.cells[i].far_pb);
            if (g_w.cells[i].near_pb)
                D3DResource_Release((D3DResource *)g_w.cells[i].near_pb);
        }
        free(g_w.cells);
    }
    memset(&g_w, 0, sizeof g_w);
    g_w.number = -1;
    PHASE("world: level let go");
}

/* Lets the loaded level go once frames have stopped drawing a world for a while (the title's
 * scene through the intro movies): its memory is back before the next level asks for it. Render
 * thread only. */
static uint32_t free_memory(void);
int openrac_xbox_world_number(void) {
    return g_w.number;
}

/* Whether level `number` is ready to be drawn, or would not load. */
int openrac_xbox_world_ready(int number) {
    return g_w.number == number || g_w.failed == number + 1;
}

/* Memory is short: at least `bytes` of the models' blocks go, the last made first, and what has none is
 * drawn directly until there is room to record it again (openrac_xbox_world_remake): the menu that leaves
 * Kerwan wants over 3 MB (boot116 ended there). Returns the bytes let go. Render thread, between frames. */
static uint32_t piece_drop(uint32_t piece);
static void lists_free(void);
uint32_t openrac_xbox_world_give_back(uint32_t bytes) {
    uint32_t k, from = g_w.inst_chunks, freed = 0, dropped = 0;
    if (!g_w.block_last || from == 0)
        return 0;
    D3DDevice_BlockUntilIdle();
    lists_free();
    while (from > 0 && freed < bytes)
        freed += (uint32_t)XPhysicalSize(g_w.inst_mem[--from]);
    for (k = from; k < g_w.inst_chunks; ++k) {
        dropped += piece_drop(k);
        XPhysicalFree(g_w.inst_mem[k]);
    }
    if (g_w.first_pieces > from)
        g_w.first_pieces = from;
    g_w.inst_chunks = from;
    g_w.inst_fill = NULL;
    g_w.inst_at = g_w.inst_room = 0;
    g_w.block_next_key = 0;
    log_line("world: memory short, %d KB of the models' blocks let go (%d of them), %d KB free", (int)(freed / 1024),
             (int)dropped, (int)(free_memory() / 1024));
    return freed;
}

void openrac_xbox_world_idle(void) {
    /* The title's scene only: a level stays through its pause menu (letting Veldin go there
     * cost a 14 s reload on unpausing). */
    if (g_w.number != 99)
        return;
    log_line("world: level %d let go (no world drawn for a while)", g_w.number, 0, 0);
    unload();
    g_w.failed = 0;
}

/* Lets the loaded level go: the game is loading another. Render thread only. */
void openrac_xbox_world_release(void) {
    MEMORYSTATUS before, after;
    const int number = g_w.number;
    if (number < 0)
        return;
    GlobalMemoryStatus(&before);
    unload();
    g_w.failed = 0;
    GlobalMemoryStatus(&after);
    log_line("world: level %d let go for the next, memory free %d KB before, %d KB after", number,
             (int)(before.dwAvailPhys / 1024), (int)(after.dwAvailPhys / 1024));
}

static int read_at(HANDLE f, uint32_t offset, void *to, uint32_t bytes) {
    DWORD got = 0;
    if (SetFilePointer(f, (LONG)offset, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
        return 0;
    while (bytes > 0) {
        DWORD piece = bytes > (1u << 20) ? (1u << 20) : bytes;
        if (!ReadFile(f, to, piece, &got, NULL) || got != piece)
            return 0;
        to = (uint8_t *)to + piece;
        bytes -= piece;
    }
    return 1;
}

static void *alloc_read(HANDLE f, uint32_t offset, uint32_t bytes) {
    void *p = malloc(bytes ? bytes : 1);
    if (p && !read_at(f, offset, p, bytes)) {
        free(p);
        p = NULL;
    }
    return p;
}

static void build_cells(void);
static int pvs_visible(unsigned word);
static void pvs_update(const float *eye);

/* The small copy of the vertices' positions: per mesh, its box (from its vertices), and each
 * coordinate in 16 bits within it. */
#define GROUP 32 /* triangles */

static float dot3(const float *a, const float *b);

static void quantise(void) {
    uint32_t m, s, v, ngroups = 0;
    /* The groups: per submesh, a sphere round each GROUP triangles (centre of their box, and
     * the furthest corner), so the clipping skips most of a big mesh at once. */
    g_w.sub_groups = (uint32_t *)malloc((g_w.h.submeshes.count + 1) * sizeof(uint32_t));
    for (s = 0; s < g_w.h.submeshes.count; ++s)
        ngroups += (g_w.submeshes[s].indices / 3 + GROUP - 1) / GROUP;
    g_w.groups = (float *)malloc((size_t)ngroups * 16 + 16);
    if (g_w.sub_groups && g_w.groups) {
        uint32_t at = 0;
        for (s = 0; s < g_w.h.submeshes.count; ++s) {
            const XlvSubmesh *sub = &g_w.submeshes[s];
            const uint16_t *idx = g_w.indices + sub->first_index;
            const uint8_t *vertices = g_w.sub_v[s];
            uint32_t t;
            g_w.sub_groups[s] = at;
            for (t = 0; t + 2 < sub->indices; t += 3 * GROUP, ++at) {
                const uint32_t end = t + 3 * GROUP < sub->indices ? t + 3 * GROUP : sub->indices - sub->indices % 3;
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, r2 = 0, *g = g_w.groups + at * 4;
                uint32_t k;
                int j;
                for (k = t; k < end; ++k) {
                    const float *p = (const float *)(vertices + (size_t)idx[k] * 24);
                    for (j = 0; j < 3; ++j) {
                        if (p[j] < lo[j]) lo[j] = p[j];
                        if (p[j] > hi[j]) hi[j] = p[j];
                    }
                }
                for (j = 0; j < 3; ++j)
                    g[j] = (lo[j] + hi[j]) * 0.5f;
                for (k = t; k < end; ++k) {
                    const float *p = (const float *)(vertices + (size_t)idx[k] * 24);
                    const float d[3] = {p[0] - g[0], p[1] - g[1], p[2] - g[2]};
                    const float dd = dot3(d, d);
                    if (dd > r2) r2 = dd;
                }
                g[3] = sqrtf(r2) * 1.001f + 1e-4f;
            }
        }
    } else {
        free(g_w.sub_groups);
        free(g_w.groups);
        g_w.sub_groups = NULL;
        g_w.groups = NULL;
    }
    for (m = 0; m < g_w.h.meshes.count; ++m) {
        const XlvMesh *mesh = &g_w.meshes[m];
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, *box = g_w.qbox + m * 4, half = 0;
        int k;
        for (s = 0; s < mesh->submeshes; ++s) {
            const XlvSubmesh *sub = &g_w.submeshes[mesh->first_submesh + s];
            const uint8_t *vertices = g_w.sub_v[mesh->first_submesh + s];
            for (v = 0; v < sub->vertices; ++v) {
                const float *p = (const float *)(vertices + (size_t)v * 24);
                for (k = 0; k < 3; ++k) {
                    if (p[k] < lo[k]) lo[k] = p[k];
                    if (p[k] > hi[k]) hi[k] = p[k];
                }
            }
        }
        for (k = 0; k < 3; ++k) {
            box[k] = lo[k] <= hi[k] ? (lo[k] + hi[k]) * 0.5f : 0.0f;
            if (lo[k] <= hi[k] && (hi[k] - lo[k]) * 0.5f > half)
                half = (hi[k] - lo[k]) * 0.5f;
        }
        box[3] = (half > 1e-6f ? half : 1e-6f) / 32000.0f;
        for (s = 0; s < mesh->submeshes; ++s) {
            const XlvSubmesh *sub = &g_w.submeshes[mesh->first_submesh + s];
            const uint8_t *vertices = g_w.sub_v[mesh->first_submesh + s];
            for (v = 0; g_w.sub_cpos[mesh->first_submesh + s] && v < sub->vertices; ++v) {
                const float *p = (const float *)(vertices + (size_t)v * 24);
                float *q = g_w.sub_cpos[mesh->first_submesh + s] + (size_t)v * 3;
                for (k = 0; k < 3; ++k)
                    q[k] = p[k];
            }
        }
    }
}

/* ---- The sky, cut finer at load ----
 *
 * The sky's shells are big triangles round the eye, and the shader drops any with a corner behind
 * the camera or beyond the guard band - most of them in any view - so all of them went through the
 * CPU's clipping each frame (boot74: a third of a frame). Cut until no edge spans more than
 * SKY_MAX_DEGREES as seen from the eye, every triangle with any part on screen has all its corners
 * inside the guard band and in front of the near plane, so the shader drops only triangles that
 * show nothing and the sky needs no clipping. An edge is cut by its own two corners alone, so the
 * triangles either side of it agree (no cracks). */

#define SKY_MAX_DEGREES 10.0f
#define SKY_MAX_VERTICES 65000u

typedef struct {
    uint8_t *v;     /* 24-byte vertices */
    float *dir;     /* per vertex: its direction from the eye (0, 0, 0: too near to have one) */
    uint32_t n, cap, dcap;
    uint16_t *idx;
    uint32_t ni, icap;
    uint32_t *keys, *vals, hcap, hn; /* edge (low << 16 | high) -> its middle */
} SkyBuild;

static int sky_grow(void **p, uint32_t *cap, uint32_t need, uint32_t size) {
    uint32_t c = *cap ? *cap : 256;
    void *q;
    if (need <= *cap)
        return 1;
    while (c < need)
        c *= 2;
    q = realloc(*p, (size_t)c * size);
    if (!q)
        return 0;
    *p = q;
    *cap = c;
    return 1;
}

static void sky_direction(SkyBuild *b, uint32_t i, const float *rows) {
    float p[3], w[3], len;
    int r;
    memcpy(p, b->v + (size_t)i * 24, 12);
    for (r = 0; r < 3; ++r)
        w[r] = rows[r * 4] * p[0] + rows[r * 4 + 1] * p[1] + rows[r * 4 + 2] * p[2] + rows[r * 4 + 3];
    len = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    for (r = 0; r < 3; ++r)
        b->dir[i * 3 + r] = len > 1e-3f ? w[r] / len : 0.0f;
}

static int sky_add(SkyBuild *b, const uint8_t *vertex, const float *rows) {
    if (b->n >= SKY_MAX_VERTICES || !sky_grow((void **)&b->v, &b->cap, b->n + 1, 24))
        return -1;
    if (b->dcap < b->cap) {
        float *d = (float *)realloc(b->dir, (size_t)b->cap * 12);
        if (!d)
            return -1;
        b->dir = d;
        b->dcap = b->cap;
    }
    memcpy(b->v + (size_t)b->n * 24, vertex, 24);
    sky_direction(b, b->n, rows);
    return (int)b->n++;
}

static int sky_long(const SkyBuild *b, uint32_t a, uint32_t c, float cos_max) {
    const float *da = b->dir + a * 3, *dc = b->dir + c * 3;
    const float d = da[0] * dc[0] + da[1] * dc[1] + da[2] * dc[2];
    if ((da[0] == 0.0f && da[1] == 0.0f && da[2] == 0.0f) || (dc[0] == 0.0f && dc[1] == 0.0f && dc[2] == 0.0f))
        return 0;
    return d < cos_max;
}

static int sky_middle(SkyBuild *b, uint32_t a, uint32_t c, const float *rows) {
    const uint32_t key = (a < c ? a : c) << 16 | (a < c ? c : a);
    uint32_t h, k;
    uint8_t m[24];
    float pa[6], pc[6], pm[6];
    int idx, s;
    if (b->hn * 2 >= b->hcap) {
        /* Grown and rehashed. */
        const uint32_t cap = b->hcap ? b->hcap * 2 : 1024;
        uint32_t *keys = (uint32_t *)malloc((size_t)cap * 4), *vals = (uint32_t *)malloc((size_t)cap * 4);
        if (!keys || !vals) {
            free(keys);
            free(vals);
            return -1;
        }
        memset(keys, 0xFF, (size_t)cap * 4);
        for (k = 0; k < b->hcap; ++k)
            if (b->keys[k] != 0xFFFFFFFFu) {
                h = (b->keys[k] * 2654435761u) & (cap - 1);
                while (keys[h] != 0xFFFFFFFFu)
                    h = (h + 1) & (cap - 1);
                keys[h] = b->keys[k];
                vals[h] = b->vals[k];
            }
        free(b->keys);
        free(b->vals);
        b->keys = keys;
        b->vals = vals;
        b->hcap = cap;
    }
    h = (key * 2654435761u) & (b->hcap - 1);
    while (b->keys[h] != 0xFFFFFFFFu) {
        if (b->keys[h] == key)
            return (int)b->vals[h];
        h = (h + 1) & (b->hcap - 1);
    }
    memcpy(pa, b->v + (size_t)a * 24, 24);
    memcpy(pc, b->v + (size_t)c * 24, 24);
    for (s = 0; s < 6; ++s)
        pm[s] = (pa[s] + pc[s]) * 0.5f;
    {
        /* The colour's bytes halfway. */
        const uint8_t *ca = (const uint8_t *)&pa[3], *cc = (const uint8_t *)&pc[3];
        uint8_t *cm = (uint8_t *)&pm[3];
        for (s = 0; s < 4; ++s)
            cm[s] = (uint8_t)((ca[s] + cc[s] + 1) / 2);
    }
    memcpy(m, pm, 24);
    idx = sky_add(b, m, rows);
    if (idx < 0)
        return -1;
    b->keys[h] = key;
    b->vals[h] = (uint32_t)idx;
    ++b->hn;
    return idx;
}

static int sky_emit(SkyBuild *b, uint32_t a, uint32_t c, uint32_t d) {
    if (!sky_grow((void **)&b->idx, &b->icap, b->ni + 3, 2))
        return 0;
    b->idx[b->ni++] = (uint16_t)a;
    b->idx[b->ni++] = (uint16_t)c;
    b->idx[b->ni++] = (uint16_t)d;
    return 1;
}

/* A submesh's triangles (`verts`, 24 bytes each, colours from `colours` when not NULL; `idx`) cut
 * as above, seen from the eye through the instance's rows (3 by 4, the eye at 0). Returns 0 when
 * it would not fit (more than SKY_MAX_VERTICES, or memory). */
static int sky_tessellate(const uint8_t *verts, uint32_t nverts, const uint16_t *idx, uint32_t nidx,
                          const uint32_t *colours, const float *rows, SkyBuild *b) {
    const float cos_max = cosf(SKY_MAX_DEGREES * 3.14159265f / 180.0f);
    uint32_t *stack = NULL, sn = 0, scap = 0, i;
    int ok = 1;
    memset(b, 0, sizeof *b);
    for (i = 0; i < nverts && ok; ++i) {
        uint8_t v[24];
        memcpy(v, verts + (size_t)i * 24, 24);
        if (colours)
            memcpy(v + 12, &colours[i], 4);
        ok = sky_add(b, v, rows) >= 0;
    }
    for (i = 0; ok && i + 2 < nidx; i += 3) {
        if (idx[i] >= nverts || idx[i + 1] >= nverts || idx[i + 2] >= nverts)
            continue;
        if (!sky_grow((void **)&stack, &scap, sn + 3, 4)) {
            ok = 0;
            break;
        }
        stack[sn++] = idx[i];
        stack[sn++] = idx[i + 1];
        stack[sn++] = idx[i + 2];
        while (ok && sn) {
            uint32_t t[3], m[3];
            int cut[3], ncut = 0, r, k;
            sn -= 3;
            t[0] = stack[sn];
            t[1] = stack[sn + 1];
            t[2] = stack[sn + 2];
            for (k = 0; k < 3; ++k)
                ncut += cut[k] = sky_long(b, t[k], t[(k + 1) % 3], cos_max);
            if (ncut == 0) {
                ok = sky_emit(b, t[0], t[1], t[2]);
                continue;
            }
            /* Turned so the cut edges come first: edge k runs from corner k to k + 1. */
            for (r = 0; r < 3; ++r) {
                const int first = ncut == 3 || (ncut == 1 ? cut[0] : cut[0] && cut[1]);
                uint32_t tt;
                int tc;
                if (first)
                    break;
                tt = t[0]; t[0] = t[1]; t[1] = t[2]; t[2] = tt;
                tc = cut[0]; cut[0] = cut[1]; cut[1] = cut[2]; cut[2] = tc;
            }
            for (k = 0; k < 3; ++k) {
                int mi = 0;
                if (cut[k]) {
                    mi = sky_middle(b, t[k], t[(k + 1) % 3], rows);
                    if (mi < 0) {
                        ok = 0;
                        break;
                    }
                }
                m[k] = (uint32_t)mi;
            }
            if (!ok || !sky_grow((void **)&stack, &scap, sn + 12, 4)) {
                ok = 0;
                break;
            }
#define PUSH(a, c, d) (stack[sn++] = (a), stack[sn++] = (c), stack[sn++] = (d))
            if (ncut == 3) {
                PUSH(t[0], m[0], m[2]);
                PUSH(m[0], t[1], m[1]);
                PUSH(m[2], m[1], t[2]);
                PUSH(m[0], m[1], m[2]);
            } else if (ncut == 2) {
                PUSH(m[0], t[1], m[1]);
                PUSH(t[0], m[0], m[1]);
                PUSH(t[0], m[1], t[2]);
            } else {
                PUSH(t[0], m[0], t[2]);
                PUSH(m[0], t[1], t[2]);
            }
#undef PUSH
        }
    }
    free(stack);
    free(b->keys);
    free(b->vals);
    b->keys = b->vals = NULL;
    free(b->dir);
    b->dir = NULL;
    if (!ok) {
        free(b->v);
        free(b->idx);
        memset(b, 0, sizeof *b);
    }
    return ok;
}

/* tex_flags beside the two clamp bits: a picture see-through nearly all over. The level files
 * call a material blended only for the sky, and cut out when a texel is wholly clear: panes, flames
 * and holograms (alpha about a half, never 0) came out solid - the blue windows of the room on
 * Novalis (tie 669, boot112). */
#define TEX_SEE_THROUGH 4
static int dxt5_see_through(const uint8_t *blocks, uint32_t bytes) {
    uint32_t i, sum = 0, n = bytes / 16;
    /* Each block's alpha between its two ends, near enough for a mean. */
    for (i = 0; i < n; ++i)
        sum += blocks[i * 16] + blocks[i * 16 + 1];
    return n != 0 && sum / (2 * n) < 180;
}

/* Marks the solid submeshes with such pictures blended, but the terrain's (kind 0: the PS2 draws
 * it without blending) and the sky's, which is blended already. */
static void blend_see_through(void) {
    uint8_t *not_these = (uint8_t *)calloc(g_w.h.meshes.count + 1, 1);
    uint32_t i, k;
    int made = 0;
    if (!not_these || !g_w.meshes || !g_w.submeshes || !g_w.instances || !g_w.tex_flags) {
        free(not_these);
        return;
    }
    for (i = 0; i < g_w.h.instances.count; ++i)
        if (g_w.instances[i].mesh < g_w.h.meshes.count
            && (g_w.instances[i].kind == 0 || g_w.instances[i].kind == 3))
            not_these[g_w.instances[i].mesh] = 1;
    for (i = 0; i < g_w.h.meshes.count; ++i)
        for (k = 0; !not_these[i] && k < g_w.meshes[i].submeshes; ++k) {
            XlvSubmesh *sub = &g_w.submeshes[g_w.meshes[i].first_submesh + k];
            if (sub->alpha == 0 && sub->texture >= 0 && (uint32_t)sub->texture < g_w.h.textures.count
                && (g_w.tex_flags[sub->texture] & TEX_SEE_THROUGH)) {
                sub->alpha = 2;
                ++made;
            }
        }
    free(not_these);
    log_line("world: %d see-through surfaces blended", made, 0, 0);
}

/* ---- The mobys' glass ----
 *
 * A character's surfaces share one picture, lenses, visors and lamps with the rest, and the level
 * files call it all solid (or cut out at a half): Big Al's glasses were green plastic. The console
 * draws every moby blended, by its texels' alpha, and lets those under three quarters leave the depth
 * as it is. So as a level loads, the triangles whose part of the picture is mostly half clear are
 * taken out of their submesh into one of their own, drawn blended after all of the moby's others. */
static uint8_t **g_glass_of; /* per texture: its width and height, two bytes each, and a byte a
                              * texel (0 clear, 1 half, 2 solid); or NULL */

/* The pictures of the meshes no instance uses: the mobys'. */
static uint8_t *textures_of_mobys(void) {
    uint8_t *placed = (uint8_t *)calloc(g_w.h.meshes.count + 1, 1), *of = (uint8_t *)calloc(g_w.h.textures.count + 1, 1);
    uint32_t i, k;
    if (placed && of && g_w.meshes && g_w.submeshes && g_w.instances) {
        for (i = 0; i < g_w.h.instances.count; ++i)
            if (g_w.instances[i].mesh < g_w.h.meshes.count)
                placed[g_w.instances[i].mesh] = 1;
        /* The scenery's simpler meshes, and the whole ones they came in place of. */
        for (i = g_w.lod_first_mesh; g_w.lods && i < g_w.h.meshes.count; ++i)
            placed[i] = 1;
        for (i = 0; g_w.lods && i < g_w.lh.classes.count; ++i)
            placed[g_w.lod_classes[i].mesh] = 1;
        for (i = 0; i < g_w.h.meshes.count; ++i)
            for (k = 0; !placed[i] && k < g_w.meshes[i].submeshes; ++k) {
                const int t = g_w.submeshes[g_w.meshes[i].first_submesh + k].texture;
                if (t >= 0 && (uint32_t)t < g_w.h.textures.count)
                    of[t] = 1;
            }
    }
    free(placed);
    return of;
}

/* Which texels of a picture are half clear; NULL when none is. */
static uint8_t *glass_texels(const XlvTexture *t, const uint8_t *data) {
    const uint32_t w = t->width, h = t->height;
    uint32_t i, k, half = 0;
    uint8_t *out, *whole;
    if ((t->format != 2 && t->format != 4 && t->format != 5) || !(whole = (uint8_t *)malloc(w * h + 4)))
        return NULL;
    whole[0] = (uint8_t)w;
    whole[1] = (uint8_t)(w >> 8);
    whole[2] = (uint8_t)h;
    whole[3] = (uint8_t)(h >> 8);
    out = whole + 4;
    for (i = 0; i < (t->format == 4 ? w * h / 16 : w * h); ++i) {
        uint32_t a[8], bits[2];
        const uint8_t *b = data + (size_t)i * 16;
        if (t->format != 4) {
            const uint32_t v = t->format == 5 ? data[i * 4 + 3] : (data[i * 2 + 1] >> 4) * 17u;
            out[i] = v <= 4 ? 0 : v < 230 ? 1 : 2;
            half += out[i] == 1;
            continue;
        }
        /* DXT5: two alphas, those between them, and 3 bits a texel. */
        a[0] = b[0];
        a[1] = b[1];
        for (k = 2; k < 8; ++k)
            a[k] = a[0] > a[1] ? ((8 - k) * a[0] + (k - 1) * a[1]) / 7
                   : k < 6     ? ((6 - k) * a[0] + (k - 1) * a[1]) / 5
                   : k == 6    ? 0
                               : 255;
        bits[0] = b[2] | b[3] << 8 | b[4] << 16;
        bits[1] = b[5] | b[6] << 8 | b[7] << 16;
        for (k = 0; k < 16; ++k) {
            const uint32_t v = a[bits[k >> 3] >> 3 * (k & 7) & 7];
            uint8_t *o = out + ((i / (w / 4)) * 4 + k / 4) * w + (i % (w / 4)) * 4 + k % 4;
            *o = v <= 4 ? 0 : v < 230 ? 1 : 2;
            half += *o == 1;
        }
    }
    if (half)
        return whole;
    free(whole);
    return NULL;
}

/* A place for the glass of each of the mobys' submeshes that may have some, after its mesh's others. */
static void glass_places(void) {
    uint8_t *of_moby = (uint8_t *)calloc(g_w.h.meshes.count + 1, 1);
    XlvSubmesh *all = NULL;
    uint32_t i, k, n = 0, at = 0;
    if (!of_moby || !g_w.meshes || !g_w.submeshes || !g_w.moby_classes || !g_glass_of) {
        free(of_moby);
        return;
    }
    for (i = 0; i < g_w.h.moby_classes.count; ++i)
        if (g_w.moby_classes[i].mesh < g_w.h.meshes.count)
            of_moby[g_w.moby_classes[i].mesh] = 1;
#define MAY_BE_GLASS(m, sub, k) \
    (of_moby[m] && (sub)->alpha != 2 && (sub)->indices && (sub)->texture >= 0 && g_w.meshes[m].submeshes < 128 \
     && (uint32_t)(sub)->texture < g_w.h.textures.count && g_glass_of[(sub)->texture])
    for (i = 0; i < g_w.h.meshes.count; ++i) {
        if (g_w.meshes[i].first_submesh != at)
            goto done; /* not in order: as the file has them */
        for (k = 0; k < g_w.meshes[i].submeshes; ++k, ++at)
            n += MAY_BE_GLASS(i, &g_w.submeshes[at], k) != 0;
    }
    if (n == 0 || at != g_w.h.submeshes.count || !(all = (XlvSubmesh *)malloc((at + n + 1) * sizeof *all)))
        goto done;
    for (at = i = 0; i < g_w.h.meshes.count; ++i) {
        const XlvSubmesh *from = &g_w.submeshes[g_w.meshes[i].first_submesh];
        const uint32_t count = g_w.meshes[i].submeshes, first = at;
        for (k = 0; k < count; ++k)
            all[at++] = from[k];
        for (k = 0; k < count; ++k)
            if (MAY_BE_GLASS(i, &from[k], k)) {
                all[at] = from[k];
                all[at].indices = 0;
                all[at].alpha = 2;
                all[at].glass = (uint8_t)(at - (first + k));
                ++at;
            }
        g_w.meshes[i].first_submesh = first;
        g_w.meshes[i].submeshes = at - first;
    }
    free(g_w.submeshes);
    g_w.submeshes = all;
    g_w.h.submeshes.count = at;
done:
    free(of_moby);
}

/* The mostly half clear triangles into those places: more than half of the texels they show, looked at
 * in 21 spots, and few solid ones (an edge's soft texels are not glass). */
static void glass_split(void) {
    uint32_t si, t, room = 0, parts = 0, triangles = 0;
    uint16_t *put_by = NULL;
    for (si = 0; si < g_w.h.submeshes.count; ++si) {
        XlvSubmesh *glass = &g_w.submeshes[si], *sub = glass - glass->glass;
        const uint8_t *vertices = g_w.sub_v[si], *texels;
        uint16_t *idx = g_w.indices + sub->first_index;
        uint32_t kept = 0, n = 0;
        int w, h, flags;
        if (!glass->glass || !(texels = g_glass_of[sub->texture]) || !vertices)
            continue;
        if (sub->indices > room) {
            uint16_t *grown = (uint16_t *)realloc(put_by, sub->indices * sizeof *put_by);
            if (!grown)
                continue;
            put_by = grown;
            room = sub->indices;
        }
        w = texels[0] | texels[1] << 8;
        h = texels[2] | texels[3] << 8;
        flags = g_w.tex_flags[sub->texture];
        texels += 4;
        for (t = 0; t + 2 < sub->indices; t += 3) {
            float uv[3][2];
            int i, j, seen[3] = {0, 0, 0};
            for (i = 0; i < 3; ++i)
                memcpy(uv[i], vertices + (size_t)idx[t + i] * 24 + 16, 8);
            for (i = 0; i < 6; ++i)
                for (j = 0; j + i < 6; ++j) {
                    const float b = ((float)i + 1.0f / 3.0f) / 6.0f, c = ((float)j + 1.0f / 3.0f) / 6.0f, a = 1.0f - b - c;
                    int x = (int)floorf((uv[0][0] * a + uv[1][0] * b + uv[2][0] * c) * (float)w),
                        y = (int)floorf((uv[0][1] * a + uv[1][1] * b + uv[2][1] * c) * (float)h);
                    x = (flags & 1) ? (x < 0 ? 0 : x >= w ? w - 1 : x) : ((x % w) + w) % w;
                    y = (flags & 2) ? (y < 0 ? 0 : y >= h ? h - 1 : y) : ((y % h) + h) % h;
                    ++seen[texels[y * w + x]];
                }
            if (seen[1] > 10 && seen[2] < 7) {
                memcpy(put_by + n, idx + t, 6);
                n += 3;
            } else {
                memmove(idx + kept, idx + t, 6);
                kept += 3;
            }
        }
        if (!n)
            continue;
        memcpy(idx + kept, put_by, n * sizeof *idx);
        sub->indices = kept;
        glass->first_index = sub->first_index + kept;
        glass->indices = n;
        ++parts;
        triangles += n / 3;
    }
    free(put_by);
    log_line("world: %d parts of the mobys see-through, %d triangles", (int)parts, (int)triangles, 0);
}

static void glass_done(void) {
    uint32_t i;
    for (i = 0; g_glass_of && i < g_w.h.textures.count; ++i)
        free(g_glass_of[i]);
    free(g_glass_of);
    g_glass_of = NULL;
}

/* Whether an instance has a blended surface: drawn after the rest (build_cells). */
static int instance_blends(const XlvInstance *in) {
    const XlvMesh *mesh = &g_w.meshes[in->mesh];
    uint32_t k;
    for (k = 0; k < mesh->submeshes; ++k)
        if (g_w.submeshes[mesh->first_submesh + k].alpha == 2)
            return 1;
    return 0;
}

/* A DXT1 (8-byte blocks) or DXT5 (16: alpha, then the colour block) texture decoded to 16 bits a
 * texel, row by row: R5G6B5 for DXT1, A4R4G4B4 for DXT5. */
static void dxt_decode(const uint8_t *src, int w, int h, int dxt5, uint16_t *out) {
    int bx, by, x, y;
    for (by = 0; by < h; by += 4)
        for (bx = 0; bx < w; bx += 4, src += dxt5 ? 16 : 8) {
            const uint8_t *c = dxt5 ? src + 8 : src;
            const unsigned c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8;
            const uint32_t bits = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
            int r[4], g[4], b[4], a[8];
            r[0] = (c0 >> 11) * 255 / 31; g[0] = ((c0 >> 5) & 63) * 255 / 63; b[0] = (c0 & 31) * 255 / 31;
            r[1] = (c1 >> 11) * 255 / 31; g[1] = ((c1 >> 5) & 63) * 255 / 63; b[1] = (c1 & 31) * 255 / 31;
            if (c0 > c1 || dxt5) {
                r[2] = (2 * r[0] + r[1]) / 3; g[2] = (2 * g[0] + g[1]) / 3; b[2] = (2 * b[0] + b[1]) / 3;
                r[3] = (r[0] + 2 * r[1]) / 3; g[3] = (g[0] + 2 * g[1]) / 3; b[3] = (b[0] + 2 * b[1]) / 3;
            } else {
                r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; b[2] = (b[0] + b[1]) / 2;
                r[3] = g[3] = b[3] = 0;
            }
            if (dxt5) {
                int k;
                a[0] = src[0];
                a[1] = src[1];
                for (k = 2; k < 8; ++k)
                    a[k] = a[0] > a[1] ? ((8 - k) * a[0] + (k - 1) * a[1]) / 7
                         : k < 6      ? ((6 - k) * a[0] + (k - 1) * a[1]) / 5
                         : k == 6     ? 0 : 255;
            }
            for (y = 0; y < 4 && by + y < h; ++y)
                for (x = 0; x < 4 && bx + x < w; ++x) {
                    const int n = y * 4 + x, k = (bits >> (2 * n)) & 3;
                    uint16_t *o = &out[(by + y) * w + bx + x];
                    if (dxt5) {
                        const int bit = 3 * n;
                        const uint64_t ab = (uint64_t)src[2] | (uint64_t)src[3] << 8 | (uint64_t)src[4] << 16 |
                                            (uint64_t)src[5] << 24 | (uint64_t)src[6] << 32 | (uint64_t)src[7] << 40;
                        const int ai = (int)((ab >> bit) & 7);
                        *o = (uint16_t)((a[ai] >> 4) << 12 | (r[k] >> 4) << 8 | (g[k] >> 4) << 4 | (b[k] >> 4));
                    } else
                        *o = (uint16_t)((r[k] >> 3) << 11 | (g[k] >> 2) << 5 | (b[k] >> 3));
                }
        }
}

/* A texture's smaller levels (texture_levels.c), from its whole size as the file has it; `work` is
 * room for its pixels. */
/* Which textures get smaller levels: those the ground, the ties and the shrubs are made of. A
 * character's or a machine's stay whole, as on the console: the letters round the Gadgetron globe ran
 * together into a plain ring. */
static uint8_t *textures_of_level(void) {
    uint8_t *of = (uint8_t *)calloc(g_w.h.textures.count + 1, 1);
    uint32_t i, s, part;
    if (!of || !g_w.instances || !g_w.meshes || !g_w.submeshes)
        return of;
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        /* (A tie's has its number there instead: taken for a picture's, other models' textures got smaller
         * copies, the letters round the globe among them, and were a smear from boot148 on.) */
        const uint32_t sprite = in->kind != 2 ? 0 : (uint32_t)in->pad[0] | ((uint32_t)in->pad[1] << 8) | ((uint32_t)in->pad[2] << 16);
        if (in->kind > 2)
            continue;
        for (part = 0; part < 2; ++part) {
            const uint32_t m = part ? sprite - 1 : in->mesh; /* a shrub's distant picture too */
            if ((part && sprite == 0) || m >= g_w.h.meshes.count)
                continue;
            for (s = 0; s < g_w.meshes[m].submeshes; ++s) {
                const int t = g_w.submeshes[g_w.meshes[m].first_submesh + s].texture;
                if (t >= 0 && (uint32_t)t < g_w.h.textures.count)
                    of[t] = 1;
            }
        }
    }
    return of;
}

static uint32_t g_level_ms;

/* How the world's textures are smoothed: far off, two of a texture's smaller copies blended, and the
 * smaller ones taken a little sooner. The one of five ways liked best in play (boot135), with the
 * video chip's own soft filter over the whole picture (gs_d3d.c). Set with every state of the world's.
 * (The chip's softer kernels for close up are left out: Direct3D sets them with no smaller copies at
 * all, and far off shimmers.) */
static void look_states(void) {
    static const float sooner = 0.6f;
    D3DDevice_SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
    D3DDevice_SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
    D3DDevice_SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_LINEAR);
    D3DDevice_SetTextureStageState(0, D3DTSS_MIPMAPLODBIAS, *(const DWORD *)&sooner);
}
static void texture_smaller(D3DTexture *tex, const XlvTexture *t, const void *source, uint32_t *work, int levels) {
    int w = t->width, h = t->height, level, cut;
    const int count = w * h, dxt = t->format == 3 || t->format == 4;
    int i;
    if (dxt) {
        openrac_texture_unpack(source, t->format == 4, w, h, work);
    } else if (t->format == 5) {
        memcpy(work, source, (size_t)count * 4);
    } else {
        for (i = 0; i < count; ++i) {
            const uint32_t c = ((const uint16_t *)source)[i];
            work[i] = 0xFF000000u | (c >> 11) * 255 / 31 << 16 | ((c >> 5) & 63) * 255 / 63 << 8 | (c & 31) * 255 / 31;
        }
    }
    cut = (t->format == 4 || t->format == 5) && openrac_texture_cut_out(work, count);
    for (level = 1; level < levels; ++level) {
        D3DLOCKED_RECT lr;
        openrac_texture_halve(work, w, h, cut);
        w >>= 1;
        h >>= 1;
        D3DTexture_LockRect(tex, level, &lr, NULL, 0);
        if (dxt) {
            openrac_texture_pack(work, t->format == 4, w, h, lr.pBits);
        } else if (t->format == 5) {
            XGSwizzleRect(work, 0, NULL, lr.pBits, w, h, NULL, 4);
        } else {
            uint16_t *small = (uint16_t *)(work + w * h); /* the pixels past the level, free by now */
            for (i = 0; i < w * h; ++i)
                small[i] = (uint16_t)((work[i] >> 19 & 31) << 11 | (work[i] >> 10 & 63) << 5 | (work[i] >> 3 & 31));
            XGSwizzleRect(small, 0, NULL, lr.pBits, w, h, NULL, 2);
        }
        D3DTexture_UnlockRect(tex, level);
    }
}

/* The sky's instances cut finer (sky_tessellate), from the vertices in cached memory. An instance
 * that does not fit keeps the old way (drawn whole, its dropped triangles clipped). */
static void sky_build(void) {
    uint32_t i, s, pieces = 0, bytes = 0, at, tris_in = 0, tris_out = 0;
    SkyBuild *built;
    g_w.sky_first = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    if (!g_w.sky_first)
        return;
    for (i = 0; i < g_w.h.instances.count; ++i) {
        g_w.sky_first[i] = ~0u;
        if (g_w.instances[i].kind == 3 && g_w.instances[i].mesh < g_w.h.meshes.count)
            pieces += g_w.meshes[g_w.instances[i].mesh].submeshes;
    }
    if (!pieces)
        return;
    built = (SkyBuild *)calloc(pieces, sizeof(SkyBuild));
    g_w.sky = (struct SkyPiece *)calloc(pieces, sizeof(struct SkyPiece));
    if (!built || !g_w.sky) {
        free(built);
        free(g_w.sky);
        g_w.sky = NULL;
        return;
    }
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        const XlvMesh *mesh;
        float rows[12];
        uint32_t first = g_w.sky_count, colour_at = 0; /* of the instance's colours */
        int r, k, ok = 1;
        if (in->kind != 3 || in->mesh >= g_w.h.meshes.count)
            continue;
        mesh = &g_w.meshes[in->mesh];
        for (r = 0; r < 3; ++r)
            for (k = 0; k < 4; ++k)
                rows[r * 4 + k] = in->matrix[k * 4 + r];
        for (s = 0; s < mesh->submeshes && ok; ++s) {
            const uint32_t si = mesh->first_submesh + s;
            const XlvSubmesh *sub = &g_w.submeshes[si];
            const uint32_t *colours = NULL;
            if (g_w.inst_c[i]) {
                if (in->first_colour + colour_at + sub->vertices <= g_w.h.colours.count)
                    colours = (const uint32_t *)g_w.inst_c[i] + colour_at;
                colour_at += sub->vertices;
            }
            ok = sub->first_vertex + sub->vertices <= g_w.h.vertices.count
                 && sub->first_index + sub->indices <= g_w.h.indices.count
                 && sky_tessellate(g_w.sub_v[si], sub->vertices,
                                   g_w.indices + sub->first_index, sub->indices, colours, rows,
                                   &built[g_w.sky_count]);
            if (ok) {
                g_w.sky[g_w.sky_count].sub = si;
                ++g_w.sky_count;
            }
        }
        if (!ok) {
            /* Not this one: what was cut of it let go. */
            while (g_w.sky_count > first) {
                --g_w.sky_count;
                free(built[g_w.sky_count].v);
                free(built[g_w.sky_count].idx);
                memset(&built[g_w.sky_count], 0, sizeof(SkyBuild));
            }
            continue;
        }
        g_w.sky_first[i] = first;
        for (s = 0; s < mesh->submeshes; ++s)
            tris_in += g_w.submeshes[mesh->first_submesh + s].indices / 3;
    }
    for (i = 0; i < g_w.sky_count; ++i)
        bytes += (built[i].n * 24 + 15) & ~15u;
    g_w.sky_mem = bytes ? XPhysicalAlloc(bytes, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE) : NULL;
    if (!g_w.sky_mem) {
        for (i = 0; i < g_w.h.instances.count; ++i)
            g_w.sky_first[i] = ~0u;
        for (i = 0; i < g_w.sky_count; ++i) {
            free(built[i].v);
            free(built[i].idx);
        }
        g_w.sky_count = 0;
        free(built);
        return;
    }
    for (i = 0, at = 0; i < g_w.sky_count; ++i) {
        struct SkyPiece *p = &g_w.sky[i];
        memcpy((uint8_t *)g_w.sky_mem + at, built[i].v, (size_t)built[i].n * 24);
        XGSetVertexBufferHeader(built[i].n * 24, 0, 0, 0, &p->stream, at);
        D3DResource_Register((D3DResource *)&p->stream, g_w.sky_mem);
        p->indices = built[i].idx;
        p->count = built[i].ni;
        tris_out += built[i].ni / 3;
        free(built[i].v);
        at += (built[i].n * 24 + 15) & ~15u;
    }
    free(built);
    log_line("world: the sky's %d triangles cut into %d (%d KB)", (int)tris_in, (int)tris_out, (int)(bytes / 1024));
}

/* The vertices and the instances' colours, in blocks of this size, a submesh's or an instance's
 * whole in one (at most 140 KB in the disc's levels): memory the chip reads must be in one piece,
 * and Novalis's 5 MB of colours found none with 17 MB free. */
#define CHUNK (256u * 1024u)

/* The next items of the file from `offset`, in the order they come, given places in new blocks and
 * read. `bytes` of item k: size_of(k), 0 for one with none (its place NULL). */
/* A submesh's own vertices: a glass one has another's. */
static int of_lod(uint32_t k) { return g_w.lods && k >= g_w.lod_first_sub; }
static uint32_t submesh_vertices(uint32_t k) { return g_w.submeshes[k].glass ? 0 : g_w.submeshes[k].vertices; }
static int of_mob(uint32_t k) { return g_w.mobs && k >= g_w.mob_first_sub && !of_lod(k); }
static uint32_t vertices_of(uint32_t k) { return g_w.submeshes[k].glass || of_lod(k) || of_mob(k) ? 0 : g_w.submeshes[k].vertices * 24; }
static uint32_t colours_of(uint32_t k) {
    const XlvInstance *in = &g_w.instances[k];
    uint32_t s, n = 0;
    if (in->first_colour >= LOD_COLOURS || in->mesh >= g_w.h.meshes.count)
        return 0;
    for (s = 0; s < g_w.meshes[in->mesh].submeshes; ++s)
        n += g_w.submeshes[g_w.meshes[in->mesh].first_submesh + s].vertices;
    return n * 4;
}
static uint32_t vertices_at(uint32_t k) { return g_w.submeshes[k].first_vertex * 24; }
static uint32_t colours_at(uint32_t k) { return g_w.instances[k].first_colour * 4; }

/* How many vertices from submesh `k` on belong in one piece of memory: a mesh's together, for its block. */
static uint32_t *g_together;
static void together_done(void) {
    free(g_together);
    g_together = NULL;
}
static void together_make(void) {
    uint32_t i, s;
    together_done();
    g_together = (uint32_t *)calloc(g_w.h.submeshes.count + 1, 4);
    for (i = 0; g_together && i < g_w.h.meshes.count; ++i)
        for (s = 0; s < g_w.meshes[i].submeshes; ++s)
            g_together[g_w.meshes[i].first_submesh] += submesh_vertices(g_w.meshes[i].first_submesh + s);
}

static int chunks_fill(HANDLE f, uint32_t offset, uint8_t **places, uint32_t count, uint32_t cap,
                       uint32_t (*size_of)(uint32_t), uint32_t (*at_of)(uint32_t)) {
    uint32_t k = 0;
    while (k < count) {
        uint8_t *mem = NULL;
        uint32_t from = 0, used = 0, room;
        /* As big a piece as there is: Kerwan had 12 MB free and no 256 KB of it in one piece. */
        for (room = CHUNK; room >= 32u * 1024u && !mem; room >>= 1) {
            if (room < CHUNK && size_of(k) > room)
                break;
            mem = (uint8_t *)XPhysicalAlloc(room, MAXULONG_PTR, 0, PAGE_READWRITE);
        }
        room <<= 1;
        if (!mem || g_w.chunk_count == cap) {
            if (mem)
                XPhysicalFree(mem);
            return 0;
        }
        /* As many as fit, as long as each follows the last in the file. */
        const uint32_t start = k;
        uint32_t end;
        for (; k < count; ++k) {
            const uint32_t n = size_of(k);
            if (!n)
                continue;
            if (used == 0 && n > room) { /* the first here is bigger than the piece */
                XPhysicalFree(mem);
                return 0;
            }
            if (used == 0)
                from = at_of(k);
            else if (at_of(k) != from + used || used + n > room)
                break;
            else if (g_together && places != g_w.inst_c && g_together[k]
                     && used + n / submesh_vertices(k) * g_together[k] > room)
                break; /* the next piece has room for all of it (or it is bigger than a piece) */
            used += n;
        }
        end = k;
        if (!used) {
            XPhysicalFree(mem);
            break;
        }
        g_w.chunk_size[g_w.chunk_count] = room;
        g_w.chunks[g_w.chunk_count++] = mem;
        if (!read_at(f, offset + from, mem, used))
            return 0;
        for (k = start; k < end; ++k)
            if (size_of(k))
                places[k] = mem + (at_of(k) - from);
    }
    return 1;
}

static uint32_t mob_vertices_of(uint32_t k) { return of_mob(k) && !g_w.submeshes[k].glass ? g_w.submeshes[k].vertices * 24 : 0; }

/* Opens level_NN.mob and puts its meshes and submeshes after the level's, whose own moby classes' are left
 * empty; the classes then have these, with those for further off after them, numbered by no moby. The handle,
 * or INVALID_HANDLE_VALUE without one (the level as it is). `f`: the level's file. */
static HANDLE mobs_open(int number, HANDLE f) {
    char path[64];
    HANDLE mf;
    XlvMesh *meshes;
    XlvSubmesh *submeshes;
    XlvMobyClass *classes = NULL;
    struct MobClass *own = NULL;
    uint32_t i, k, n = 0;
    const uint32_t had = g_w.h.moby_classes.count;
    _snprintf(path, sizeof path, "D:\\data\\xbox\\level_%02d.mob", number);
    mf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (mf == INVALID_HANDLE_VALUE) {
        log_line("world: no D:\\data\\xbox\\level_%02d.mob: the characters whole at any distance", number, 0, 0);
        return mf;
    }
    if (!read_at(mf, 0, &g_w.mh, sizeof g_w.mh) || memcmp(g_w.mh.magic, "OXMB", 4) != 0 || g_w.mh.version != 1
        || g_w.mh.level != (uint32_t)number || g_w.mh.classes != had || g_w.mh.own.count != had
        || g_w.mh.textures != g_w.h.textures.count || g_w.mh.skins.count != g_w.mh.vertices.count || g_w.h.version < 6) {
        log_line("world: level_%02d.mob does not go with this level's file (left out)", number, 0, 0);
        goto none;
    }
    own = (struct MobClass *)alloc_read(mf, g_w.mh.own.offset, had * sizeof *own);
    classes = (XlvMobyClass *)malloc((had * 2 + 1) * sizeof *classes);
    g_w.simpler = (uint32_t *)malloc((had * 2 + 1) * 4);
    meshes = (XlvMesh *)realloc(g_w.meshes, (g_w.h.meshes.count + g_w.mh.meshes.count) * sizeof *meshes);
    if (meshes)
        g_w.meshes = meshes;
    submeshes = (XlvSubmesh *)realloc(g_w.submeshes, (g_w.h.submeshes.count + g_w.mh.submeshes.count) * sizeof *submeshes);
    if (submeshes)
        g_w.submeshes = submeshes;
    if (!own || !classes || !g_w.simpler || !meshes || !submeshes
        || !read_at(f, g_w.h.moby_classes.offset, classes, had * sizeof *classes)
        || !read_at(mf, g_w.mh.meshes.offset, meshes + g_w.h.meshes.count, g_w.mh.meshes.count * sizeof *meshes)
        || !read_at(mf, g_w.mh.submeshes.offset, submeshes + g_w.h.submeshes.count, g_w.mh.submeshes.count * sizeof *submeshes))
        goto none;
    for (i = 0; i < had; ++i)
        if (classes[i].mesh >= g_w.h.meshes.count || own[i].mesh >= g_w.mh.meshes.count
            || (own[i].simpler != ~0u && own[i].simpler >= g_w.mh.meshes.count))
            goto none;
    for (i = 0; i < had; ++i)
        for (k = 0; k < meshes[classes[i].mesh].submeshes; ++k) {
            XlvSubmesh *sub = &submeshes[meshes[classes[i].mesh].first_submesh + k];
            sub->vertices = sub->indices = 0;
        }
    g_w.mob_first_mesh = g_w.h.meshes.count;
    g_w.mob_first_sub = g_w.h.submeshes.count;
    for (i = 0; i < g_w.mh.meshes.count; ++i)
        meshes[g_w.mob_first_mesh + i].first_submesh += g_w.mob_first_sub;
    g_w.h.meshes.count += g_w.mh.meshes.count;
    g_w.h.submeshes.count += g_w.mh.submeshes.count;
    for (i = 0; i < had; ++i) {
        const uint32_t mesh[2] = {own[i].mesh, own[i].simpler};
        g_w.simpler[i] = ~0u;
        for (k = 0; k < 2; ++k) {
            XlvMobyClass *c = k ? &classes[had + n] : &classes[i];
            const XlvMesh *m;
            if (mesh[k] == ~0u)
                continue;
            m = &meshes[g_w.mob_first_mesh + mesh[k]];
            if (k) {
                *c = classes[i];
                c->class_id |= 0x80000000u; /* (no moby's) */
                g_w.simpler[had + n] = ~0u;
                g_w.simpler[i] = had + n++;
            }
            c->mesh = g_w.mob_first_mesh + mesh[k];
            c->first_skin = own[i].skinned && m->submeshes ? submeshes[m->first_submesh].first_vertex : 0xFFFFFFFFu;
        }
    }
    g_w.moby_classes = classes;
    g_w.h.moby_classes.count = had + n;
    g_w.mobs = 1;
    free(own);
    log_line("world: %d characters and objects from a file of their own, %d with a simpler shape for further off", (int)had, (int)n, 0);
    return mf;
none:
    free(own);
    free(classes);
    free(g_w.simpler);
    g_w.simpler = NULL;
    CloseHandle(mf);
    return INVALID_HANDLE_VALUE;
}

/* ---- The ties' levels of detail (level_NN.lod) ---- */

/* Opens it and puts its meshes, submeshes and instances after the level's, before anything is made of
 * those. The level's own ties' meshes are left empty: the file's first level is the same, its equal
 * vertices merged. The handle, or INVALID_HANDLE_VALUE without one (the level as it is). */
static HANDLE lods_open(int number) {
    char path[64];
    HANDLE f;
    XlvMesh *meshes = NULL;
    XlvSubmesh *submeshes = NULL;
    XlvInstance *instances = NULL;
    uint32_t *ties = NULL, i, k, more = 0;
    _snprintf(path, sizeof path, "D:\\data\\xbox\\level_%02d.lod", number);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        log_line("world: no D:\\data\\xbox\\level_%02d.lod: the scenery whole at any distance", number, 0, 0);
        return f;
    }
    if (!read_at(f, 0, &g_w.lh, sizeof g_w.lh) || memcmp(g_w.lh.magic, "OXLD", 4) != 0 || (g_w.lh.version != 1 && g_w.lh.version != 2)
        || g_w.lh.level != (uint32_t)number || g_w.lh.instances != g_w.h.instances.count
        || g_w.lh.textures != g_w.h.textures.count) {
        log_line("world: level_%02d.lod does not go with this level's file (left out)", number, 0, 0);
        goto none;
    }
    if (g_w.lh.version < 2)
        memset(&g_w.lh.normals, 0, sizeof g_w.lh.normals + sizeof g_w.lh.ground);
    g_w.lod_classes = (struct LodClass *)alloc_read(f, g_w.lh.classes.offset, g_w.lh.classes.count * sizeof(struct LodClass));
    ties = (uint32_t *)alloc_read(f, g_w.lh.ties.offset, g_w.lh.ties.count * 8);
    if (!g_w.lod_classes || !ties)
        goto none;
    for (i = 0; i < g_w.lh.ties.count; ++i) {
        const struct LodClass *c;
        if (ties[i * 2] >= g_w.h.instances.count || ties[i * 2 + 1] >= g_w.lh.classes.count)
            goto none;
        c = &g_w.lod_classes[ties[i * 2 + 1]];
        if (c->of[0] >= g_w.lh.meshes.count || g_w.instances[ties[i * 2]].mesh != c->mesh)
            goto none;
        more += (c->of[1] != ~0u) + (c->of[2] != ~0u);
    }
    meshes = (XlvMesh *)realloc(g_w.meshes, (g_w.h.meshes.count + g_w.lh.meshes.count) * sizeof *meshes);
    if (meshes)
        g_w.meshes = meshes;
    submeshes = (XlvSubmesh *)realloc(g_w.submeshes, (g_w.h.submeshes.count + g_w.lh.submeshes.count) * sizeof *submeshes);
    if (submeshes)
        g_w.submeshes = submeshes;
    instances = (XlvInstance *)realloc(g_w.instances, (g_w.h.instances.count + more) * sizeof *instances);
    if (instances)
        g_w.instances = instances;
    g_w.lods = (struct TieLod *)calloc(g_w.lh.ties.count + 1, sizeof *g_w.lods);
    if (!meshes || !submeshes || !instances || !g_w.lods
        || !read_at(f, g_w.lh.meshes.offset, meshes + g_w.h.meshes.count, g_w.lh.meshes.count * sizeof *meshes)
        || !read_at(f, g_w.lh.submeshes.offset, submeshes + g_w.h.submeshes.count, g_w.lh.submeshes.count * sizeof *submeshes))
        goto none;
    for (i = 0; i < g_w.lh.meshes.count; ++i)
        meshes[g_w.h.meshes.count + i].first_submesh += g_w.h.submeshes.count;
    for (i = 0; i < g_w.lh.classes.count; ++i)
        for (k = 0; k < meshes[g_w.lod_classes[i].mesh].submeshes; ++k) {
            XlvSubmesh *sub = &submeshes[meshes[g_w.lod_classes[i].mesh].first_submesh + k];
            sub->vertices = sub->indices = 0;
        }
    g_w.lod_first_mesh = g_w.h.meshes.count;
    g_w.lod_first_sub = g_w.h.submeshes.count;
    g_w.h.meshes.count += g_w.lh.meshes.count;
    g_w.h.submeshes.count += g_w.lh.submeshes.count;
    for (i = 0; i < g_w.lh.ties.count; ++i) {
        const struct LodClass *c = &g_w.lod_classes[ties[i * 2 + 1]];
        XlvInstance *in = &instances[ties[i * 2]];
        struct TieLod *l = &g_w.lods[i];
        const float *m = in->matrix, *at = c->centre;
        in->mesh = g_w.lod_first_mesh + c->of[0];
        in->first_colour = LOD_COLOURS;
        in->pad[0] = (uint8_t)(i + 1);
        in->pad[1] = (uint8_t)((i + 1) >> 8);
        in->pad[2] = (uint8_t)((i + 1) >> 16);
        for (k = 0; k < 3; ++k)
            l->centre[k] = m[k] * at[0] + m[4 + k] * at[1] + m[8 + k] * at[2] + m[12 + k];
        l->cls = (uint16_t)ties[i * 2 + 1];
        l->base = ties[i * 2];
        for (k = 0; k < 2; ++k) {
            l->ii[k] = ~0u;
            if (c->of[1 + k] >= g_w.lh.meshes.count)
                continue;
            l->ii[k] = g_w.all_instances;
            instances[g_w.all_instances] = *in;
            instances[g_w.all_instances++].mesh = g_w.lod_first_mesh + c->of[1 + k];
        }
    }
    free(ties);
    log_line("world: %d ties in up to three levels of detail, %d instances more for those further off",
             (int)g_w.lh.ties.count, (int)(g_w.all_instances - g_w.h.instances.count), 0);
    return f;
none:
    free(ties);
    free(g_w.lods);
    free(g_w.lod_classes);
    g_w.lods = NULL;
    g_w.lod_classes = NULL;
    CloseHandle(f);
    return INVALID_HANDLE_VALUE;
}

/* The level's indices, less those of the meshes left empty, then the mobys' file's, then the levels of detail's. */
static uint16_t *level_indices(HANDLE f, HANDLE mf, HANDLE lf) {
    const uint32_t lod_sub = g_w.lods ? g_w.lod_first_sub : g_w.h.submeshes.count;
    const uint32_t own = g_w.mobs ? g_w.mob_first_sub : lod_sub;
    const uint32_t mobs = g_w.mobs ? g_w.mh.indices.count : 0, lods = g_w.lods ? g_w.lh.indices.count : 0;
    uint32_t k, n = 0, at = 0, run_from = 0, run = 0;
    uint16_t *all;
    if (!g_w.mobs && !g_w.lods)
        return (uint16_t *)alloc_read(f, g_w.h.indices.offset, g_w.h.indices.count * 2);
    for (k = 0; k < own; ++k)
        n += g_w.submeshes[k].indices;
    all = (uint16_t *)malloc((size_t)(n + mobs + lods) * 2 + 2);
    if (!all)
        return NULL;
    for (k = 0; k <= own; ++k) {
        XlvSubmesh *sub = k < own ? &g_w.submeshes[k] : NULL;
        if (sub && sub->indices == 0)
            continue;
        if (run && (!sub || sub->first_index != run_from + run)) {
            if (!read_at(f, g_w.h.indices.offset + run_from * 2, all + at - run, run * 2))
                goto bad;
            run = 0;
        }
        if (!sub)
            break;
        if (!run)
            run_from = sub->first_index;
        run += sub->indices;
        sub->first_index = at;
        at += sub->indices;
    }
    if ((mobs && !read_at(mf, g_w.mh.indices.offset, all + n, mobs * 2))
        || (lods && !read_at(lf, g_w.lh.indices.offset, all + n + mobs, lods * 2)))
        goto bad;
    for (k = own; k < g_w.h.submeshes.count; ++k)
        g_w.submeshes[k].first_index += k < lod_sub ? n : n + mobs;
    g_w.h.indices.count = n + mobs + lods;
    return all;
bad:
    free(all);
    return NULL;
}

static uint32_t lod_vertices_of(uint32_t k) { return of_lod(k) ? g_w.submeshes[k].vertices * 24 : 0; }
static uint32_t lod_deltas_of(uint32_t k) { return of_lod(k) ? g_w.submeshes[k].vertices * 4 : 0; }
static uint32_t lod_deltas_at(uint32_t k) { return g_w.submeshes[k].first_vertex * 4; }

static uint32_t mesh_vertices(uint32_t mesh) {
    uint32_t s, n = 0;
    for (s = 0; s < g_w.meshes[mesh].submeshes; ++s)
        n += g_w.submeshes[g_w.meshes[mesh].first_submesh + s].vertices;
    return n;
}

#define LOD_SWELLS 0.75f /* units the furthest corner moves */
/* What the ties' colours are made from. 1: read; 0: no memory, or the file ends. */
static int lods_colours(HANDLE lf) {
    uint8_t *pairs;
    uint32_t c, d, v, most = 1, n = 0;
    g_w.palettes_of = (uint32_t *)alloc_read(lf, g_w.lh.palettes.offset, g_w.lh.ties.count * 256);
    g_w.lod_slots = (uint8_t *)alloc_read(lf, g_w.lh.slots.offset, g_w.lh.slots.count);
    g_w.inst_piece = (uint16_t *)calloc(g_w.all_instances + 1, 2);
    g_w.mesh_class = (uint16_t *)calloc(g_w.lh.meshes.count + 1, 2);
    g_w.mesh_piece = (uint16_t *)calloc(g_w.lh.meshes.count + 1, 2);
    g_w.mesh_normals = (const uint8_t **)calloc(g_w.lh.meshes.count + 1, sizeof *g_w.mesh_normals);
    g_w.mesh_blends = (uint32_t *)malloc(g_w.lh.meshes.count * 4 + 4);
    if (!g_w.palettes_of || !g_w.lod_slots || !g_w.inst_piece || !g_w.mesh_class || !g_w.mesh_piece || !g_w.mesh_normals
        || !g_w.mesh_blends)
        return 0;
    memset(g_w.mesh_blends, 0xFF, g_w.lh.meshes.count * 4);
    /* A big shape whose corners move far on the way (Batalia's rocks, 3 units of 20) did so from 10 to 30
     * units off, as the game's tables have it: it swelled before him as he walked up to it (boot155). Such
     * ones change further off and slower, where it is a fraction of a dot a step; 10 to 17 % more vertices
     * in the levels that have many. */
    for (c = 0; c < g_w.lh.classes.count; ++c) {
        struct LodClass *k = (struct LodClass *)&g_w.lod_classes[c];
        if (k->move[0] > LOD_SWELLS || k->move[1] > LOD_SWELLS) {
            if (k->near_to < 30.0f) k->near_to = 30.0f;
            if (k->mid_to < 70.0f) k->mid_to = 70.0f;
            if (k->far_to < 130.0f) k->far_to = 130.0f;
        }
    }
    for (c = 0; c < g_w.lh.classes.count; ++c)
        for (d = 0; d < 3; ++d) {
            const struct LodClass *k = &g_w.lod_classes[c];
            uint32_t count;
            if (k->of[d] >= g_w.lh.meshes.count)
                continue;
            count = mesh_vertices(g_w.lod_first_mesh + k->of[d]);
            g_w.mesh_class[k->of[d]] = (uint16_t)c;
            if (count > most)
                most = count;
            if (d < 2 && k->move[d] > 0.0f) {
                g_w.mesh_blends[k->of[d]] = n;
                n += count * 2;
            }
        }
    /* (Without these, or memory for them, a tie's shape changes alone.) */
    pairs = (uint8_t *)alloc_read(lf, g_w.lh.blends.offset, g_w.lh.blends.count * 2);
    g_w.blends = pairs ? (uint8_t *)malloc(n + 1) : NULL;
    for (c = 0; g_w.blends && c < g_w.lh.meshes.count; ++c)
        if (g_w.mesh_blends[c] != ~0u)
            memcpy(g_w.blends + g_w.mesh_blends[c],
                   pairs + 2 * g_w.submeshes[g_w.meshes[g_w.lod_first_mesh + c].first_submesh].first_vertex,
                   mesh_vertices(g_w.lod_first_mesh + c) * 2);
    free(pairs);
    g_w.plain = (uint8_t *)XPhysicalAlloc(most * 4, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
    for (v = 0; g_w.plain && v < most; ++v)
        ((uint32_t *)g_w.plain)[v] = 0x80404040u;
    log_line("world: the ties' colours are made from %d KB as they are drawn", (int)((g_w.lh.ties.count * 256 + g_w.lh.slots.count + n) / 1024), 0, 0);
    return g_w.plain != NULL;
}

#define NORMAL_PIECE (64u * 1024u)
/* The point lights' normals (world_lights): the ground's, and what the ties' are made from. Without them, or
 * memory for them, blasts light only the characters. */
static void normals_load(HANDLE lf) {
    uint32_t *ground = NULL, i, v, used = NORMAL_PIECE, bytes = 0;
    while (g_w.ground < g_w.h.instances.count && g_w.instances[g_w.ground].kind == 0)
        ++g_w.ground;
    for (g_w.ground_ties = g_w.ground; g_w.ground_ties < g_w.h.instances.count && g_w.instances[g_w.ground_ties].kind == 1;)
        ++g_w.ground_ties;
    if (g_w.lh.normals.count != g_w.lh.classes.count) {
        log_line("world: this level's .lod file has no normals (an older one): blasts do not light the level", 0, 0, 0);
        return;
    }
    g_w.class_normals = (uint32_t *)alloc_read(lf, g_w.lh.normals.offset, g_w.lh.normals.count * 256);
    ground = (uint32_t *)alloc_read(lf, g_w.lh.ground.offset, g_w.lh.ground.count * 4);
    g_w.sub_normals = (D3DVertexBuffer *)calloc(g_w.h.submeshes.count + 1, sizeof *g_w.sub_normals);
    for (i = 0; g_w.class_normals && ground && g_w.sub_normals && i < g_w.h.submeshes.count; ++i) {
        const XlvSubmesh *sub = &g_w.submeshes[i];
        const uint32_t size = sub->vertices * 4;
        uint32_t *to;
        if (!size || sub->glass || size > NORMAL_PIECE || of_lod(i) || of_mob(i) || sub->first_vertex + sub->vertices > g_w.lh.ground.count)
            continue;
        if (used + size > NORMAL_PIECE) {
            if (g_w.normal_pieces == sizeof g_w.normal_mem / sizeof g_w.normal_mem[0]
                || !(g_w.normal_mem[g_w.normal_pieces] = XPhysicalAlloc(NORMAL_PIECE, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE)))
                break;
            ++g_w.normal_pieces;
            used = 0;
        }
        to = (uint32_t *)((uint8_t *)g_w.normal_mem[g_w.normal_pieces - 1] + used);
        for (v = 0; v < sub->vertices; ++v)
            to[v] = ground[sub->first_vertex + v];
        XGSetVertexBufferHeader(size, 0, 0, 0, &g_w.sub_normals[i], 0);
        D3DResource_Register((D3DResource *)&g_w.sub_normals[i], to);
        used += size;
        bytes += size;
    }
    free(ground);
    log_line("world: normals for the blasts' light on the ground, %d KB", (int)(bytes / 1024), 0, 0);
}

/* Whether a mesh's vertices move towards the next level of detail's (stream 2, the shader g_shader_morph). */
static int mesh_morphs(uint32_t mesh) {
    const uint32_t si = g_w.meshes[mesh].first_submesh;
    return g_shader_morph && g_w.sub_morph && of_lod(si) && g_w.sub_m[si] != NULL;
}

static int chunks_load(HANDLE f, HANDLE mf, HANDLE lf) {
    /* Room for each block's end left empty by an item that did not fit. */
    const uint32_t cap = (g_w.h.vertices.count * 24 + g_w.h.colours.count * 4
                          + (g_w.mobs ? g_w.mh.vertices.count * 24 : 0)
                          + (g_w.lods ? g_w.lh.vertices.count * 28 : 0)) / (16u * 1024u) + 64;
    uint32_t k;
    g_w.sub_v = (uint8_t **)calloc(g_w.h.submeshes.count + 1, sizeof *g_w.sub_v);
    g_w.inst_c = (uint8_t **)calloc(g_w.all_instances + 1, sizeof *g_w.inst_c);
    g_w.chunks = (void **)calloc(cap, sizeof *g_w.chunks);
    g_w.chunk_size = (uint32_t *)calloc(cap, sizeof *g_w.chunk_size);
    if (!g_w.sub_v || !g_w.inst_c || !g_w.chunks || !g_w.chunk_size)
        return 0;
    together_make();
    if (!chunks_fill(f, g_w.h.vertices.offset, g_w.sub_v, g_w.h.submeshes.count, cap, vertices_of, vertices_at)
        || (g_w.mobs && !chunks_fill(mf, g_w.mh.vertices.offset, g_w.sub_v, g_w.h.submeshes.count, cap, mob_vertices_of, vertices_at))
        || !chunks_fill(f, g_w.h.colours.offset, g_w.inst_c, g_w.h.instances.count, cap, colours_of, colours_at))
        return 0;
    if (g_w.lods) {
        g_w.sub_m = (uint8_t **)calloc(g_w.h.submeshes.count + 1, sizeof *g_w.sub_m);
        g_w.sub_morph = (D3DVertexBuffer *)calloc(g_w.h.submeshes.count + 1, sizeof *g_w.sub_morph);
        if (!g_w.sub_m || !g_w.sub_morph
            || !chunks_fill(lf, g_w.lh.vertices.offset, g_w.sub_v, g_w.h.submeshes.count, cap, lod_vertices_of, vertices_at)
            || !chunks_fill(lf, g_w.lh.deltas.offset, g_w.sub_m, g_w.h.submeshes.count, cap, lod_deltas_of, lod_deltas_at)
            || !lods_colours(lf))
            return 0;
        normals_load(lf);
        for (k = g_w.lod_first_sub; k < g_w.h.submeshes.count; ++k) {
            XGSetVertexBufferHeader(g_w.submeshes[k].vertices * 4, 0, 0, 0, &g_w.sub_morph[k], 0);
            D3DResource_Register((D3DResource *)&g_w.sub_morph[k], g_w.sub_m[k]);
        }
        for (k = 0; k < g_w.lh.classes.count; ++k) { /* those that stay as they are: no stream */
            const struct LodClass *c = &g_w.lod_classes[k];
            uint32_t d;
            for (d = 0; d < 3; ++d)
                if (c->of[d] != ~0u && (d == 2 || !(c->move[d] > 0.0f)))
                    g_w.sub_m[g_w.meshes[g_w.lod_first_mesh + c->of[d]].first_submesh] = NULL;
        }
    }
    for (k = 0; k < g_w.h.submeshes.count; ++k)
        if (g_w.submeshes[k].glass)
            g_w.sub_v[k] = g_w.sub_v[k - g_w.submeshes[k].glass];
    return 1;
}

/* Room for the positions the clipping looks through, a place in it per submesh: all but the skinned
 * classes', which only the chip poses from version 6 on (1.7 MB of them in Novalis). */
static void cpos_make(void) {
    uint32_t i, s, n = 0;
    g_w.sub_cpos = (float **)calloc(g_w.h.submeshes.count + 1, sizeof *g_w.sub_cpos);
    if (!g_w.sub_cpos || !g_w.submeshes || !g_w.meshes)
        return;
    for (i = 0; g_w.h.version >= 6 && g_w.moby_classes && i < g_w.h.moby_classes.count; ++i) {
        const XlvMobyClass *k = &g_w.moby_classes[i];
        if (k->first_skin == 0xFFFFFFFFu || k->mesh >= g_w.h.meshes.count)
            continue;
        for (s = 0; s < g_w.meshes[k->mesh].submeshes; ++s)
            g_w.sub_cpos[g_w.meshes[k->mesh].first_submesh + s] = (float *)1; /* none */
    }
    /* The sky's: nothing else is looked through on the processor since
     * the chip cuts the triangles itself (boot138). */
    for (i = 0; i < g_w.h.submeshes.count; ++i)
        if (!g_w.submeshes[i].glass)
            g_w.sub_cpos[i] = (float *)1;
    for (i = 0; i < g_w.h.instances.count; ++i)
        for (s = 0; g_w.instances[i].kind == 3 && g_w.instances[i].mesh < g_w.h.meshes.count
                    && s < g_w.meshes[g_w.instances[i].mesh].submeshes; ++s)
            g_w.sub_cpos[g_w.meshes[g_w.instances[i].mesh].first_submesh + s] = NULL;
    for (i = 0; i < g_w.h.submeshes.count; ++i)
        if (!g_w.sub_cpos[i] && !g_w.submeshes[i].glass)
            n += g_w.submeshes[i].vertices;
    g_w.cpos = (float *)malloc((size_t)n * 12 + 12);
    n = 0;
    for (i = 0; i < g_w.h.submeshes.count; ++i) {
        if (g_w.sub_cpos[i] || !g_w.cpos) {
            g_w.sub_cpos[i] = NULL;
        } else if (g_w.submeshes[i].glass) {
            g_w.sub_cpos[i] = g_w.sub_cpos[i - g_w.submeshes[i].glass];
        } else {
            g_w.sub_cpos[i] = g_w.cpos + (size_t)n * 3;
            n += g_w.submeshes[i].vertices;
        }
    }
}

/* A submesh's triangles whose three vertices have one joint each first in its indices, the others after, both
 * in the order they had (the chip keeps vertices by it), and how many indices those are. `skin`: its vertices'
 * joints and weights, 8 bytes each. */
static void singles_first(uint32_t si, const uint8_t *skin) {
    const XlvSubmesh *sub = &g_w.submeshes[si];
    uint16_t *ix = g_w.indices + sub->first_index, *rest;
    uint32_t i, front = 0, back = 0;
    if (!g_w.sub_single || sub->indices > 0xFFFF)
        return;
    rest = (uint16_t *)malloc((size_t)sub->indices * 2 + 2);
    if (!rest)
        return;
    for (i = 0; i + 2 < sub->indices; i += 3) {
        const uint16_t t[3] = {ix[i], ix[i + 1], ix[i + 2]};
        const int lone = skin[t[0] * 8 + 4] == 255 && skin[t[1] * 8 + 4] == 255 && skin[t[2] * 8 + 4] == 255;
        uint16_t *to = lone ? ix + front : rest + back;
        to[0] = t[0];
        to[1] = t[1];
        to[2] = t[2];
        *(lone ? &front : &back) += 3;
    }
    memcpy(ix + front, rest, (size_t)back * 2);
    free(rest);
    g_w.sub_single[si] = (uint16_t)front;
}

static int g_had_lods; /* the last load_level found the file */
static int load_level(int number, int with_lods) {
    char path[64];
    HANDLE f, lf = INVALID_HANDLE_VALUE, mf = INVALID_HANDLE_VALUE;
    uint32_t i, n, colour_streams = 0;
    uint16_t *texels = NULL;
    DWORD start = GetTickCount();

    unload();
    shine_reserve();
    PHASE("world: loading a level");
    _snprintf(path, sizeof path, "D:\\data\\xbox\\level_%02d.xlv", number);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        log_line("world: no D:\\data\\xbox\\level_%02d.xlv (convert it with xbox/tools/make_levels.py)", number, 0, 0);
        return 0;
    }
    if (!read_at(f, 0, &g_w.h, sizeof g_w.h) || memcmp(g_w.h.magic, "OXLV", 4) != 0 || (g_w.h.version < 2 || g_w.h.version > 6)) {
        char why[160];
        _snprintf(why, sizeof why, "world: level_%02d.xlv is not a level this build reads (starts %02x %02x %02x %02x, version %lu; 2 to 6 are read)",
                  number, (unsigned char)g_w.h.magic[0], (unsigned char)g_w.h.magic[1], (unsigned char)g_w.h.magic[2],
                  (unsigned char)g_w.h.magic[3], (unsigned long)g_w.h.version);
        why[sizeof why - 1] = 0;
        openrac_xbox_log_info(why);
        CloseHandle(f);
        return 0;
    }
    if (g_w.h.version < 4) {
        /* No visibility: those header words were the start of the texture table. */
        g_w.h.occlusion.count = g_w.h.occlusion.offset = 0;
        g_w.h.pvs.count = g_w.h.pvs.offset = 0;
    }

    {
        char line[120];
        _snprintf(line, sizeof line, "world: level %d, %lu KB of file, with %lu KB free", number,
                  (unsigned long)(GetFileSize(f, NULL) / 1024), (unsigned long)(free_memory() / 1024));
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
    }
    g_w.meshes = (XlvMesh *)alloc_read(f, g_w.h.meshes.offset, g_w.h.meshes.count * sizeof(XlvMesh));
    g_w.submeshes = (XlvSubmesh *)alloc_read(f, g_w.h.submeshes.offset, g_w.h.submeshes.count * sizeof(XlvSubmesh));
    g_w.instances = (XlvInstance *)alloc_read(f, g_w.h.instances.offset, g_w.h.instances.count * sizeof(XlvInstance));
    g_w.all_instances = g_w.h.instances.count;
    if (g_w.meshes && g_w.submeshes && g_w.instances)
        mf = mobs_open(number, f);
    if (with_lods && g_w.meshes && g_w.submeshes && g_w.instances)
        lf = lods_open(number);
    g_had_lods = g_w.lods != NULL;
    /* Textures: each read into a texture of its own - the 16-bit formats swizzled, DXT copied in
     * as the chip reads it (compressed, not swizzled), or decoded to 16 bits when the chip's DXT
     * can't be had or D:\data\xbox\no_dxt is there. */
    {
        XlvTexture *table = (XlvTexture *)alloc_read(f, g_w.h.textures.offset, g_w.h.textures.count * sizeof(XlvTexture));
        HANDLE marker = CreateFileA("D:\\data\\xbox\\no_dxt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, NULL);
        const int no_dxt = marker != INVALID_HANDLE_VALUE;
        uint16_t *decoded = NULL;
        int made_dxt = 0, made_16 = 0, decoded_n = 0, bad_size = 0, bad_read = 0, failed = 0, mismatched = 0;
        HRESULT last_hr = 0;
        if (no_dxt)
            CloseHandle(marker);
        g_w.textures = (D3DTexture **)calloc(g_w.h.textures.count + 1, sizeof(D3DTexture *));
        g_w.tex_flags = (uint8_t *)calloc(g_w.h.textures.count + 1, 1);
        texels = (uint16_t *)malloc(512 * 512 * 2);
        uint32_t *work = (uint32_t *)malloc(512 * 512 * 4); /* NULL: the whole sizes alone */
        uint8_t *of_level = textures_of_level(), *of_mobys = textures_of_mobys();
        glass_done();
        g_glass_of = (uint8_t **)calloc(g_w.h.textures.count + 1, sizeof *g_glass_of);
        g_w.palettes = (D3DPalette **)calloc(g_w.h.textures.count + 1, sizeof(D3DPalette *));
        g_level_ms = GetTickCount();
        for (i = 0; table && texels && i < g_w.h.textures.count; ++i) {
            const XlvTexture *t = &table[i];
            D3DTexture *tex = NULL;
            D3DLOCKED_RECT lr;
            HRESULT hr;
            int dxt = t->format == 3 || t->format == 4;
            const uint32_t want = dxt ? (uint32_t)t->width * t->height / (t->format == 3 ? 2 : 1)
                          : t->format == 6 ? 1024 + (uint32_t)t->width * t->height
                                      : (uint32_t)t->width * t->height * (t->format == 5 ? 4 : 2);
            const uint16_t *source = texels;
            int levels = work && t->format != 2 && t->format != 6 && of_level && of_level[i] ? openrac_texture_levels(t->width, t->height) : 1;
            D3DFORMAT format = t->format == 1 ? D3DFMT_R5G6B5 : t->format == 5 ? D3DFMT_A8R8G8B8 : D3DFMT_A4R4G4B4;
            if (t->width > 512 || t->height > 512 || t->bytes != want || t->bytes > 512 * 512 * 2) {
                ++bad_size;
                continue;
            }
            if (!read_at(f, t->offset, texels, t->bytes)) {
                ++bad_read;
                continue;
            }
            if (t->format == 6) { /* 256 colours: the palette, then a byte a texel */
                D3DPalette *pal = g_w.palettes ? D3DDevice_CreatePalette2(D3DPALETTE_256) : NULL;
                D3DCOLOR *colours;
                if (!pal || FAILED(D3DDevice_CreateTexture(t->width, t->height, 1, 0, D3DFMT_P8, 0, &tex))) {
                    if (pal)
                        D3DResource_Release((D3DResource *)pal);
                    ++failed;
                    continue;
                }
                D3DPalette_Lock(pal, &colours, 0);
                memcpy(colours, texels, 1024);
                D3DTexture_LockRect(tex, 0, &lr, NULL, 0);
                XGSwizzleRect((const uint8_t *)texels + 1024, 0, NULL, lr.pBits, t->width, t->height, NULL, 1);
                D3DTexture_UnlockRect(tex, 0);
                g_w.palettes[i] = pal;
                g_w.textures[i] = tex;
                g_w.tex_flags[i] = t->flags & 3;
                ++made_16;
                continue;
            }
            if (dxt && !no_dxt) {
                hr = D3DDevice_CreateTexture(t->width, t->height, levels, 0, t->format == 3 ? D3DFMT_DXT1 : D3DFMT_DXT5, 0, &tex);
                if (FAILED(hr)) {
                    last_hr = hr;
                    ++failed;
                    tex = NULL;
                }
            }
            if (tex) {
                D3DTexture_LockRect(tex, 0, &lr, NULL, 0);
                memcpy(lr.pBits, texels, t->bytes);
                if (memcmp(lr.pBits, texels, t->bytes < 64 ? t->bytes : 64) != 0)
                    ++mismatched;
                if (made_dxt == 0) {
                    char line[200];
                    _snprintf(line, sizeof line,
                              "world: first DXT texture %ux%u format %u: header format %08lx size %08lx data %08lx, pitch %d",
                              t->width, t->height, t->format, (unsigned long)tex->Format, (unsigned long)tex->Size,
                              (unsigned long)tex->Data, lr.Pitch);
                    line[sizeof line - 1] = 0;
                    openrac_xbox_log_info(line);
                }
                D3DTexture_UnlockRect(tex, 0);
                ++made_dxt;
            } else {
                if (dxt) {
                    /* Decoded to 16 bits: R5G6B5 for DXT1 (opaque), A4R4G4B4 for DXT5. */
                    if (!decoded)
                        decoded = (uint16_t *)malloc(512 * 512 * 2);
                    if (!decoded) {
                        ++failed;
                        continue;
                    }
                    dxt_decode((const uint8_t *)texels, t->width, t->height, t->format == 4, decoded);
                    source = decoded;
                    levels = 1;
                    format = t->format == 3 ? D3DFMT_R5G6B5 : D3DFMT_A4R4G4B4;
                    ++decoded_n;
                }
                hr = D3DDevice_CreateTexture(t->width, t->height, levels, 0, format, 0, &tex);
                if (FAILED(hr)) {
                    last_hr = hr;
                    ++failed;
                    continue;
                }
                D3DTexture_LockRect(tex, 0, &lr, NULL, 0);
                XGSwizzleRect(source, 0, NULL, lr.pBits, t->width, t->height, NULL, t->format == 5 ? 4 : 2);
                D3DTexture_UnlockRect(tex, 0);
                ++made_16;
            }
            if (levels > 1)
                texture_smaller(tex, t, texels, work, levels);
            g_w.textures[i] = tex;
            g_w.tex_flags[i] = t->flags & 3;
            if (t->format == 4 && dxt5_see_through((const uint8_t *)texels, t->bytes))
                g_w.tex_flags[i] |= TEX_SEE_THROUGH;
            if (g_glass_of && of_mobys && of_mobys[i])
                g_glass_of[i] = glass_texels(t, (const uint8_t *)texels);
        }
        {
            char line[200];
            _snprintf(line, sizeof line,
                      "world: %lu textures (%lu ms): %d DXT, %d 16-bit (%d decoded from DXT%s); %d wrong size, %d unread, %d not made (last %08lx), %d copied wrong",
                      (unsigned long)g_w.h.textures.count, (unsigned long)g_level_ms, made_dxt, made_16, decoded_n, no_dxt ? ", no_dxt there" : "",
                      bad_size, bad_read, failed, (unsigned long)last_hr, mismatched);
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
        }
        g_level_ms = GetTickCount() - g_level_ms;
        free(work);
        free(of_level);
        free(of_mobys);
        free(decoded);
        free(table);
        free(texels);
    }

    g_w.indices = level_indices(f, mf, lf);
    blend_see_through();
    if (g_w.h.version == 2) {
        /* Version 2: no skins (its header ends at the classes; its classes are 12 bytes). */
        uint8_t *old = (uint8_t *)alloc_read(f, g_w.h.moby_classes.offset, g_w.h.moby_classes.count * 12);
        g_w.h.skins.count = g_w.h.skins.offset = 0;
        g_w.moby_classes = (XlvMobyClass *)malloc((g_w.h.moby_classes.count + 1) * sizeof(XlvMobyClass));
        for (i = 0; old && g_w.moby_classes && i < g_w.h.moby_classes.count; ++i) {
            memcpy(&g_w.moby_classes[i], old + i * 12, 12);
            g_w.moby_classes[i].first_skin = 0xFFFFFFFFu;
        }
        if (!old) {
            free(g_w.moby_classes);
            g_w.moby_classes = NULL;
        }
        free(old);
    } else if (!g_w.mobs) {
        g_w.moby_classes = (XlvMobyClass *)alloc_read(f, g_w.h.moby_classes.offset,
                                                      g_w.h.moby_classes.count * sizeof(XlvMobyClass));
    }
    glass_places();
    if (g_w.mobs)
        g_w.mob_first_sub = g_w.meshes[g_w.mob_first_mesh].first_submesh;
    if (g_w.lods) /* (the mobys' glass has its places before them) */
        g_w.lod_first_sub = g_w.meshes[g_w.lod_first_mesh].first_submesh;
    cpos_make();
    g_w.qbox = (float *)malloc((size_t)g_w.h.meshes.count * 16 + 16);
    /* The vertices are read where they stay, cached for now: the copy of their positions the
     * clipping looks through is made from them (write-combined memory is slow to read), and what
     * else the load needs of them. A copy of them on the side was 8 MB for Novalis. */
    if (!g_w.indices || !g_w.meshes || !g_w.submeshes || !g_w.instances || !g_w.moby_classes
        || !g_w.cpos || !g_w.qbox || !chunks_load(f, mf, lf)) {
        /* Which piece: the memory it was in, or the file. */
        char why[200];
        _snprintf(why, sizeof why, "world: not had: vertices and colours %d (%lu blocks of them), indices %d, meshes %d/%d, instances %d, classes %d, positions %d (%lu KB), last error %lu",
                  !g_w.chunks, (unsigned long)g_w.chunk_count, !g_w.indices, !g_w.meshes, !g_w.submeshes, !g_w.instances, !g_w.moby_classes,
                  !g_w.cpos, (unsigned long)(g_w.h.vertices.count * 12 / 1024), (unsigned long)GetLastError());
        why[sizeof why - 1] = 0;
        openrac_xbox_log_info(why);
        CloseHandle(f);
        if (lf != INVALID_HANDLE_VALUE)
            CloseHandle(lf);
        if (mf != INVALID_HANDLE_VALUE)
            CloseHandle(mf);
        log_line("world: level %d did not fit or could not be read, %d KB free now", number, (int)(free_memory() / 1024), 0);
        glass_done();
        together_done();
        unload();
        return 0;
    }
    CloseHandle(f);
    if (lf != INVALID_HANDLE_VALUE)
        CloseHandle(lf);
    if (mf != INVALID_HANDLE_VALUE) { /* its skins are the ones */
        g_w.skins = (uint8_t *)alloc_read(mf, g_w.mh.skins.offset, g_w.mh.skins.count * 8);
        g_w.h.skins.count = g_w.skins ? g_w.mh.skins.count : 0;
        CloseHandle(mf);
    }
    {
        uint32_t whole = 0;
        for (i = 0; i < g_w.chunk_count; ++i)
            whole += g_w.chunk_size[i] == CHUNK;
        log_line("world: vertices and colours in %d pieces, %d of them of 256 KB; %d KB free", (int)g_w.chunk_count,
                 (int)whole, (int)(free_memory() / 1024));
    }
    together_done();
    glass_split();
    glass_done();
    quantise();
    /* The skinned classes: their joints and weights, and their meshes' vertices kept where the
     * processor reads them fast, to pose each frame. */
    g_w.class_vertices = (uint8_t **)calloc(g_w.h.moby_classes.count + 1, sizeof(uint8_t *));
    if (g_w.h.skins.count && !g_w.mobs) {
        HANDLE f2 = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f2 != INVALID_HANDLE_VALUE) {
            g_w.skins = (uint8_t *)alloc_read(f2, g_w.h.skins.offset, g_w.h.skins.count * 8);
            CloseHandle(f2);
        }
    }
    /* The game's visibility: each instance's word and the camera grid (version 4). */
    g_w.occl = (uint16_t *)malloc((g_w.h.instances.count + 1) * 2);
    for (i = 0; g_w.occl && i < g_w.h.instances.count; ++i)
        g_w.occl[i] = PVS_ALWAYS;
    if (g_w.occl && g_w.h.occlusion.count == g_w.h.instances.count && g_w.h.pvs.count >= 8) {
        HANDLE f3 = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f3 != INVALID_HANDLE_VALUE) {
            g_w.pvs = (uint8_t *)malloc(g_w.h.pvs.count);
            if (!read_at(f3, g_w.h.occlusion.offset, g_w.occl, g_w.h.instances.count * 2)
                || !g_w.pvs || !read_at(f3, g_w.h.pvs.offset, g_w.pvs, g_w.h.pvs.count)) {
                free(g_w.pvs);
                g_w.pvs = NULL;
                for (i = 0; i < g_w.h.instances.count; ++i)
                    g_w.occl[i] = PVS_ALWAYS;
            } else {
                g_w.pvs_bytes = g_w.h.pvs.count;
            }
            CloseHandle(f3);
        }
    }
    memset(g_w.mask, 0xFF, sizeof g_w.mask);
    g_w.mask_kept = 0;
    for (i = 0; g_w.skins && g_w.class_vertices && i < g_w.h.moby_classes.count; ++i) {
        const XlvMobyClass *k = &g_w.moby_classes[i];
        uint32_t first, count = 0, s2;
        const XlvMesh *mesh;
        if (k->first_skin == 0xFFFFFFFFu || k->mesh >= g_w.h.meshes.count)
            continue;
        mesh = &g_w.meshes[k->mesh];
        first = g_w.submeshes[mesh->first_submesh].first_vertex;
        for (s2 = 0; s2 < mesh->submeshes; ++s2)
            count += submesh_vertices(mesh->first_submesh + s2);
        if (k->first_skin + count > g_w.h.skins.count)
            continue;
        /* From version 6 on only the chip poses (draw_posed): a mark that the class has a skin, no
         * copy of its positions (1.7 MB for Novalis). */
        g_w.class_vertices[i] = (uint8_t *)malloc(g_w.h.version >= 6 ? 1 : (size_t)count * 12);
        if (g_w.class_vertices[i] && g_w.h.version < 6) {
            uint32_t v2;
            for (v2 = 0; v2 < count; ++v2)
                memcpy(g_w.class_vertices[i] + (size_t)v2 * 12, g_w.sub_v[mesh->first_submesh] + (size_t)v2 * 24, 12);
        }
    }
    sky_build();
    /* Read through: the chip's from here on. What the cache still holds of them is written back
     * first. */
    __asm__ __volatile__("wbinvd");
    for (i = 0; i < g_w.chunk_count; ++i)
        XPhysicalProtect(g_w.chunks[i], g_w.chunk_size[i], PAGE_READWRITE | PAGE_WRITECOMBINE);

    /* A stream per submesh: its vertices. */
    g_w.sub_streams = (D3DVertexBuffer *)calloc(g_w.h.submeshes.count + 1, sizeof(D3DVertexBuffer));
    for (i = 0; i < g_w.h.submeshes.count; ++i) {
        XGSetVertexBufferHeader(g_w.submeshes[i].vertices * 24, 0, 0, 0, &g_w.sub_streams[i], 0);
        D3DResource_Register((D3DResource *)&g_w.sub_streams[i], g_w.sub_v[i]);
    }
    /* The skinned classes' joints and weights where the chip reads them, a stream per submesh,
     * and each class's joint count (posed on the chip when its palette fits the constants). */
    if (g_w.skins && g_w.h.skins.count) {
        g_w.skin_streams = (D3DVertexBuffer *)calloc(g_w.h.submeshes.count + 1, sizeof(D3DVertexBuffer));
        g_w.class_joints = (uint8_t *)calloc(g_w.h.moby_classes.count + 1, 1);
        g_w.sub_single = (uint16_t *)calloc(g_w.h.submeshes.count + 1, 2);
        if (!g_w.skin_streams || !g_w.class_joints) {
            free(g_w.skin_streams);
            free(g_w.class_joints);
            g_w.skin_streams = NULL;
            g_w.class_joints = NULL;
        } else {
            uint32_t e, block_used = 0, block_room = 0;
            for (e = 0; e < g_w.h.skins.count; ++e) {
                uint8_t sk[8], *o = g_w.skins + (size_t)e * 8;
                int j;
                memcpy(sk, o, 8);
                /* An unused slot (weight 0, its number perhaps past the palette) given the first
                 * joint's number, so that it reads a real joint; a lone joint (weight 255 first)
                 * as it is. */
                for (j = 0; j < 4; ++j) {
                    o[j] = sk[4 + j] ? sk[j] : sk[0];
                    o[4 + j] = sk[4] == 255 ? (j == 0 ? 255 : 0) : sk[4 + j];
                }
            }
            /* Each submesh its own palette: the joints its vertices use, in order, and its
             * vertices' joint numbers made places in that list (a class may use 111 joints, more
             * than the constants hold, while one submesh uses a few). */
            g_w.sub_joint_first = (uint32_t *)calloc(g_w.h.submeshes.count + 1, 4);
            g_w.sub_joint_count = (uint8_t *)calloc(g_w.h.submeshes.count + 1, 1);
            g_w.sub_joints = (uint8_t *)malloc((size_t)g_w.h.submeshes.count * SKIN_JOINTS + 1);
            for (i = 0; g_w.sub_joint_first && g_w.sub_joint_count && g_w.sub_joints && i < g_w.h.moby_classes.count; ++i) {
                const XlvMobyClass *k = &g_w.moby_classes[i];
                const XlvMesh *mesh;
                uint32_t first, count = 0, s2, e2;
                int fits = 1;
                if (k->first_skin == 0xFFFFFFFFu || k->mesh >= g_w.h.meshes.count)
                    continue;
                mesh = &g_w.meshes[k->mesh];
                first = g_w.submeshes[mesh->first_submesh].first_vertex;
                for (s2 = 0; s2 < mesh->submeshes; ++s2)
                    count += submesh_vertices(mesh->first_submesh + s2);
                if (k->first_skin + count > g_w.h.skins.count)
                    continue;
                for (s2 = 0; s2 < mesh->submeshes; ++s2) {
                    const uint32_t si = mesh->first_submesh + s2;
                    const XlvSubmesh *sub = &g_w.submeshes[si];
                    uint8_t place[256];
                    uint32_t n = 0;
                    if (sub->glass) {
                        const uint32_t whole = si - sub->glass; /* (blended: its triangles keep their order) */
                        g_w.sub_joint_first[si] = g_w.sub_joint_first[whole];
                        g_w.sub_joint_count[si] = g_w.sub_joint_count[whole];
                        g_w.skin_streams[si] = g_w.skin_streams[whole];
                        continue;
                    }
                    memset(place, 0xFF, sizeof place);
                    g_w.sub_joint_first[si] = si * SKIN_JOINTS;
                    for (e2 = 0; e2 < sub->vertices && fits; ++e2) {
                        uint8_t *o = g_w.skins + (size_t)(k->first_skin + sub->first_vertex - first + e2) * 8;
                        int j;
                        for (j = 0; j < 4; ++j) {
                            if (place[o[j]] == 0xFF) {
                                if (n == SKIN_JOINTS) {
                                    fits = 0;
                                    break;
                                }
                                place[o[j]] = (uint8_t)n;
                                g_w.sub_joints[si * SKIN_JOINTS + n++] = o[j];
                            }
                            o[j] = place[o[j]];
                        }
                    }
                    g_w.sub_joint_count[si] = (uint8_t)n;
                    if (fits && sub->alpha != 2)
                        singles_first(si, g_w.skins + (size_t)(k->first_skin + sub->first_vertex - first) * 8);
                    /* Where the chip reads them: blocks as the vertices' are (in one piece, 1.1 MB for
                     * Novalis, there was no memory for them and nobody moved: boot108, boot109). */
                    if (block_used + sub->vertices * 8 > block_room) {
                        void *mem = NULL;
                        for (block_room = CHUNK; g_w.skin_block_count < 64 && !mem && block_room >= sub->vertices * 8
                                                 && block_room >= 16u * 1024u; block_room >>= 1)
                            mem = XPhysicalAlloc(block_room, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
                        block_room <<= 1;
                        if (!mem) {
                            block_used = block_room = 0;
                            fits = 0;
                            continue;
                        }
                        g_w.skin_blocks[g_w.skin_block_count++] = mem;
                        block_used = 0;
                    }
                    {
                        uint8_t *to = (uint8_t *)g_w.skin_blocks[g_w.skin_block_count - 1] + block_used;
                        const uint8_t *from = g_w.skins + (size_t)(k->first_skin + sub->first_vertex - first) * 8;
                        for (e2 = 0; e2 < sub->vertices; ++e2) {
                            uint8_t v8[8];
                            int j;
                            memcpy(v8, from + (size_t)e2 * 8, 8);
                            for (j = 0; j < 4; ++j)
                                v8[j] = joint_row(v8[j]);
                            memcpy(to + (size_t)e2 * 8, v8, 8);
                        }
                        block_used += sub->vertices * 8;
                        XGSetVertexBufferHeader(sub->vertices * 8, 0, 0, 0, &g_w.skin_streams[si], 0);
                        D3DResource_Register((D3DResource *)&g_w.skin_streams[si], to);
                    }
                }
                g_w.class_joints[i] = fits ? 1 : 0;
            }
            {
                int classes = 0, fit = 0;
                for (i = 0; i < g_w.h.moby_classes.count; ++i)
                    if (g_w.moby_classes[i].first_skin != 0xFFFFFFFFu) {
                        ++classes;
                        fit += g_w.class_joints[i] != 0;
                    }
                log_line("world: %d skinned classes, %d posed on the chip (each submesh up to %d joints)",
                         classes, fit, SKIN_JOINTS);
            }
        }
    }
    /* The chip's copy of the joints and weights is the one used from version 6 on. */
    if (g_w.h.version >= 6 && g_w.skin_block_count) {
        free(g_w.skins);
        g_w.skins = NULL;
    }
    /* A colour stream per submesh of each instance that has its own colours. */
    g_w.colour_stream_first = (uint32_t *)malloc((g_w.all_instances + 1) * 4);
    for (i = 0; i < g_w.all_instances; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        g_w.colour_stream_first[i] = ~0u;
        if (in->first_colour == LOD_COLOURS) {
            g_w.colour_stream_first[i] = LOD_COLOURS;
        } else if (in->first_colour != 0xFFFFFFFFu && in->mesh < g_w.h.meshes.count) {
            g_w.colour_stream_first[i] = colour_streams;
            colour_streams += g_w.meshes[in->mesh].submeshes;
        }
    }
    g_w.colour_streams = (D3DVertexBuffer *)calloc(colour_streams + 1, sizeof(D3DVertexBuffer));
    for (i = 0; i < g_w.all_instances; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        uint32_t s, at;
        if (g_w.colour_stream_first[i] >= LOD_COLOURS)
            continue;
        at = 0;
        for (s = 0; s < g_w.meshes[in->mesh].submeshes; ++s) {
            const XlvSubmesh *sub = &g_w.submeshes[g_w.meshes[in->mesh].first_submesh + s];
            D3DVertexBuffer *vb = &g_w.colour_streams[g_w.colour_stream_first[i] + s];
            XGSetVertexBufferHeader(sub->vertices * 4, 0, 0, 0, vb, at * 4);
            D3DResource_Register((D3DResource *)vb, g_w.inst_c[i]);
            at += sub->vertices;
        }
    }
    XGSetIndexBufferHeader(g_w.h.indices.count * 2, 0, D3DFMT_INDEX16, 0, &g_w.index_header, 0);
    D3DResource_Register((D3DResource *)&g_w.index_header, g_w.indices);
    g_w.visible = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    g_w.bounds = (float *)malloc((g_w.h.instances.count + 1) * 16);
    for (i = 0; g_w.bounds && i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        float *b = g_w.bounds + i * 4;
        b[0] = in->centre[0];
        b[1] = in->centre[1];
        b[2] = in->centre[2];
        b[3] = (in->kind == 3 || in->mesh >= g_w.h.meshes.count) ? -1.0f : in->radius;
    }
    /* The shrubs' numbers: the level file has them in the game's order (make_levels.py writes
     * every one of the export's, which keeps the game's), so the nth is the game's nth. */
    g_w.shrub_of = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    g_w.shrub_total = 0;
    for (i = 0; g_w.shrub_of && i < g_w.h.instances.count; ++i)
        g_w.shrub_of[i] = g_w.instances[i].kind == 2 ? g_w.shrub_total++ : ~0u;
    g_w.number = number;
    n = g_w.h.instances.count;
    log_line("world: level %d loaded, %d instances, in %d ms", number, (int)n, (int)(GetTickCount() - start));
    {
        LONG k = 0;
        for (i = 0; g_w.class_vertices && i < g_w.h.moby_classes.count && k < 512; ++i)
            if (g_w.class_vertices[i])
                g_skinned_ids[k++] = (int32_t)g_w.moby_classes[i].class_id;
        InterlockedExchange(&g_skinned_level, number);
        InterlockedExchange(&g_skinned_count, k);
    }
    shine_load(number);
    PHASE("world: recording the level's command buffers");
    build_cells();
    PHASE("world: level ready");
    return 1;
}

static int load(int number) {
    if (load_level(number, 1))
        return 1;
    /* No room for the ties' levels of detail: the level as it was before them. */
    return g_had_lods && load_level(number, 0);
}

/* ---- Drawing ---- */

static float dot3(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

/* Whether a sphere is within the view's cone and its 2000 units. */
static int sphere_in_view(const openrac_gs_world *c, const float *centre, float radius) {
    const float r[3] = {-c->left[0], -c->left[1], -c->left[2]};
    const float hx = sqrtf(1.0f + c->tan_x * c->tan_x), hy = sqrtf(1.0f + c->tan_y * c->tan_y);
    float d[3], z, x, y;
    d[0] = centre[0] - c->eye[0];
    d[1] = centre[1] - c->eye[1];
    d[2] = centre[2] - c->eye[2];
    z = dot3(d, c->forward);
    if (z < -radius || z > 2000.0f + radius)
        return 0;
    x = dot3(d, r);
    y = dot3(d, c->up);
    return !(fabsf(x) - z * c->tan_x > radius * hx || fabsf(y) - z * c->tan_y > radius * hy);
}

/* The instances to draw directly: the sky's shells first, then (`statics`) the static ones in
 * view. */
/* What the game's shrub renderer drew of each of the level's shrubs this frame (openrac_gs_world's
 * shrub_alpha), or NULL when not known (every shrub drawn); the shrubs left out for it. */
static const uint8_t *g_shrub_alpha;
/* The level's shrubs as the game keeps them (openrac_gs_world's shrub_static), from which
 * ShrubProc's fades and billboards are worked out each frame from this renderer's own view, or
 * NULL. */
static const openrac_gs_shrub_static *g_shrub_static;
/* A shrub's billboard this frame: the sprite's matrix (column-major), its mesh, its alpha and its colour. */
struct Billboard {
    float m[16];
    uint32_t mesh, alpha, colour;
};
static struct Billboard *g_bb;
static uint32_t g_bb_count, g_bb_cap;
/* Each frame, summed for the log: shrubs past their draw distance, meshes drawn fading, meshes
 * drawn whole, billboards drawn (alone or crossing over), billboards that found no mesh. */
static uint32_t g_shrub_fades[5];
/* From a debugger: 1 leaves out the draw-distance test (g_no_reach) or the camera grid's words
 * (g_no_occl) for every directly drawn instance. */
volatile int g_no_reach, g_no_occl;
static uint32_t g_shrubs_hidden;

/* Whether instance `i` is a shrub the game did not draw this frame. */
static int shrub_hidden(uint32_t i) {
    return g_shrub_alpha && g_w.shrub_of && g_w.shrub_of[i] != ~0u && g_shrub_alpha[g_w.shrub_of[i]] == 0;
}

static uint32_t cull(const openrac_gs_world *c, int statics) {
    const float r[3] = {-c->left[0], -c->left[1], -c->left[2]};
    const float hx = sqrtf(1.0f + c->tan_x * c->tan_x), hy = sqrtf(1.0f + c->tan_y * c->tan_y);
    uint32_t i, n = 0;
    if (g_w.sky_list)
        for (i = 0; i < g_w.sky_list_count; ++i)
            g_w.visible[n++] = g_w.sky_list[i];
    else
        for (i = 0; i < g_w.h.instances.count; ++i)
            if (g_w.instances[i].kind == 3)
                g_w.visible[n++] = i;
    for (i = 0; statics && i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        float d[3], z, x, y;
        if (in->kind == 3 || in->mesh >= g_w.h.meshes.count)
            continue;
        if (g_w.occl && g_w.occl[i] != PVS_ALWAYS && !pvs_visible(g_w.occl[i]))
            continue;
        if (shrub_hidden(i)) {
            ++g_shrubs_hidden;
            continue;
        }
        d[0] = in->centre[0] - c->eye[0];
        d[1] = in->centre[1] - c->eye[1];
        d[2] = in->centre[2] - c->eye[2];
        z = dot3(d, c->forward);
        if (z < -in->radius || z > 2000.0f + in->radius)
            continue;
        if (in->draw_distance > 0.0f && dot3(d, d) > (in->draw_distance + in->radius) * (in->draw_distance + in->radius))
            continue;
        /* Smaller than about a pixel and a half on screen (480 lines over the view's height). */
        if (z > 1.0f && in->radius * 480.0f < 0.75f * z * c->tan_y * 2.0f)
            continue;
        x = dot3(d, r);
        y = dot3(d, c->up);
        if (fabsf(x) - z * c->tan_x > in->radius * hx || fabsf(y) - z * c->tan_y > in->radius * hy)
            continue;
        g_w.visible[n++] = i;
    }
    return n;
}

/* What the device was last set to, so a draw sets only what changes (each call is CPU time the
 * game shares). -1: not known. */
static struct {
    D3DTexture *tex;
    int textured, address, alpha_test, blend, zwrite, aref;
} g_set;

/* Drawing shrubs: their cut-out textures blended, as the PS2 draws every shrub (PRIM 0x7C, ABE;
 * ALPHA_1 (Cs - Cd) As + Cd) with the alpha test at 0x20 of 0x80, a quarter (SHRUB_SKY.md 4).
 * Cut out at a half and unblended, Veldin's soft dirt patches by the hangar were solid olive
 * slabs cutting through one another and the ground (boot83-84). */
static int g_shrub_pass;

static void forget_state(void) {
    g_set.tex = (D3DTexture *)1;
    g_set.textured = g_set.address = g_set.alpha_test = g_set.blend = g_set.zwrite = g_set.aref = -1;
}

static uint32_t g_draws; /* draw calls this frame */


/* Sets what `sub` needs and draws it, with its vertices from `stream` and colours from `colours`
 * (NULL: its own). Sets only what changed since the last (g_set). */
/* The moby being drawn's fade (0x80 whole): below, its alpha scaled in texture stage 1 by the
 * texture factor's and blended, its alpha test's reference scaled with it. */
static uint32_t g_fade = 0x80, g_fade_set = 0x80;
/* The texture factor holds a fade's alpha: a recorded buffer, which multiplies by it in stage 1
 * if that is still on, needs it whole again first (fade_unset). */
static int g_tf_faded;
static void fade_state(void) {
    if (g_fade == g_fade_set)
        return;
    if (g_fade < 0x80) {
        D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, (DWORD)(((g_fade * 255u) / 0x80u) << 24) | 0x00FFFFFFu);
        g_tf_faded = 1;
        D3DDevice_SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        D3DDevice_SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
        D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
        D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
        D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
    } else {
        D3DDevice_SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        /* Whole again: untextured parts here and the 2D picture's boxes and text multiply by it
         * too (boot101-104's help window went see-through with the last object that faded). */
        if (g_tf_faded) {
            D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, g_tint ? g_tint : 0xFFFFFFFFu);
            g_tf_faded = 0;
        }
    }
    g_fade_set = g_fade;
}

/* Before a recorded buffer runs: the texture factor whole (the buffers do not set it, and a
 * fade's stage 1, still on, would fade them). */
static void fade_unset(void) {
    g_fade = 0x80;
    if (g_tf_faded) {
        D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu);
        g_tf_faded = 0;
        g_fade_set = 0x7FFFFFFFu;
    }
}

static int g_fog_on; /* the frame fogs the world (not the sky, not the 2D picture) */
/* The fog's line in the shader (c10), and the sky's: F 1, no fog. Fog stays switched on for the
 * whole world, the sky kept out by its constants: FOGENABLE is among the states Direct3D sends
 * only with a draw, so switched on after the sky's draws it did not reach the chip before the
 * level's recorded buffers ran, and most of the level went unfogged (boot102). */
static float g_fog_k[4] = {0.0f, 1.0f, 1.0f, 1.0f};
/* From a debugger: 1 no fog, 2 everything wholly fogged (what keeps its colour gets no fog). */
volatile int g_fog_debug;
/* The shared shader constants c4-c10 (camera, near plane, guard, fog) as the frame set them. A
 * posed moby's joint palette (c-36 up, three a joint) runs over them past 13 joints; the next draw
 * through the other shaders puts them back (shader_matrix). boot98-103 did not: every unposed moby
 * listed after a posed one was transformed by joints for a camera and went missing, Veldin's
 * plants all together, coming and going with which four mobys were nearest. */
static float g_shared_k[7][4];
static int g_shared_lost;
static const float g_fog_none[4] = {0.0f, 1.0f, 1.0f, 1.0f};

/* The see-through surfaces' solid texels alone (a window's frame, in the same picture as its panes),
 * with their depth. */
static int g_glass_solid;
/* An effect moby (openrac_gs_moby.effect) being drawn: all of it blended, no depth left. */
static int g_effect;
/* The point lights' pass over the level (world_lights). */
static int g_lit_pass;

static void submesh_state(const XlvSubmesh *sub, int sky) {
    D3DTexture *tex = (sub->texture >= 0 && (uint32_t)sub->texture < g_w.h.textures.count)
                          ? g_w.textures[sub->texture] : NULL;
    const int textured = tex != NULL;
    const int shrub_cut = g_shrub_pass && sub->alpha == 1;
    const int solid = g_glass_solid && sub->alpha == 2 && !sky;
    const int alpha_test = (sub->alpha == 1 || solid) && !g_effect,
              blend = (sub->alpha == 2 && !solid) || sky || shrub_cut || g_fade < 0x80 || g_effect || g_lit_pass,
              zwrite = !sky && (sub->alpha != 2 || solid) && !g_effect && !g_lit_pass,
              aref = ((solid ? 0xE0 : shrub_cut ? 0x40 : 0x80) * (int)g_fade) >> 7;
    fade_state();

    if (tex != g_set.tex) {
        if (tex && g_w.palettes && g_w.palettes[sub->texture])
            D3DDevice_SetPalette(0, g_w.palettes[sub->texture]);
        D3DDevice_SetTexture(0, (D3DBaseTexture *)tex);
        g_set.tex = tex;
    }
    if ((textured | (g_tint ? 2 : 0)) != g_set.textured) {
        D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, textured ? D3DTA_TEXTURE : (g_tint ? D3DTA_TFACTOR : D3DTA_DIFFUSE));
        D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG2, (textured && !g_tint) ? D3DTA_DIFFUSE : D3DTA_TFACTOR);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, textured ? D3DTA_TEXTURE : D3DTA_DIFFUSE);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, textured ? D3DTA_DIFFUSE : D3DTA_TFACTOR);
        g_set.textured = textured | (g_tint ? 2 : 0);
    }
    if (textured) {
        const int address = g_w.tex_flags[sub->texture] & 3;
        if (address != g_set.address) {
            D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSU, (address & 1) ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
            D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSV, (address & 2) ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
            g_set.address = address;
        }
    }
    if (alpha_test != g_set.alpha_test) {
        D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, alpha_test);
        g_set.alpha_test = alpha_test;
    }
    if (blend != g_set.blend) {
        D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, blend);
        g_set.blend = blend;
    }
    if (alpha_test && aref != g_set.aref) {
        D3DDevice_SetRenderState(D3DRS_ALPHAREF, (DWORD)aref);
        g_set.aref = aref;
    }
    if (zwrite != g_set.zwrite) {
        D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, zwrite);
        g_set.zwrite = zwrite;
    }
}

/* ---- Triangle lists kept where the chip reads them ----
 *
 * A model's indices are the same every picture, and Direct3D copies them into its queue for every draw:
 * 280 KB a picture for Batalia's characters, a sixth of the drawing thread's time there (boot153). So a
 * list is written out once, as the draw's commands, and the chip jumps there and back, as with the
 * scenery's blocks (block_run): its last word says where back is, so a copy is for one draw until the chip
 * has finished that picture. Another is made where a model is there more than once, as far as there is
 * room; what has none free is drawn as before. (The chip's own call and return do not work on the Xbox.) */
#define LIST_CHUNK (128u * 1024u)
#define LIST_CHUNKS 28u /* (10 until boot157: full before the first fight on Batalia, and the rest copied) */
#define LIST_MOST 3072u
#define LIST_LEAST 150u  /* indices; shorter ones are as quick copied */
#define LIST_MADE 24u    /* written out in one picture at most */
#define LIST_FLOOR (7u * 1024u * 1024u) /* memory left free for the rest */
static struct ListCopy { const uint16_t *of; uint32_t *at; uint32_t count, words, used; uint16_t next; } *g_lists;
static uint16_t g_list_heads[1024];
static uint32_t g_list_count, g_list_chunks, g_list_at, g_list_made;
static uint8_t *g_list_mem[LIST_CHUNKS];
static int g_recording; /* between D3DDevice_BeginPushBuffer and its end: no jumps out of what is recorded */
volatile int g_no_lists; /* from a debugger */
uint32_t g_lists_run[2]; /* drawn from a copy; copied by Direct3D */
static uint32_t g_block_picture, g_block_done; /* the scenery's blocks' */
static uint32_t free_memory(void);
static uint32_t list_chunk_limit(void);
static uint32_t inst_piece_limit(void);
static uint32_t chip_address(const void *p);

/* The chip is idle. */
static void lists_free(void) {
    while (g_list_chunks)
        XPhysicalFree(g_list_mem[--g_list_chunks]);
    memset(g_list_heads, 0, sizeof g_list_heads);
    g_list_count = g_list_at = 0;
}

static struct ListCopy *list_make(const uint16_t *idx, uint32_t n, uint16_t *head) {
    const uint32_t pairs = n / 2, batches = (pairs + 510) / 511, words = 2 + batches + pairs + (n & 1) * 2 + 2 + 1;
    const uint32_t bytes = (words * 4 + 31) & ~31u;
    struct ListCopy *l;
    uint32_t *o, left = pairs;
    if (g_list_made >= LIST_MADE || bytes > LIST_CHUNK || g_list_count + 1 >= LIST_MOST)
        return NULL;
    if (!g_lists && !(g_lists = (struct ListCopy *)malloc(LIST_MOST * sizeof *g_lists)))
        return NULL;
    if (!g_list_chunks || g_list_at + bytes > LIST_CHUNK) {
        if (g_list_chunks == list_chunk_limit() || free_memory() < LIST_FLOOR
            || !(g_list_mem[g_list_chunks] = (uint8_t *)XPhysicalAlloc(LIST_CHUNK, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE)))
            return NULL;
        ++g_list_chunks;
        g_list_at = 0;
    }
    l = &g_lists[++g_list_count]; /* 0: none */
    l->of = idx;
    l->count = n;
    l->words = words;
    l->used = 0;
    l->at = o = (uint32_t *)(g_list_mem[g_list_chunks - 1] + g_list_at);
    l->next = *head;
    *head = (uint16_t)g_list_count;
    g_list_at += bytes;
    ++g_list_made;
    *o++ = 1u << 18 | 0x17FC; /* begin: a triangle list */
    *o++ = D3DPT_TRIANGLELIST;
    while (left) {
        const uint32_t now = left < 511 ? left : 511;
        *o++ = 0x40000000u | now << 18 | 0x1800; /* two indices a word */
        memcpy(o, idx, now * 4);
        o += now;
        idx += now * 2;
        left -= now;
    }
    if (n & 1) {
        *o++ = 1u << 18 | 0x1808;
        *o++ = *idx;
    }
    *o++ = 1u << 18 | 0x17FC;
    *o++ = 0;
    return l;
}

/* `idx`: the level's, there unchanged until it is let go (lists_free). */
static void draw_list(uint32_t n, const uint16_t *idx) {
    if (n >= LIST_LEAST && !g_recording && !g_no_lists) {
        uint16_t *const head = &g_list_heads[((uintptr_t)idx >> 1) * 2654435761u >> 22];
        struct ListCopy *l = NULL;
        uint32_t i;
        for (i = *head; i; i = g_lists[i].next)
            if (g_lists[i].of == idx && g_lists[i].count == n && (int32_t)(g_lists[i].used - g_block_done) <= 0) {
                l = &g_lists[i];
                break;
            }
        if (l || (l = list_make(idx, n, head)) != NULL) {
            DWORD *p = D3DDevice_BeginPush(8); /* (with the state and the streams set and not sent yet) */
            l->used = g_block_picture;
            *p++ = chip_address(l->at) | 1u;
            l->at[l->words - 1] = chip_address(p) | 1u;
            D3DDevice_EndPush(p);
            ++g_lists_run[0];
            return;
        }
    }
    ++g_lists_run[1];
    D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, n, idx);
}

static void draw_submesh(const XlvSubmesh *sub, D3DVertexBuffer *stream, D3DVertexBuffer *colours, int sky) {
    if (sub->indices == 0) /* all of it glass, or none */
        return;
    D3DDevice_SetStreamSource(0, stream, 24);
    if (colours)
        D3DDevice_SetStreamSource(1, colours, 4);
    submesh_state(sub, sky);
    draw_list(sub->indices, g_w.indices + sub->first_index);
    ++g_draws;
}

static int g_morphing; /* draw_mesh: with the vertices' ways to the next level of detail (g_shader_morph) */
static const uint8_t *g_morph_colours; /* and the colours they change to */
static const uint8_t *g_made_colours; /* the colours of a tie drawn directly (colour_first LOD_COLOURS) */

/* A stream of 4 bytes a vertex, from the `at`-th at `base`, for the next draw or two. */
static D3DVertexBuffer *short_stream(const uint8_t *base, uint32_t at, uint32_t count) {
    static D3DVertexBuffer headers[64];
    static uint32_t next;
    D3DVertexBuffer *vb = &headers[next++ & 63];
    XGSetVertexBufferHeader(count * 4, 0, 0, 0, vb, at * 4);
    D3DResource_Register((D3DResource *)vb, (void *)base);
    return vb;
}

/* Draws `mesh`'s submeshes, with the colour streams from `colour_first` (~0: the mesh's own). */
static void draw_mesh(const XlvMesh *mesh, uint32_t colour_first, int sky) {
    uint32_t s, at = 0;
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        if (g_morphing) {
            D3DDevice_SetStreamSource(2, &g_w.sub_morph[si], 4);
            D3DDevice_SetStreamSource(3, short_stream(g_morph_colours, at, g_w.submeshes[si].vertices), 4);
        }
        draw_submesh(&g_w.submeshes[si], &g_w.sub_streams[si],
                     colour_first == LOD_COLOURS ? short_stream(g_made_colours, at, g_w.submeshes[si].vertices)
                     : colour_first != ~0u       ? &g_w.colour_streams[colour_first + s] : NULL, sky);
        at += g_w.submeshes[si].vertices;
    }
}

/* ---- Mobys posed by the game's animation ----
 *
 * A skinned class's mesh, each vertex moved by its joints' matrices from the frame's palette
 * (blended by its weights), on the processor; then drawn through the shader at the moby's matrix
 * like any other. A class or a moby without a palette is drawn in its bind pose. */

int openrac_xbox_world_skinned(int level, int32_t class_id) {
    LONG n = g_skinned_count, i;
    if (g_skinned_level != level)
        return 0;
    for (i = 0; i < n; ++i)
        if (g_skinned_ids[i] == class_id)
            return 1;
    return 0;
}

static uint32_t g_posed_vertices;

/* Posed vertices go straight into a ring of write-combined memory the chip reads, three frames'
 * slots, each slot reused once the chip is past the frame that filled it (its fence). Drawn from
 * there, a draw puts only its indices in the command stream; drawn from the processor's memory
 * (DrawIndexedVerticesUP), every vertex of every triangle went into it. */
#define RING_SLOTS 3
#define RING_SLOT_BYTES (512u * 1024u)
#define RING_HEADERS 256
static uint8_t *g_ring;
static int g_ring_tried, g_ring_slot;
static uint32_t g_ring_at, g_ring_headers_used;
static DWORD g_ring_fence[RING_SLOTS];
static D3DVertexBuffer g_ring_vb[RING_SLOTS][RING_HEADERS];
static uint64_t g_pose_cycles, g_posedraw_cycles;
static uint64_t cycles_now(void);

static void ring_begin_frame(void) {
    /* Level files from version 6 on are posed by the chip only: no ring for them (1.5 MB). */
    if (!g_ring && !g_ring_tried && g_w.number >= 0 && g_w.h.version < 6) {
        g_ring_tried = 1;
        g_ring = (uint8_t *)XPhysicalAlloc(RING_SLOTS * RING_SLOT_BYTES, MAXULONG_PTR, 0,
                                           PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!g_ring)
            log_line("world: no memory for the posed vertices' ring; drawn from the processor's", 0, 0, 0);
    }
    g_ring_slot = (g_ring_slot + 1) % RING_SLOTS;
    g_ring_at = 0;
    g_ring_headers_used = 0;
    if (g_ring && g_ring_fence[g_ring_slot]) {
        D3DDevice_BlockOnFence(g_ring_fence[g_ring_slot]);
        g_ring_fence[g_ring_slot] = 0;
    }
}

static void ring_end_frame(DWORD fence) {
    g_ring_fence[g_ring_slot] = fence;
}

/* The frame's slot of the ring is begun once, by the world or by a menu's own mobys, whichever
 * draws first (openrac_xbox_own_frame, at each frame's start and end). */
static int g_ring_open;

/* `count` positions from `src` posed by the palette into `out` (12 bytes each, both). */
static void pose_vertices(uint8_t *out, const uint8_t *src, const uint8_t *skin, uint32_t count,
                          const float (*joints)[12], uint32_t nj) {
    uint32_t i;
    for (i = 0; i < count; ++i) {
        const float *p = (const float *)(src + (size_t)i * 12);
        const uint8_t *sk = skin + (size_t)i * 8;
        float *o = (float *)(out + (size_t)i * 12);
        float x = p[0], y = p[1], z = p[2];
        /* Ahead into the cache (the game's thread leaves little of the mesh there). */
        __builtin_prefetch(src + (size_t)(i + 32) * 12, 0, 0);
        __builtin_prefetch(skin + (size_t)(i + 32) * 8, 0, 0);
        if (sk[4] == 255 && sk[0] < nj) {
            /* One joint, the most usual: its matrix as it is. */
            const float *m = joints[sk[0]];
            o[0] = x * m[0] + y * m[3] + z * m[6] + m[9];
            o[1] = x * m[1] + y * m[4] + z * m[7] + m[10];
            o[2] = x * m[2] + y * m[5] + z * m[8] + m[11];
            continue;
        }
        {
            float m[12] = {0};
            int j, e, any = 0;
            for (j = 0; j < 4; ++j) {
                const float w = sk[4 + j] * (1.0f / 255.0f);
                const float *jm;
                if (sk[4 + j] == 0 || sk[j] >= nj)
                    continue;
                jm = joints[sk[j]];
                for (e = 0; e < 12; ++e)
                    m[e] += w * jm[e];
                any = 1;
            }
            if (any) {
                o[0] = x * m[0] + y * m[3] + z * m[6] + m[9];
                o[1] = x * m[1] + y * m[4] + z * m[7] + m[10];
                o[2] = x * m[2] + y * m[5] + z * m[8] + m[11];
            } else {
                o[0] = x;
                o[1] = y;
                o[2] = z;
            }
        }
    }
}

/* Off from a debugger (0): posed on the processor, to compare. */
volatile int g_skin_on = 1;
volatile uint32_t g_skinned_on_chip;
/* The light of the moby to draw next, for the shaders (VSH_LIGHT) and for its clipped triangles. */
typedef struct MobyLight {
    float to[3][4], colour[3][4], back[4], ambient[4], glow[4];
} MobyLight;
static MobyLight g_lit;
volatile int g_light_on = 1; /* 0 from a debugger: unlit, as before boot106 */

static void unit3(float *v) {
    const float d = dot3(v, v), q = d > 0.0f ? 1.0f / sqrtf(d) : 0.0f;
    v[0] *= q;
    v[1] *= q;
    v[2] *= q;
}

static void moby_light(const openrac_gs_world *w, const openrac_gs_light *l, const float *m) {
    MobyLight *o = &g_lit;
    const float byte = 1.0f / 255.0f, whole = 128.0f / 255.0f;
    float axes[3][3], dir[3][3], col[3][4];
    int i, k;
    memset(o, 0, sizeof *o);
    o->back[3] = 0.5f;
    o->ambient[3] = whole;
    if (!w->have_lights || g_w.h.version < 6 || !g_light_on) {
        o->ambient[0] = o->ambient[1] = o->ambient[2] = whole;
        return;
    }
    for (i = 0; i < 2; ++i) {
        const float *c0 = w->light_sets[l->set0 & 15][i * 2], *d0 = w->light_sets[l->set0 & 15][i * 2 + 1];
        const float *c1 = w->light_sets[l->set1 & 15][i * 2], *d1 = w->light_sets[l->set1 & 15][i * 2 + 1];
        const float t = l->fade / 256.0f;
        for (k = 0; k < 4; ++k)
            col[i][k] = l->fade ? c0[k] + (c1[k] - c0[k]) * t : c0[k];
        for (k = 0; k < 3; ++k)
            dir[i][k] = l->fade ? d0[k] + (d1[k] - d0[k]) * t : d0[k];
        if (l->fade)
            unit3(dir[i]);
    }
    for (k = 0; k < 3; ++k) {
        col[2][k] = l->point_colour[k];
        dir[2][k] = l->point_direction[k];
    }
    col[2][3] = 0.0f;
    /* The directions in the model's space, along its unit axes. */
    for (i = 0; i < 3; ++i) {
        for (k = 0; k < 3; ++k)
            axes[i][k] = m[i * 4 + k];
        unit3(axes[i]);
    }
    for (i = 0; i < 3; ++i) {
        for (k = 0; k < 3; ++k) {
            o->to[i][k] = -dot3(axes[k], dir[i]);
            o->colour[i][k] = (l->fade && col[i][k] < 0.0f ? 0.0f : col[i][k]) * whole;
        }
        o->back[i] = -(col[i][3] < 0.0f ? -col[i][3] : col[i][3]);
    }
    for (k = 0; k < 3; ++k) {
        o->ambient[k] = l->ambient[k] * byte;
        o->glow[k] = l->glow[k] * byte;
    }
    o->glow[3] = l->glows ? 1.0f : 0.0f;
}

static void moby_light_set(void) {
    D3DDevice_SetVertexShaderConstant(-45, g_lit.to, 7);
    D3DDevice_SetVertexShaderConstant(86, g_lit.ambient, 2);
}

/* A vertex's colour as VSH_LIGHT makes it, from its packed normal: the clipped triangles'. */
static DWORD moby_lit_colour(DWORD packed) {
    float n[3] = {((packed >> 16) & 0xFF) / 255.0f - 0.5f, ((packed >> 8) & 0xFF) / 255.0f - 0.5f,
                  (packed & 0xFF) / 255.0f - 0.5f};
    float c[3] = {g_lit.ambient[0], g_lit.ambient[1], g_lit.ambient[2]};
    DWORD out = 0x80000000u;
    int i, k;
    unit3(n);
    for (i = 0; i < 3; ++i) {
        const float d = dot3(n, g_lit.to[i]), f = d > d * g_lit.back[i] ? d : d * g_lit.back[i];
        for (k = 0; k < 3; ++k)
            c[k] += f * g_lit.colour[i][k];
    }
    if (g_lit.glow[3] != 0.0f && (packed >> 24) == 0)
        memcpy(c, g_lit.glow, sizeof c);
    for (k = 0; k < 3; ++k)
        out |= (DWORD)(int)((c[k] < 0.0f ? 0.0f : c[k] > 1.0f ? 1.0f : c[k]) * 255.0f + 0.5f) << (16 - 8 * k);
    return out;
}

/* A posed moby that reaches past the guard frustum (posed_guard, further down): the triangles of a
 * submesh to draw, told by its posed positions, the others put by to be clipped after it. */
static int g_posed_guard;
static int posed_guard(uint32_t k, uint32_t count, const float *mm);
static const uint16_t *posed_kept(uint32_t s, uint32_t si, uint32_t at, const float (*joints)[12], uint32_t nj, uint32_t *n);
static void posed_clip(uint32_t k, const float (*joints)[12], uint32_t nj, const float *mm);

/* The shader the mobys' loop has set last (0: not known, or not in that loop: draw_posed then sets its
 * own and the plain mobys' after). Each change sends the program to the chip, 700 bytes, and
 * Direct3D's own copy with it: twice for each posed moby until boot140. */
static DWORD g_moby_vs;
static int g_moby_loop;
volatile int g_simpler_on = 1; /* 0 from a debugger: every moby whole */
static int g_skin_loaded; /* the two posing programs in the chip: 0 none, else 1 + whether those that glow */
static void moby_vs(DWORD shader) {
    if (g_moby_vs != shader) {
        D3DDevice_SetVertexShader(shader);
        g_moby_vs = shader;
        g_skin_loaded = 0;
    }
}
/* The chip's program not known any more. */
static void moby_vs_lost(void) {
    g_moby_vs = 0;
    g_skin_loaded = 0;
}
/* The posing program for vertices of `one` joint or of any: both sent once, then only pointed at. */
static void skin_vs(int lone) {
    const int glows = g_lit.glow[3] != 0.0f;
    const DWORD *pair = g_skin_vs[glows];
    if (g_skin_loaded != 1 + glows) {
        D3DDevice_LoadVertexShader(pair[0], 0);
        D3DDevice_LoadVertexShader(pair[1], g_skin_length[glows][0]);
        g_skin_loaded = 1 + glows;
        g_moby_vs = 0;
    }
    if (g_moby_vs != pair[lone]) {
        D3DDevice_SelectVertexShader(pair[lone], lone ? g_skin_length[glows][0] : 0);
        g_moby_vs = pair[lone];
    }
}

static int draw_posed(uint32_t k, const float (*joints)[12], uint32_t nj, const float *mm) {
    const XlvMobyClass *cls = &g_w.moby_classes[k];
    const XlvMesh *mesh = &g_w.meshes[cls->mesh];
    const uint8_t *src = g_w.class_vertices[k], *skin = g_w.skins + (size_t)cls->first_skin * 8;
    const uint32_t first = g_w.submeshes[mesh->first_submesh].first_vertex;
    uint32_t count = 0, s, bytes, base;
    uint64_t t0 = cycles_now(), t1;
    for (s = 0; s < mesh->submeshes; ++s)
        count += submesh_vertices(mesh->first_submesh + s);
    if (g_shader_skin && g_w.skin_streams && g_w.class_joints && g_w.class_joints[k] && g_skin_on) {
        /* On the chip: each submesh's joints as constants, the camera's rows times the moby's in c90-c93. */
        static float rows[SKIN_JOINTS * 12];
        float mrow[16];
        int r, q;
        for (r = 0; r < 4; ++r)
            for (q = 0; q < 4; ++q)
                mrow[r * 4 + q] = g_cam_rows[r * 4] * mm[q * 4] + g_cam_rows[r * 4 + 1] * mm[q * 4 + 1]
                                  + g_cam_rows[r * 4 + 2] * mm[q * 4 + 2] + (q == 3 ? g_cam_rows[r * 4 + 3] : 0.0f);
        const int guarded = g_posed_guard && posed_guard(k, count, mm);
        D3DDevice_SetVertexShaderConstant(90, mrow, 4);
        g_posed_vertices += count;
        t1 = cycles_now();
        g_pose_cycles += t1 - t0;
        if (!g_moby_loop)
            moby_vs_lost();
        for (s = 0; s < mesh->submeshes; ++s) {
            const uint32_t si = mesh->first_submesh + s;
            const XlvSubmesh *sub = &g_w.submeshes[si];
            const uint32_t used = g_w.sub_joint_count[si];
            const uint8_t *list = &g_w.sub_joints[g_w.sub_joint_first[si]];
            const uint16_t *indices = g_w.indices + sub->first_index;
            uint32_t j, n = sub->indices;
            if (sub->indices == 0 || used == 0)
                continue;
            if (guarded) {
                indices = posed_kept(s, si, sub->first_vertex - first, joints, nj, &n);
                if (n == 0)
                    continue;
            }
            for (j = 0; j < used; ++j) {
                const float *jm = list[j] < nj ? joints[list[j]] : joints[0];
                for (r = 0; r < 3; ++r) {
                    rows[j * 12 + r * 4 + 0] = jm[r];
                    rows[j * 12 + r * 4 + 1] = jm[3 + r];
                    rows[j * 12 + r * 4 + 2] = jm[6 + r];
                    rows[j * 12 + r * 4 + 3] = jm[9 + r];
                }
            }
            D3DDevice_SetVertexShaderConstant(-36, rows, (used < 40 ? used : 40) * 3);
            if (used > 40)
                D3DDevice_SetVertexShaderConstant(-96, rows + 40 * 12, (used - 40) * 3);
            if (used * 3 > 36 + 4)
                g_shared_lost = 1;
            D3DDevice_SetStreamSource(0, &g_w.sub_streams[si], 24);
            D3DDevice_SetStreamSource(1, &g_w.skin_streams[si], 8);
            submesh_state(sub, 0);
            {
                /* Of one joint first; a few such alone are not worth a draw of their own. */
                uint32_t single = !guarded && g_w.sub_single ? g_w.sub_single[si] : 0;
                if (single < 24 && single < n)
                    single = 0;
                if (single) {
                    skin_vs(1);
                    D3DDevice_FlushVertexCache();
                    draw_list(single, indices);
                    ++g_draws;
                }
                if (n > single) {
                    skin_vs(0);
                    D3DDevice_FlushVertexCache();
                    if (guarded) /* made for this picture */
                        D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, n, indices);
                    else
                        draw_list(n - single, indices + single);
                    ++g_draws;
                }
            }
        }
        if (guarded) {
            posed_clip(k, joints, nj, mm);
            moby_vs_lost();
        }
        if (!g_moby_loop) {
            D3DDevice_SetVertexShader(g_shader_moby);
            moby_vs_lost();
        }
        ++g_skinned_on_chip;
        g_posedraw_cycles += cycles_now() - t1;
        return 1;
    }
    bytes = (count * 12 + 15) & ~15u;
    /* No room in the ring (or no posed shader): drawn in its bind pose instead. */
    if (g_w.h.version >= 6 /* its vertices have normals, which that shader does not read */
        || !g_ring || !g_shader_posed || g_ring_at + bytes > RING_SLOT_BYTES
        || g_ring_headers_used + mesh->submeshes > RING_HEADERS)
        return 0;
    g_posed_vertices += count;
    base = (uint32_t)g_ring_slot * RING_SLOT_BYTES + g_ring_at;
    pose_vertices(g_ring + base, src, skin, count, joints, nj);
    g_ring_at += bytes;
    t1 = cycles_now();
    g_pose_cycles += t1 - t0;
    moby_vs_lost();
    D3DDevice_SetVertexShader(g_shader_posed);
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        const XlvSubmesh *sub = &g_w.submeshes[si];
        D3DVertexBuffer *vb = &g_ring_vb[g_ring_slot][g_ring_headers_used++];
        XGSetVertexBufferHeader(sub->vertices * 12, 0, 0, 0, vb, base + (sub->first_vertex - first) * 12);
        D3DResource_Register((D3DResource *)vb, g_ring);
        D3DDevice_SetStreamSource(0, vb, 12);
        D3DDevice_SetStreamSource(1, &g_w.sub_streams[si], 24);
        submesh_state(sub, 0);
        D3DDevice_FlushVertexCache(); /* the chip keeps transformed vertices by index */
        D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, sub->indices, g_w.indices + sub->first_index);
        ++g_draws;
    }
    D3DDevice_SetVertexShader(g_shader_moby);
    g_posedraw_cycles += cycles_now() - t1;
    return 1;
}

/* ---- The mobys' shine ----
 *
 * The game draws a moby's metal and glass a second time over itself, with the level's chrome or
 * glass picture as a sphere map: the vendor's ball, Clank, the ships, the weapons' steel. The
 * meshes and the pictures of every level are in D:\\data\\xbox\\shine.bin (xbox/tools/make_shine.py);
 * without the file nothing shines. Full to 8 units from the camera, gone at 24 (MobyProc's gate). */
typedef struct {
    int32_t class_id;
    uint32_t first_part, parts;
} ShineClass;
typedef struct {
    uint32_t glass, first_vertex, vertices, first_index, indices, joints;
    uint8_t list[60];
} ShinePart;
static struct {
    uint8_t *tables; /* the classes, the parts and the indices */
    const ShineClass *classes;
    const ShinePart *parts;
    const uint16_t *indices;
    uint8_t *vertices; /* 24 bytes each, where the chip reads them */
    D3DVertexBuffer *streams; /* per part */
    D3DTexture *maps[2];      /* chrome, glass */
    uint32_t class_count;
    int16_t *of; /* per class of the level's: its place in `classes`, or -1 */
} g_shine;
volatile int g_shine_on = 1; /* 0 from a debugger: none */
#define SHINE_REACH 24.0f

/* The room for any level's, taken once and kept: taken and given back with each level (the first try) it
 * left the memory in pieces, and by the third planet the level's own buffers no longer fitted. */
static struct {
    int tried;
    uint8_t *vertices, *tables;
    D3DTexture *maps[2];
    uint32_t vertex_bytes, table_bytes;
} g_shine_room;

static void shine_unload(void) {
    free(g_shine.streams);
    free(g_shine.of);
    memset(&g_shine, 0, sizeof g_shine);
}

/* The room the largest of the file's levels needs; `levels` of them. 0 when there is no memory for it. */
static int shine_room(HANDLE f, uint32_t levels) {
    uint32_t i, entry[3], h[10], vertices = 0, tables = 0;
    if (g_shine_room.tried)
        return g_shine_room.vertices != NULL;
    g_shine_room.tried = 1;
    for (i = 0; i < levels && i < 64; ++i) {
        uint32_t v, t;
        if (!read_at(f, 12 + 12 * i, entry, sizeof entry) || !read_at(f, entry[1], h, sizeof h))
            return 0;
        v = h[2] * 24;
        t = h[0] * sizeof(ShineClass) + h[1] * sizeof(ShinePart) + h[3] * 2;
        if (v > vertices)
            vertices = v;
        if (t > tables)
            tables = t;
    }
    if (!vertices || vertices > 0x100000 || tables > 0x100000)
        return 0;
    g_shine_room.vertices = (uint8_t *)XPhysicalAlloc(vertices, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
    g_shine_room.tables = (uint8_t *)malloc(tables);
    if (!g_shine_room.vertices || !g_shine_room.tables
        || FAILED(D3DDevice_CreateTexture(128, 128, 1, 0, D3DFMT_A8R8G8B8, 0, &g_shine_room.maps[0]))
        || FAILED(D3DDevice_CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, 0, &g_shine_room.maps[1]))) {
        if (g_shine_room.vertices)
            XPhysicalFree(g_shine_room.vertices);
        free(g_shine_room.tables);
        if (g_shine_room.maps[0])
            D3DResource_Release((D3DResource *)g_shine_room.maps[0]);
        memset(&g_shine_room, 0, sizeof g_shine_room);
        g_shine_room.tried = 1;
        return 0;
    }
    g_shine_room.vertex_bytes = vertices;
    g_shine_room.table_bytes = tables;
    return 1;
}

/* Before the first level takes its own memory. */
static void shine_reserve(void) {
    HANDLE f;
    uint32_t head[3];
    if (g_shine_room.tried)
        return;
    f = CreateFileA("D:\\data\\xbox\\shine.bin", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;
    if (read_at(f, 0, head, sizeof head) && head[0] == 0x4853584Fu && head[1] == 1)
        shine_room(f, head[2]);
    CloseHandle(f);
}

/* The level's part of the file, into that room. Called when nothing of the last one is in use (load). */
static void shine_load(int number) {
    static const uint32_t size[2] = {128, 64};
    HANDLE f = CreateFileA("D:\\data\\xbox\\shine.bin", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    uint32_t head[3], entry[3] = {0, 0, 0}, h[10], i, k, class_bytes, part_bytes, index_bytes, used = 0;
    uint8_t *piece = NULL;
    int ok = 0;
    if (f == INVALID_HANDLE_VALUE) {
        static int told;
        if (!told)
            log_line("world: no D:\\data\\xbox\\shine.bin: metal and glass drawn without their shine", 0, 0, 0);
        told = 1;
        return;
    }
    if (read_at(f, 0, head, sizeof head) && head[0] == 0x4853584Fu /* "OXSH" */ && head[1] == 1) {
        for (i = 0; i < head[2]; ++i)
            if (read_at(f, 12 + 12 * i, entry, sizeof entry) && (int32_t)entry[0] == number)
                break;
        if (i < head[2] && read_at(f, entry[1], h, sizeof h) && h[0] && h[0] < 1024 && h[1] < 4096 && h[2] < 65536 && h[3] < 262144) {
            class_bytes = h[0] * sizeof(ShineClass);
            part_bytes = h[1] * sizeof(ShinePart);
            index_bytes = h[3] * 2;
            if (shine_room(f, head[2]) && h[2] * 24 <= g_shine_room.vertex_bytes
                && class_bytes + part_bytes + index_bytes <= g_shine_room.table_bytes) {
                g_shine.tables = g_shine_room.tables;
                g_shine.vertices = g_shine_room.vertices;
            }
            g_shine.streams = (D3DVertexBuffer *)calloc(h[1], sizeof(D3DVertexBuffer));
            g_shine.of = (int16_t *)malloc((g_w.h.moby_classes.count + 1) * 2);
            piece = (uint8_t *)malloc(32768);
            ok = g_shine.tables && g_shine.streams && g_shine.of && g_shine.vertices && piece
                 && read_at(f, entry[1] + h[6], g_shine.tables, class_bytes)
                 && read_at(f, entry[1] + h[7], g_shine.tables + class_bytes, part_bytes)
                 && read_at(f, entry[1] + h[9], g_shine.tables + class_bytes + part_bytes, index_bytes);
            for (i = 0; ok && i < h[2] * 24; i += 32760) {
                const uint32_t n = h[2] * 24 - i < 32760 ? h[2] * 24 - i : 32760;
                uint32_t v;
                ok = read_at(f, entry[1] + h[8] + i, piece, n);
                for (v = 0; v + 24 <= n; v += 24) /* the joints as the posing programs have them */
                    for (k = 16; k < 20; ++k)
                        piece[v + k] = joint_row(piece[v + k]);
                memcpy(g_shine.vertices + i, piece, n);
            }
            for (k = 0; ok && k < 2; ++k) {
                const uint32_t bytes = size[k] * size[k] * 4;
                D3DLOCKED_RECT r;
                if (!h[4 + k])
                    continue;
                g_shine.maps[k] = g_shine_room.maps[k];
                D3DTexture_LockRect(g_shine.maps[k], 0, &r, NULL, 0);
                for (i = 0; ok && i < bytes; i += 32768) {
                    const uint32_t n = bytes - i < 32768 ? bytes - i : 32768;
                    ok = read_at(f, entry[1] + h[4 + k] + i, piece, n);
                    memcpy((uint8_t *)r.pBits + i, piece, n);
                }
            }
        }
    }
    CloseHandle(f);
    free(piece);
    if (!ok) {
        const int empty = i < head[2] && entry[2] != 0 && !g_shine.tables;
        shine_unload();
        if (!empty)
            log_line("world: level %d has no shine: not in shine.bin, or no memory for it", number, 0, 0);
        return;
    }
    g_shine.class_count = h[0];
    g_shine.classes = (const ShineClass *)g_shine.tables;
    g_shine.parts = (const ShinePart *)(g_shine.tables + class_bytes);
    g_shine.indices = (const uint16_t *)(g_shine.tables + class_bytes + part_bytes);
    for (i = 0; i < h[1]; ++i) {
        const ShinePart *p = &g_shine.parts[i];
        XGSetVertexBufferHeader(p->vertices * 24, 0, 0, 0, &g_shine.streams[i], p->first_vertex * 24);
        D3DResource_Register((D3DResource *)&g_shine.streams[i], g_shine.vertices);
    }
    for (k = 0; k < g_w.h.moby_classes.count; ++k) {
        g_shine.of[k] = -1;
        for (i = 0; i < h[0]; ++i)
            if (g_shine.classes[i].class_id == (int32_t)g_w.moby_classes[k].class_id) {
                g_shine.of[k] = (int16_t)i;
                ++used;
            }
    }
    log_line("world: shine for %d of the level's classes (%d vertices, %d KB)", (int)used, (int)h[2],
             (int)((class_bytes + part_bytes + index_bytes + h[2] * 24) / 1024 + 80));
}

/* How much of its shine a moby shows, 0 to 1, by its depth (g_cam_rows' last row). */
static float shine_of(uint32_t k, const float *mm) {
    float depth, part;
    if (!g_shine_on || !g_shine.tables || !g_shader_shine || k >= g_w.h.moby_classes.count || g_shine.of[k] < 0)
        return 0.0f;
    depth = g_cam_rows[12] * mm[12] + g_cam_rows[13] * mm[13] + g_cam_rows[14] * mm[14] + g_cam_rows[15];
    part = (SHINE_REACH - depth) * (1.0f / 16.0f);
    return part < 0.0f ? 0.0f : part > 1.0f ? 1.0f : part;
}

/* What every shine is drawn with: blended over the moby, its depth tested and left as it is. */
static void shine_begin(void) {
    g_fade = 0x80;
    fade_state();
    D3DDevice_SetVertexShader(g_shader_shine);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
    D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
}

static void shine_end(void) {
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetVertexShader(g_shader_moby);
    forget_state();
}

/* The shine of a moby of the level's class k, `much` of it (0 to 1), posed by its palette (none: its bind
 * pose), at its matrix; `right` and `up` the camera's. */
static void draw_shine(uint32_t k, const float (*joints)[12], uint32_t nj, const float *mm, const float *right,
                       const float *up, float much) {
    static const float still[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    static float rows[SKIN_JOINTS * 12];
    const ShineClass *cls = &g_shine.classes[g_shine.of[k]];
    float mrow[16], uv[8], colour[4] = {112.0f / 255.0f, 112.0f / 255.0f, 112.0f / 255.0f, much * (128.0f / 255.0f)};
    uint32_t i, j;
    int r, q;
    for (r = 0; r < 4; ++r)
        for (q = 0; q < 4; ++q)
            mrow[r * 4 + q] = g_cam_rows[r * 4] * mm[q * 4] + g_cam_rows[r * 4 + 1] * mm[q * 4 + 1]
                              + g_cam_rows[r * 4 + 2] * mm[q * 4 + 2] + (q == 3 ? g_cam_rows[r * 4 + 3] : 0.0f);
    /* The depth a little nearer (MobyProc's pull), so that the moby's own surface does not hide it. */
    for (q = 0; q < 4; ++q)
        mrow[8 + q] -= 1.0e-4f * mrow[12 + q];
    D3DDevice_SetVertexShaderConstant(90, mrow, 4);
    for (q = 0; q < 3; ++q) {
        /* The matrix's columns, their length out: a moby's scale is one number for all three. */
        const float d = dot3(mm + q * 4, mm + q * 4), n = d > 0.0f ? 0.5f / sqrtf(d) : 0.0f;
        uv[q] = dot3(right, mm + q * 4) * n;
        uv[4 + q] = -dot3(up, mm + q * 4) * n;
    }
    uv[3] = uv[7] = 0.5f;
    D3DDevice_SetVertexShaderConstant(-45, uv, 2);
    D3DDevice_SetVertexShaderConstant(86, colour, 1);
    for (i = 0; i < cls->parts; ++i) {
        const ShinePart *p = &g_shine.parts[cls->first_part + i];
        const uint32_t used = p->joints;
        if (!g_shine.maps[p->glass & 1] || used == 0 || used > SKIN_JOINTS)
            continue;
        for (j = 0; j < used; ++j) {
            const float *jm = nj == 0 ? still : p->list[j] < nj ? joints[p->list[j]] : joints[0];
            for (r = 0; r < 3; ++r) {
                rows[j * 12 + r * 4 + 0] = jm[r];
                rows[j * 12 + r * 4 + 1] = jm[3 + r];
                rows[j * 12 + r * 4 + 2] = jm[6 + r];
                rows[j * 12 + r * 4 + 3] = jm[9 + r];
            }
        }
        D3DDevice_SetVertexShaderConstant(-36, rows, (used < 40 ? used : 40) * 3);
        if (used > 40)
            D3DDevice_SetVertexShaderConstant(-96, rows + 40 * 12, (used - 40) * 3);
        if (used * 3 > 36 + 4)
            g_shared_lost = 1;
        D3DDevice_SetTexture(0, (D3DBaseTexture *)g_shine.maps[p->glass & 1]);
        D3DDevice_SetStreamSource(0, &g_shine.streams[cls->first_part + i], 24);
        D3DDevice_FlushVertexCache();
        D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, p->indices, g_shine.indices + p->first_index);
        ++g_draws;
    }
}

/* ---- The static level in command buffers ---- */

static const DWORD kDeclOwn[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3),
    D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR), D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_END()};
/* Posed mobys: the posed positions from the ring (stream 0), colours and coordinates from the
 * level's own vertices (stream 1). */
static const DWORD kDeclPosed[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3),
    D3DVSD_STREAM(1), D3DVSD_SKIP(3), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_END()};
static const DWORD kDeclInst[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_SKIP(1),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_STREAM(1), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_END()};

static const DWORD kDeclMorph[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_SKIP(1),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_STREAM(1), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_STREAM(2), D3DVSD_REG(1, D3DVSDT_NORMPACKED3),
    D3DVSD_STREAM(3), D3DVSD_REG(2, D3DVSDT_D3DCOLOR),
    D3DVSD_END()};

static const DWORD kDeclLitGround[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_STREAM(3), D3DVSD_REG(2, D3DVSDT_NORMPACKED3),
    D3DVSD_END()};
static const DWORD kDeclLitTie[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_SKIP(1),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_STREAM(1), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_STREAM(3), D3DVSD_REG(2, D3DVSDT_NORMPACKED3),
    D3DVSD_END()};
static const DWORD kDeclLitMoved[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_SKIP(1),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
    D3DVSD_STREAM(1), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_STREAM(2), D3DVSD_REG(1, D3DVSDT_NORMPACKED3),
    D3DVSD_STREAM(3), D3DVSD_REG(2, D3DVSDT_NORMPACKED3),
    D3DVSD_END()};
static const DWORD kDeclLean[] = {
    D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
    D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2), D3DVSD_REG(1, D3DVSDT_FLOAT1),
    D3DVSD_END()};

/* The shader, assembled once (XGAssembleShader, which also adds the viewport's scale). */
static int make_shaders(void) {
    LPXGBUFFER code = NULL, errors = NULL;
    int ok;
    if (g_shader_tried)
        return g_shader_own != 0 && g_shader_inst != 0;
    g_shader_tried = 1;
    if (FAILED(XGAssembleShader("world.vsh", kShader, sizeof kShader - 1, 0, NULL, &code, &errors, NULL,
                                NULL, NULL, NULL)) || !code) {
        char line[240];
        _snprintf(line, sizeof line, "world: the vertex shader did not assemble: %s",
                  errors ? (const char *)XGBuffer_GetBufferPointer(errors) : "(no log)");
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        if (errors)
            XGBuffer_Release(errors);
        return 0;
    }
    ok = SUCCEEDED(D3DDevice_CreateVertexShader(kDeclOwn, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                &g_shader_own, 0))
         && SUCCEEDED(D3DDevice_CreateVertexShader(kDeclInst, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                   &g_shader_inst, 0));
    if (ok && FAILED(D3DDevice_CreateVertexShader(kDeclPosed, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                  &g_shader_posed, 0)))
        g_shader_posed = 0;
    XGBuffer_Release(code);
    if (errors)
        XGBuffer_Release(errors);
    code = errors = NULL;
    if (ok) {
        if (FAILED(XGAssembleShader("morph.vsh", kShaderMorph, sizeof kShaderMorph - 1, 0, NULL, &code, &errors, NULL, NULL,
                                    NULL, NULL)) || !code
            || FAILED(D3DDevice_CreateVertexShader(kDeclMorph, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                   &g_shader_morph, 0))) {
            log_line("world: no shader for the scenery's change of shape with the distance", 0, 0, 0);
            g_shader_morph = 0;
        }
        if (code)
            XGBuffer_Release(code);
        if (errors)
            XGBuffer_Release(errors);
        code = errors = NULL;
        if (FAILED(XGAssembleShader("lean.vsh", kShaderLean, sizeof kShaderLean - 1, 0, NULL, &code, &errors, NULL, NULL,
                                    NULL, NULL)) || !code
            || FAILED(D3DDevice_CreateVertexShader(kDeclLean, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                   &g_shader_lean, 0))) {
            log_line("world: no shader for the glows that lean", 0, 0, 0);
            g_shader_lean = 0;
        }
        if (code)
            XGBuffer_Release(code);
        if (errors)
            XGBuffer_Release(errors);
        code = errors = NULL;
    }
    if (ok) {
        /* (Its last step alone is another.) */
        static const char last[] = "mov oT0, v9\n";
        static char text[sizeof kShader + 16];
        memcpy(text, kShader, sizeof kShader - sizeof last);
        strcpy(text + sizeof kShader - sizeof last, "add oT0, v9, c3\n");
        if (FAILED(XGAssembleShader("sheet.vsh", text, strlen(text), 0, NULL, &code, &errors, NULL, NULL, NULL, NULL)) || !code
            || FAILED(D3DDevice_CreateVertexShader(kDeclOwn, (const DWORD *)XGBuffer_GetBufferPointer(code), &g_shader_sheet, 0))) {
            log_line("world: no shader for the sheets of water: they go the slow way", 0, 0, 0);
            g_shader_sheet = 0;
        }
        if (code)
            XGBuffer_Release(code);
        if (errors)
            XGBuffer_Release(errors);
        code = errors = NULL;
    }
    if (ok) {
        int lit;
        for (lit = 0; lit < 3; ++lit) {
            static char text[1024];
            strcpy(text, "xvs.1.1\n");
            strcat(text, lit == 2 ? kLitPlaceMoved : kLitPlace);
            strcat(text, lit ? kLitTie : kLitGround);
            strcat(text, kLitRest);
            if (FAILED(XGAssembleShader("lit.vsh", text, strlen(text), 0, NULL, &code, &errors, NULL, NULL, NULL, NULL)) || !code
                || FAILED(D3DDevice_CreateVertexShader(lit == 2 ? kDeclLitMoved : lit ? kDeclLitTie : kDeclLitGround,
                                                       (const DWORD *)XGBuffer_GetBufferPointer(code), &g_shader_lit[lit], 0))) {
                char line[240];
                _snprintf(line, sizeof line, "world: no shader for the blasts' light on the level (%d): %s", lit,
                          errors ? (const char *)XGBuffer_GetBufferPointer(errors) : "(no log)");
                line[sizeof line - 1] = 0;
                openrac_xbox_log_info(line);
                g_shader_lit[lit] = 0;
            }
            if (code)
                XGBuffer_Release(code);
            if (errors)
                XGBuffer_Release(errors);
            code = errors = NULL;
        }
        if (!g_shader_lit[1] || !g_shader_lit[2])
            g_shader_lit[0] = 0;
        /* c-96 to c95 for the posing shader's palette; the fixed pipeline (the 2D picture's
         * transformed vertices) still works in this mode. */
        D3DDevice_SetShaderConstantMode(D3DSCM_192CONSTANTSANDFIXEDPIPELINE);
        {
            int glows, lone, made = 1;
            for (glows = 0; glows < 2; ++glows)
                for (lone = 0; lone < 2; ++lone) {
                    const char *text = kShaderSkin[glows][lone];
                    if (FAILED(XGAssembleShader("skin.vsh", text, strlen(text), 0, NULL, &code, &errors, NULL, NULL, NULL,
                                                NULL)) || !code
                        || FAILED(D3DDevice_CreateVertexShader(kDeclSkin, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                               &g_skin_vs[glows][lone], 0))) {
                        char line[240];
                        _snprintf(line, sizeof line, "world: a posing shader did not assemble: %s",
                                  errors ? (const char *)XGBuffer_GetBufferPointer(errors) : "(no log)");
                        line[sizeof line - 1] = 0;
                        openrac_xbox_log_info(line);
                        made = 0;
                    } else {
                        /* (The program's own first word has its length in the upper half.) */
                        g_skin_length[glows][lone] = ((const DWORD *)XGBuffer_GetBufferPointer(code))[0] >> 16;
                    }
                    if (code)
                        XGBuffer_Release(code);
                    if (errors)
                        XGBuffer_Release(errors);
                    code = errors = NULL;
                }
            g_shader_skin = made ? g_skin_vs[0][0] : 0;
            log_line("world: posing programs of %d and %d steps (%d with a glow)", (int)g_skin_length[0][0],
                     (int)g_skin_length[0][1], (int)g_skin_length[1][0]);
        }
        if (g_shader_skin
            && (FAILED(XGAssembleShader("shine.vsh", kShaderShine, sizeof kShaderShine - 1, 0, NULL, &code, &errors, NULL,
                                        NULL, NULL, NULL)) || !code
                || FAILED(D3DDevice_CreateVertexShader(kDeclShine, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                       &g_shader_shine, 0)))) {
            char line[240];
            _snprintf(line, sizeof line, "world: the shine's shader did not assemble: %s",
                      errors ? (const char *)XGBuffer_GetBufferPointer(errors) : "(no log)");
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
            g_shader_shine = 0;
        }
        if (code)
            XGBuffer_Release(code);
        if (errors)
            XGBuffer_Release(errors);
        code = errors = NULL;
        if (FAILED(XGAssembleShader("moby.vsh", kShaderMoby, sizeof kShaderMoby - 1, 0, NULL, &code, &errors, NULL,
                                    NULL, NULL, NULL)) || !code
            || FAILED(D3DDevice_CreateVertexShader(kDeclOwn, (const DWORD *)XGBuffer_GetBufferPointer(code),
                                                   &g_shader_moby, 0))) {
            char line[240];
            _snprintf(line, sizeof line, "world: the mobys' shader did not assemble (unlit): %s",
                      errors ? (const char *)XGBuffer_GetBufferPointer(errors) : "(no log)");
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
            g_shader_moby = g_shader_own;
        }
        if (code)
            XGBuffer_Release(code);
        if (errors)
            XGBuffer_Release(errors);
    }
    if (!ok) {
        g_shader_own = g_shader_inst = 0;
        log_line("world: the vertex shader could not be created", 0, 0, 0);
    }
    return ok;
}

/* Every state the cells' draws depend on, set inside the buffer at its start. Direct3D leaves out
 * a call that sets what it believes the device holds, and what it believes after recording is
 * not what the device holds when the buffer runs; each state is set to another value first, so
 * that the real one is always written. */
static void record_start(void) {
    static const struct { D3DRENDERSTATETYPE s; DWORD v, other; } rs[] = {
        {D3DRS_ZENABLE, D3DZB_TRUE, D3DZB_FALSE},
        {D3DRS_ZFUNC, D3DCMP_LESSEQUAL, D3DCMP_ALWAYS},
        {D3DRS_DEPTHCLIPCONTROL, D3DDCC_CULLPRIMITIVE, 0},
        {D3DRS_CULLMODE, D3DCULL_NONE, D3DCULL_CW},
        {D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu, 0},
        {D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL, D3DCMP_ALWAYS},
        {D3DRS_ALPHAREF, 0x80, 0},
        {D3DRS_SRCBLEND, D3DBLEND_SRCALPHA, D3DBLEND_ONE},
        {D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA, D3DBLEND_ZERO},
        {D3DRS_BLENDOP, D3DBLENDOP_ADD, D3DBLENDOP_SUBTRACT},
        {D3DRS_ALPHATESTENABLE, FALSE, TRUE},
        {D3DRS_ALPHABLENDENABLE, FALSE, TRUE},
        {D3DRS_ZWRITEENABLE, TRUE, FALSE},
    };
    static const struct { D3DTEXTURESTAGESTATETYPE s; DWORD v, other; } ts[] = {
        {D3DTSS_COLOROP, D3DTOP_MODULATE2X, D3DTOP_MODULATE},
        {D3DTSS_ALPHAOP, D3DTOP_MODULATE2X, D3DTOP_MODULATE},
        {D3DTSS_COLORARG1, D3DTA_DIFFUSE, D3DTA_TEXTURE},
        {D3DTSS_COLORARG2, D3DTA_TFACTOR, D3DTA_DIFFUSE},
        {D3DTSS_ALPHAARG1, D3DTA_DIFFUSE, D3DTA_TEXTURE},
        {D3DTSS_ALPHAARG2, D3DTA_TFACTOR, D3DTA_DIFFUSE},
        {D3DTSS_ADDRESSU, D3DTADDRESS_WRAP, D3DTADDRESS_CLAMP},
        {D3DTSS_ADDRESSV, D3DTADDRESS_WRAP, D3DTADDRESS_CLAMP},
        {D3DTSS_MAGFILTER, D3DTEXF_POINT, D3DTEXF_POINT}, /* these three: look_states */
        {D3DTSS_MINFILTER, D3DTEXF_POINT, D3DTEXF_POINT},
        {D3DTSS_MIPFILTER, D3DTEXF_NONE, D3DTEXF_NONE},
    };
    uint32_t i;
    for (i = 0; i < sizeof rs / sizeof rs[0]; ++i) {
        D3DDevice_SetRenderState(rs[i].s, rs[i].other);
        D3DDevice_SetRenderState(rs[i].s, rs[i].v);
    }
    for (i = 0; i < sizeof ts / sizeof ts[0]; ++i) {
        D3DDevice_SetTextureStageState(0, ts[i].s, ts[i].other);
        D3DDevice_SetTextureStageState(0, ts[i].s, ts[i].v);
    }
    look_states();
    D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    D3DDevice_SetVertexShader(g_shader_own);
    /* The texture factor was set whole above, behind fade_state's back. */
    g_tf_faded = 0;
    g_fade_set = 0x7FFFFFFFu;
    D3DDevice_SetStreamSource(0, NULL, 0);
    D3DDevice_SetStreamSource(1, NULL, 0);
    D3DDevice_SetStreamSource(2, NULL, 0);
    D3DDevice_SetStreamSource(3, NULL, 0);
    D3DDevice_SetTexture(0, NULL);
    /* What g_set must match: the values just set (no texture, untextured arguments, wrapping). */
    g_set.tex = NULL;
    g_set.textured = 0;
    g_set.address = 0;
    g_set.alpha_test = 0;
    g_set.blend = 0;
    g_set.zwrite = 1;
    g_set.aref = 0x80;
}

/* Records instance `ii`'s submeshes of one kind (blended or not) into the open buffer. */
static void record_instance(uint32_t ii, int blended, int *shader) {
    const XlvInstance *in = &g_w.instances[ii];
    const XlvMesh *mesh = &g_w.meshes[in->mesh];
    const int own = g_w.colour_stream_first[ii] == ~0u;
    int matrix_set = 0;
    uint32_t s;
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        const XlvSubmesh *sub = &g_w.submeshes[si];
        if ((sub->alpha == 2) != blended || sub->indices == 0)
            continue;
        if (!matrix_set) {
            /* The instance's matrix as three rows (column-major in the file). */
            float rows[12];
            int r, k;
            for (r = 0; r < 3; ++r)
                for (k = 0; k < 4; ++k)
                    rows[r * 4 + k] = in->matrix[k * 4 + r];
            D3DDevice_SetVertexShaderConstant(0, rows, 3);
            /* The chip keeps transformed vertices by index between draws (boot35's band). */
            D3DDevice_FlushVertexCache();
            matrix_set = 1;
        }
        if (*shader != own) {
            D3DDevice_SetVertexShader(own ? g_shader_own : g_shader_inst);
            *shader = own;
        }
        draw_submesh(sub, &g_w.sub_streams[si], own || g_w.colour_stream_first[ii] == LOD_COLOURS ? NULL : &g_w.colour_streams[g_w.colour_stream_first[ii] + s], 0);
    }
}

/* One buffer of `n` instances: the opaque and cut-out submeshes, then the blended. NULL when it
 * could not be made (out of memory). */
/* A recording is called by the chip's own call and return, not run by D3DDevice_RunPushBuffer:
 * that has the chip jump to it and writes the jump back into its end each time. For one still in
 * use, by the last frame or another instance in this one, the write is left to an interrupt, and
 * each recording is filled up to 1 KB with empty commands so that the chip does not read its end
 * before that. The emulator does, and goes back into commands written over since (it stopped in
 * boot107 to boot109). 0: Direct3D's way. */
#ifndef RECORDING_CALLS
#define RECORDING_CALLS 0
#endif

/* Before D3DDevice_BeginPushBuffer: no filling up (the mark of a buffer the CPU copies). */
static void recording_open(D3DPushBuffer *pb) {
    if (RECORDING_CALLS)
        pb->Common |= 0x80000000u;
}

/* After D3DDevice_EndPushBuffer: the return, in the word it keeps for the jump back. */
static void recording_seal(D3DPushBuffer *pb) {
    if (RECORDING_CALLS)
        *(volatile DWORD *)(pb->Data + pb->Size - 4) = 0x00020000u;
}

static void recording_run(D3DPushBuffer *pb) {
    DWORD *p;
    if (!RECORDING_CALLS) {
        D3DDevice_RunPushBuffer(pb, NULL);
        return;
    }
    p = D3DDevice_BeginPush(1); /* sends the state set and not sent yet, too */
    *p++ = (pb->Data & 0x0FFFFFFCu) | 2u;
    D3DDevice_EndPush(p);
}

static D3DPushBuffer *record_buffer(const uint32_t *list, uint32_t n) {
    uint32_t i, size = 1536, attempt;
    for (i = 0; i < n; ++i) {
        const XlvMesh *mesh = &g_w.meshes[g_w.instances[list[i]].mesh];
        uint32_t s;
        size += 128;
        for (s = 0; s < mesh->submeshes; ++s)
            size += g_w.submeshes[mesh->first_submesh + s].indices * 2 + 160;
    }
    size = (size + 4095) & ~4095u;
    for (attempt = 0; attempt < 3; ++attempt, size *= 2) {
        D3DPushBuffer *pb;
        int shader = 1;
        PHASE("world: recording, making a buffer");
        pb = D3DDevice_CreatePushBuffer2(size, FALSE);
        if (!pb)
            return NULL;
        PHASE("world: recording a cell");
        recording_open(pb);
            g_recording = 1;
            D3DDevice_BeginPushBuffer(pb);
        record_start();
        for (i = 0; i < n; ++i)
            record_instance(list[i], 0, &shader);
        for (i = 0; i < n; ++i)
            record_instance(list[i], 1, &shader);
        PHASE("world: recording, ending a cell");
        g_recording = 0;
        if (SUCCEEDED(D3DDevice_EndPushBuffer())) {
            recording_seal(pb);
            g_w.cell_bytes += pb->Size;
            return pb;
        }
        D3DResource_Release((D3DResource *)pb);
    }
    return NULL;
}

/* The static instances by area (a grid on the ground, 64 units a side), each cell recorded as two
 * buffers: what is always drawn, and what has a draw distance (shrubs), drawn while the eye is
 * near enough. Any failure leaves the direct path. */
/* The static level's models as command blocks: a model's states, textures and indices, recorded once by
 * Direct3D, without what one instance has and another has not (its matrix and where its vertices and
 * colours are). An instance sends those itself and has the chip jump into a free copy of its model's
 * block, whose last word is written to jump back to it (block_run). Up to boot147 each instance had a
 * recording of its own, run by D3DDevice_RunPushBuffer: 10 MB of them in Kerwan, Quartu's big ones left
 * out for want of room and their indices copied by the processor every picture (a third of the drawing
 * thread's time). A copy is free once the chip has finished the picture that used it last, so there are
 * as many of a model as two or three pictures show of it, made as they are needed. */
#define INST_CHUNK (64u * 1024u) /* small enough for the holes between the textures */
/* Memory kept free for the rest of the game while the level is played. */
#define INST_FREE_FLOOR (4u * 1024u * 1024u)
#define BLOCK_SCRATCH (128u * 1024u)
#define BLOCK_IDLE 120   /* pictures a piece of copies is not drawn from before it may be used for others */
#define BLOCK_PLENTY (3072u * 1024u) /* of copies and colours; from there on such a piece is looked for before more memory */
#define BLOCK_COPIES 24 /* made in one picture at most: the rest of it is drawn directly */
struct Block {
    uint32_t *at;              /* where the chip reads it, the jump back in its last word */
    uint32_t words, used, next, key; /* its length with that word; the picture that used it last; the model's next copy */
    uint32_t piece;            /* the piece of memory it is in */
};
static uint32_t g_block_picture = 1, g_block_done = 0; /* this picture's number; the last one the chip has finished */
static DWORD g_block_fence[8];
static uint32_t g_block_made, g_block_made_now;
/* Instances drawn directly though in view: no block for them or none free (0), others (1). */
volatile uint32_t g_run_miss[2];

static uint32_t free_memory(void) {
    MEMORYSTATUS ms;
    GlobalMemoryStatus(&ms);
    return (uint32_t)ms.dwAvailPhys;
}

/* A stock console has 64 MB. The caches used to grow until a few megabytes were left, which
 * filled a 128 MB test machine and left a stock machine nothing. The limits keep the speed
 * path for the models that need it and stop there. */
static int console_stock(void) {
    MEMORYSTATUS ms;
    GlobalMemoryStatus(&ms);
    return ms.dwTotalPhys <= 80u * 1024u * 1024u;
}

static uint32_t list_chunk_limit(void) {
    const uint32_t most = console_stock() ? 12u : 20u;
    return most < LIST_CHUNKS ? most : LIST_CHUNKS;
}

static uint32_t inst_piece_limit(void) {
    const uint32_t most = console_stock() ? 48u : 96u; /* 3 MB, or 6 MB, of 64 KB pieces */
    const uint32_t room = (uint32_t)(sizeof g_w.inst_mem / sizeof g_w.inst_mem[0]);
    return most < room ? most : room;
}

static uint32_t chip_address(const void *p) { return (uint32_t)(uintptr_t)p & 0x0FFFFFFFu; }

/* A model as an instance draws it: with its own colours or the instance's, among the shrubs or not. */
static uint32_t block_key(const XlvInstance *in, int inst_colours) {
    return in->mesh * 4 + (in->kind == 2 ? 2 : 0) + (inst_colours ? 1 : 0);
}

/* Lets the blocks in a piece of memory go. How many they were. */
static uint32_t piece_drop(uint32_t piece) {
    uint32_t i, n = 0;
    for (i = 0; i < g_w.block_count; ++i) {
        struct Block *b = &g_w.blocks[i];
        uint32_t *last = &g_w.block_last[b->key], before;
        if (!b->at || b->piece != piece)
            continue;
        for (before = b->next; g_w.blocks[before].next != i; before = g_w.blocks[before].next)
            ;
        g_w.blocks[before].next = b->next;
        if (*last == i)
            *last = before == i ? ~0u : before;
        if (*last == ~0u)
            g_w.block_gone = 1; /* its model is to be recorded again */
        g_w.inst_bytes -= (b->words * 4 + 63) & ~63u;
        b->at = NULL;
        b->next = g_w.block_free;
        g_w.block_free = i;
        ++n;
    }
    /* And what was made for the ties there. */
    for (i = 0; g_w.inst_piece && i < g_w.all_instances; ++i)
        if (g_w.inst_piece[i] == piece && g_w.instances[i].first_colour == LOD_COLOURS)
            g_w.inst_c[i] = NULL;
    for (i = 0; g_w.lods && i < g_w.lh.ties.count; ++i) {
        if (g_w.lods[i].towards_piece[0] == piece)
            g_w.lods[i].towards[0] = NULL;
        if (g_w.lods[i].towards_piece[1] == piece)
            g_w.lods[i].towards[1] = NULL;
    }
    for (i = 0; g_w.mesh_piece && i < g_w.lh.meshes.count; ++i)
        if (g_w.mesh_piece[i] == piece)
            g_w.mesh_normals[i] = NULL;
    return n;
}

/* A piece of copies no picture was drawn from for a while, emptied; ~0 for none. */
static uint32_t piece_idle(uint32_t bytes, uint32_t age) {
    uint32_t k, best = ~0u;
    for (k = g_w.first_pieces; k < g_w.inst_chunks; ++k)
        if (g_block_picture - g_w.piece_used[k] > age && XPhysicalSize(g_w.inst_mem[k]) >= bytes) {
            age = g_block_picture - g_w.piece_used[k];
            best = k;
        }
    if (best != ~0u)
        piece_drop(best);
    return best;
}

/* `bytes` in the piece being filled, or the next; NULL for none. */
static uint8_t *piece_room(uint32_t bytes, uint32_t align) {
    uint8_t *at;
    g_w.inst_at = (g_w.inst_at + align - 1) & ~(align - 1);
    if (!g_w.inst_fill || g_w.inst_at + bytes > g_w.inst_room) {
        const uint32_t size = bytes > INST_CHUNK ? (bytes + 4095) & ~4095u : INST_CHUNK;
        uint32_t piece = g_w.inst_chunks * INST_CHUNK > g_w.first_pieces * INST_CHUNK + BLOCK_PLENTY
                             ? piece_idle(bytes, BLOCK_IDLE) : ~0u;
        if (piece == ~0u) {
            uint8_t *mem = NULL;
            if (g_w.inst_chunks < inst_piece_limit() && free_memory() >= size + INST_FREE_FLOOR)
                mem = (uint8_t *)XPhysicalAlloc(size, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
            if (mem) {
                piece = g_w.inst_chunks++;
                g_w.inst_mem[piece] = mem;
            } else if ((piece = piece_idle(bytes, 8)) == ~0u) { /* (8 pictures: the chip is past them) */
                return NULL;
            }
        }
        g_w.filling = piece;
        g_w.inst_fill = (uint8_t *)g_w.inst_mem[piece];
        g_w.inst_at = 0;
        g_w.inst_room = (uint32_t)XPhysicalSize(g_w.inst_mem[piece]);
    }
    g_w.piece_used[g_w.filling] = g_block_picture;
    at = g_w.inst_fill + g_w.inst_at;
    g_w.inst_at += bytes;
    return at;
}

/* Room for a block of `words`, its number; ~0 for none. */
static uint32_t block_room(uint32_t words, uint32_t key) {
    const uint32_t bytes = (words * 4 + 63) & ~63u;
    struct Block *b;
    uint8_t *at;
    uint32_t n;
    if (g_w.block_free == ~0u && g_w.block_count == g_w.block_cap) {
        const uint32_t cap = g_w.block_cap ? g_w.block_cap * 2 : 1024;
        struct Block *grown = (struct Block *)realloc(g_w.blocks, cap * sizeof *grown);
        if (!grown)
            return ~0u;
        g_w.blocks = grown;
        g_w.block_cap = cap;
    }
    if (!(at = piece_room(bytes, 64)))
        return ~0u;
    n = g_w.block_free;
    if (n != ~0u)
        g_w.block_free = g_w.blocks[n].next;
    else
        n = g_w.block_count++;
    b = &g_w.blocks[n];
    b->at = (uint32_t *)at;
    b->words = words;
    b->used = 0;
    b->key = key;
    b->piece = g_w.filling;
    g_w.inst_bytes += bytes;
    return n;
}

static uint32_t g_colours_made, g_colours_plain; /* ties given their colours, and those there was no room for */

/* A tie's colours, for instance `ii` of its levels: each vertex's by its light slot, made when it is first
 * drawn and kept while it is. Up to boot149 all of them were made at load: 9.5 MB for Quartu, and no room
 * left there for the blocks. */
static const uint8_t *tie_colours(uint32_t ii) {
    const XlvInstance *in = &g_w.instances[ii];
    const uint32_t tie = (in->pad[0] | (uint32_t)in->pad[1] << 8 | (uint32_t)in->pad[2] << 16) - 1;
    const uint32_t *pal = g_w.palettes_of + tie * 64;
    const uint8_t *slot;
    uint32_t n, v, *to;
    if (g_w.inst_c[ii] && g_w.inst_c[ii] != g_w.plain) {
        g_w.piece_used[g_w.inst_piece[ii]] = g_block_picture;
        return g_w.inst_c[ii];
    }
    n = mesh_vertices(in->mesh);
    if (!(to = (uint32_t *)piece_room(n * 4, 16))) {
        ++g_colours_plain;
        return g_w.inst_c[ii] = g_w.plain;
    }
    slot = g_w.lod_slots + g_w.submeshes[g_w.meshes[in->mesh].first_submesh].first_vertex;
    for (v = 0; v < n; ++v)
        to[v] = pal[slot[v] & 63];
    ++g_colours_made;
    g_w.inst_c[ii] = (uint8_t *)to;
    g_w.inst_piece[ii] = (uint16_t)g_w.filling;
    return g_w.inst_c[ii];
}

/* The normals of a tie's mesh, a level of detail's, by its class's and its vertices' slots; NULL: none. */
static const uint8_t *tie_normals(uint32_t mesh) {
    const uint32_t m = mesh - g_w.lod_first_mesh;
    const uint8_t *slot;
    const uint32_t *of;
    uint32_t n, v, *to;
    if (!g_w.class_normals)
        return NULL;
    if (g_w.mesh_normals[m]) {
        g_w.piece_used[g_w.mesh_piece[m]] = g_block_picture;
        return g_w.mesh_normals[m];
    }
    n = mesh_vertices(mesh);
    if (!(to = (uint32_t *)piece_room(n * 4, 16)))
        return NULL;
    of = g_w.class_normals + g_w.mesh_class[m] * 64;
    slot = g_w.lod_slots + g_w.submeshes[g_w.meshes[mesh].first_submesh].first_vertex;
    for (v = 0; v < n; ++v)
        to[v] = of[slot[v] & 63];
    g_w.mesh_normals[m] = (const uint8_t *)to;
    g_w.mesh_piece[m] = (uint16_t)g_w.filling;
    return g_w.mesh_normals[m];
}

/* Into the ring of its model's copies, after the one used last. */
static void block_link(uint32_t n) {
    uint32_t *last = &g_w.block_last[g_w.blocks[n].key];
    if (*last == ~0u) {
        g_w.blocks[n].next = n;
        *last = n;
    } else {
        g_w.blocks[n].next = g_w.blocks[*last].next;
        g_w.blocks[*last].next = n;
    }
}

/* Whether a mesh's vertices (and the ways they move) are in one piece: its submeshes' indices can then
 * count from the mesh's first vertex. */
static int mesh_whole(const XlvMesh *mesh) {
    uint32_t s, n = 0;
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        if (g_w.sub_v[si] != g_w.sub_v[mesh->first_submesh] + n * 24)
            return 0;
        if (of_lod(si) && g_w.sub_m[mesh->first_submesh] && g_w.sub_m[si] != g_w.sub_m[mesh->first_submesh] + n * 4)
            return 0;
        n += g_w.submeshes[si].vertices;
    }
    return n > 0 && n <= 65536;
}

static uint32_t *g_block_scratch; /* where models are recorded, kept from one to the next (at load) */
/* Records a model's first block. 1: done; 0: it cannot be (drawn directly); -1: no memory now. */
static int block_record(uint32_t key) {
    const XlvMesh *mesh = &g_w.meshes[key >> 2];
    const uint32_t first = mesh->first_submesh;
    const int inst_colours = key & 1, moves = inst_colours && mesh_morphs(key >> 2);
    D3DPushBuffer pb = g_w.inst_tmpl;
    uint32_t k, i, base, need = 2048, words, out, n;
    uint32_t *scratch, *w;
    uint16_t *idx;
    if (!mesh_whole(mesh))
        return 0;
    for (k = 0; k < mesh->submeshes; ++k)
        need += g_w.submeshes[first + k].indices * 2 + 512;
    if (need > BLOCK_SCRATCH)
        return 0;
    scratch = g_block_scratch ? g_block_scratch : (uint32_t *)XPhysicalAlloc(BLOCK_SCRATCH, MAXULONG_PTR, 0, PAGE_READWRITE);
    idx = (uint16_t *)malloc(need);
    if (!scratch || !idx) {
        if (scratch && !g_block_scratch)
            XPhysicalFree(scratch);
        free(idx);
        return -1;
    }
    pb.Common |= 0x80000000u; /* a buffer the processor copies: not filled up to 1 KB */
    pb.Data = (DWORD)scratch;
    pb.Size = 0;
    pb.AllocationSize = BLOCK_SCRATCH;
    /* The 3D world's common states set outside the recording, so that Direct3D's idea of them, from
     * which it builds what a draw sends, is the world's and not what the 2D picture left at load
     * (boot91's lighting). The frame sets them the same way before blocks run. */
    record_start();
    /* The streams' layout is written from the shader; the program itself is the frame's to set. */
    D3DDevice_SetVertexShader(moves ? g_shader_morph : inst_colours ? g_shader_inst : g_shader_own);
    g_recording = 1;
    D3DDevice_BeginPushBuffer(&pb);
    /* Each state its draws set per submesh, written after another value so that Direct3D cannot leave
     * it out; the streams set from none write the layout. */
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetStreamSource(0, NULL, 0);
    D3DDevice_SetStreamSource(1, NULL, 0);
    D3DDevice_SetStreamSource(2, NULL, 0);
    D3DDevice_SetStreamSource(3, NULL, 0);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHAREF, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_TFACTOR);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
    D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSU, D3DTADDRESS_MIRROR);
    D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSV, D3DTADDRESS_MIRROR);
    forget_state();
    D3DDevice_SetStreamSource(0, &g_w.sub_streams[first], 24);
    if (inst_colours)
        D3DDevice_SetStreamSource(1, &g_w.sub_streams[first], 4); /* (where they are is the instance's to send) */
    if (moves) {
        D3DDevice_SetStreamSource(2, &g_w.sub_morph[first], 4);
        D3DDevice_SetStreamSource(3, &g_w.sub_streams[first], 4);
    }
    g_shrub_pass = (key & 2) != 0; /* the shrubs' cut-outs blended (submesh_state) */
    for (k = base = 0; k < mesh->submeshes; ++k) {
        const XlvSubmesh *sub = &g_w.submeshes[first + k];
        if (sub->indices) {
            for (i = 0; i < sub->indices; ++i)
                idx[i] = (uint16_t)(g_w.indices[sub->first_index + i] + base);
            submesh_state(sub, 0);
            D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, sub->indices, idx);
        }
        base += sub->vertices;
    }
    g_shrub_pass = 0;
    g_recording = 0;
    if (FAILED(D3DDevice_EndPushBuffer()) || pb.Size < 8 || pb.Size > BLOCK_SCRATCH) {
        if (!g_block_scratch)
            XPhysicalFree(scratch);
        free(idx);
        return 0;
    }
    /* The commands but those that say where the streams are (0x1720 + 4 each). (pb.Size has the room for
     * the jump back in it.) */
    words = pb.Size / 4 - 1;
    w = scratch;
    for (i = out = 0; i < words;) {
        const uint32_t head = w[i], count = head >> 18 & 0x7FF, method = head & 0x1FFC;
        if ((head & 0xA0000003u) || i + 1 + count > words) /* not a command: Direct3D did something else */
            break;
        if (!(method >= 0x1720 && method < 0x1760) && !(method == 0x0100 && w[i + 1] == 0)) {
            memmove(w + out, w + i, (1 + count) * 4);
            out += 1 + count;
        }
        i += 1 + count;
    }
    n = i < words ? ~0u : block_room(out + 1, key);
    if (n != ~0u) {
        memcpy(g_w.blocks[n].at, w, out * 4);
        block_link(n);
    }
    if (!g_block_scratch)
        XPhysicalFree(scratch);
    free(idx);
    return i < words ? 0 : n == ~0u ? -1 : 1;
}

/* A copy of a model's block that the chip is not reading; NULL when there is none (drawn directly). */
static struct Block *block_take(uint32_t key) {
    const uint32_t last = g_w.block_last[key];
    uint32_t n;
    if (last == ~0u) {
        if (g_w.block_gone && g_w.block_want[key] && g_w.block_asked_count < sizeof g_w.block_asked / sizeof g_w.block_asked[0])
            g_w.block_asked[g_w.block_asked_count++] = key; /* in view: recorded again before the others */
        return NULL;
    }
    n = g_w.blocks[last].next; /* the one used longest ago */
    if ((int32_t)(g_w.blocks[n].used - g_block_done) > 0) {
        const uint32_t from = n;
        g_w.piece_used[g_w.blocks[from].piece] = g_block_picture; /* read from below: not to be emptied for it */
        if (g_block_made_now >= BLOCK_COPIES || (n = block_room(g_w.blocks[from].words, key)) == ~0u)
            return NULL;
        {
            /* 16 bytes at a time: this memory is not cached. */
            const __m128 *src = (const __m128 *)g_w.blocks[from].at;
            __m128 *dst = (__m128 *)g_w.blocks[n].at;
            uint32_t q;
            for (q = 0; q < (g_w.blocks[n].words + 3) / 4; ++q)
                _mm_stream_ps((float *)(dst + q), _mm_load_ps((const float *)(src + q)));
        }
        block_link(n);
        ++g_block_made_now;
        ++g_block_made;
    }
    g_w.block_last[key] = n;
    g_w.blocks[n].used = g_block_picture;
    g_w.piece_used[g_w.blocks[n].piece] = g_block_picture;
    return &g_w.blocks[n];
}

/* Draws instance `ii` by its model's block: its matrix (and for the shader that moves its vertices how far
 * they have, `k`, how much of the change in colour that is, `t`, and the colours they change to), where its streams are, and the jump there and back. */
static void block_run(struct Block *b, const XlvInstance *in, uint32_t ii, int inst_colours, float k, float t, const uint8_t *to) {
    const uint32_t si = g_w.meshes[in->mesh].first_submesh, vertices = chip_address(g_w.sub_v[si]);
    const float *m = in->matrix;
    DWORD *p = D3DDevice_BeginPush(40); /* (sends the state set and not sent yet, too) */
    float *f;
    *p++ = 1u << 18 | 0x1710; /* the vertices kept by number are another instance's */
    *p++ = 0;
    *p++ = 1u << 18 | 0x1EA4; /* constants from c0 on */
    *p++ = 96;
    *p++ = (k > 0.0f ? 16u : 12u) << 18 | 0x0B80;
    f = (float *)p;
    f[0] = m[0]; f[1] = m[4]; f[2] = m[8]; f[3] = m[12];
    f[4] = m[1]; f[5] = m[5]; f[6] = m[9]; f[7] = m[13];
    f[8] = m[2]; f[9] = m[6]; f[10] = m[10]; f[11] = m[14];
    p += 12;
    if (k > 0.0f) {
        f[12] = k; f[13] = t; f[14] = 1.0f - t; f[15] = 0.0f;
        p += 4;
    }
    *p++ = 1u << 18 | 0x1720; /* places */
    *p++ = vertices;
    if (inst_colours && mesh_morphs(in->mesh)) {
        *p++ = 1u << 18 | 0x1724; /* the ways they move */
        *p++ = chip_address(g_w.sub_m[si]);
        *p++ = 1u << 18 | 0x1728; /* the colours they change to */
        *p++ = chip_address(to ? to : g_w.inst_c[ii]);
    }
    *p++ = 1u << 18 | 0x172C; /* colours */
    *p++ = inst_colours ? chip_address(g_w.inst_c[ii]) : vertices + 12;
    *p++ = 1u << 18 | 0x1744; /* texture coordinates */
    *p++ = vertices + 16;
    *p++ = chip_address(b->at) | 1u;
    b->at[b->words - 1] = chip_address(p) | 1u;
    D3DDevice_EndPush(p);
}

/* A picture begins: what the chip has finished by now. */
static void blocks_begin(void) {
    ++g_block_picture;
    g_block_made_now = 0;
    g_list_made = 0;
    if (g_block_picture - g_block_done > 7)
        D3DDevice_BlockOnFence(g_block_fence[(g_block_done + 1) & 7]);
    while (g_block_done + 1 < g_block_picture && !D3DDevice_IsFencePending(g_block_fence[(g_block_done + 1) & 7]))
        ++g_block_done;
}

/* The models' first blocks, all of them, at load. */
static void build_blocks(void) {
    const uint32_t keys = g_w.h.meshes.count * 4;
    uint32_t i, key, made = 0, refused = 0, wanted = 0;
    D3DPushBuffer *tmpl;
    if (!g_w.word_list || g_w.word_count == 0)
        return;
    g_w.block_last = (uint32_t *)malloc(keys * sizeof *g_w.block_last);
    g_w.block_want = (uint8_t *)calloc(keys, 1);
    tmpl = D3DDevice_CreatePushBuffer2(4096, FALSE);
    if (!g_w.block_last || !g_w.block_want || !tmpl) {
        free(g_w.block_last);
        g_w.block_last = NULL;
        if (tmpl)
            D3DResource_Release((D3DResource *)tmpl);
        return;
    }
    g_w.block_free = ~0u;
    g_w.inst_tmpl = *tmpl;
    D3DResource_Release((D3DResource *)tmpl);
    memset(g_w.block_last, 0xFF, keys * sizeof *g_w.block_last);
    for (i = 0; i < g_w.all_instances; ++i)
        if (g_w.instances[i].kind != 3 && g_w.instances[i].mesh < g_w.h.meshes.count)
            g_w.block_want[block_key(&g_w.instances[i], g_w.colour_stream_first[i] != ~0u)] = 1;
    g_block_scratch = (uint32_t *)XPhysicalAlloc(BLOCK_SCRATCH, MAXULONG_PTR, 0, PAGE_READWRITE);
    for (key = 0; key < keys; ++key) {
        int got;
        if (!g_w.block_want[key])
            continue;
        ++wanted;
        got = block_record(key);
        if (got > 0)
            ++made;
        else if (got == 0) {
            g_w.block_want[key] = 0;
            ++refused;
        }
    }
    if (g_block_scratch)
        XPhysicalFree(g_block_scratch);
    g_block_scratch = NULL;
    forget_state();
    g_w.first_pieces = g_w.inst_chunks; /* the copies in pieces of their own */
    g_w.inst_fill = NULL;
    log_line("world: %d of %d models recorded, %d KB", (int)made, (int)wanted, (int)(g_w.inst_bytes / 1024));
    log_line("world: %d models drawn directly; %d KB free", (int)refused, (int)(free_memory() / 1024), 0);
    g_w.block_gone = made + refused < wanted;
}

/* The models whose blocks were let go (give_back), recorded again a few a frame once there is memory.
 * Between frames, while a level is played. Render thread. */
void openrac_xbox_world_remake(void) {
    static DWORD wait_until;
    const uint64_t start = cycles_now();
    const uint32_t keys = g_w.h.meshes.count * 4;
    const DWORD tint = g_tint;
    const uint32_t fade = g_fade;
    const int solid = g_glass_solid;
    uint32_t done = 0, asked = 0;
    if (!g_w.block_gone || !g_w.block_last || (int)(GetTickCount() - wait_until) < 0)
        return;
    if (free_memory() < INST_FREE_FLOOR + 1024u * 1024u) {
        wait_until = GetTickCount() + 1000;
        return;
    }
    g_tint = 0;
    g_fade = 0x80;
    g_glass_solid = 0;
    while (g_w.block_next_key < keys && cycles_now() - start < 1100000u) { /* 1.5 ms */
        const uint32_t key = asked < g_w.block_asked_count ? g_w.block_asked[asked++] : g_w.block_next_key++;
        int got;
        if (!g_w.block_want[key] || g_w.block_last[key] != ~0u)
            continue;
        got = block_record(key);
        ++done;
        if (got < 0) { /* the memory is needed elsewhere again */
            wait_until = GetTickCount() + 10000;
            g_w.block_next_key = 0;
            break;
        }
        if (got == 0)
            g_w.block_want[key] = 0;
    }
    g_w.block_asked_count = 0;
    g_tint = tint;
    g_fade = fade;
    g_glass_solid = solid;
    if (done)
        forget_state();
    if (g_w.block_next_key >= keys) {
        log_line("world: the models let go are recorded again; %d KB free", (int)(free_memory() / 1024), 0, 0);
        g_w.block_gone = 0;
        g_w.block_next_key = 0;
    }
}

/* The place of a visibility word's bit in the mask, WORD_BITS for a word that is always seen
 * (pvs_visible's cases). */
#define WORD_BITS 1024u
static uint32_t word_bit(uint32_t ii) {
    const unsigned word = g_w.occl ? g_w.occl[ii] : PVS_ALWAYS, byte = word >> 8, bit = word & 255;
    unsigned k = 0;
    if (word == PVS_ALWAYS || byte >= 128 || !bit || (bit & (bit - 1)))
        return WORD_BITS;
    while (!(bit & (1u << k)))
        ++k;
    return byte * 8 + k;
}

/* The first pass's part of word_list put in the order of its visibility words' bits, so that the
 * frame looks at the instances of the bits that are set and no other. It read the word of each of
 * Kerwan's 6,000, from all over the memory: a tenth of the drawing thread (boot140's profile). */
static void words_by_bit(void) {
    const uint32_t n = g_w.word_shrubs_from;
    uint32_t *sorted, *at, v, k;
    if (!g_w.wcull || !g_w.word_list || n == 0)
        return;
    g_w.word_bits = (uint32_t *)calloc(WORD_BITS + 2, sizeof *g_w.word_bits);
    g_w.word_seen = (struct WordSeen *)malloc((n + 1) * 2 * sizeof *g_w.word_seen);
    sorted = (uint32_t *)malloc(n * sizeof *sorted);
    at = (uint32_t *)malloc((WORD_BITS + 1) * sizeof *at);
    if (g_w.word_bits && g_w.word_seen && sorted && at) {
        for (v = 0; v < n; ++v)
            ++g_w.word_bits[word_bit(g_w.word_list[v]) + 1];
        for (k = 0; k <= WORD_BITS; ++k) {
            at[k] = g_w.word_bits[k];
            g_w.word_bits[k + 1] += g_w.word_bits[k];
        }
        for (v = 0; v < n; ++v)
            sorted[at[word_bit(g_w.word_list[v])]++] = g_w.word_list[v];
        memcpy(g_w.word_list, sorted, n * sizeof *sorted);
    } else {
        free(g_w.word_bits);
        free(g_w.word_seen);
        g_w.word_bits = NULL;
        g_w.word_seen = NULL;
    }
    free(sorted);
    free(at);
}

static void build_cells(void) {
    const float side = 64.0f;
    float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
    uint32_t i, nx, ny, c, statics = 0, recorded = 0, nwords = 0, ngroups;
    uint32_t *cell_of, *order, *first, *count;
    uint16_t *word_group, *words;
    DWORD start = GetTickCount();

    if (!make_shaders())
        return;
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        if (in->kind == 3 || in->mesh >= g_w.h.meshes.count)
            continue;
        ++statics;
        if (in->centre[0] < lo[0]) lo[0] = in->centre[0];
        if (in->centre[1] < lo[1]) lo[1] = in->centre[1];
        if (in->centre[0] > hi[0]) hi[0] = in->centre[0];
        if (in->centre[1] > hi[1]) hi[1] = in->centre[1];
    }
    if (statics == 0)
        return;
    nx = (uint32_t)((hi[0] - lo[0]) / side) + 1;
    ny = (uint32_t)((hi[1] - lo[1]) / side) + 1;
    if (nx > 64) nx = 64;
    if (ny > 64) ny = 64;

    /* The instances with a visibility word are not recorded: a recorded buffer per word (973 in
     * Veldin) ran out of memory (boot81-82). They are drawn directly, those the camera's cell
     * can see; the always-visible rest is recorded by area. The shrubs are drawn directly too,
     * those the game's shrub renderer draws this frame (it hides some: boot83's dirt patch
     * across Veldin's hangar doorway). */
    word_group = NULL;
    words = NULL;
    g_w.word_list = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    g_w.word_count = 0;
    for (i = 0; g_w.word_list && i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        if (in->kind == 3 || in->mesh >= g_w.h.meshes.count)
            continue;
        /* Every static now (boot86): one drawn from a recorded buffer could not leave out the
         * triangles the shader drops (draw_mesh_guarded) when it comes near the camera. */
        g_w.word_list[g_w.word_count++] = i;
    }
    if (!g_w.word_list)
        g_w.word_count = 0;
    /* The shrubs after the rest (the frame draws them in a pass of their own), in the same order. */
    g_w.word_shrubs_from = g_w.word_glass_from = g_w.word_count;
    g_w.wcull_mem = malloc((g_w.word_count + 2) * sizeof *g_w.wcull);
    g_w.wcull = g_w.wcull_mem ? (struct WordCull *)(((uintptr_t)g_w.wcull_mem + 31) & ~(uintptr_t)31) : NULL;
    if (g_w.word_list && g_w.wcull) {
        uint32_t *sorted = (uint32_t *)malloc((g_w.word_count + 1) * 4), n = 0, pass;
        if (sorted) {
            /* Then those with see-through surfaces, over all the rest. */
            for (pass = 0; pass < 3; ++pass) {
                if (pass == 1)
                    g_w.word_shrubs_from = n;
                if (pass == 2)
                    g_w.word_glass_from = n;
                for (i = 0; i < g_w.word_count; ++i)
                    if ((instance_blends(&g_w.instances[g_w.word_list[i]]) ? 2 : g_w.instances[g_w.word_list[i]].kind == 2) == (int)pass)
                        sorted[n++] = g_w.word_list[i];
            }
            memcpy(g_w.word_list, sorted, g_w.word_count * 4);
            free(sorted);
        } else {
            free(g_w.wcull_mem);
            g_w.wcull_mem = NULL;
            g_w.wcull = NULL;
        }
    }
    words_by_bit();
    for (i = 0; g_w.wcull && i < g_w.word_count; ++i) {
        const XlvInstance *in = &g_w.instances[g_w.word_list[i]];
        struct WordCull *w = &g_w.wcull[i];
        w->centre[0] = in->centre[0];
        w->centre[1] = in->centre[1];
        w->centre[2] = in->centre[2];
        w->radius = in->radius;
        w->reach = in->draw_distance > 0.0f ? (in->draw_distance + in->radius) * (in->draw_distance + in->radius) : 0.0f;
        w->ii = g_w.word_list[i];
        w->colours = g_w.colour_stream_first[w->ii] != ~0u;
        w->lod = g_w.lods && in->kind == 1 ? in->pad[0] | (uint32_t)in->pad[1] << 8 | (uint32_t)in->pad[2] << 16 : 0;
    }
    g_w.sky_list_count = 0;
    g_w.sky_list = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    for (i = 0; g_w.sky_list && i < g_w.h.instances.count; ++i)
        if (g_w.instances[i].kind == 3)
            g_w.sky_list[g_w.sky_list_count++] = i;
    statics -= g_w.word_count;
    nwords = 0;
    ngroups = nx * ny;

    /* Each static instance's group (times two: the near half second), then the instances by group. */
    cell_of = (uint32_t *)malloc(g_w.h.instances.count * 4 + 4);
    order = (uint32_t *)malloc(statics * 4 + 4);
    first = (uint32_t *)calloc(ngroups * 2 + 1, 4);
    count = (uint32_t *)calloc(ngroups * 2 + 1, 4);
    g_w.cells = (struct Cell *)calloc(ngroups, sizeof(struct Cell));
    if (!cell_of || !order || !first || !count || !g_w.cells) {
        free(cell_of); free(order); free(first); free(count); free(g_w.cells); free(word_group); free(words);
        g_w.cells = NULL;
        return;
    }
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        uint32_t x, y;
        cell_of[i] = ~0u;
        if (in->kind == 3 || in->mesh >= g_w.h.meshes.count)
            continue;
        x = (uint32_t)((in->centre[0] - lo[0]) / side);
        y = (uint32_t)((in->centre[1] - lo[1]) / side);
        if (x >= nx) x = nx - 1;
        if (y >= ny) y = ny - 1;
        if (g_w.word_list)
            continue; /* drawn directly (above) */
        cell_of[i] = (y * nx + x) * 2 + (in->draw_distance > 0.0f ? 1 : 0);
        ++count[cell_of[i]];
    }
    for (c = 1; c < ngroups * 2; ++c)
        first[c] = first[c - 1] + count[c - 1];
    memset(count, 0, (ngroups * 2 + 1) * 4);
    for (i = 0; i < g_w.h.instances.count; ++i)
        if (cell_of[i] != ~0u)
            order[first[cell_of[i]] + count[cell_of[i]]++] = i;

    g_w.cell_count = ngroups;
    for (c = 0; c < ngroups; ++c) {
        struct Cell *cell = &g_w.cells[c];
        cell->word = (uint16_t)PVS_ALWAYS;
        const uint32_t *far_list = order + first[c * 2], *near_list = order + first[c * 2 + 1];
        const uint32_t nfar = count[c * 2], nnear = count[c * 2 + 1];
        float bl[3] = {1e30f, 1e30f, 1e30f}, bh[3] = {-1e30f, -1e30f, -1e30f};
        uint32_t k, axis;
        if (nfar + nnear == 0)
            continue;
        /* The cell's bounds: its instances' spheres. */
        for (k = 0; k < nfar + nnear; ++k) {
            const XlvInstance *in = &g_w.instances[k < nfar ? far_list[k] : near_list[k - nfar]];
            for (axis = 0; axis < 3; ++axis) {
                if (in->centre[axis] - in->radius < bl[axis]) bl[axis] = in->centre[axis] - in->radius;
                if (in->centre[axis] + in->radius > bh[axis]) bh[axis] = in->centre[axis] + in->radius;
            }
            if (k >= nfar && in->draw_distance + in->radius > cell->reach)
                cell->reach = in->draw_distance + in->radius;
        }
        for (axis = 0; axis < 3; ++axis)
            cell->centre[axis] = 0.5f * (bl[axis] + bh[axis]);
        cell->radius = 0.5f * sqrtf((bh[0] - bl[0]) * (bh[0] - bl[0]) + (bh[1] - bl[1]) * (bh[1] - bl[1])
                                    + (bh[2] - bl[2]) * (bh[2] - bl[2]));
        if (nfar) {
            cell->far_pb = record_buffer(far_list, nfar);
            if (!cell->far_pb)
                break;
            recorded += nfar;
        }
        if (nnear) {
            cell->near_pb = record_buffer(near_list, nnear);
            if (!cell->near_pb)
                break;
            recorded += nnear;
        }
    }
    free(cell_of); free(order); free(first); free(count); free(word_group); free(words);
    /* What recording left Direct3D believing: forgotten (the frame sets what it uses). */
    forget_state();
    if (recorded != statics) {
        log_line("world: recording the level stopped after %d of %d instances (out of memory?); drawing directly",
                 (int)recorded, (int)statics, 0);
        for (c = 0; c < g_w.cell_count; ++c) {
            if (g_w.cells[c].far_pb)
                D3DResource_Release((D3DResource *)g_w.cells[c].far_pb);
            if (g_w.cells[c].near_pb)
                D3DResource_Release((D3DResource *)g_w.cells[c].near_pb);
        }
        free(g_w.cells);
        g_w.cells = NULL;
        g_w.cell_count = 0;
        return;
    }
    log_line("world: %d instances recorded in %d groups' command buffers, %d KB", (int)statics, (int)ngroups,
             (int)(g_w.cell_bytes / 1024));
    log_line("world: %d instances drawn directly when seen (%d bytes of the game's camera grid)",
             (int)g_w.word_count, (int)g_w.pvs_bytes, 0);
    build_blocks();
    log_line("world: recording took %d ms", (int)(GetTickCount() - start), 0, 0);
}


/* ---- The game's baked visibility (scene/pvs.h, docs/engine/formats/OCCLUSION.md) ----
 *
 * A sparse grid of 4-unit camera cells, each naming a mask of 1,024 bits; each terrain fragment
 * and tie has a word (byte index in the high byte, one bit in the low one) and shows only when
 * the camera's cell's mask has its bit. The levels count on it to hide what is never meant to be
 * seen: Veldin's ground under the hangar's floor, which pokes through the floor without it. */

static unsigned pvs_u16(size_t at) {
    return g_w.pvs[at] | ((unsigned)g_w.pvs[at + 1] << 8);
}

/* ORs cell `c`'s mask into `out`; 0 when the cell is empty or a read would leave the grid. */
static int pvs_lookup(const int *c, uint8_t *out) {
    size_t masks, node = 4;
    int axis;
    if (!g_w.pvs || g_w.pvs_bytes < 8)
        return 0;
    masks = pvs_u16(0) | ((size_t)pvs_u16(2) << 16);
    if (masks < 8 || masks > g_w.pvs_bytes)
        return 0;
    for (axis = 2; axis >= 0; --axis) {
        long offset;
        unsigned count, slot;
        if (node > masks || masks - node < 4)
            return 0;
        offset = (long)c[axis] - (long)pvs_u16(node);
        count = pvs_u16(node + 2);
        if (count > (masks - node - 4) / 2 || offset < 0 || offset >= (long)count)
            return 0;
        slot = pvs_u16(node + 4 + (size_t)offset * 2);
        if (axis) {
            if (!slot)
                return 0;
            node = (size_t)slot * 4;
        } else {
            const size_t at = masks + (size_t)slot * 128;
            int i;
            if (slot == 0xFFFF || at > g_w.pvs_bytes || g_w.pvs_bytes - at < 128)
                return 0;
            for (i = 0; i < 128; ++i)
                out[i] |= g_w.pvs[at + i];
        }
    }
    return 1;
}

/* This frame's mask for the eye (UpdateOcclusion): its cell's, else its six neighbours' together;
 * outside the grid the last mask found stays; before any, everything shows. */
static void pvs_update(const float *eye) {
    int c[3], k;
    uint8_t m[128];
    if (!g_w.pvs)
        return;
    for (k = 0; k < 3; ++k) {
        const float v = eye[k] * 0.25f;
        if (!(v > -1e9f && v < 1e9f))
            return;
        c[k] = (int)v; /* truncated, as the game does */
    }
    memset(m, 0, sizeof m);
    if (!pvs_lookup(c, m)) {
        int found = 0, axis, step;
        for (axis = 0; axis < 3; ++axis)
            for (step = -1; step <= 1; step += 2) {
                int n[3] = {c[0], c[1], c[2]};
                n[axis] += step;
                found |= pvs_lookup(n, m);
            }
        if (!found)
            return; /* outside: the kept mask (or everything) */
    }
    m[127] |= 128;
    memcpy(g_w.mask, m, sizeof m);
    g_w.mask_kept = 1;
}

/* Whether visibility word `word` shows under this frame's mask; a malformed word always does. */
static int pvs_visible(unsigned word) {
    const unsigned byte = word >> 8, bit = word & 255;
    return byte >= 128 || !bit || (bit & (bit - 1)) || (g_w.mask[byte] & bit);
}

/* The next debug view: from a debugger (it was Back and Black together until boot134). */
void openrac_xbox_world_debug(void) {
    static const char *const names[5] = {
        "world: debug view off", "world: debug view: terrain red, ties green, shrubs blue, clipped pieces magenta, mobys yellow",
        "world: debug view: no terrain", "world: debug view: no clipped pieces", "world: debug view: no shrubs"};
    g_debug = (g_debug + 1) % 5; /* 5-7 only from a debugger */
    openrac_xbox_log_info(names[g_debug]);
}

/* Tints the next draws (debug view 1) with `colour` (0: none); the texture factor is 0x80 grey
 * scaled by two in the combiner, so these are half-bright. */
static void tint(DWORD colour) {
    if (g_debug != 1 && !(g_debug == 5 && colour == 0xFF000080u))
        colour = 0;
    if (colour == g_tint)
        return;
    g_tint = colour;
    D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, colour ? colour : 0xFFFFFFFFu);
}

/* The processor's cycle counter, for the time each part of the world takes. */
static uint64_t cycles_now(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t g_part[7];
static DWORD g_fence, g_busy;

/* ---- Triangles the shader drops ----
 *
 * The shader drops a triangle with a corner nearer than the near plane or further aside than the
 * guard band (see kShader); the part of it on screen is drawn here, clipped on the CPU. Only
 * meshes whose sphere leaves the guard frustum are looked at; their triangles are first tested
 * roughly from the small copy of the positions, and the few near a plane exactly from the GPU's
 * own vertices, as the shader tests them. */

/* The shader's (c8.y) and the projection's. The game's own is 1/32 (32 of its 1024ths, at +0xA0 of
 * its view); half a unit cut the fronts of faces off in the close-ups, and the insides of the
 * heads showed (boot119). An eighth leaves the depth buffer finer than 0.05 at 300 units. */
#define NEAR_PLANE 0.125f
#define CLIP_NEAR 0.13f   /* where the CPU clips, just inside both */
#define CLIP_GUARD 2.95f

typedef struct {
    float x, y, z;
    DWORD colour;
    float u, v;
} ClipVertex;

static ClipVertex g_clip[3 * 1024];
static uint32_t g_clip_count, g_clip_tris;
static int g_clip_quads; /* what is in g_clip is quads, four corners each, not triangles */
static uint32_t g_clip_rough, g_clip_exact; /* triangles looked at roughly and exactly, since the last report */

/* This frame's camera for the clipping: right, up, forward rows and the eye. */
static struct {
    float r[3], u[3], f[3], eye[3], tx, ty;
    float plane[5][4]; /* the guard frustum, world space: n.p + d >= 0 inside, n of length 1 */
} g_cc;

static void clip_camera(const openrac_gs_world *c) {
    int k, i;
    for (k = 0; k < 3; ++k) {
        g_cc.r[k] = -c->left[k];
        g_cc.u[k] = c->up[k];
        g_cc.f[k] = c->forward[k];
        g_cc.eye[k] = c->eye[k];
    }
    g_cc.tx = c->tan_x;
    g_cc.ty = c->tan_y;
    /* near: f.(p-eye) - near; sides: G*t*f.(p-eye) -/+ r.(p-eye) (and u). */
    for (i = 0; i < 5; ++i) {
        float n[3], len, d;
        for (k = 0; k < 3; ++k) {
            switch (i) {
            case 0: n[k] = g_cc.f[k]; break;
            case 1: n[k] = GUARD * g_cc.tx * g_cc.f[k] - g_cc.r[k]; break;
            case 2: n[k] = GUARD * g_cc.tx * g_cc.f[k] + g_cc.r[k]; break;
            case 3: n[k] = GUARD * g_cc.ty * g_cc.f[k] - g_cc.u[k]; break;
            default: n[k] = GUARD * g_cc.ty * g_cc.f[k] + g_cc.u[k]; break;
            }
        }
        len = sqrtf(dot3(n, n));
        d = -dot3(n, g_cc.eye) - (i == 0 ? NEAR_PLANE : 0.0f);
        for (k = 0; k < 3; ++k)
            g_cc.plane[i][k] = n[k] / len;
        g_cc.plane[i][3] = d / len;
    }
}

/* Whether a sphere crosses a wall of the guard frustum (so some of its triangles may be dropped
 * and have a part on screen). One wholly outside a wall has nothing to show: the chip drops all
 * of its triangles, and the clipping would only find that out triangle by triangle (the sky
 * behind the camera, the level behind it: most of a frame's clipping time, boot47). */
static int leaves_guard(const float *centre, float radius);

static int needs_clip(const float *centre, float radius) { return !g_chip_now && leaves_guard(centre, radius); }

static int leaves_guard(const float *centre, float radius) {
    const float r = radius * 1.06f + 0.05f;
    int i, crosses = 0;
    for (i = 0; i < 5; ++i) {
        const float d = dot3(g_cc.plane[i], centre) + g_cc.plane[i][3];
        if (d < -r)
            return 0;
        if (d < r)
            crosses = 1;
    }
    return crosses;
}

static DWORD lerp_colour(DWORD a, DWORD b, float t) {
    DWORD out = 0;
    int shift;
    for (shift = 0; shift < 32; shift += 8) {
        const float ca = (float)((a >> shift) & 0xFF), cb = (float)((b >> shift) & 0xFF);
        out |= ((DWORD)(ca + (cb - ca) * t + 0.5f) & 0xFF) << shift;
    }
    return out;
}

static void clip_flush(const XlvSubmesh *sub, int sky) {
    if (g_clip_count == 0) {
        g_clip_quads = 0;
        return;
    }
    if (sub) /* NULL: a world quad's, its state set */
        submesh_state(sub, sky);
    D3DDevice_DrawVerticesUP(g_clip_quads ? D3DPT_QUADLIST : D3DPT_TRIANGLELIST, g_clip_count, g_clip, sizeof(ClipVertex));
    g_clip_tris += g_clip_quads ? g_clip_count / 2 : g_clip_count / 3;
    g_clip_count = 0;
    g_clip_quads = 0;
    ++g_draws;
}

/* A clipping plane's distance for a vertex in view space (x right, y up, z forward). */
static float clip_distance(int plane, const float *vv) {
    switch (plane) {
    case 0: return vv[2] - CLIP_NEAR;
    case 1: return CLIP_GUARD * g_cc.tx * vv[2] - vv[0];
    case 2: return CLIP_GUARD * g_cc.tx * vv[2] + vv[0];
    case 3: return CLIP_GUARD * g_cc.ty * vv[2] - vv[1];
    default: return CLIP_GUARD * g_cc.ty * vv[2] + vv[1];
    }
}

typedef struct {
    ClipVertex v;
    float view[3];
} Corner;

static void to_view(Corner *o) {
    const float rel[3] = {o->v.x - g_cc.eye[0], o->v.y - g_cc.eye[1], o->v.z - g_cc.eye[2]};
    o->view[0] = dot3(rel, g_cc.r);
    o->view[1] = dot3(rel, g_cc.u);
    o->view[2] = dot3(rel, g_cc.f);
}

/* Whether the shader drops a corner (view space). */
static int dropped(const float *vv) {
    return vv[2] < NEAR_PLANE || fabsf(vv[0]) > GUARD * g_cc.tx * vv[2] || fabsf(vv[1]) > GUARD * g_cc.ty * vv[2];
}

/* An instance that reaches past the guard frustum, through the shader: only the triangles the
 * shader keeps (no corner nearer than the near plane or past the guard band), from an index list
 * made here; the rest are clipped on the CPU (clip_mesh). The shader's mark on a dropped corner
 * (a depth out of range) does not drop its triangle: the chip's depth clipping discards pixels,
 * not primitives (as xemu models it), so the rest of such a triangle was drawn with its depth
 * pulled toward the mark, in front of everything: Veldin's dirt patch over the hangar's floor and
 * Ratchet's legs (boot73-85). `m` is the instance's matrix (column-major), as clip_mesh takes it. */
/* The matrix `rows` (3 of 4, to the world) followed by the camera, as columns: a corner's x and y
 * over the guard band's half widths a unit deep, and its depth twice. The shader keeps the corner
 * when the depth is past the near plane and neither x nor y is beyond it. */
typedef struct {
    __m128 c[4];
} GuardMatrix;
static void guard_matrix(GuardMatrix *g, const float *rows, float guard) {
    const float gx = 1.0f / (guard * g_cc.tx), gy = 1.0f / (guard * g_cc.ty);
    int k;
    for (k = 0; k < 4; ++k) {
        const float w = k == 3 ? 1.0f : 0.0f;
        const float p[3] = {rows[k] - w * g_cc.eye[0], rows[4 + k] - w * g_cc.eye[1], rows[8 + k] - w * g_cc.eye[2]};
        const float z = dot3(p, g_cc.f);
        g->c[k] = _mm_setr_ps(dot3(p, g_cc.r) * gx, dot3(p, g_cc.u) * gy, z, z);
    }
}
/* Which walls a corner is outside of: bits 0 and 1 right and up, 2 and 3 left and down, 4 the near
 * plane at `nearest`. */
static __inline int guard_outside(const GuardMatrix *g, const float *p, float nearest) {
    const __m128 v = _mm_add_ps(_mm_add_ps(_mm_mul_ps(g->c[0], _mm_set1_ps(p[0])), _mm_mul_ps(g->c[1], _mm_set1_ps(p[1]))),
                                _mm_add_ps(_mm_mul_ps(g->c[2], _mm_set1_ps(p[2])), g->c[3]));
    const __m128 depth = _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128 minus = _mm_sub_ps(_mm_setzero_ps(), v);
    return (_mm_movemask_ps(_mm_cmpgt_ps(v, depth)) & 3) | (_mm_movemask_ps(_mm_cmpgt_ps(minus, depth)) & 3) << 2
           | _mm_comilt_ss(depth, _mm_set_ss(nearest)) << 4;
}
static __inline int guard_drops(const GuardMatrix *g, const float *p) {
    const __m128 v = _mm_add_ps(_mm_add_ps(_mm_mul_ps(g->c[0], _mm_set1_ps(p[0])), _mm_mul_ps(g->c[1], _mm_set1_ps(p[1]))),
                                _mm_add_ps(_mm_mul_ps(g->c[2], _mm_set1_ps(p[2])), g->c[3]));
    const __m128 depth = _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128 size = _mm_max_ps(v, _mm_sub_ps(_mm_setzero_ps(), v));
    return (_mm_movemask_ps(_mm_cmpgt_ps(size, depth)) & 3) != 0 || _mm_comilt_ss(depth, _mm_set_ss(NEAR_PLANE));
}

static uint16_t *g_safe;
static uint32_t g_safe_cap;
/* The triangles draw_mesh_guarded found dropped, for clip_recorded: each its submesh in the mesh
 * (bits 20 up) and its number in the submesh (the low 20 bits). g_drop_full: one would not fit
 * (memory), so the instance is clipped the old way, every triangle tested again. */
static uint32_t *g_drop;
static uint32_t g_drop_count, g_drop_cap;
static int g_drop_full;
/* Each vertex's test, worked out once a submesh however many triangles share it: g_vmark[v] is
 * g_vstamp * 2 plus whether the shader drops it, for the submesh being tested. */
static uint32_t *g_vmark;
static uint32_t g_vmark_cap, g_vstamp;
/* The instances of a pass whose dropped triangles wait in g_drop for the clipping after it. */
typedef struct {
    uint32_t ii, first, count;
    int again;
} ClipJob;
static ClipJob *g_jobs;
static uint32_t g_jobs_count, g_jobs_cap;

static void drop_add(uint32_t s, uint32_t t) {
    if (g_drop_count == g_drop_cap) {
        const uint32_t cap = g_drop_cap ? g_drop_cap * 2 : 8192;
        uint32_t *grown = (uint32_t *)realloc(g_drop, cap * sizeof *g_drop);
        if (!grown) {
            g_drop_full = 1;
            return;
        }
        g_drop = grown;
        g_drop_cap = cap;
    }
    g_drop[g_drop_count++] = (s << 20) | (t / 3);
}

static void draw_mesh_guarded(const XlvMesh *mesh, uint32_t colour_first, const float *m, int sky) {
    GuardMatrix to_guard;
    float rows[12], scale;
    uint32_t s;
    int r, k;
    for (r = 0; r < 3; ++r)
        for (k = 0; k < 4; ++k)
            rows[r * 4 + k] = m[k * 4 + r];
    scale = sqrtf(rows[0] * rows[0] + rows[4] * rows[4] + rows[8] * rows[8]);
    {
        const float s1 = sqrtf(rows[1] * rows[1] + rows[5] * rows[5] + rows[9] * rows[9]),
                    s2 = sqrtf(rows[2] * rows[2] + rows[6] * rows[6] + rows[10] * rows[10]);
        if (s1 > scale) scale = s1;
        if (s2 > scale) scale = s2;
    }
    guard_matrix(&to_guard, rows, GUARD);
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        const XlvSubmesh *sub = &g_w.submeshes[si];
        const uint16_t *idx = g_w.indices + sub->first_index;
        const float *q = g_w.sub_cpos[si];
        const float *group = g_w.groups ? g_w.groups + (size_t)g_w.sub_groups[si] * 4 : NULL;
        uint32_t t, kept = 0, stamp;
        if (!q)
            continue;
        if (sub->indices > g_safe_cap) {
            uint16_t *grown = (uint16_t *)realloc(g_safe, sub->indices * sizeof *g_safe);
            if (!grown) {
                /* Nothing safe to draw it with: all of it clipped instead. */
                for (t = 0; t + 2 < sub->indices; t += 3)
                    drop_add(s, t);
                continue;
            }
            g_safe = grown;
            g_safe_cap = sub->indices;
        }
        if (sub->vertices > g_vmark_cap) {
            uint32_t *grown = (uint32_t *)realloc(g_vmark, sub->vertices * sizeof *g_vmark);
            if (!grown) {
                for (t = 0; t + 2 < sub->indices; t += 3)
                    drop_add(s, t);
                continue;
            }
            memset(grown, 0, sub->vertices * sizeof *grown);
            g_vmark = grown;
            g_vmark_cap = sub->vertices;
            g_vstamp = 0;
        }
        /* A new stamp for this submesh (all marks cleared once the count would run out). */
        if (++g_vstamp >= 0x7FFFFFFFu) {
            memset(g_vmark, 0, g_vmark_cap * sizeof *g_vmark);
            g_vstamp = 1;
        }
        stamp = g_vstamp << 1;
        for (t = 0; t + 2 < sub->indices; t += 3) {
            int drop = 0;
            /* A group wholly inside the guard frustum: all of it kept. */
            if (group && t % (3 * GROUP) == 0) {
                const float *g = group + (t / (3 * GROUP)) * 4;
                const float w[3] = {rows[0] * g[0] + rows[1] * g[1] + rows[2] * g[2] + rows[3],
                                    rows[4] * g[0] + rows[5] * g[1] + rows[6] * g[2] + rows[7],
                                    rows[8] * g[0] + rows[9] * g[1] + rows[10] * g[2] + rows[11]};
                if (!leaves_guard(w, g[3] * scale)) {
                    const uint32_t end = t + 3 * GROUP < sub->indices ? t + 3 * GROUP : sub->indices - sub->indices % 3;
                    memcpy(g_safe + kept, idx + t, (end - t) * sizeof *idx);
                    kept += end - t;
                    t = end - 3;
                    continue;
                }
            }
            /* Each corner as the shader tests it, from the cached copy of the positions; a vertex
             * already tested in this submesh is not worked out again. */
            for (k = 0; k < 3; ++k) {
                const uint32_t vi = idx[t + k];
                const uint32_t mark = g_vmark[vi];
                if ((mark & ~1u) == stamp) {
                    drop |= (int)(mark & 1u);
                } else {
                    const int d = guard_drops(&to_guard, q + (size_t)vi * 3);
                    g_vmark[vi] = stamp | (uint32_t)d;
                    drop |= d;
                }
            }
            if (!drop) {
                g_safe[kept++] = idx[t];
                g_safe[kept++] = idx[t + 1];
                g_safe[kept++] = idx[t + 2];
            } else {
                drop_add(s, t);
            }
        }
        if (kept == 0)
            continue;
        D3DDevice_SetStreamSource(0, &g_w.sub_streams[si], 24);
        if (colour_first < LOD_COLOURS)
            D3DDevice_SetStreamSource(1, &g_w.colour_streams[colour_first + s], 4);
        submesh_state(sub, sky);
        D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, kept, kept == sub->indices ? idx : g_safe);
        ++g_draws;
    }
}

/* One triangle the shader drops, its corners in c3 (world and view space): its colours and
 * coordinates fetched from the GPU's memory (`gpu`, its submesh's vertices; `colours` the
 * instance's own from `at`, or NULL), clipped to the guard frustum and queued (clip_flush). */
static int g_clip_lit; /* the triangles clipped are a moby's: g_lit lights them */
static void clip_corners(const Corner *c3, const XlvSubmesh *sub, int sky);
static void clip_triangle(Corner *c3, const uint16_t *idx, uint32_t t, const uint8_t *gpu, const DWORD *colours,
                          uint32_t at, const XlvSubmesh *sub, int sky) {
    int plane, k;
    /* Wholly outside one of the planes it is clipped to: the clipping keeps nothing of it
     * (the same test it makes), so its colours are not fetched from the GPU's memory. */
    for (plane = 0; plane < 5; ++plane)
        if (clip_distance(plane, c3[0].view) < 0.0f && clip_distance(plane, c3[1].view) < 0.0f
            && clip_distance(plane, c3[2].view) < 0.0f)
            break;
    if (plane < 5)
        return;
    for (k = 0; k < 3; ++k) {
        const uint32_t i = idx[t + k];
        float p[3];
        memcpy(p, gpu + (size_t)i * 24 + 12, 12);
        memcpy(&c3[k].v.colour, p, 4);
        if (colours)
            c3[k].v.colour = colours[at + i];
        else if (g_clip_lit)
            c3[k].v.colour = moby_lit_colour(c3[k].v.colour);
        c3[k].v.u = p[1];
        c3[k].v.v = p[2];
    }
    clip_corners(c3, sub, sky);
}

/* A triangle with its colours and texture coordinates, clipped to the five planes in turn. */
static void clip_corners(const Corner *c3, const XlvSubmesh *sub, int sky) {
    const Corner *poly[2][9];
    Corner made[10]; /* two a plane at most */
    int n = 3, plane, a, r, now = 0, nmade = 0;
    poly[0][0] = &c3[0];
    poly[0][1] = &c3[1];
    poly[0][2] = &c3[2];
    for (plane = 0; plane < 5 && n >= 3; ++plane) {
        const Corner **in = poly[now], **out = poly[now ^ 1];
        float d[9];
        int m2 = 0, outside = 0;
        for (a = 0; a < n; ++a) {
            d[a] = clip_distance(plane, in[a]->view);
            outside |= d[a] < 0.0f;
        }
        if (!outside)
            continue;
        for (a = 0; a < n; ++a) {
            const int b = a + 1 < n ? a + 1 : 0;
            const Corner *pa = in[a], *pb = in[b];
            const float da = d[a], db = d[b];
            if (da >= 0.0f)
                out[m2++] = pa;
            if ((da >= 0.0f) != (db >= 0.0f)) {
                const float f = da / (da - db);
                Corner *o = &made[nmade++];
                out[m2++] = o;
                o->v.x = pa->v.x + (pb->v.x - pa->v.x) * f;
                o->v.y = pa->v.y + (pb->v.y - pa->v.y) * f;
                o->v.z = pa->v.z + (pb->v.z - pa->v.z) * f;
                o->v.u = pa->v.u + (pb->v.u - pa->v.u) * f;
                o->v.v = pa->v.v + (pb->v.v - pa->v.v) * f;
                o->v.colour = lerp_colour(pa->v.colour, pb->v.colour, f);
                for (r = 0; r < 3; ++r)
                    o->view[r] = pa->view[r] + (pb->view[r] - pa->view[r]) * f;
            }
        }
        n = m2;
        now ^= 1;
    }
    if (n < 3)
        return;
    {
        const Corner **done = poly[now];
        if (g_clip_count + 3 * (n - 2) > sizeof g_clip / sizeof g_clip[0])
            clip_flush(sub, sky);
        for (a = 1; a + 1 < n; ++a) {
            g_clip[g_clip_count++] = done[0]->v;
            g_clip[g_clip_count++] = done[a]->v;
            g_clip[g_clip_count++] = done[a + 1]->v;
        }
    }
}

/* `mesh` at the column-major matrix `m` (plus `offset`, or NULL): its triangles the shader drops,
 * clipped to the guard frustum, in world space (drawn through the shader with identity rows, clip_shader). `colours`:
 * the instance's own colours in the GPU's memory, or NULL. */
/* `near_cull`: a triangle with a corner nearer than the near plane is left out, not clipped. No
 * caller asks for it now: boot83 left shrubs' out, on the belief that the PS2 does not clip them,
 * but it does (program 912339, for the shrubs across the guard band), and Veldin's big dirt
 * patch by the hangar came and went in pieces as the camera moved (boot84). */
static void clip_mesh(const float *m, const float *offset, uint32_t mesh_index, const DWORD *colours, int sky,
                      int near_cull) {
    const XlvMesh *mesh = &g_w.meshes[mesh_index];
    float rows[12], slack, scale;
    uint32_t s, at = 0;
    int r, k;
    for (r = 0; r < 3; ++r)
        for (k = 0; k < 4; ++k)
            rows[r * 4 + k] = m[k * 4 + r];
    if (offset) {
        rows[3] += offset[0];
        rows[7] += offset[1];
        rows[11] += offset[2];
    }
    /* The cached copy is the GPU's positions exactly: only rounding to allow for. */
    slack = 0.001f;

    scale = sqrtf(rows[0] * rows[0] + rows[4] * rows[4] + rows[8] * rows[8]);
    {
        const float s1 = sqrtf(rows[1] * rows[1] + rows[5] * rows[5] + rows[9] * rows[9]),
                    s2 = sqrtf(rows[2] * rows[2] + rows[6] * rows[6] + rows[10] * rows[10]);
        if (s1 > scale) scale = s1;
        if (s2 > scale) scale = s2;
    }

    for (s = 0; s < mesh->submeshes; ++s) {
        const XlvSubmesh *sub = &g_w.submeshes[mesh->first_submesh + s];
        const uint16_t *idx = g_w.indices + sub->first_index;
        const float *q = g_w.sub_cpos[mesh->first_submesh + s];
        const float *group = g_w.groups ? g_w.groups + (size_t)g_w.sub_groups[mesh->first_submesh + s] * 4 : NULL;
        const uint8_t *gpu = g_w.sub_v[mesh->first_submesh + s];
        uint32_t t;
        if (!q) { /* a skinned class standing unposed: what the shader dropped stays out */
            at += sub->vertices;
            continue;
        }
        for (t = 0; t + 2 < sub->indices; t += 3) {
            Corner c3[3];
            int near_any = 0, drop = 0;
            /* A group wholly inside the guard frustum: none of its triangles is dropped. */
            if (group && t % (3 * GROUP) == 0) {
                const float *g = group + (t / (3 * GROUP)) * 4;
                const float w[3] = {rows[0] * g[0] + rows[1] * g[1] + rows[2] * g[2] + rows[3],
                                    rows[4] * g[0] + rows[5] * g[1] + rows[6] * g[2] + rows[7],
                                    rows[8] * g[0] + rows[9] * g[1] + rows[10] * g[2] + rows[11]};
                if (!leaves_guard(w, g[3] * scale) && !(g_debug_shrub_cpu && g_shrub_pass)) {
                    t += 3 * GROUP - 3;
                    continue;
                }
            }
            /* Roughly, from the copy: is any corner within reach of the guard frustum's walls?
             * (boot76 also skipped a triangle wholly outside one wall here: holes appeared, and
             * it saved little, so it went.) */
            ++g_clip_rough;
            for (k = 0; k < 3 && !near_any; ++k) {
                const float *p = q + (size_t)idx[t + k] * 3;
                float w[3];
                int i;
                for (r = 0; r < 3; ++r)
                    w[r] = rows[r * 4] * p[0] + rows[r * 4 + 1] * p[1] + rows[r * 4 + 2] * p[2] + rows[r * 4 + 3];
                for (i = 0; i < 5; ++i)
                    if (dot3(g_cc.plane[i], w) + g_cc.plane[i][3] < slack) {
                        near_any = 1;
                        break;
                    }
            }
            if (!near_any && !(g_debug_shrub_cpu && g_shrub_pass))
                continue;
            /* Exactly, from the cached copy of the GPU's positions, as the shader tests them; the
             * colours and coordinates (from the GPU's memory) only for a triangle it drops. */
            ++g_clip_exact;
            for (k = 0; k < 3; ++k) {
                const float *p = q + (size_t)idx[t + k] * 3;
                c3[k].v.x = rows[0] * p[0] + rows[1] * p[1] + rows[2] * p[2] + rows[3];
                c3[k].v.y = rows[4] * p[0] + rows[5] * p[1] + rows[6] * p[2] + rows[7];
                c3[k].v.z = rows[8] * p[0] + rows[9] * p[1] + rows[10] * p[2] + rows[11];
                to_view(&c3[k]);
                drop |= dropped(c3[k].view);
            }
            if (!drop && !(g_debug_shrub_cpu && g_shrub_pass))
                continue;
            if (near_cull && (c3[0].view[2] < NEAR_PLANE || c3[1].view[2] < NEAR_PLANE || c3[2].view[2] < NEAR_PLANE))
                continue;
            clip_triangle(c3, idx, t, gpu, colours, at, sub, sky);
        }
        clip_flush(sub, sky);
        at += sub->vertices;
    }
}

/* The triangles draw_mesh_guarded found dropped for one instance (g_drop[first..first+count),
 * in submesh order), clipped as clip_mesh would, without testing every triangle again. */
static void clip_recorded(const float *m, uint32_t mesh_index, const DWORD *colours, uint32_t first, uint32_t count) {
    const XlvMesh *mesh = &g_w.meshes[mesh_index];
    GuardMatrix to_clip;
    float rows[12];
    uint32_t e, s = ~0u, at = 0, done_s = 0;
    const XlvSubmesh *sub = NULL;
    const uint16_t *idx = NULL;
    const float *q = NULL;
    const uint8_t *gpu = NULL;
    int r, k;
    for (r = 0; r < 3; ++r)
        for (k = 0; k < 4; ++k)
            rows[r * 4 + k] = m[k * 4 + r];
    guard_matrix(&to_clip, rows, CLIP_GUARD);
    for (e = first; e < first + count; ++e) {
        const uint32_t es = g_drop[e] >> 20, t = (g_drop[e] & 0xFFFFFu) * 3;
        Corner c3[3];
        if (es != s) {
            if (sub)
                clip_flush(sub, 0);
            /* The colours' offset: the vertices of the submeshes before it. */
            for (; done_s < es; ++done_s)
                at += g_w.submeshes[mesh->first_submesh + done_s].vertices;
            s = es;
            sub = &g_w.submeshes[mesh->first_submesh + s];
            idx = g_w.indices + sub->first_index;
            q = g_w.sub_cpos[mesh->first_submesh + s];
            if (!q) {
                sub = NULL;
                s = ~0u;
                continue;
            }
            gpu = g_w.sub_v[mesh->first_submesh + s];
        }
        ++g_clip_exact;
        /* All three corners outside one wall: nothing of it shows (most of them, a frame). */
        if (guard_outside(&to_clip, q + (size_t)idx[t] * 3, CLIP_NEAR)
            & guard_outside(&to_clip, q + (size_t)idx[t + 1] * 3, CLIP_NEAR)
            & guard_outside(&to_clip, q + (size_t)idx[t + 2] * 3, CLIP_NEAR))
            continue;
        for (k = 0; k < 3; ++k) {
            const float *p = q + (size_t)idx[t + k] * 3;
            c3[k].v.x = rows[0] * p[0] + rows[1] * p[1] + rows[2] * p[2] + rows[3];
            c3[k].v.y = rows[4] * p[0] + rows[5] * p[1] + rows[6] * p[2] + rows[7];
            c3[k].v.z = rows[8] * p[0] + rows[9] * p[1] + rows[10] * p[2] + rows[11];
            to_view(&c3[k]);
        }
        clip_triangle(c3, idx, t, gpu, colours, at, sub, 0);
    }
    if (sub)
        clip_flush(sub, 0);
}

/* The clipped pieces through the same shader as the rest (world-space corners, identity rows):
 * depth worked out the same way, so a piece and the triangles beside or under it (a path over the
 * ground) do not fight over which is in front, as with the fixed pipeline's own arithmetic. */
static void clip_shader(void);

/* ---- Posed mobys near the camera ----
 *
 * The chip poses them, so what its shader drops is found here from positions posed on the
 * processor: only for a moby whose sphere crosses the guard frustum. */
/* The positions and the joints of the classes last near the camera, copied from the chip's memory
 * (slow for the processor to read, and the only place that has them from version 6 on): 20 bytes a
 * vertex, positions first. */
typedef struct {
    uint32_t k, count, used;
    uint8_t *data;
} NearClass;
static NearClass g_near[4];
static uint32_t g_near_clock;
static const NearClass *g_near_now;
static float g_near_joints[SKIN_JOINTS][12]; /* one submesh's own palette */

static void near_forget(void) {
    uint32_t i;
    for (i = 0; i < sizeof g_near / sizeof g_near[0]; ++i)
        free(g_near[i].data);
    memset(g_near, 0, sizeof g_near);
    g_near_now = NULL;
}

static const NearClass *near_class(uint32_t k, uint32_t count) {
    const XlvMesh *mesh = &g_w.meshes[g_w.moby_classes[k].mesh];
    NearClass *n = &g_near[0];
    uint32_t i, s, at = 0;
    for (i = 0; i < sizeof g_near / sizeof g_near[0]; ++i) {
        if (g_near[i].data && g_near[i].k == k) {
            g_near[i].used = ++g_near_clock;
            return &g_near[i];
        }
        if (g_near[i].used < n->used)
            n = &g_near[i];
    }
    free(n->data);
    n->used = 0;
    n->data = (uint8_t *)malloc((size_t)count * 20);
    if (!n->data)
        return NULL;
    n->k = k;
    n->count = count;
    n->used = ++g_near_clock;
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s, vertices = submesh_vertices(si);
        const uint8_t *v = g_w.sub_v[si];
        const uint8_t *skin = (const uint8_t *)((g_w.skin_streams[si].Data & 0x0FFFFFFFu) | 0x80000000u);
        for (i = 0; i < vertices; ++i)
            memcpy(n->data + (size_t)(at + i) * 12, v + (size_t)i * 24, 12);
        memcpy(n->data + (size_t)count * 12 + (size_t)at * 8, skin, (size_t)vertices * 8);
        at += vertices;
    }
    return n;
}

/* A submesh's joints in its vertices' numbering, for pose_vertices; how many. */
static uint32_t near_joints(uint32_t si, const float (*joints)[12], uint32_t nj) {
    const uint8_t *list = &g_w.sub_joints[g_w.sub_joint_first[si]];
    const uint32_t used = g_w.sub_joint_count[si];
    uint32_t j;
    for (j = 0; j < used; ++j)
        memcpy(g_near_joints[j], list[j] < nj ? joints[list[j]] : joints[0], sizeof g_near_joints[j]);
    return used;
}

static uint8_t *g_posed; /* its class's vertices, posed, 12 bytes each */
static uint32_t g_posed_cap;
static GuardMatrix g_posed_to_guard;

/* Its vertices posed, with room for their tests (0 with no memory: drawn whole, as before). */
static int posed_guard(uint32_t k, uint32_t count, const float *mm) {
    float rows[12];
    int r, q;
    if (g_w.h.version < 6)
        return 0; /* no normals to light the pieces by */
    if (count > g_posed_cap) {
        uint8_t *grown = (uint8_t *)realloc(g_posed, (size_t)count * 12);
        if (!grown)
            return 0;
        g_posed = grown;
        g_posed_cap = count;
    }
    if (count > g_vmark_cap) {
        uint32_t *grown = (uint32_t *)realloc(g_vmark, count * sizeof *g_vmark);
        if (!grown)
            return 0;
        g_vmark = grown;
        g_vmark_cap = count;
        memset(g_vmark, 0, count * sizeof *g_vmark);
        g_vstamp = 0;
    }
    g_near_now = near_class(k, count);
    if (!g_near_now)
        return 0;
    for (r = 0; r < 3; ++r)
        for (q = 0; q < 4; ++q)
            rows[r * 4 + q] = mm[q * 4 + r];
    guard_matrix(&g_posed_to_guard, rows, GUARD);
    g_drop_count = 0;
    return 1;
}

static const uint16_t *posed_kept(uint32_t s, uint32_t si, uint32_t at, const float (*joints)[12], uint32_t nj, uint32_t *n) {
    const XlvSubmesh *sub = &g_w.submeshes[si];
    const uint16_t *idx = g_w.indices + sub->first_index;
    const float *p = (const float *)(g_posed + (size_t)at * 12);
    uint32_t t, i, kept = 0;
    if (sub->indices > g_safe_cap) {
        uint16_t *grown = (uint16_t *)realloc(g_safe, sub->indices * sizeof *g_safe);
        if (!grown)
            return idx;
        g_safe = grown;
        g_safe_cap = sub->indices;
    }
    pose_vertices(g_posed + (size_t)at * 12, g_near_now->data + (size_t)at * 12,
                  g_near_now->data + (size_t)g_near_now->count * 12 + (size_t)at * 8, sub->vertices,
                  (const float(*)[12])g_near_joints, near_joints(si, joints, nj));
    for (i = 0; i < sub->vertices; ++i)
        g_vmark[i] = (uint32_t)guard_drops(&g_posed_to_guard, p + (size_t)i * 3);
    for (t = 0; t + 2 < sub->indices; t += 3) {
        if (g_vmark[idx[t]] | g_vmark[idx[t + 1]] | g_vmark[idx[t + 2]]) {
            drop_add(s, t);
        } else {
            g_safe[kept++] = idx[t];
            g_safe[kept++] = idx[t + 1];
            g_safe[kept++] = idx[t + 2];
        }
    }
    /* The marks are not draw_mesh_guarded's stamps: cleared for it. */
    memset(g_vmark, 0, sub->vertices * sizeof *g_vmark);
    *n = kept;
    return kept == sub->indices ? idx : g_safe;
}

/* The triangles posed_kept put by, clipped, lit as the shader lights them: each normal turned by
 * its vertex's joints. */
static void posed_clip(uint32_t k, const float (*joints)[12], uint32_t nj, const float *mm) {
    const XlvMobyClass *cls = &g_w.moby_classes[k];
    const XlvMesh *mesh = &g_w.meshes[cls->mesh];
    const uint8_t *skin = g_near_now->data + (size_t)g_near_now->count * 12;
    const uint32_t first = g_w.submeshes[mesh->first_submesh].first_vertex;
    const XlvSubmesh *sub = NULL;
    uint32_t e, s = ~0u, used = 0;
    int i, r, plane;
    if (g_drop_count == 0)
        return;
    clip_shader();
    for (e = 0; e < g_drop_count; ++e) {
        const uint32_t es = g_drop[e] >> 20, t = (g_drop[e] & 0xFFFFFu) * 3;
        const uint16_t *idx;
        uint32_t at;
        Corner c3[3];
        if (es != s) {
            if (sub)
                clip_flush(sub, 0);
            s = es;
            sub = &g_w.submeshes[mesh->first_submesh + s];
            used = near_joints(mesh->first_submesh + s, joints, nj);
        }
        idx = g_w.indices + sub->first_index + t;
        at = sub->first_vertex - first;
        for (i = 0; i < 3; ++i) {
            const float *p = (const float *)(g_posed + (size_t)(at + idx[i]) * 12);
            float *o = &c3[i].v.x;
            for (r = 0; r < 3; ++r)
                o[r] = mm[r] * p[0] + mm[4 + r] * p[1] + mm[8 + r] * p[2] + mm[12 + r];
            to_view(&c3[i]);
        }
        for (plane = 0; plane < 5; ++plane)
            if (clip_distance(plane, c3[0].view) < 0.0f && clip_distance(plane, c3[1].view) < 0.0f
                && clip_distance(plane, c3[2].view) < 0.0f)
                break;
        if (plane < 5)
            continue;
        for (i = 0; i < 3; ++i) {
            const uint8_t *gpu = g_w.sub_v[mesh->first_submesh + s] + (size_t)idx[i] * 24 + 12;
            float way[2][3] = {{0}}, posed[2][3];
            uint8_t both[16];
            DWORD packed, turned;
            memcpy(&packed, gpu, 4);
            memcpy(&c3[i].v.u, gpu + 4, 8);
            /* The normal posed as a place, less where the joints put the origin. */
            for (r = 0; r < 3; ++r)
                way[1][r] = (float)((packed >> (16 - 8 * r)) & 0xFF) / 255.0f - 0.5f;
            memcpy(both, skin + (size_t)(at + idx[i]) * 8, 8);
            memcpy(both + 8, both, 8);
            pose_vertices((uint8_t *)posed, (const uint8_t *)way, both, 2, (const float(*)[12])g_near_joints, used);
            for (r = 0; r < 3; ++r)
                way[1][r] = posed[1][r] - posed[0][r];
            unit3(way[1]);
            turned = packed & 0xFF000000u;
            for (r = 0; r < 3; ++r)
                turned |= (DWORD)(int)((way[1][r] * 0.5f + 0.5f) * 255.0f + 0.5f) << (16 - 8 * r);
            c3[i].v.colour = moby_lit_colour(turned);
        }
        clip_corners(c3, sub, 0);
    }
    if (sub)
        clip_flush(sub, 0);
    g_drop_count = 0;
}

/* Triangles clipped here drawn by the fixed pipeline, without fog: right after a posed moby the
 * level's shader put them nowhere (the planet a flight goes to, hidden while the ship flew). */
static void clip_fixed(void) {
    D3DMATRIX world;
    memset(&world, 0, sizeof world);
    world._11 = world._22 = world._33 = world._44 = 1.0f;
    D3DDevice_SetTransform(D3DTS_WORLD, &world);
    D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    D3DDevice_SetRenderState(D3DRS_FOGENABLE, FALSE);
    D3DDevice_FlushVertexCache();
}

/* The characters' shadows on the ground: closed volumes counted in the stencil, their fronts against
 * their backs, and what lies inside made a quarter darker, once, however many overlap: as the console
 * counts them in its picture's alpha (docs/engine/systems/SHADOWS.md, 5). Drawn over the level and
 * before the mobys, which cast them and are not darkened. The stencil is 0x80 at the picture's start. */
volatile int openrac_xbox_shadows = 1;
static uint32_t g_shadow_corners;
static void world_shadows(const openrac_gs_world *c) {
    const float right[3] = {-c->left[0], -c->left[1], -c->left[2]};
    float x0 = 640.0f, y0 = 480.0f, x1 = 0.0f, y1 = 0.0f;
    uint32_t i, k;
    int any = 0;
    if (!openrac_xbox_shadows)
        return;
    for (i = 0; i < c->shadow_count && i < OPENRAC_GS_SHADOWS; ++i) {
        /* Its outlines' corners, near and far, and the volumes' surface as one strip of them. */
        const float *p, *strip;
        uint32_t length;
        const uint32_t n = openrac_xbox_shadow_volume(c, &c->shadows[i], &p, &strip, &length);
        float sx0 = 640.0f, sy0 = 480.0f, sx1 = 0.0f, sy1 = 0.0f;
        for (k = 0; k < n; ++k) {
            const float d[3] = {p[k * 3] - c->eye[0], p[k * 3 + 1] - c->eye[1], p[k * 3 + 2] - c->eye[2]};
            const float z = dot3(d, c->forward);
            float x, y;
            /* Its corners all in front of the camera and not far off the screen: the chip leaves out a
             * triangle it cannot draw, and the counts would no longer add up. */
            if (z < 0.3f)
                break;
            x = 320.0f + 320.0f * dot3(d, right) / (z * c->tan_x);
            y = 240.0f - 240.0f * dot3(d, c->up) / (z * c->tan_y);
            if (x < -1600.0f || x > 2240.0f || y < -1600.0f || y > 2080.0f)
                break;
            sx0 = x < sx0 ? x : sx0;
            sx1 = x > sx1 ? x : sx1;
            sy0 = y < sy0 ? y : sy0;
            sy1 = y > sy1 ? y : sy1;
        }
        if (n < 3 || k < n || sx1 <= 0.0f || sx0 >= 640.0f || sy1 <= 0.0f || sy0 >= 480.0f)
            continue;
        if (!any) {
            any = 1;
            clip_flush(NULL, 0);
            g_fade = 0x80;
            fade_state();
            clip_fixed(); /* game units, no fog */
            D3DDevice_SetTexture(0, NULL);
            D3DDevice_SetVertexShader(D3DFVF_XYZ);
            D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
            D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, 0);
            D3DDevice_SetRenderState(D3DRS_STENCILENABLE, TRUE);
            D3DDevice_SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
            D3DDevice_SetRenderState(D3DRS_STENCILREF, 0x80);
            D3DDevice_SetRenderState(D3DRS_STENCILMASK, 0xFF);
            D3DDevice_SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
            D3DDevice_SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
            D3DDevice_SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
        }
        D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);
        D3DDevice_SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_INCR);
        D3DDevice_DrawVerticesUP(D3DPT_TRIANGLESTRIP, length, strip, 12);
        D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
        D3DDevice_SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_DECR);
        D3DDevice_DrawVerticesUP(D3DPT_TRIANGLESTRIP, length, strip, 12);
        g_shadow_corners += length;
        g_draws += 2;
        x0 = sx0 < x0 ? sx0 : x0;
        x1 = sx1 > x1 ? sx1 : x1;
        y0 = sy0 < y0 ? sy0 : y0;
        y1 = sy1 > y1 ? sy1 : y1;
    }
    if (!any)
        return;
    {
        struct {
            float x, y, z, rhw;
            DWORD colour;
        } q[4];
        x0 = x0 < 2.0f ? 0.0f : x0 - 2.0f;
        y0 = y0 < 2.0f ? 0.0f : y0 - 2.0f;
        x1 = x1 > 638.0f ? 640.0f : x1 + 2.0f;
        y1 = y1 > 478.0f ? 480.0f : y1 + 2.0f;
        for (k = 0; k < 4; ++k) {
            q[k].x = k == 1 || k == 2 ? x1 : x0;
            q[k].y = k >= 2 ? y1 : y0;
            q[k].z = 0.0f;
            q[k].rhw = 1.0f;
            q[k].colour = 0x40000000u; /* a quarter of black */
        }
        D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
        D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        D3DDevice_SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
        D3DDevice_SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
        D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        D3DDevice_SetVertexShader(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        D3DDevice_DrawVerticesUP(D3DPT_QUADLIST, 4, q, sizeof q[0]);
        ++g_draws;
    }
    D3DDevice_SetRenderState(D3DRS_STENCILENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE2X);
    D3DDevice_SetRenderState(D3DRS_FOGENABLE, g_fog_on);
    forget_state();
}

/* to_view and clip_distance's five tests of a corner, four numbers at a time. */
typedef struct {
    __m128 eye, c[3];  /* the camera's place; its right, up and forward by columns */
    __m128 half;       /* the clipping's half widths a unit deep: x, x, y, y */
    __m128 flip;       /* the signs -x, +x, -y, +y */
    __m128 drop, nearest; /* `dropped`: the shader's half widths, x and y; the near planes */
} ViewQuick;

static void view_quick(ViewQuick *q) {
    int k;
    q->eye = _mm_setr_ps(g_cc.eye[0], g_cc.eye[1], g_cc.eye[2], 0.0f);
    for (k = 0; k < 3; ++k)
        q->c[k] = _mm_setr_ps(g_cc.r[k], g_cc.u[k], g_cc.f[k], 0.0f);
    q->half = _mm_setr_ps(CLIP_GUARD * g_cc.tx, CLIP_GUARD * g_cc.tx, CLIP_GUARD * g_cc.ty, CLIP_GUARD * g_cc.ty);
    q->flip = _mm_setr_ps(-0.0f, 0.0f, -0.0f, 0.0f);
    q->drop = _mm_setr_ps(GUARD * g_cc.tx, GUARD * g_cc.ty, 1.0e30f, 1.0e30f);
    q->nearest = _mm_setr_ps(CLIP_NEAR, NEAR_PLANE, -1.0e30f, -1.0e30f);
}

/* A place in view space: right, up, forward, 0. */
static __inline __m128 view_of(const ViewQuick *q, const float *p) {
    const __m128 d = _mm_sub_ps(_mm_movelh_ps(_mm_loadl_pi(_mm_setzero_ps(), (const __m64 *)p), _mm_load_ss(p + 2)), q->eye);
    return _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(d, d, 0x00), q->c[0]), _mm_mul_ps(_mm_shuffle_ps(d, d, 0x55), q->c[1])),
                      _mm_mul_ps(_mm_shuffle_ps(d, d, 0xAA), q->c[2]));
}

/* The planes it is past, a bit each: near, then the four sides; bit 8: the shader drops it. */
static __inline int planes_past(const ViewQuick *q, __m128 v) {
    const __m128 z = _mm_shuffle_ps(v, v, 0xAA);
    const __m128 side = _mm_add_ps(_mm_mul_ps(z, q->half), _mm_xor_ps(_mm_shuffle_ps(v, v, 0x50), q->flip));
    const __m128 wide = _mm_andnot_ps(_mm_set1_ps(-0.0f), v);
    const int close = _mm_movemask_ps(_mm_cmplt_ps(z, q->nearest));
    const int out = _mm_movemask_ps(_mm_cmplt_ps(side, _mm_setzero_ps()));
    const int drop = _mm_movemask_ps(_mm_cmpgt_ps(wide, _mm_mul_ps(z, q->drop))) & 3;
    return (close & 1) | out << 1 | ((close & 2) | drop ? 0x100 : 0);
}

/* Quads waiting to be drawn through g_shader_lean. */
typedef struct {
    float x, y, z;
    DWORD colour;
    float u, v, lean;
} LeanVertex;
/* Written where the chip reads them: a fight's are 200 KB a picture, which Direct3D copied into its queue.
 * One of four places a picture, free once the chip has finished the picture that used it; without, as
 * before. */
#define LEAN_PLACES 4
#define LEAN_MOST (4u * OPENRAC_GS_QUADS) /* vertices: a picture's at most */
static LeanVertex g_lean_few[4 * 256], *g_lean = g_lean_few;
static uint32_t g_lean_count, g_lean_room = 4 * 256, g_lean_from; /* of them, already drawn */
static struct { LeanVertex *at; uint32_t used; D3DVertexBuffer stream; } g_lean_place[LEAN_PLACES];
static int g_lean_far; /* in one of those */
volatile int g_no_lean_far; /* from a debugger */
/* The chip is idle. */
static void lean_free(void) {
    int i;
    for (i = 0; i < LEAN_PLACES; ++i)
        if (g_lean_place[i].at)
            XPhysicalFree(g_lean_place[i].at);
    memset(g_lean_place, 0, sizeof g_lean_place);
    g_lean = g_lean_few;
    g_lean_room = 4 * 256;
    g_lean_count = g_lean_from = 0;
    g_lean_far = 0;
}
/* A picture's quads begin. */
static void lean_begin(void) {
    const uint32_t bytes = LEAN_MOST * sizeof(LeanVertex);
    int i;
    g_lean = g_lean_few;
    g_lean_room = 4 * 256;
    g_lean_count = g_lean_from = 0;
    g_lean_far = 0;
    for (i = 0; i < LEAN_PLACES && !g_no_lean_far; ++i) {
        if (!g_lean_place[i].at) {
            if (free_memory() < LIST_FLOOR
                || !(g_lean_place[i].at = (LeanVertex *)XPhysicalAlloc(bytes, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE)))
                return;
            XGSetVertexBufferHeader(bytes, 0, 0, 0, &g_lean_place[i].stream, 0);
            D3DResource_Register((D3DResource *)&g_lean_place[i].stream, g_lean_place[i].at);
        } else if ((int32_t)(g_lean_place[i].used - g_block_done) > 0) {
            continue;
        }
        g_lean_place[i].used = g_block_picture;
        g_lean = g_lean_place[i].at;
        g_lean_room = LEAN_MOST;
        g_lean_far = i + 1;
        return;
    }
}
static void lean_flush(void) {
    const uint32_t n = g_lean_count - g_lean_from;
    g_clip_tris += n / 2;
    if (!g_lean_far) {
        if (n)
            D3DDevice_DrawVerticesUP(D3DPT_QUADLIST, n, g_lean, sizeof(LeanVertex));
        g_lean_count = 0;
    } else if (n) {
        D3DDevice_SetStreamSource(0, &g_lean_place[g_lean_far - 1].stream, sizeof(LeanVertex));
        D3DDevice_FlushVertexCache();
        D3DDevice_DrawVertices(D3DPT_QUADLIST, g_lean_from, n);
        g_lean_from = g_lean_count;
    }
}
static void lean_shader(void) {
    const float k[4] = {-2000.0f / (2000.0f - NEAR_PLANE) * NEAR_PLANE, 1.0f, 0.0f, 0.0f};
    D3DDevice_SetVertexShader(g_shader_lean);
    D3DDevice_SetVertexShaderConstant(3, k, 1);
}

/* A quad's corners after those waiting, in the order round it. */
static __inline void quad_corners(const openrac_gs_quad *q) {
    static const uint8_t round[4] = {1, 3, 2, 0};
    ClipVertex *o;
    int k;
    if (g_shader_lean) {
        LeanVertex *l;
        if (g_lean_count == g_lean_room) {
            lean_flush();
            if (g_lean_count == g_lean_room) /* (never: there is room for all there are) */
                return;
        }
        l = &g_lean[g_lean_count];
        g_lean_count += 4;
        for (k = 0; k < 4; ++k, ++l) {
            const int r = round[k];
            l->x = q->corner[r][0];
            l->y = q->corner[r][1];
            l->z = q->corner[r][2];
            l->colour = q->colour[r];
            l->u = q->st[r][0];
            l->v = q->st[r][1];
            l->lean = q->lean[r];
        }
        return;
    }
    if (!g_clip_quads || g_clip_count + 4 > sizeof g_clip / sizeof g_clip[0]) {
        clip_flush(NULL, 0);
        g_clip_quads = 1;
    }
    o = &g_clip[g_clip_count];
    g_clip_count += 4;
    for (k = 0; k < 4; ++k, ++o) {
        const int r = round[k];
        o->x = q->corner[r][0];
        o->y = q->corner[r][1];
        o->z = q->corner[r][2];
        o->colour = q->colour[r];
        o->u = q->st[r][0];
        o->v = q->st[r][1];
    }
}

static void clip_shader(void);
/* openrac_gs_world's quads: clipped here (a quad may reach past the camera), drawn like the
 * clipped triangles, a run of one look at a time. No fog, as the game sends none with them. */
static void world_quads(const openrac_gs_world *c) {
    uint32_t i, look = ~0u;
    int k, ready = 0;
    ViewQuick quick;
    lean_begin();
    clip_flush(NULL, 0);
    g_fade = 0x80;
    fade_state();
    /* Through the shader where the chip cuts what reaches past the view (g_chip_now): then only those
     * far away or across the near plane are looked at here. */
    if (g_chip_now) {
        clip_shader();
        if (g_shader_lean)
            lean_shader();
        D3DDevice_SetRenderState(D3DRS_FOGENABLE, FALSE);
    } else {
        clip_fixed();
    }
    view_quick(&quick);
    for (i = 0; i < c->quad_count; ++i) {
        const openrac_gs_quad *q = &c->quads[i];
        Corner at[4], tri[3];
        __builtin_prefetch(q + 2, 0, 0);
        __builtin_prefetch((const char *)(q + 2) + 64, 0, 0);
        __builtin_prefetch((const char *)(q + 2) + 128, 0, 0);
        if (q->look != look) {
            lean_flush();
            clip_flush(NULL, 0);
            look = q->look;
            ready = look < c->look_count && openrac_xbox_gs_quad_state(&c->looks[look]);
        }
        if (!ready)
            continue;
        {
            /* Most are wholly in view, or wholly past one of its sides: no triangle to clip. */
            int any = 0, all = 31;
            if (g_chip_now) {
                const float u[3] = {q->corner[0][0] - c->eye[0], q->corner[0][1] - c->eye[1], q->corner[0][2] - c->eye[2]};
                const float v[3] = {q->corner[3][0] - c->eye[0], q->corner[3][1] - c->eye[1], q->corner[3][2] - c->eye[2]};
                const float w1[3] = {q->corner[1][0] - c->eye[0], q->corner[1][1] - c->eye[1], q->corner[1][2] - c->eye[2]};
                const float w2[3] = {q->corner[2][0] - c->eye[0], q->corner[2][1] - c->eye[1], q->corner[2][2] - c->eye[2]};
                const float du = dot3(u, c->forward), dv = dot3(v, c->forward);
                /* (Across the near plane: cut below, as world_strips does.) */
                if (du < 1000.0f && dv < 1000.0f && du > CLIP_NEAR && dv > CLIP_NEAR && dot3(w1, c->forward) > CLIP_NEAR
                    && dot3(w2, c->forward) > CLIP_NEAR) {
                    quad_corners(q);
                    continue;
                }
            }
            __m128 far4 = _mm_setzero_ps();
            for (k = 0; k < 4; ++k) {
                const __m128 v = view_of(&quick, q->corner[k]);
                const int out = planes_past(&quick, v);
                far4 = _mm_max_ps(far4, v);
                any |= out;
                all &= out;
            }
            if (_mm_cvtss_f32(_mm_shuffle_ps(far4, far4, 0xAA)) <= 1950.0f) {
                if (all)
                    continue;
                if ((any & 31) == 0) {
                    quad_corners(q);
                    continue;
                }
            }
            if (g_clip_quads)
                clip_flush(NULL, 0);
        }
        if (g_shader_lean && g_chip_now) { /* cut here, as it is, through the usual shader */
            lean_flush();
            D3DDevice_SetVertexShader(g_shader_own);
        }
        for (k = 0; k < 4; ++k) {
            at[k].v.x = q->corner[k][0];
            at[k].v.y = q->corner[k][1];
            at[k].v.z = q->corner[k][2];
            at[k].v.colour = q->colour[k];
            at[k].v.u = q->st[k][0];
            at[k].v.v = q->st[k][1];
            to_view(&at[k]);
        }
        /* One past the far end of the depths (2000 units), which the chip leaves out, is brought
         * towards the camera and made smaller by as much, and looks the same: the clouds over the
         * planet at the Fleet are 7000 units away. */
        {
            float far_z = 0.0f;
            for (k = 0; k < 4; ++k)
                far_z = at[k].view[2] > far_z ? at[k].view[2] : far_z;
            if (far_z > 1950.0f) {
                const float by = 1950.0f / far_z;
                for (k = 0; k < 4; ++k) {
                    at[k].v.x = c->eye[0] + (at[k].v.x - c->eye[0]) * by;
                    at[k].v.y = c->eye[1] + (at[k].v.y - c->eye[1]) * by;
                    at[k].v.z = c->eye[2] + (at[k].v.z - c->eye[2]) * by;
                    at[k].view[0] *= by;
                    at[k].view[1] *= by;
                    at[k].view[2] *= by;
                }
            }
        }
        memcpy(tri, at, sizeof tri);
        clip_corners(tri, NULL, 0);
        memcpy(tri, at + 1, sizeof tri);
        clip_corners(tri, NULL, 0);
        if (g_shader_lean && g_chip_now) {
            clip_flush(NULL, 0);
            D3DDevice_SetVertexShader(g_shader_lean);
        }
    }
    lean_flush();
    clip_flush(NULL, 0);
    forget_state();
    D3DDevice_SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    D3DDevice_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    D3DDevice_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
}

/* openrac_gs_world's strips: water in two layers of scrolling texture, seas, lava, trails. Whole
 * through the shader where no corner is one it drops (its fog is the world's, on where the game's
 * is), else the triangles clipped here. */
static void clip_shader(void);

/* The kept sheets (xbox_sheets.h) where the chip reads them, each put there as it is first drawn. */
#define SHEET_CHUNK (64u * 1024u)
#define SHEET_CHUNKS 16
static struct {
    uint8_t *mem[SHEET_CHUNKS];
    uint32_t chunks, at; /* how far the last one is filled */
    D3DVertexBuffer stream[OPENRAC_XBOX_SHEETS];
    const openrac_gs_strip_vertex *of[OPENRAC_XBOX_SHEETS]; /* the copy it was made from; NULL: not there */
} g_sheets;

/* The chip is idle. */
static void sheets_free(void) {
    while (g_sheets.chunks)
        XPhysicalFree(g_sheets.mem[--g_sheets.chunks]);
    memset(&g_sheets, 0, sizeof g_sheets);
}

static D3DVertexBuffer *sheet_stream(uint32_t n) {
    const openrac_xbox_sheet *s = &openrac_xbox_sheets[n];
    const uint32_t bytes = s->count * sizeof *s->v;
    if (g_sheets.of[n] == s->v)
        return &g_sheets.stream[n];
    if (!g_sheets.chunks || g_sheets.at + bytes > SHEET_CHUNK) {
        if (g_sheets.chunks == SHEET_CHUNKS || free_memory() < 1024u * 1024u
            || !(g_sheets.mem[g_sheets.chunks] = (uint8_t *)XPhysicalAlloc(SHEET_CHUNK, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE)))
            return NULL;
        ++g_sheets.chunks;
        g_sheets.at = 0;
    }
    memcpy(g_sheets.mem[g_sheets.chunks - 1] + g_sheets.at, s->v, bytes);
    XGSetVertexBufferHeader(bytes, 0, 0, 0, &g_sheets.stream[n], g_sheets.at);
    D3DResource_Register((D3DResource *)&g_sheets.stream[n], g_sheets.mem[g_sheets.chunks - 1]);
    g_sheets.at += bytes;
    g_sheets.of[n] = s->v;
    return &g_sheets.stream[n];
}

static void world_strips(const openrac_gs_world *c) {
    Corner at[3];
    int scrolling = 0; /* the sheets' shader is set */
    uint32_t i, k;
    ViewQuick quick;
    clip_flush(NULL, 0);
    g_fade = 0x80;
    fade_state();
    clip_shader();
    view_quick(&quick);
    for (i = 0; i < c->strip_count; ++i) {
        const openrac_gs_draw *s = &c->strips[i];
        const uint32_t kept = c->strip_sheets[i].sheet;
        const openrac_gs_strip_vertex *v = kept ? openrac_xbox_sheets[(kept - 1) % OPENRAC_XBOX_SHEETS].v : c->strip_vertices + s->first;
        const float scroll[4] = {kept ? c->strip_sheets[i].du : 0.0f, kept ? c->strip_sheets[i].dv : 0.0f, 0.0f, 0.0f};
        D3DVertexBuffer *stream;
        int all = 31, any = 0;
        if (!v || (!kept && s->first + s->count > c->strip_vertex_count)
            || !sphere_in_view(c, c->strip_spheres[i], c->strip_spheres[i][3] + 0.01f))
            continue;
        /* The chip cuts what reaches past the view's sides. One that crosses the near plane, a ship's trail
         * as it goes by, is cut here: left to the chip (boot144 to boot146) such a one could flash over
         * the screen for a picture. */
        if (g_chip_now) {
            const float *b = c->strip_spheres[i];
            const float to[3] = {b[0] - c->eye[0], b[1] - c->eye[1], b[2] - c->eye[2]};
            all = 0;
            if (dot3(to, c->forward) - b[3] < CLIP_NEAR) {
                int ahead = 0;
                for (k = 0; k < s->count; ++k) {
                    const float d[3] = {v[k].x - c->eye[0], v[k].y - c->eye[1], v[k].z - c->eye[2]};
                    *(dot3(d, c->forward) < CLIP_NEAR ? &any : &ahead) = 1;
                }
                all = !ahead;
            }
        }
        for (k = 0; !g_chip_now && k < s->count && (all || !any); ++k) {
            const int out = planes_past(&quick, view_of(&quick, &v[k].x));
            all &= out;
            any |= out;
        }
        if (all || !openrac_xbox_gs_quad_state(s))
            continue; /* wholly past one side, or its texture is not here yet */
        D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, s->depth_write);
        D3DDevice_SetRenderState(D3DRS_FOGENABLE, g_fog_on && s->own);
        if (kept && !any && g_shader_sheet && (stream = sheet_stream((kept - 1) % OPENRAC_XBOX_SHEETS)) != NULL) {
            if (!scrolling)
                D3DDevice_SetVertexShader(g_shader_sheet);
            scrolling = 1;
            D3DDevice_SetVertexShaderConstant(3, scroll, 1);
            D3DDevice_SetStreamSource(0, stream, sizeof *v);
            D3DDevice_FlushVertexCache();
            D3DDevice_DrawVertices(D3DPT_TRIANGLESTRIP, 0, s->count);
            ++g_draws;
            continue;
        }
        if (scrolling)
            D3DDevice_SetVertexShader(g_shader_own);
        scrolling = 0;
        if (!any && !kept) {
            D3DDevice_DrawVerticesUP(D3DPT_TRIANGLESTRIP, s->count, v, sizeof *v);
            ++g_draws;
            continue;
        }
        for (k = 0; k + 2 < s->count; ++k) {
            int n;
            for (n = 0; n < 3; ++n) {
                memcpy(&at[n].v, &v[k + n], sizeof at[n].v);
                at[n].v.u += scroll[0];
                at[n].v.v += scroll[1];
                to_view(&at[n]);
            }
            clip_corners(at, NULL, 0);
        }
        clip_flush(NULL, 0);
    }
    forget_state();
    D3DDevice_SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    D3DDevice_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    D3DDevice_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    D3DDevice_SetRenderState(D3DRS_FOGENABLE, g_fog_on);
}

static void clip_shader(void) {
    static const float rows[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    D3DDevice_SetVertexShader(g_shader_own);
    /* A posed moby's joints may lie over the camera (g_shared_k). */
    if (g_shared_lost) {
        D3DDevice_SetVertexShaderConstant(4, g_shared_k, 7);
        g_shared_lost = 0;
    }
    D3DDevice_SetVertexShaderConstant(0, rows, 3);
    D3DDevice_FlushVertexCache();
}

/* The shader's matrix (c0-c2): the column-major `m` (plus `offset`, or NULL) as rows. */
static void shader_matrix(const float *m, const float *offset) {
    float rows[12];
    int r, k;
    for (r = 0; r < 3; ++r)
        for (k = 0; k < 4; ++k)
            rows[r * 4 + k] = m[k * 4 + r];
    if (offset) {
        rows[3] += offset[0];
        rows[7] += offset[1];
        rows[11] += offset[2];
    }
    if (g_shared_lost) {
        D3DDevice_SetVertexShaderConstant(4, g_shared_k, 7);
        g_shared_lost = 0;
    }
    D3DDevice_SetVertexShaderConstant(0, rows, 3);
    D3DDevice_FlushVertexCache();
}

/* The colour of a shrub's billboard: the mean of its lit colours (the loader's average of the 24 that
 * LightShrubs works out), here of its vertices'. Until boot153 they had their texture's own colours: in
 * Batalia, whose plants are lit at half of that, each one went bright and dark again as it changed over,
 * and with the camera turning: what counts is the depth, not the distance. */
static uint32_t shrub_mean(uint32_t ii) {
    const uint32_t k = g_w.shrub_of ? g_w.shrub_of[ii] : ~0u;
    const uint32_t *v = (const uint32_t *)g_w.inst_c[ii];
    uint32_t n, i, sum[3] = {0, 0, 0}, mean = 0x808080;
    if (!g_shrub_means || g_shrub_means_of != g_w.shrub_total) {
        free(g_shrub_means);
        g_shrub_means = (uint32_t *)calloc(g_w.shrub_total + 1, 4);
        g_shrub_means_of = g_w.shrub_total;
    }
    if (g_shrub_means && k < g_w.shrub_total && g_shrub_means[k])
        return g_shrub_means[k] & 0xFFFFFF;
    if (v && (n = mesh_vertices(g_w.instances[ii].mesh)) != 0) {
        for (i = 0; i < n; ++i) {
            sum[0] += v[i] & 255;
            sum[1] += v[i] >> 8 & 255;
            sum[2] += v[i] >> 16 & 255;
        }
        mean = sum[0] / n | (sum[1] / n) << 8 | (sum[2] / n) << 16;
    }
    if (g_shrub_means && k < g_w.shrub_total)
        g_shrub_means[k] = mean | 0x80000000u;
    return mean;
}

/* The shrubs' billboards (the far shrubs' sprites), those of a kind in one draw: first the whole ones, as
 * the PS2's first pass has them (depth written; its test is at 0xC0 of 0xFF, but on its one-size texture:
 * the smaller copies here lose their leaves by it), then the fading ones (no test, no
 * depth). */
static void billboards_draw(void) {
    static struct BoardVertex { float at[3]; uint32_t colour; float uv[2]; } out[4 * 96];
    uint32_t pass, b, n;
    if (!g_bb_count)
        return;
    g_fade = 0x80;
    clip_shader();
    for (pass = 0; pass < 2; ++pass) {
        uint32_t left = g_bb_count, from = 0;
        while (left) {
            const XlvSubmesh *sub;
            /* (Copies: the vertices lie in memory the processor reads a word at a time and slowly. Read there for
             * every billboard, they were a quarter of the drawing thread's time in Batalia (boot154).) */
            float corner[4][6];
            uint32_t mesh, i, v, have = 0;
            while (from < g_bb_count && g_bb[from].mesh == ~0u)
                ++from;
            if (from == g_bb_count)
                break;
            mesh = g_bb[from].mesh;
            sub = &g_w.submeshes[g_w.meshes[mesh].first_submesh];
            /* Its four corners: y a half to one side or the other, z 0 or 1. */
            for (v = 0; v < sub->vertices; ++v) {
                float p[6];
                memcpy(p, g_w.sub_v[g_w.meshes[mesh].first_submesh] + v * 24, sizeof p);
                i = p[2] < 0.5f ? (p[1] < 0.0f ? 0 : 1) : p[1] < 0.0f ? 3 : 2;
                memcpy(corner[i], p, sizeof p);
                have |= 1u << i;
            }
            n = 0;
            if (have == 15) {
                submesh_state(sub, 0);
                D3DDevice_SetRenderState(D3DRS_ALPHAREF, g_set.aref = pass ? 1 : 0x60);
                D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, g_set.zwrite = !pass);
            }
            for (b = from; b <= g_bb_count; ++b) {
                if (n == sizeof out / sizeof out[0] || (b == g_bb_count && n)) {
                    D3DDevice_DrawVerticesUP(D3DPT_QUADLIST, n, out, sizeof out[0]);
                    ++g_draws;
                    n = 0;
                }
                if (b == g_bb_count)
                    break;
                if (g_bb[b].mesh != mesh || (g_bb[b].alpha >= 0x80) == (pass != 0) || have != 15)
                    continue;
                for (i = 0; i < 4; ++i) {
                    const float *m = g_bb[b].m, *p = corner[i];
                    uint32_t k;
                    for (k = 0; k < 3; ++k)
                        out[n].at[k] = m[k] * p[0] + m[4 + k] * p[1] + m[8 + k] * p[2] + m[12 + k];
                    out[n].colour = g_bb[b].colour | g_bb[b].alpha << 24;
                    out[n].uv[0] = p[4];
                    out[n++].uv[1] = p[5];
                }
            }
            /* This kind is done in this pass (marked, and unmarked again below). */
            for (b = from; b < g_bb_count; ++b)
                if (g_bb[b].mesh == mesh) {
                    g_bb[b].m[3] = (float)mesh;
                    g_bb[b].mesh = ~0u;
                    --left;
                }
        }
        for (b = 0; b < g_bb_count; ++b)
            g_bb[b].mesh = (uint32_t)g_bb[b].m[3];
    }
    g_bb_count = 0;
}

/* The static level's instances drawn one by one. Three passes: the terrain and ties; the shrubs,
 * blended over them as the PS2 draws them after both (RENDER_PIPELINE.md 2); and, after the mobys
 * and the water, the instances with see-through surfaces, which write no depth: a moby drawn after
 * them went over them (boot126: the ships of Novalis in front of the window's frame they are
 * behind). Each pass: those in view (with a visibility word: that the camera's cell sees; the shrubs
 * the game draws) and within their draw distances, then the triangles the shader dropped, clipped. */
static uint32_t g_words_drawn, g_words_run;
/* Counted once a picture: the one before's point lights may still need the first level of detail. */
static uint32_t g_lod_picture = 1, g_lod_drawn[4];
/* From a debugger: 1 the first level of detail alone, 2 no vertex moves. */
volatile int g_lod_debug;

/* Which instance stands for a tie at its distance, ~0 for none, and how far its vertices have moved
 * towards the next level of detail (k, in the shader's units): the PS2's TieProc
 * (port/renderer/world/tie_lod.cpp), which goes by the depth of its class's centre. Here by its distance from
 * the place the camera turns about, and that place's from the camera: the same straight ahead, and never
 * less, but turning the camera changes nothing (on the PS2 rocks beside the way change shape and shading as
 * it turns). */
#define LOD_ORBIT 4.64f /* the camera behind him, in play */
static float g_lod_focus[3];
static uint32_t lod_pick(const struct WordCull *w, const openrac_gs_world *c, float *k, float *t) {
    const struct TieLod *l = &g_w.lods[w->lod - 1];
    const struct LodClass *k3 = &g_w.lod_classes[l->cls];
    const float d[3] = {l->centre[0] - g_lod_focus[0], l->centre[1] - g_lod_focus[1], l->centre[2] - g_lod_focus[2]};
    const float z = sqrtf(dot3(d, d)) + LOD_ORBIT;
    uint32_t ii = w->ii;
    (void)c;
    *k = 0.0f;
    if (z <= k3->near_to || g_lod_debug == 1) {
        ++g_lod_drawn[0];
        return ii;
    }
    if (z > k3->far_to) {
        ++g_lod_drawn[2];
        return l->ii[1];
    }
    if (z <= k3->mid_to) {
        *t = (z - k3->near_to) / (k3->mid_to - k3->near_to);
        *k = *t * k3->move[0];
        ++g_lod_drawn[0];
    } else {
        *t = (z - k3->mid_to) / (k3->far_to - k3->mid_to);
        *k = *t * k3->move[1];
        ii = l->ii[0];
        ++g_lod_drawn[1];
    }
    /* Less than a fifth of a dot on the screen: as good as not. */
    if (*k < 0.0005f * z || !g_shader_morph || g_lod_debug == 2)
        *k = 0.0f;
    else
        ++g_lod_drawn[3];
    return ii;
}

/* The colours the vertices of a tie that changes go towards, for its first or second level of detail: each
 * the mean of two others of its own (the PS2's VU1 tie program). Made when it starts to change and kept
 * while it does; its own colours where there is no room. */
static const uint8_t *blend_colours(struct TieLod *l, uint32_t ii) {
    const int level = ii != l->base;
    const uint32_t mesh = g_w.instances[ii].mesh, *pal = g_w.palettes_of + (uint32_t)(l - g_w.lods) * 64;
    const uint8_t *pairs;
    uint32_t n, k, *to;
    if (l->towards[level]) {
        g_w.piece_used[l->towards_piece[level]] = g_block_picture;
        return l->towards[level];
    }
    if (!g_w.blends || g_w.mesh_blends[mesh - g_w.lod_first_mesh] == ~0u)
        return g_w.inst_c[ii];
    n = mesh_vertices(mesh);
    if (!(to = (uint32_t *)piece_room(n * 4, 16)))
        return g_w.inst_c[ii];
    pairs = g_w.blends + g_w.mesh_blends[mesh - g_w.lod_first_mesh];
    for (k = 0; k < n; ++k) {
        const uint32_t a = pal[pairs[k * 2] & 63], b = pal[pairs[k * 2 + 1] & 63];
        to[k] = (a & b) + ((a ^ b) >> 1 & 0x7F7F7F7Fu);
    }
    l->towards[level] = (const uint8_t *)to;
    l->towards_piece[level] = (uint16_t)g_w.filling;
    return l->towards[level];
}

/* The first pass's instances in view, into word_seen: those with their mesh's colours, then those
 * with their own, then the ties on their way to another level of detail, so that the shader changes
 * twice (it changed back and forth, and each change sends the whole program to the chip). Returns how
 * many. */
static uint32_t words_seen(const openrac_gs_world *c, const float *side_r, float side_hx, float side_hy) {
    const uint32_t room = g_w.word_shrubs_from + 1;
    struct WordSeen *out = g_w.word_seen, *own = g_w.word_seen + room;
    uint32_t bit, n[2] = {0, 0}, moving = 0;
    ++g_lod_picture;
    {
        const float flat = sqrtf(c->forward[0] * c->forward[0] + c->forward[1] * c->forward[1]);
        const float by = flat > 0.1f ? LOD_ORBIT / flat : 0.0f;
        g_lod_focus[0] = c->eye[0] + c->forward[0] * by;
        g_lod_focus[1] = c->eye[1] + c->forward[1] * by;
        g_lod_focus[2] = c->eye[2];
    }
    for (bit = 0; bit <= WORD_BITS; ++bit) {
        const struct WordCull *w, *end;
        if (bit < WORD_BITS && !g_no_occl) {
            if ((bit & 7) == 0 && g_w.mask[bit >> 3] == 0) {
                bit += 7;
                continue;
            }
            if (!(g_w.mask[bit >> 3] & (1u << (bit & 7))))
                continue;
        }
        w = g_w.wcull + g_w.word_bits[bit];
        end = g_w.wcull + g_w.word_bits[bit + 1];
        for (; w < end; ++w) {
            const float d[3] = {w->centre[0] - c->eye[0], w->centre[1] - c->eye[1], w->centre[2] - c->eye[2]};
            const float z = dot3(d, c->forward);
            struct WordSeen *to;
            uint32_t ii = w->ii;
            float k = 0.0f, t = 0.0f;
            __builtin_prefetch(w + 3, 0, 0);
            if (z < -w->radius || z > 2000.0f + w->radius
                || fabsf(dot3(d, side_r)) - z * c->tan_x > w->radius * side_hx
                || fabsf(dot3(d, c->up)) - z * c->tan_y > w->radius * side_hy)
                continue;
            if (!g_no_reach && w->reach > 0.0f && dot3(d, d) > w->reach)
                continue;
            if (w->lod && (ii = lod_pick(w, c, &k, &t)) == ~0u)
                continue;
            if (w->lod)
                tie_colours(ii);
            to = k > 0.0f ? &own[room - 1 - moving++] : w->colours ? &own[n[1]++] : &out[n[0]++];
            to->ii = ii;
            to->k = k;
            to->t = t;
            to->to = k > 0.0f ? blend_colours(&g_w.lods[w->lod - 1], ii) : NULL;
            to->colours = w->colours;
            __builtin_prefetch(&g_w.instances[ii], 0, 0);
        }
    }
    memmove(out + n[0], own, n[1] * sizeof *own);
    memmove(out + n[0] + n[1], own + room - moving, moving * sizeof *own);
    return n[0] + n[1] + moving;
}

/* The shader of an instance drawn with its mesh's colours (0), its own (1), its own and moving (2), and
 * how far it has moved. */
static DWORD word_shader(int layout) {
    return layout == 2 ? g_shader_morph : layout ? g_shader_inst : g_shader_own;
}
static void word_moved(float k, float t) {
    const float k4[4] = {k, t, 1.0f - t, 0.0f};
    D3DDevice_SetVertexShaderConstant(3, k4, 1);
}

/* One instance drawn directly, its shader set. */
static void draw_word(uint32_t ii, int own_colours, uint32_t mesh_alpha, int phase) {
    const XlvInstance *in = &g_w.instances[ii];
    g_made_colours = g_w.inst_c[ii];
    shader_matrix(in->matrix, NULL);
    g_fade = mesh_alpha;
    if (needs_clip(in->centre, in->radius)) {
        /* Its dropped triangles are kept for the clipping after the pass. */
        const uint32_t from = g_drop_count;
        g_drop_full = 0;
        draw_mesh_guarded(&g_w.meshes[in->mesh], own_colours ? g_w.colour_stream_first[ii] : ~0u, in->matrix, 0);
        if (g_jobs_count == g_jobs_cap) {
            const uint32_t cap = g_jobs_cap ? g_jobs_cap * 2 : 512;
            ClipJob *grown = (ClipJob *)realloc(g_jobs, cap * sizeof *g_jobs);
            if (grown) {
                g_jobs = grown;
                g_jobs_cap = cap;
            }
        }
        if (g_jobs_count < g_jobs_cap) {
            ClipJob *job = &g_jobs[g_jobs_count++];
            job->ii = ii;
            job->first = from;
            job->count = g_drop_count - from;
            /* Not all recorded (memory), or the debugger's view that clips all of a
             * shrub: tested again, triangle by triangle. */
            job->again = g_drop_full || (g_debug_shrub_cpu && phase);
        }
    } else {
        draw_mesh(&g_w.meshes[in->mesh], own_colours ? g_w.colour_stream_first[ii] : ~0u, 0);
    }
    g_fade = 0x80;
}

static void draw_words(const openrac_gs_world *c, int pass, int shaders) {
    const uint32_t from = !g_w.wcull || pass == 0 ? 0 : pass == 1 ? g_w.word_shrubs_from : g_w.word_glass_from;
    const uint32_t to = !g_w.wcull || pass == 2 ? g_w.word_count : pass == 0 ? g_w.word_shrubs_from : g_w.word_glass_from;
    const int phase = pass == 1;
    int current_decl, run, ran = 0;
    uint32_t v;
    /* The view's sides, once a pass (sphere_in_view's work, per instance before). */
    const float side_r[3] = {-c->left[0], -c->left[1], -c->left[2]};
    const float side_hx = sqrtf(1.0f + c->tan_x * c->tan_x), side_hy = sqrtf(1.0f + c->tan_y * c->tan_y);
    const int seen = pass == 0 && g_w.wcull && g_w.word_bits;
    const uint32_t count = seen ? words_seen(c, side_r, side_hx, side_hy) : to - from;
    uint32_t nth;
    /* Those drawn directly (fading, or with no buffer), after the buffers of the pass: between two
     * buffers each had all the state and the programs sent again twice (over 100 programs a picture
     * where the camera has a dozen fading plants near it). */
    static struct { uint32_t ii; uint16_t alpha, colours; float k, t; const uint8_t *to; } later[1024];
    uint32_t nlater = 0;
    g_shrub_pass = phase;
    current_decl = -1;
    for (nth = 0; nth < count; ++nth) {
        /* (Of those seen, nothing is read a second time: their entries have left the cache by now.) */
        const struct WordCull *const cull = g_w.wcull && !seen ? &g_w.wcull[from + nth] : NULL;
        if (cull) {
            /* Read in order and mostly passed over: a few ahead, or each waits for the memory. */
            __builtin_prefetch(cull + 6);
        }
        if (seen && nth + 4 < count) {
            /* What block_run reads of the next few, or it waits for the memory five times an instance. */
            const XlvInstance *a = &g_w.instances[g_w.word_seen[nth + 4].ii], *b = &g_w.instances[g_w.word_seen[nth + 2].ii];
            __builtin_prefetch(a, 0, 0);
            __builtin_prefetch((const char *)a + 32, 0, 0);
            __builtin_prefetch((const char *)a + 64, 0, 0);
            __builtin_prefetch(&g_w.meshes[b->mesh], 0, 0);
            if (g_w.block_last) {
                const XlvInstance *d = &g_w.instances[g_w.word_seen[nth + 1].ii];
                const uint32_t last = g_w.block_last[block_key(d, (int)g_w.word_seen[nth + 1].colours)];
                __builtin_prefetch(&g_w.block_last[block_key(b, (int)g_w.word_seen[nth + 2].colours)], 0, 0);
                __builtin_prefetch(&g_w.sub_v[g_w.meshes[d->mesh].first_submesh], 0, 0);
                if (last != ~0u)
                    __builtin_prefetch(&g_w.blocks[last], 0, 0);
            }
        }
        uint32_t ii = seen ? g_w.word_seen[nth].ii : cull ? cull->ii : g_w.word_list[from + nth];
        float k = seen ? g_w.word_seen[nth].k : 0.0f, t = seen ? g_w.word_seen[nth].t : 0.0f;
        const uint8_t *to_colours = seen ? g_w.word_seen[nth].to : NULL;
        struct Block *block = NULL;
        const int has_colours = seen ? (int)g_w.word_seen[nth].colours : cull ? (int)cull->colours : g_w.colour_stream_first[ii] != ~0u;
        const XlvInstance *in;
        int own_colours, layout;
        uint32_t mesh_alpha = 0x80; /* the mesh's alpha (ShrubProc's fade), 0x80 whole */
        if (seen) {
            in = &g_w.instances[ii]; /* looked at already (words_seen); read only where it must be */
        } else if (g_w.wcull) {
            const struct WordCull *w = cull;
            float d[3], z, x, y;
            /* A shrub the game's shrub renderer decided on this frame (shrub_alpha): drawn
             * when it does and in view, as the PS2 does; the camera grid's words and the
             * draw distance are for the rest (boot99's grass and flowers coming and going
             * at the start where they disagreed with the game). */
            const int game_decides = phase && g_shrub_alpha && g_w.shrub_of && g_w.shrub_of[ii] != ~0u;
            if (!game_decides && !g_no_occl && g_w.occl && g_w.occl[ii] != PVS_ALWAYS && !pvs_visible(g_w.occl[ii])) {
                continue;
            }
            if (phase && shrub_hidden(ii)) {
                ++g_shrubs_hidden;
                continue;
            }
            d[0] = w->centre[0] - c->eye[0];
            d[1] = w->centre[1] - c->eye[1];
            d[2] = w->centre[2] - c->eye[2];
            z = dot3(d, c->forward);
            x = dot3(d, side_r);
            y = dot3(d, c->up);
            if (z < -w->radius || z > 2000.0f + w->radius
                || fabsf(x) - z * c->tan_x > w->radius * side_hx || fabsf(y) - z * c->tan_y > w->radius * side_hy) {
                continue;
            }
            if (!game_decides && !g_no_reach && w->reach > 0.0f && dot3(d, d) > w->reach) {
                continue;
            }
            if (w->lod) {
                if ((ii = lod_pick(w, c, &k, &t)) == ~0u)
                    continue;
                tie_colours(ii);
                if (k > 0.0f)
                    to_colours = blend_colours(&g_w.lods[w->lod - 1], ii);
            }
            in = &g_w.instances[ii];
            /* ShrubProc's fades (game/rac1/shrub_proc.cpp's judge and fade), from this
             * view's depth: past its draw distance a shrub is gone; its mesh fades out over
             * the last 8 units (16 alpha a unit); a class with a billboard draws its mesh
             * whole nearer than F, crosses over to the billboard from F to F + 8, then
             * draws the billboard alone, fading at half the rate towards the draw
             * distance. Across the guard band the mesh is drawn whole. boot99-102 drew
             * every mesh whole and no billboards. */
            if (game_decides && g_shrub_static) {
                const openrac_gs_shrub_static *ss = &g_shrub_static[g_w.shrub_of[ii]];
                const float dd = ss->draw_distance;
                if (z > dd) {
                    ++g_shrub_fades[0];
                    continue;
                }
                if (!leaves_guard(w->centre, w->radius)) {
                    const float far_fade = (dd - z) * 16.0f;
                    float mesh = far_fade, bb = -1.0f;
                    const uint32_t bbm = (uint32_t)in->pad[0] | ((uint32_t)in->pad[1] << 8) | ((uint32_t)in->pad[2] << 16);
                    const int sprite = bbm != 0 && bbm - 1 < g_w.h.meshes.count;
                    /* A level file with no sprite for it (before version 5): the mesh's
                     * own fade, as a class with no billboard. */
                    if (ss->billboard && !sprite)
                        ++g_shrub_fades[4];
                    if (ss->billboard && sprite) {
                        const float f = (float)ss->fade, zz = z > 0.0f ? z : 0.0f;
                        bb = 128.0f;
                        if (ss->fade != 0) {
                            if (zz < f) {
                                mesh = 128.0f;
                                bb = -1.0f;
                            } else {
                                mesh = 128.0f - (zz - f) * 16.0f;
                                bb = (zz - f) * 16.0f;
                            }
                        }
                        if (bb >= 128.0f) {
                            mesh = 0.0f;
                            bb = far_fade * 0.5f;
                        }
                    }
                    mesh_alpha = mesh >= 128.0f ? 0x80u : mesh <= 0.0f ? 0u : (uint32_t)mesh;
                    if (bb >= 1.0f) {
                        {
                            if (g_bb_count == g_bb_cap) {
                                const uint32_t cap = g_bb_cap ? g_bb_cap * 2 : 256;
                                struct Billboard *grown = (struct Billboard *)realloc(g_bb, cap * sizeof *g_bb);
                                if (grown) {
                                    g_bb = grown;
                                    g_bb_cap = cap;
                                }
                            }
                            if (g_bb_count < g_bb_cap) {
                                /* billboard_matrix: turned about Z towards the eye (the
                                 * direction normalised in 3D, its x and y kept). */
                                struct Billboard *b = &g_bb[g_bb_count++];
                                const float rx = ss->x - c->eye[0], ry = ss->y - c->eye[1], rz = ss->z - c->eye[2];
                                const float l2 = rx * rx + ry * ry + rz * rz;
                                const float q = l2 > 1e-12f ? 1.0f / sqrtf(l2) : 0.0f;
                                const float dx = rx * q, dy = ry * q;
                                b->m[0] = dx; b->m[1] = dy; b->m[2] = 0.0f; b->m[3] = 0.0f;
                                b->m[4] = ss->width * dy; b->m[5] = -ss->width * dx; b->m[6] = 0.0f; b->m[7] = 0.0f;
                                b->m[8] = 0.0f; b->m[9] = 0.0f; b->m[10] = ss->height; b->m[11] = 0.0f;
                                b->m[12] = ss->x; b->m[13] = ss->y; b->m[14] = ss->z + ss->offset; b->m[15] = 1.0f;
                                b->mesh = bbm - 1;
                                b->colour = shrub_mean(ii);
                                b->alpha = bb >= 128.0f ? 0x80u : (uint32_t)bb;
                                ++g_shrub_fades[3];
                            }
                        }
                    }
                    if (mesh_alpha == 0)
                        continue;
                }
                ++g_shrub_fades[mesh_alpha < 0x80 ? 1 : 2];
            }
        } else {
            in = &g_w.instances[ii];
            if ((in->kind == 2) != phase)
                continue;
            if (g_w.occl && g_w.occl[ii] != PVS_ALWAYS && !pvs_visible(g_w.occl[ii])) {
                continue;
            }
            if (shrub_hidden(ii)) {
                ++g_shrubs_hidden;
                continue;
            }
            if (!sphere_in_view(c, in->centre, in->radius)) {
                continue;
            }
            if (in->draw_distance > 0.0f) {
                const float d[3] = {in->centre[0] - c->eye[0], in->centre[1] - c->eye[1], in->centre[2] - c->eye[2]};
                if (dot3(d, d) > (in->draw_distance + in->radius) * (in->draw_distance + in->radius)) {
                    continue;
                }
            }
        }
        own_colours = has_colours && g_decl_colours != 0;
        layout = own_colours && k > 0.0f ? 2 : own_colours;
        /* By its model's block, drawn whole as it is. */
        run = g_w.block_last && !g_glass_solid && g_debug == 0 && !g_debug_shrub_cpu && mesh_alpha == 0x80 && own_colours == has_colours
              && (block = block_take(block_key(in, has_colours))) != NULL;
        if (!run && g_debug == 0)
            ++g_run_miss[g_w.block_last && mesh_alpha != 0x80 ? 1 : 0];
        if (!run && pass < 2 && nlater < sizeof later / sizeof later[0]) {
            later[nlater].ii = ii;
            later[nlater].alpha = (uint16_t)mesh_alpha;
            later[nlater].k = k;
            later[nlater].t = t;
            later[nlater].to = to_colours;
            later[nlater++].colours = (uint16_t)layout;
            continue;
        }
        if (!run && ran) {
            /* What the buffers left the device holding, set again directly. */
            record_start();
            forget_state();
            /* The shader and layout sent again: Direct3D believes they are what the last
             * recording made at load, not what the buffers just left. */
            D3DDevice_SetVertexShader(own_colours ? g_shader_own : g_shader_inst);
            current_decl = -1;
            ran = 0;
        }
        if (layout != current_decl) {
            D3DDevice_SetVertexShader(word_shader(layout));
            current_decl = layout;
        }
        if (layout == 2 && !run)
            word_moved(k, t);
        if (run) {
            if (g_shared_lost) {
                D3DDevice_SetVertexShaderConstant(4, g_shared_k, 7);
                g_shared_lost = 0;
            }
            fade_unset();
            block_run(block, in, ii, has_colours, layout == 2 ? k : 0.0f, t, to_colours);
            ran = 1;
            ++g_words_run;
            ++g_words_drawn;
            continue;
        }
        g_morphing = layout == 2;
        g_morph_colours = to_colours;
        draw_word(ii, own_colours, mesh_alpha, phase);
        g_morphing = 0;
        ++g_words_drawn;
    }
    if (nlater) {
        int colours;
        if (ran) {
            record_start();
            forget_state();
            D3DDevice_SetVertexShader(g_shader_own);
            ran = 0;
        }
        for (colours = 0; colours < 3; ++colours) {
            int set = 0;
            for (nth = 0; nth < nlater; ++nth) {
                if (later[nth].colours != colours)
                    continue;
                if (!set)
                    D3DDevice_SetVertexShader(word_shader(colours));
                set = 1;
                if (colours == 2)
                    word_moved(later[nth].k, later[nth].t);
                g_morphing = colours == 2;
                g_morph_colours = later[nth].to;
                draw_word(later[nth].ii, colours != 0, later[nth].alpha, phase);
                g_morphing = 0;
                ++g_words_drawn;
            }
        }
    }
    if (ran) {
        record_start();
        forget_state();
        D3DDevice_SetVertexShader(g_shader_own);
        D3DDevice_SetVertexShader(g_shader_inst);
        ran = 0;
    }
    current_decl = -1;

    if (phase && shaders)
        billboards_draw();

    /* The triangles the shader dropped, clipped: of the instances drawn above that reach
     * past the guard frustum, as draw_mesh_guarded found them. */
    clip_shader();
    for (v = 0; v < g_jobs_count; ++v) {
        const ClipJob *job = &g_jobs[v];
        const XlvInstance *in = &g_w.instances[job->ii];
        const DWORD *own = (const DWORD *)g_w.inst_c[in - g_w.instances];
        if (job->again)
            clip_mesh(in->matrix, NULL, in->mesh, own, 0, 0);
        else if (job->count)
            clip_recorded(in->matrix, in->mesh, own, job->first, job->count);
    }
    g_jobs_count = 0;
    g_drop_count = 0;
    g_shrub_pass = 0;
}

/* ---- Point lights on the level ----
 *
 * A blast's flash on the ground and the walls round it (LIGHTING.md, 1, 2 and 5). The PS2 works the colours
 * of what a light reaches out again every tick; here those are in the models' blocks, so the lit pieces are
 * drawn once more, added, the chip working the light out for each vertex from its normal (level_NN.lod has
 * them from version 2 on): the ground light by light, each vertex by its own place, a tie by one light made
 * of all that reach its centre. (Up to boot148 the processor did it, a few pieces a picture and with one
 * brightness for a whole piece: in a fight the ground's light ended in straight lines.) */
#define LIT_SLOTS 8
#define LIT_WANT 160
#define LIT_NEAR 8.0f      /* looked for this much further than it reaches, until it has moved most of that */
#define LIT_VERTICES 30000 /* drawn in one picture, all the lights together, and */
#define LIT_DRAWS 320      /* in as many draws */
static struct LitSlot {
    float at[4]; /* where the light was when its instances were looked for, and its reach; 0: none */
    uint32_t wanted;
    struct { uint32_t ii; float far2; } want[LIT_WANT]; /* the nearest first */
} *g_lit_slots;
static uint16_t *g_lit_seen; /* per instance: the picture a tie was last lit in */
static uint16_t g_lit_picture;
volatile int g_no_lit; /* from a debugger */
static uint32_t g_lit_drawn; /* vertices, since the last report */

static void lit_forget(void) {
    uint32_t i;
    for (i = 0; g_lit_slots && i < LIT_SLOTS; ++i)
        g_lit_slots[i].at[3] = 0.0f;
    free(g_lit_seen);
    g_lit_seen = NULL;
}

/* Which of the level's terrain and ties the light `l` reaches or nearly does. (Its shrubs, the last the PS2
 * lights, are left as they are.) */
static void lit_find(struct LitSlot *o, const float *l) {
    const float reach = l[7] + LIT_NEAR;
    uint32_t i, k;
    memcpy(o->at, l + 4, 16);
    o->wanted = 0;
    for (i = 0; i < g_w.ground_ties; ++i) {
        const float *b = g_w.bounds + i * 4;
        const float d[3] = {b[0] - l[4], b[1] - l[5], b[2] - l[6]};
        const float d2 = dot3(d, d), far1 = reach + (i < g_w.ground ? b[3] : 0.0f);
        __builtin_prefetch(b + 32, 0, 0);
        if (d2 >= far1 * far1 || (o->wanted == LIT_WANT && o->want[LIT_WANT - 1].far2 <= d2))
            continue;
        /* A level has some of its ties twice or three times in one place (a rock of Umbris's): one drawn
         * over another is the same picture, but their light would add up. */
        for (k = 0; k < o->wanted; ++k)
            if (o->want[k].far2 == d2 && g_w.instances[o->want[k].ii].mesh == g_w.instances[i].mesh
                && memcmp(g_w.instances[o->want[k].ii].centre, g_w.instances[i].centre, 12) == 0)
                break;
        if (k < o->wanted)
            continue;
        k = o->wanted < LIT_WANT ? o->wanted++ : LIT_WANT - 1;
        for (; k > 0 && o->want[k - 1].far2 > d2; --k)
            o->want[k] = o->want[k - 1];
        o->want[k].ii = i;
        o->want[k].far2 = d2;
    }
}

/* A light that has some light. */
static int lit_on(const float *l) {
    return l[7] > 0.0f && l[7] < 1000.0f && (l[0] > 0.02f || l[1] > 0.02f || l[2] > 0.02f);
}

static uint32_t g_lit_left, g_lit_draws_left;
static DWORD g_lit_vs;

/* Instance `ii` drawn once more with the light in the constants. */
static void lit_draw(uint32_t ii, DWORD shader, int moves) {
    const XlvInstance *in = &g_w.instances[ii];
    const XlvMesh *mesh = &g_w.meshes[in->mesh];
    const uint32_t colours = g_w.colour_stream_first[ii];
    const int tie = colours == LOD_COLOURS;
    const uint8_t *made = tie ? tie_colours(ii) : NULL, *normals = tie ? tie_normals(in->mesh) : NULL;
    uint32_t s, at = 0;
    if (tie && !normals)
        return;
    if (g_lit_vs != shader) {
        D3DDevice_SetVertexShader(shader);
        g_lit_vs = shader;
    }
    shader_matrix(in->matrix, NULL);
    for (s = 0; s < mesh->submeshes && g_lit_draws_left; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        const XlvSubmesh *sub = &g_w.submeshes[si];
        at += sub->vertices;
        if (sub->indices == 0 || sub->alpha == 2 || (!tie && !g_w.sub_normals[si].Data))
            continue;
        if (moves)
            D3DDevice_SetStreamSource(2, &g_w.sub_morph[si], 4);
        D3DDevice_SetStreamSource(3, tie ? short_stream(normals, at - sub->vertices, sub->vertices) : &g_w.sub_normals[si], 4);
        draw_submesh(sub, &g_w.sub_streams[si], tie ? short_stream(made, at - sub->vertices, sub->vertices)
                     : colours != ~0u ? &g_w.colour_streams[colours + s] : NULL, 0);
        --g_lit_draws_left;
        g_lit_left = g_lit_left > sub->vertices ? g_lit_left - sub->vertices : 0;
        g_lit_drawn += sub->vertices;
    }
}

/* All the lights that reach a tie's centre as one: where it comes from (towards it, 1 long) and its colour. */
static int lit_merged(const openrac_gs_world *c, const float *centre, float *from, float *colour) {
    uint32_t i, k, n = 0;
    for (k = 0; k < 3; ++k)
        from[k] = colour[k] = 0.0f;
    for (i = 0; i < LIT_SLOTS; ++i) {
        const float *l = c->points[i];
        const float d[3] = {l[4] - centre[0], l[5] - centre[1], l[6] - centre[2]};
        const float d2 = dot3(d, d);
        float away, part;
        if (!lit_on(l) || d2 >= l[7] * l[7] || d2 <= 0.0f)
            continue;
        away = sqrtf(d2);
        part = 1.0f - away / l[7];
        for (k = 0; k < 3; ++k) {
            from[k] += d[k] / away;
            colour[k] += l[k] * part;
        }
        ++n;
    }
    if (n > 1) {
        const float len = sqrtf(dot3(from, from));
        for (k = 0; k < 3 && len > 0.0f; ++k)
            from[k] /= len;
    }
    return n != 0 && (colour[0] > 0.02f || colour[1] > 0.02f || colour[2] > 0.02f);
}

/* The level's pieces the point lights reach, once more, added. After the static level. */
static void world_lights(const openrac_gs_world *c) {
    uint32_t i, k, v, finds = 2;
    int begun = 0;
    if (!c->have_lights || g_no_lit || !g_shader_lit[0] || !g_w.sub_normals || !g_w.bounds || !g_w.instances)
        return;
    for (i = 0; i < LIT_SLOTS; ++i) {
        const float *l = c->points[i];
        struct LitSlot *o;
        float d[3], k4[4], limit[4];
        if (!lit_on(l))
            continue;
        if (!g_lit_slots)
            g_lit_slots = (struct LitSlot *)calloc(LIT_SLOTS, sizeof *g_lit_slots);
        if (!g_lit_seen)
            g_lit_seen = (uint16_t *)calloc(g_w.h.instances.count + 1, 2);
        if (!g_lit_slots || !g_lit_seen)
            return;
        o = &g_lit_slots[i];
        for (k = 0; k < 3; ++k)
            d[k] = l[4 + k] - o->at[k];
        if (o->at[3] != l[7] || dot3(d, d) > (LIT_NEAR - 2.0f) * (LIT_NEAR - 2.0f)) {
            if (!finds)
                continue; /* its turn comes in the next */
            --finds;
            lit_find(o, l);
        }
        if (!begun) {
            begun = 1;
            if (++g_lit_picture == 0) {
                memset(g_lit_seen, 0, g_w.h.instances.count * 2);
                g_lit_picture = 1;
            }
            forget_state();
            g_lit_pass = 1;
            g_lit_vs = 0;
            g_lit_left = LIT_VERTICES;
            g_lit_draws_left = LIT_DRAWS;
            g_fade = 0x80;
            D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
            D3DDevice_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            D3DDevice_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
            D3DDevice_SetRenderState(D3DRS_FOGCOLOR, 0); /* what the fog leaves of it, not the fog once more */
        }
        for (v = 0; v < o->wanted && g_lit_left && g_lit_draws_left; ++v) {
            const uint32_t ii = o->want[v].ii;
            const float *b = g_w.bounds + ii * 4;
            const int ground = ii < g_w.ground;
            if (!sphere_in_view(c, b, b[3]) || (!g_no_occl && g_w.occl && g_w.occl[ii] != PVS_ALWAYS && !pvs_visible(g_w.occl[ii])))
                continue;
            if (ground) {
                for (k = 0; k < 3; ++k)
                    d[k] = b[k] - l[4 + k];
                if (dot3(d, d) >= (l[7] + b[3]) * (l[7] + b[3]))
                    continue;
                limit[0] = 1.0f; limit[1] = 0.0f; limit[2] = 1.0f; limit[3] = 1.0f / l[7];
                D3DDevice_SetVertexShaderConstant(11, limit, 1);
                k4[0] = l[4]; k4[1] = l[5]; k4[2] = l[6]; k4[3] = 1.0f;
                D3DDevice_SetVertexShaderConstant(12, k4, 1);
                for (k = 0; k < 3; ++k)
                    k4[k] = l[k] * 0.5f; /* the picture's stage doubles: 0x80 is whole there */
                D3DDevice_SetVertexShaderConstant(13, k4, 1);
                lit_draw(ii, g_shader_lit[0], 0);
            } else {
                const XlvInstance *in = &g_w.instances[ii];
                const uint32_t lod = in->pad[0] | (uint32_t)in->pad[1] << 8 | (uint32_t)in->pad[2] << 16;
                struct WordCull w;
                float from[3], colour[3], part = 0.0f, t = 0.0f;
                uint32_t at;
                if (!lod || !g_w.lods || g_lit_seen[ii] == g_lit_picture)
                    continue;
                g_lit_seen[ii] = g_lit_picture;
                if (!lit_merged(c, g_w.lods[lod - 1].centre, from, colour))
                    continue;
                /* As the level has it now: which level of detail, and how far its vertices have moved. */
                w.ii = ii;
                w.lod = lod;
                at = lod_pick(&w, c, &part, &t);
                if (at == ~0u)
                    continue;
                /* Into its own space, by its matrix's columns made 1 long. */
                for (k = 0; k < 3; ++k) {
                    const float *m = in->matrix + k * 4;
                    const float len = sqrtf(dot3(m, m));
                    k4[k] = len > 0.0f ? dot3(m, from) / len : 0.0f;
                }
                k4[3] = 1.0f;
                limit[0] = 243.0f / 255.0f; limit[1] = 0.0f; limit[2] = 1.0f; limit[3] = 0.0f;
                D3DDevice_SetVertexShaderConstant(11, limit, 1);
                D3DDevice_SetVertexShaderConstant(12, k4, 1);
                for (k = 0; k < 3; ++k)
                    k4[k] = colour[k] * 0.5f;
                D3DDevice_SetVertexShaderConstant(13, k4, 1);
                if (part > 0.0f)
                    word_moved(part, t);
                lit_draw(at, part > 0.0f ? g_shader_lit[2] : g_shader_lit[1], part > 0.0f);
            }
        }
    }
    if (begun) {
        g_lit_pass = 0;
        forget_state();
        D3DDevice_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        D3DDevice_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        D3DDevice_SetRenderState(D3DRS_FOGCOLOR, c->fog_colour | 0xFF000000u);
    }
}

/* A moby's class in moby_classes: the simpler one where the PS2 draws that; their count for none. */
static uint32_t class_of(const openrac_gs_moby *m) {
    uint32_t k;
    for (k = 0; k < g_w.h.moby_classes.count; ++k)
        if ((int32_t)g_w.moby_classes[k].class_id == m->class_id)
            return m->simpler && g_simpler_on && g_w.simpler && g_w.simpler[k] != ~0u ? g_w.simpler[k] : k;
    return k;
}

/* The mobys that are effects (openrac_gs_moby.effect), in the game's order, over the solid world and the
 * water: a blast's balls of smoke and fire. How many. */
static uint32_t effect_mobys(const openrac_gs_world *c) {
    uint32_t v, k, drawn = 0;
    for (v = 0; v < c->moby_count && v < OPENRAC_GS_MOBYS; ++v) {
        const openrac_gs_moby *m = &c->mobys[v];
        const XlvMesh *mesh;
        float scale, reach;
        if (!m->effect || m->fade == 0)
            continue;
        k = class_of(m);
        if (k == g_w.h.moby_classes.count || g_w.moby_classes[k].mesh >= g_w.h.meshes.count)
            continue;
        mesh = &g_w.meshes[g_w.moby_classes[k].mesh];
        scale = sqrtf(m->matrix[0] * m->matrix[0] + m->matrix[1] * m->matrix[1] + m->matrix[2] * m->matrix[2]);
        reach = scale * (mesh->radius + sqrtf(dot3(mesh->centre, mesh->centre)));
        if (!sphere_in_view(c, &m->matrix[12], reach * 1.1f + 0.1f))
            continue;
        if (!drawn) {
            forget_state();
            D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
            D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, D3DDCC_CULLPRIMITIVE);
            D3DDevice_SetRenderState(D3DRS_FOGENABLE, g_fog_on);
            D3DDevice_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        }
        ++drawn;
        D3DDevice_SetRenderState(D3DRS_DESTBLEND, m->effect == 2 ? D3DBLEND_ONE : D3DBLEND_INVSRCALPHA);
        g_effect = 1;
        g_fade = m->fade < 0x80 ? m->fade : 0x80;
        moby_light(c, &m->light, m->matrix);
        moby_light_set();
        D3DDevice_SetVertexShader(g_shader_moby);
        moby_vs_lost();
        shader_matrix(m->matrix, NULL);
        if (c->palette_joints[v] && g_w.class_vertices && g_w.class_vertices[k]) {
            int done;
            g_posed_guard = needs_clip(&m->matrix[12], reach * 1.3f);
            done = draw_posed(k, (const float(*)[12])c->joints[c->palette_first[v]], c->palette_joints[v], m->matrix);
            g_posed_guard = 0;
            if (done)
                continue;
            D3DDevice_SetVertexShader(g_shader_moby);
            shader_matrix(m->matrix, NULL);
        }
        if (needs_clip(&m->matrix[12], reach) && mesh->submeshes && g_w.sub_cpos[mesh->first_submesh]) {
            const uint32_t from = g_drop_count;
            draw_mesh_guarded(mesh, ~0u, m->matrix, 0);
            g_drop_count = from;
            clip_shader();
            g_clip_lit = 1;
            clip_mesh(m->matrix, NULL, g_w.moby_classes[k].mesh, NULL, 0, 0);
            g_clip_lit = 0;
        } else {
            D3DDevice_FlushVertexCache();
            draw_mesh(mesh, ~0u, 0);
        }
    }
    if (drawn) {
        g_effect = 0;
        g_fade = 0x80;
        fade_state();
        D3DDevice_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        forget_state();
    }
    return drawn;
}

/* ---- The chip's time, by the picture's parts ----
 *
 * The chip writes its clock and the pixels that passed the depth test where a visibility test ends:
 * one ends at each mark, so the time between two is the time of what was drawn between them. In one
 * picture of eight (each end also sends the chip what waits), read when it has long been drawn; every
 * 10 s in the log. What the processor's own profile cannot tell: which part the chip is slow at. */
#define CHIP_MARKS 16
#define CHIP_KEPT 4
#define CHIP_FIRST 0x300 /* (the tests' numbers, of the library's 4096) */
static const char *const g_chip_part[CHIP_MARKS] = {"start", "level", "sky", "shrubs", "lights", "shadows", "mobys", "clipped and shine",
                                                    "glass, solid", "strips", "glass", "effects", "particles", "2D", "then until the next picture"};
static struct { uint16_t marked; uint8_t waiting; } g_chip_kept[CHIP_KEPT];
static uint32_t g_chip_at, g_chip_on, g_chip_pictures;
static uint64_t g_chip_ns[CHIP_MARKS], g_chip_pixels[CHIP_MARKS];

static unsigned long g_queue_pictures;
static void chip_read(uint32_t k) {
    uint64_t last = 0;
    int m;
    if (!g_chip_kept[k].waiting)
        return;
    g_chip_kept[k].waiting = 0;
    for (m = 0; m < CHIP_MARKS; ++m) {
        UINT pixels = 0;
        ULONGLONG at = 0;
        if (!(g_chip_kept[k].marked & 1u << m))
            continue;
        if (D3DDevice_GetVisibilityTestResult(CHIP_FIRST + k * CHIP_MARKS + (uint32_t)m, &pixels, &at) != S_OK)
            return;
        if (last && at >= last && at - last < 200000000u) {
            g_chip_ns[m] += at - last;
            g_chip_pixels[m] += pixels;
        }
        last = at;
    }
    ++g_chip_pictures;
}

/* The part `m` is drawn (0: the picture starts). */
void openrac_xbox_chip_mark(int m) {
    static uint32_t pictures;
    openrac_xbox_queue_mark(m);
    if (m == 0) {
        ++g_queue_pictures;
        /* (What the chip did not do between the timed picture and this: nothing, or wait for a buffer.) */
        if (g_chip_on && D3DDevice_EndVisibilityTest(CHIP_FIRST + g_chip_at * CHIP_MARKS + 14) == S_OK)
            g_chip_kept[g_chip_at].marked |= 1u << 14;
        g_chip_on = (++pictures & 7) == 0;
        if (g_chip_on) {
            g_chip_at = (g_chip_at + 1) % CHIP_KEPT;
            chip_read(g_chip_at); /* of 32 pictures ago */
            g_chip_kept[g_chip_at].marked = 0;
            g_chip_kept[g_chip_at].waiting = 1;
        }
    }
    if (!g_chip_on)
        return;
    if (D3DDevice_EndVisibilityTest(CHIP_FIRST + g_chip_at * CHIP_MARKS + (uint32_t)m) == S_OK)
        g_chip_kept[g_chip_at].marked |= (uint16_t)(1u << m);
    D3DDevice_BeginVisibilityTest();
}

static void chip_report(void) {
    char line[700];
    int at, m;
    uint64_t whole = 0;
    if (!g_chip_pictures)
        return;
    for (m = 0; m < 14; ++m)
        whole += g_chip_ns[m];
    at = _snprintf(line, sizeof line, "chip: %lu us a picture (thousand pixels):", (unsigned long)(whole / g_chip_pictures / 1000));
    for (m = 1; m < CHIP_MARKS && g_chip_part[m] && at > 0 && at < (int)sizeof line - 60; ++m)
        at += _snprintf(line + at, sizeof line - (size_t)at, "%s %s %lu (%lu)", m > 1 ? "," : "", g_chip_part[m],
                        (unsigned long)(g_chip_ns[m] / g_chip_pictures / 1000),
                        (unsigned long)(g_chip_pixels[m] / g_chip_pictures / 1000));
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
    _snprintf(line, sizeof line, "chip: %lu pictures timed; its queue found empty %lu times of %lu; waited for room in it %ld times (%ld ms), "
              "for the last picture but one %ld (%ld ms), else %ld (%ld ms)",
              (unsigned long)g_chip_pictures, openrac_xbox_queue_dry, openrac_xbox_queue_marks, openrac_xbox_waits[0], openrac_xbox_wait_ms[0],
              openrac_xbox_waits[1], openrac_xbox_wait_ms[1], openrac_xbox_waits[2], openrac_xbox_wait_ms[2]);
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
    /* Each part's with the mark at its end; what comes between two pictures with the next one's start. */
    _snprintf(line, sizeof line, "chip: triangle lists a second: %lu from the copies it reads itself, %lu through the queue; %lu copies, %lu KB",
              (unsigned long)g_lists_run[0] / 10, (unsigned long)g_lists_run[1] / 10, (unsigned long)g_list_count,
              (unsigned long)g_list_chunks * (LIST_CHUNK / 1024));
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
    g_lists_run[0] = g_lists_run[1] = 0;
    at = _snprintf(line, sizeof line, "chip: KB of its queue a picture:");
    for (m = 0; g_queue_pictures && m < 14 && at > 0 && at < (int)sizeof line - 40; ++m)
        at += _snprintf(line + at, sizeof line - (size_t)at, "%s %s %lu", m ? "," : "", m ? g_chip_part[m] : "the picture's end",
                        openrac_xbox_queue_bytes[m] / g_queue_pictures / 1024);
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
    openrac_xbox_queue_dry = openrac_xbox_queue_marks = g_queue_pictures = 0;
    memset(openrac_xbox_queue_bytes, 0, sizeof openrac_xbox_queue_bytes);
    memset((void *)openrac_xbox_waits, 0, sizeof openrac_xbox_waits);
    memset((void *)openrac_xbox_wait_ms, 0, sizeof openrac_xbox_wait_ms);
    memset(g_chip_ns, 0, sizeof g_chip_ns);
    memset(g_chip_pixels, 0, sizeof g_chip_pixels);
    g_chip_pictures = 0;
}

/* ---- The wind ----
 * The level's swaying trees and shrubs (xbox_gs.h openrac_gs_sway) lean as TieProc and ShrubProc lean them
 * (assets/geometry/shrub.cpp wind_sway): every column of the instance's matrix is sheared by its height,
 * in the drawing's own copy, a tie's simpler meshes' with it. Only those within 77 units sway. */
#define SWAY_REACH 6000.0f /* squared */
#define SWAY_AWAY 77.5f    /* not */
#define SWAY_STEP 6.0f
#define SWAY_TALL 20.0f
#define SWAY_CLOSE 25.0f
typedef struct Sway {
    float at[3];     /* where it stands (here too, so that the many out of reach cost no look at theirs) */
    uint32_t ii[3];  /* the instance and its level-of-detail copies, ~0 for none */
    uint32_t phase;
    uint8_t whole, leans;
    float keep[6];   /* the matrix's x and y as the level file has them */
} Sway;
static Sway *g_sway;
static uint32_t g_sway_count, g_sway_level = ~0u;
static const openrac_gs_sway *g_sway_from;
static float g_sway_sine[256];
static uint16_t *g_sway_near, *g_sway_seen; /* those within reach of g_sway_eye; of them, this picture's */
static uint32_t g_sway_turn;
static uint32_t g_sway_near_count;
static int g_sway_near_known;
static float g_sway_eye[3];

static void lean(Sway *s, float x, float y) {
    int k, c;
    for (k = 0; k < 3; ++k) {
        float *m;
        if (s->ii[k] == ~0u)
            continue;
        m = g_w.instances[s->ii[k]].matrix;
        for (c = 0; c < 3; ++c) {
            m[c * 4] = s->keep[c * 2] + x * m[c * 4 + 2];
            m[c * 4 + 1] = s->keep[c * 2 + 1] + y * m[c * 4 + 2];
        }
    }
    s->leans = x != 0.0f || y != 0.0f;
}

static void sway_begin(const openrac_gs_world *c) {
    uint32_t i, k, n[2] = {0, 0}, *of[2];
    g_sway_from = c->sway;
    g_sway_level = (uint32_t)c->level;
    g_sway_count = g_sway_near_count = 0;
    g_sway_near_known = 0;
    free(g_sway);
    free(g_sway_near);
    g_sway = NULL;
    g_sway_near = NULL;
    if (!c->sway || c->sway_count == 0)
        return;
    for (i = 0; i < 256; ++i)
        g_sway_sine[i] = (float)(int)(-127.0 * sin(6.283185307179586 * i / 256.0)) / 128.0f;
    /* The nth tie and the nth shrub, in the game's order, which the level file keeps. */
    of[0] = (uint32_t *)malloc((g_w.h.instances.count + 1) * 8);
    g_sway = (Sway *)malloc(c->sway_count * sizeof *g_sway);
    g_sway_near = (uint16_t *)malloc(c->sway_count * 2 * sizeof *g_sway_near);
    g_sway_seen = g_sway_near ? g_sway_near + c->sway_count : NULL;
    if (!of[0] || !g_sway) {
        free(of[0]);
        return;
    }
    of[1] = of[0] + g_w.h.instances.count + 1;
    for (i = 0; i < g_w.h.instances.count; ++i)
        if (g_w.instances[i].kind == 1 || g_w.instances[i].kind == 2) {
            const int shrub = g_w.instances[i].kind == 2;
            of[shrub][n[shrub]++] = i;
        }
    for (i = 0; i < c->sway_count; ++i) {
        const openrac_gs_sway *from = &c->sway[i];
        Sway *s = &g_sway[g_sway_count];
        const XlvInstance *in;
        uint32_t tie;
        if (from->index >= n[!from->tie])
            continue;
        s->ii[0] = of[!from->tie][from->index];
        s->ii[1] = s->ii[2] = ~0u;
        in = &g_w.instances[s->ii[0]];
        tie = in->pad[0] | (uint32_t)in->pad[1] << 8 | (uint32_t)in->pad[2] << 16;
        if (from->tie && in->first_colour == LOD_COLOURS && tie != 0)
            for (k = 0; k < 2; ++k)
                if (g_w.lods[tie - 1].ii[k] != s->ii[0] && g_w.lods[tie - 1].ii[k] != s->ii[1])
                    s->ii[1 + k] = g_w.lods[tie - 1].ii[k];
        for (k = 0; k < 3; ++k) {
            s->at[k] = in->matrix[12 + k];
            s->keep[k * 2] = in->matrix[k * 4];
            s->keep[k * 2 + 1] = in->matrix[k * 4 + 1];
        }
        s->phase = from->phase;
        s->whole = from->mode >= 2;
        s->leans = 0;
        ++g_sway_count;
    }
    free(of[0]);
    log_line("world: the wind moves %d of the level's %d trees and %d shrubs", (int)g_sway_count, (int)n[0], (int)n[1]);
}

static void sway(const openrac_gs_world *c) {
    const uint32_t tick = c->wind;
    uint32_t i, seen = 0;
    if (g_sway_level != (uint32_t)c->level || g_sway_from != c->sway) {
        /* The same level's again: as the file has them first. */
        if (g_sway_level == (uint32_t)c->level)
            for (i = 0; i < g_sway_count; ++i)
                lean(&g_sway[i], 0.0f, 0.0f);
        sway_begin(c);
    }
    /* Those within reach of the camera, looked for again once it has moved on a little: to go through all
     * 2200 of Batalia's for each picture was a twentieth of the drawing thread's time (boot153). */
    {
        const float m[3] = {c->eye[0] - g_sway_eye[0], c->eye[1] - g_sway_eye[1], c->eye[2] - g_sway_eye[2]};
        if (!g_sway_near_known || dot3(m, m) > SWAY_STEP * SWAY_STEP) {
            g_sway_near_count = 0;
            for (i = 0; g_sway_near && i < g_sway_count; ++i) {
                Sway *s = &g_sway[i];
                const float d[3] = {s->at[0] - c->eye[0], s->at[1] - c->eye[1], s->at[2] - c->eye[2]};
                __builtin_prefetch(s + 3, 0, 0);
                if (dot3(d, d) <= (SWAY_AWAY + SWAY_STEP) * (SWAY_AWAY + SWAY_STEP))
                    g_sway_near[g_sway_near_count++] = (uint16_t)i;
                else if (s->leans)
                    lean(s, 0.0f, 0.0f);
            }
            memcpy(g_sway_eye, c->eye, sizeof g_sway_eye);
            g_sway_near_known = 1;
        }
    }
    /* Those in view, and of the further ones every other each time (half a hundredth of a unit a step): then
     * they are moved, their matrices asked for ahead. */
    ++g_sway_turn;
    for (i = 0; i < g_sway_near_count; ++i) {
        const uint16_t which = g_sway_near[i];
        const Sway *s = &g_sway[which];
        const float d[3] = {s->at[0] - c->eye[0], s->at[1] - c->eye[1], s->at[2] - c->eye[2]};
        const float z = dot3(d, c->forward);
        if (i + 4 < g_sway_near_count)
            __builtin_prefetch(&g_sway[g_sway_near[i + 4]], 0, 0);
        /* Out of the view with all it may reach: as it was. */
        if (z < -SWAY_TALL || fabsf(dot3(d, c->left)) > z * c->tan_x + SWAY_TALL * (1.0f + c->tan_x))
            continue;
        if (((i ^ g_sway_turn) & 1) && dot3(d, d) > SWAY_CLOSE * SWAY_CLOSE)
            continue;
        g_sway_seen[seen++] = which;
    }
    for (i = 0; i < seen; ++i) {
        Sway *s = &g_sway[g_sway_seen[i]];
        const float d[3] = {s->at[0] - c->eye[0], s->at[1] - c->eye[1], s->at[2] - c->eye[2]}, d2 = dot3(d, d);
        if (i + 3 < seen) {
            const Sway *const next = &g_sway[g_sway_seen[i + 3]];
            const char *const m = (const char *)g_w.instances[next->ii[0]].matrix;
            __builtin_prefetch(m, 0, 0);
            __builtin_prefetch(m + 32, 0, 0);
        }
        if (d2 > SWAY_REACH) {
            if (s->leans)
                lean(s, 0.0f, 0.0f);
        } else {
#define SINE(n) g_sway_sine[(n) & 255]
            const uint32_t u = s->phase * 67u + tick, w = s->phase * 123u + tick + (s->whole ? tick : 0u);
            const float much = (1.0f - d2 / SWAY_REACH) * (s->whole ? 1.0f : 0.5f);
            const float gust = (SINE(u) * SINE(u >> 1) * 0.2f + 0.8f) * 0.1f;
            lean(s, (SINE(w + 0x40) * 0.02f + gust) * much, SINE(w >> 1) * 0.02f * much);
#undef SINE
        }
    }
}

void openrac_xbox_world_render(const openrac_gs_world *c) {
    PHASE("world: drawing");
    static const DWORD decl[] = {
        D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_SKIP(1),
        D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
        D3DVSD_STREAM(1), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
        D3DVSD_END()};
    D3DMATRIX view, proj, world;
    DWORD depth_clip_was = 0;
    int fog_sky = 0; /* c10 holds the sky's no-fog line */
    D3DVIEWPORT8 vp = {0, 0, 640, 480, 0.0f, 1.0f};
    /* The near plane half a unit out: what comes nearer (a ledge the camera brushes past) is cut
     * away, not drawn across the whole screen. */
    const float n_plane = NEAR_PLANE, f_plane = 2000.0f, q = f_plane / (f_plane - n_plane);
    uint32_t v, nvis, mobys_drawn = 0, cells_run = 0;
    int sky_last = 0;
    static uint32_t mobys_posed;
    int current_decl = -1, use_cells, shaders, guarded;
    uint32_t drop_from;
    static uint32_t clipped_mobys[OPENRAC_GS_MOBYS];
    uint32_t nclipped = 0;
    static struct {
        uint32_t moby, k;
        float much;
    } shining[OPENRAC_GS_MOBYS];
    uint32_t nshining = 0;
    DWORD t0 = GetTickCount();
    static DWORD report_at, frames, spent;
    uint64_t tp, tn;
#define PART(k) (tn = cycles_now(), g_part[k] += tn - tp, tp = tn)
    /* The chip's work on the last frame's world, waited for (and timed): whether the chip or the
     * processor is what holds the frame back. */
    tp = cycles_now();
    /* Not waited for (boot49 waited, and the game hung at Veldin's start): only counted. */
    if (g_fence && D3DDevice_IsFencePending(g_fence))
        ++g_busy;

    if (!c || !c->valid || c->level < 0)
        return;
    if (g_w.number != c->level) {
        /* A level that would not load is tried again every 3 s (memory may have come back),
         * not given up on: that left the screen black for good. */
        static DWORD failed_at;
        if (g_w.failed == c->level + 1 && GetTickCount() - failed_at < 3000)
            return;
        if (!load(c->level)) {
            g_w.failed = c->level + 1;
            failed_at = GetTickCount();
            return;
        }
        g_w.failed = 0;
    }
    if (!g_decl_colours && FAILED(D3DDevice_CreateVertexShader(decl, NULL, &g_decl_colours, 0)))
        g_decl_colours = 0;
    blocks_begin();
    sway(c);

    /* The view (game space to the camera's: x right, y up, z forward) and the projection. */
    {
        const float r[3] = {-c->left[0], -c->left[1], -c->left[2]};
        const float *u = c->up, *f = c->forward;
        memset(&view, 0, sizeof view);
        view._11 = r[0]; view._12 = u[0]; view._13 = f[0];
        view._21 = r[1]; view._22 = u[1]; view._23 = f[1];
        view._31 = r[2]; view._32 = u[2]; view._33 = f[2];
        view._41 = -dot3(c->eye, r); view._42 = -dot3(c->eye, u); view._43 = -dot3(c->eye, f);
        view._44 = 1.0f;
        memset(&proj, 0, sizeof proj);
        proj._11 = 1.0f / c->tan_x;
        proj._22 = 1.0f / c->tan_y;
        proj._33 = q;
        proj._34 = 1.0f;
        proj._43 = -q * n_plane;
    }

    D3DDevice_SetViewport(&vp);
    D3DDevice_Clear(0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0x80); /* world_shadows */
    D3DDevice_SetTransform(D3DTS_VIEW, &view);
    D3DDevice_SetTransform(D3DTS_PROJECTION, &proj);
    D3DDevice_SetScissors(0, FALSE, NULL);
    D3DDevice_SetRenderState(D3DRS_LIGHTING, FALSE);
    D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu);
    D3DDevice_SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    D3DDevice_SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
    D3DDevice_SetRenderState(D3DRS_ALPHAREF, 0x80);
    D3DDevice_SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    D3DDevice_SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    D3DDevice_SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    look_states();
    D3DDevice_SetIndices(&g_w.index_header, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE2X);
    forget_state();
    g_draws = 0;
    g_clip_tris = 0;
    g_shrubs_hidden = 0;
    /* The game's verdict on each shrub, when it is for this level's shrubs. */
    g_shrub_alpha = (c->shrub_count != 0 && c->shrub_count == g_w.shrub_total) ? c->shrub_alpha : NULL;
    g_shrub_static = (g_shrub_alpha && c->shrub_static && c->shrub_static_count == g_w.shrub_total) ? c->shrub_static : NULL;
    g_bb_count = 0;
    /* The chip does not clip a triangle at the near plane: one with a corner behind the camera
     * is drawn smeared across the screen (long streaks from buildings near the camera). Such
     * triangles are dropped instead (D3DDCC_CULLPRIMITIVE: any corner outside the depth range),
     * as the PS2's own renderers cull them; not the sky's, which surround the camera. */
    D3DDevice_GetRenderState(D3DRS_DEPTHCLIPCONTROL, &depth_clip_was);

    /* The shader's camera (c4-c8), for the cells and the mobys. */
    shaders = make_shaders();
    if (shaders) {
        D3DMATRIX vp;
        float cam[20];
        int i, k;
        for (i = 0; i < 4; ++i)
            for (k = 0; k < 4; ++k)
                vp.m[i][k] = view.m[i][0] * proj.m[0][k] + view.m[i][1] * proj.m[1][k]
                             + view.m[i][2] * proj.m[2][k] + view.m[i][3] * proj.m[3][k];
        /* Rows for column vectors: the row-vector matrix's columns. */
        for (i = 0; i < 4; ++i)
            for (k = 0; k < 4; ++k)
                cam[i * 4 + k] = vp.m[k][i];
        cam[16] = 1.0f;
        cam[17] = g_chip_now ? NEAR_NONE : n_plane;
        cam[18] = 0.0f;
        cam[19] = -1.0f;
        memcpy(g_cam_rows, cam, sizeof g_cam_rows);
        D3DDevice_SetVertexShaderConstant(4, cam, 5);
        /* The fog (c10, the posing shader's c85): the GS's F from the depth, as the game's
         * programs make it (renderer/world/fog.h: a line from F at the near depth to F at the far
         * one, clamped to [far F, max(near F, far F)]), scaled to Direct3D's 0..1 (1: none). The
         * PS2 draws far ties into the fog; without it, a tie past its draw distance (Veldin's
         * plants by the crates) went out at full colour (boot101). */
        {
            float *fog = g_fog_k;
            const float span = c->fog_far - c->fog_near;
            g_fog_on = shaders && span > 1.0f && c->fog_far_f < 255.0f && c->fog_far_f >= 0.0f
                       && c->fog_near_f >= 0.0f && c->fog_near_f <= 255.0f;
            fog[0] = 0.0f;
            fog[1] = fog[2] = fog[3] = 1.0f;
            if (g_fog_on) {
                const float slope = (c->fog_far_f - c->fog_near_f) / span; /* F per raw unit */
                fog[0] = slope * 1024.0f / 255.0f;                         /* per game unit */
                fog[1] = (c->fog_near_f - c->fog_near * slope) / 255.0f;
                fog[2] = c->fog_far_f / 255.0f;
                fog[3] = (c->fog_near_f > c->fog_far_f ? c->fog_near_f : c->fog_far_f) / 255.0f;
                if (fog[3] > 1.0f)
                    fog[3] = 1.0f;
            }
            if (g_fog_debug) {
                fog[0] = 0.0f;
                fog[1] = fog[2] = fog[3] = g_fog_debug == 2 ? 0.0f : 1.0f;
            }
            D3DDevice_SetVertexShaderConstant(10, fog, 1);
            memcpy(g_shared_k[0], cam, 5 * sizeof g_shared_k[0]);
            memset(g_shared_k[5], 0, sizeof g_shared_k[5]);
            memcpy(g_shared_k[6], fog, sizeof g_shared_k[6]);
            g_shared_lost = 0;
            if (g_shader_skin)
                D3DDevice_SetVertexShaderConstant(85, fog, 1);
            D3DDevice_SetRenderState(D3DRS_FOGCOLOR, c->fog_colour | 0xFF000000u);
            D3DDevice_SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_NONE);
            D3DDevice_SetRenderState(D3DRS_FOGENABLE, g_fog_on);
        }
        if (g_shader_skin) {
            D3DDevice_SetVertexShaderConstant(84, g_skin_k, 1);
            D3DDevice_SetVertexShaderConstant(90, cam, 5);
        }
    }
    g_words_drawn = g_words_run = 0;
    clip_camera(c);
    pvs_update(c->eye);
    use_cells = g_use_cells && !g_debug && g_w.cells != NULL && shaders;
    tint(0);
    nvis = cull(c, !use_cells);
    /* The static level: the command buffers of the cells in view, the camera in c4-c8. */
    if (use_cells) {
        for (v = 0; v < g_w.cell_count; ++v) {
            const struct Cell *cell = &g_w.cells[v];
            float d[3];
            if (!cell->far_pb && !cell->near_pb)
                continue;
            if (cell->word != PVS_ALWAYS && !pvs_visible(cell->word))
                continue;
            if (!sphere_in_view(c, cell->centre, cell->radius))
                continue;
            if (cell->far_pb) {
                PHASE("world: running a cell's buffer");
                recording_run(cell->far_pb);
                ++cells_run;
            }
            d[0] = cell->centre[0] - c->eye[0];
            d[1] = cell->centre[1] - c->eye[1];
            d[2] = cell->centre[2] - c->eye[2];
            if (cell->near_pb && dot3(d, d) < (cell->reach + cell->radius) * (cell->reach + cell->radius)) {
                recording_run(cell->near_pb);
                ++cells_run;
            }
        }
        /* What the buffers left the device holding, set again directly, so that Direct3D's
         * idea of it is true (record_start's states, outside a recording). */
        PART(1);
        record_start();
        current_decl = -1;

        draw_words(c, 0, shaders);
        PART(2);
        openrac_xbox_chip_mark(1);
        /* The sky comes after the ground and the buildings, where they leave it to be seen (first, until
         * boot152: half a million pixels a picture in Batalia, most of them drawn over). What is drawn
         * see-through comes after it, as before. */
        D3DDevice_SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        current_decl = -1;
    }
    for (v = 0; v < nvis; ++v) {
        const uint32_t ii = g_w.visible[v];
        const XlvInstance *in = &g_w.instances[ii];
        const XlvMesh *mesh = &g_w.meshes[in->mesh];
        const int sky = in->kind == 3;
        const int own_colours = g_w.colour_stream_first[ii] != ~0u && g_decl_colours != 0;
        g_made_colours = g_w.colour_stream_first[ii] == LOD_COLOURS ? tie_colours(ii) : NULL;

        if ((g_debug == 2 && in->kind == 0) || (g_debug == 4 && in->kind == 2) || (int)ii == g_debug_hide)
            continue;
        tint(in->kind == 0 ? 0xFF800000u : in->kind == 1 ? 0xFF008000u : in->kind == 2 ? 0xFF000080u : 0);
        g_shrub_pass = in->kind == 2;
        /* Debug view 5 (set from a debugger): shrubs only where they are behind what is drawn. */
        if (g_debug >= 5) {
            DWORD zf = D3DCMP_LESSEQUAL;
            if (g_debug == 5 && in->kind == 2)
                zf = D3DCMP_GREATER;
            if (g_debug == 6 && in->kind == 2)
                zf = D3DCMP_NEVER;
            if (g_debug == 7 && !sky)
                zf = D3DCMP_NEVER;
            D3DDevice_SetRenderState(D3DRS_ZFUNC, zf);
        }
        D3DDevice_SetRenderState(D3DRS_ZENABLE, sky && !use_cells ? D3DZB_FALSE : D3DZB_TRUE);
        if (use_cells && sky != sky_last) {
            sky_depths(sky);
            sky_last = sky;
        }
        if (shaders && sky != fog_sky) {
            D3DDevice_SetVertexShaderConstant(10, sky ? g_fog_none : g_fog_k, 1);
            fog_sky = sky;
        }
        if (shaders) {
            /* Through the shader (its near and guard tests; what it drops is clipped below), the
             * sky at mid depth however far its shells are. */
            D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, D3DDCC_CULLPRIMITIVE);
            depth_row(sky);
            if (own_colours != current_decl) {
                D3DDevice_SetVertexShader(own_colours ? g_shader_inst : g_shader_own);
                current_decl = own_colours;
            }
            if (sky && g_w.sky_first && g_w.sky_first[ii] != ~0u) {
                /* Cut finer at load: nothing on screen is dropped, so nothing to clip. */
                uint32_t p;
                if (current_decl != 0) {
                    D3DDevice_SetVertexShader(g_shader_own);
                    current_decl = 0;
                }
                shader_matrix(in->matrix, c->eye);
                for (p = 0; p < mesh->submeshes; ++p) {
                    const struct SkyPiece *piece = &g_w.sky[g_w.sky_first[ii] + p];
                    D3DDevice_SetStreamSource(0, (D3DVertexBuffer *)&piece->stream, 24);
                    if (p)
                        D3DDevice_FlushVertexCache(); /* the last piece's vertices, by index */
                    submesh_state(&g_w.submeshes[piece->sub], 1);
                    draw_list(piece->count, piece->indices);
                    ++g_draws;
                }
                continue;
            }
            shader_matrix(in->matrix, sky ? c->eye : NULL);
            guarded = 0;
            drop_from = g_drop_count;
            g_drop_full = 0;
            if (g_debug_shrub_cpu && in->kind == 2)
                ;
            else if (!sky && needs_clip(in->centre, in->radius)) {
                draw_mesh_guarded(mesh, own_colours ? g_w.colour_stream_first[ii] : ~0u, in->matrix, 0);
                guarded = 1;
            } else
                draw_mesh(mesh, own_colours ? g_w.colour_stream_first[ii] : ~0u, sky);
            /* Its dropped triangles, clipped, at once: the sky's must go under the level. Those
             * draw_mesh_guarded found are clipped without being tested again. */
            if ((sky || needs_clip(in->centre, in->radius) || (g_debug_shrub_cpu && in->kind == 2)) && !(g_debug == 3 && !sky)) {
                const DWORD *own = (const DWORD *)g_w.inst_c[in - g_w.instances];
                if (!sky)
                    tint(0xFF800080u);
                clip_shader();
                current_decl = -1;
                if (guarded && !g_drop_full)
                    clip_recorded(in->matrix, in->mesh, own, drop_from, g_drop_count - drop_from);
                else
                    clip_mesh(in->matrix, sky ? c->eye : NULL, in->mesh, own, sky, 0);
            }
            g_drop_count = drop_from;
            continue;
        }
        /* The instance's matrix: column-major for column vectors, which is D3D's row-vector one. */
        memcpy(&world, in->matrix, sizeof world);
        if (sky) {
            world._41 += c->eye[0];
            world._42 += c->eye[1];
            world._43 += c->eye[2];
        }
        D3DDevice_SetTransform(D3DTS_WORLD, &world);
        /* The chip keeps transformed vertices by index between draws: the same mesh again at
         * another matrix (or another mesh at the same stream) could reuse a vertex transformed
         * for the last one, a triangle reaching from there to here. */
        D3DDevice_FlushVertexCache();
        D3DDevice_SetRenderState(D3DRS_ZENABLE, sky ? D3DZB_FALSE : D3DZB_TRUE);
        D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, sky ? depth_clip_was : D3DDCC_CULLPRIMITIVE);

        if (own_colours != current_decl) {
            D3DDevice_SetVertexShader(own_colours ? g_decl_colours : (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1));
            current_decl = own_colours;
        }
        draw_mesh(mesh, own_colours ? g_w.colour_stream_first[ii] : ~0u, sky);
    }
    if (sky_last)
        sky_depths(0);
    PART(0);
    openrac_xbox_chip_mark(2);
    if (shaders && fog_sky)
        D3DDevice_SetVertexShaderConstant(10, g_fog_k, 1);
    if (shaders)
        depth_row(0);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, D3DDCC_CULLPRIMITIVE);

    if (use_cells) {
        /* (What the sky left set, as record_start has it.) */
        record_start();
        forget_state();
        current_decl = -1;
        draw_words(c, 1, shaders);
        openrac_xbox_chip_mark(3);
        g_shrub_pass = 0;
        world_lights(c);
        openrac_xbox_chip_mark(4);
    }

    PART(2);
    g_shrub_pass = 0;
    /* The live mobys: each class's mesh, in its bind pose, at the moby's matrix. */
    if (!g_ring_open) {
        ring_begin_frame();
        g_ring_open = 1;
    }
    if (c->shadow_count)
        world_shadows(c);
    openrac_xbox_chip_mark(5);
    tint(0xFF808000u);
    mobys_drawn = 0;
    mobys_posed = 0;
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, D3DDCC_CULLPRIMITIVE);
    /* Through the shader when there is one (its near-plane test; the parts in front of what it
     * drops are clipped after), else the fixed pipeline. */
    D3DDevice_SetVertexShader(shaders ? g_shader_moby : (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1));
    moby_vs_lost();
    g_moby_vs = shaders ? g_shader_moby : 0;
    g_moby_loop = shaders;
    for (v = 0; v < c->moby_count && v < OPENRAC_GS_MOBYS; ++v) {
        const openrac_gs_moby *m = &c->mobys[v];
        const float d[3] = {m->matrix[12] - c->eye[0], m->matrix[13] - c->eye[1], m->matrix[14] - c->eye[2]};
        uint32_t k;
        if (m->fade == 0)
            continue; /* past its draw distance (kept from an earlier frame's list) */
        if (m->effect && shaders)
            continue; /* effect_mobys */
        g_fade = m->fade < 0x80 ? m->fade : 0x80;
        k = class_of(m);
        if (k == g_w.h.moby_classes.count || g_w.moby_classes[k].mesh >= g_w.h.meshes.count)
            continue;
        /* Out of view only when its whole sphere is: boot78 dropped any moby whose origin was
         * 5 units behind the camera, and a big one (the hangar's floor) with its origin behind
         * went missing, the ground under it showing through. */
        {
            const XlvMesh *cm = &g_w.meshes[g_w.moby_classes[k].mesh];
            const float sc = sqrtf(m->matrix[0] * m->matrix[0] + m->matrix[1] * m->matrix[1]
                                   + m->matrix[2] * m->matrix[2]);
            const float reach = sc * (cm->radius + sqrtf(dot3(cm->centre, cm->centre))) * 1.1f + 0.1f;
            (void)d;
            if (!sphere_in_view(c, &m->matrix[12], reach))
                continue;
        }
        if (shaders) {
            const float much = shine_of(k, m->matrix);
            if (much > 0.0f) {
                shining[nshining].moby = v;
                shining[nshining].k = k;
                shining[nshining++].much = much * (float)g_fade * (1.0f / 128.0f);
            }
            moby_light(c, &m->light, m->matrix);
            moby_light_set();
        }
        if (shaders && c->palette_joints[v] && g_w.class_vertices && g_w.class_vertices[k]) {
            /* Posed: near the camera, what its shader drops is clipped (posed_guard). A pose
             * reaches further than the sphere of the bind pose. */
            const XlvMesh *pm = &g_w.meshes[g_w.moby_classes[k].mesh];
            const float reach = sqrtf(m->matrix[0] * m->matrix[0] + m->matrix[1] * m->matrix[1]
                                      + m->matrix[2] * m->matrix[2])
                                * (pm->radius + sqrtf(dot3(pm->centre, pm->centre))) * 1.3f;
            int done;
            shader_matrix(m->matrix, NULL);
            g_posed_guard = needs_clip(&m->matrix[12], reach);
            done = draw_posed(k, (const float(*)[12])c->joints[c->palette_first[v]], c->palette_joints[v], m->matrix);
            g_posed_guard = 0;
            if (done) {
                ++mobys_posed;
                ++mobys_drawn;
                continue;
            }
        }
        if (shaders) {
            const XlvMesh *mesh = &g_w.meshes[g_w.moby_classes[k].mesh];
            const float scale = sqrtf(m->matrix[0] * m->matrix[0] + m->matrix[1] * m->matrix[1]
                                      + m->matrix[2] * m->matrix[2]);
            const float reach = scale * (mesh->radius + sqrtf(dot3(mesh->centre, mesh->centre)));
            moby_vs(g_shader_moby);
            shader_matrix(m->matrix, NULL);
            if (needs_clip(&m->matrix[12], reach)) {
                clipped_mobys[nclipped++] = v;
                /* Without the triangles that are clipped below: the chip drew what it could of
                 * them, in front of everything (the lifts' long pistons on Novalis over their
                 * discs, boot112). A skinned class has no positions here to tell them by. */
                if (mesh->submeshes && g_w.sub_cpos[mesh->first_submesh]) {
                    const uint32_t from = g_drop_count;
                    draw_mesh_guarded(mesh, ~0u, m->matrix, 0);
                    g_drop_count = from; /* clip_mesh finds them again */
                    ++mobys_drawn;
                    continue;
                }
            }
        } else {
            memcpy(&world, m->matrix, sizeof world);
            D3DDevice_SetTransform(D3DTS_WORLD, &world);
            /* The chip keeps transformed vertices by index between draws: the same mesh again
             * at another matrix could reuse a vertex transformed for the last one. */
            D3DDevice_FlushVertexCache();
        }
        draw_mesh(&g_w.meshes[g_w.moby_classes[k].mesh], ~0u, 0);
        ++mobys_drawn;
    }
    if (shaders)
        moby_vs(g_shader_moby);
    g_moby_loop = 0;
    g_fade = 0x80;
    fade_state();
    PART(3);
    openrac_xbox_chip_mark(6);
    /* The mobys' triangles the shader dropped, clipped. */
    tint(0xFF800080u);
    if (nclipped && g_debug != 3) {
        /* Through the shader, as the mobys themselves: the same depth and the same fog. */
        if (shaders)
            clip_shader();
        else
            clip_fixed();
        for (v = 0; v < nclipped; ++v) {
            const openrac_gs_moby *m = &c->mobys[clipped_mobys[v]];
            uint32_t k;
            k = class_of(m);
            moby_light(c, &m->light, m->matrix);
            g_clip_lit = 1;
            g_fade = m->fade < 0x80 ? m->fade : 0x80;
            clip_mesh(m->matrix, NULL, g_w.moby_classes[k].mesh, NULL, 0, 0);
        }
        g_clip_lit = 0;
        g_fade = 0x80;
        fade_state();
    }

    /* Their shine, over all of them. */
    if (nshining) {
        const float right[3] = {-c->left[0], -c->left[1], -c->left[2]};
        shine_begin();
        for (v = 0; v < nshining; ++v) {
            const uint32_t at = shining[v].moby;
            draw_shine(shining[v].k, c->palette_joints[at] ? (const float(*)[12])c->joints[c->palette_first[at]] : NULL,
                       c->palette_joints[at], c->mobys[at].matrix, right, c->up, shining[v].much);
        }
        shine_end();
    }

    /* The see-through surfaces' solid parts, the game's strips (water, seas), then the see-through
     * parts over all of those. The solid ones keep their depth: the ships' trails, drawn last, went
     * over the frame of Novalis's window. */
    openrac_xbox_chip_mark(7);
    if (use_cells && g_w.wcull && g_w.word_glass_from < g_w.word_count) {
        int k;
        for (k = 0; k < 2; ++k) {
            if (k)
                openrac_xbox_chip_mark(8);
            if (k && c->strip_count && c->strip_vertices)
                world_strips(c);
            if (k)
                openrac_xbox_chip_mark(9);
            record_start();
            forget_state();
            D3DDevice_SetRenderState(D3DRS_FOGENABLE, g_fog_on);
            g_glass_solid = k == 0;
            draw_words(c, 2, shaders);
            g_glass_solid = 0;
        }
        D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    } else if (c->strip_count && c->strip_vertices && shaders) {
        world_strips(c);
    }
    openrac_xbox_chip_mark(10);

    if (shaders)
        mobys_drawn += effect_mobys(c);
    openrac_xbox_chip_mark(11);

    /* The pictures the game's callbacks put in the world, in its order. */
    if (c->quad_count && shaders)
        world_quads(c);
    openrac_xbox_chip_mark(12);

    /* Every 10 s: how the world went (the picture's rate, its cost, what it drew). */
    PART(4);
    tint(0);
    g_fence = D3DDevice_InsertFence();
    g_block_fence[g_block_picture & 7] = g_fence;
    ring_end_frame(g_fence);
    ++frames;
    spent += GetTickCount() - t0;
    if (report_at == 0)
        report_at = GetTickCount();
    if (GetTickCount() - report_at >= 10000) {
        char line[380];
        const DWORD span = GetTickCount() - report_at;
        _snprintf(line, sizeof line,
                  "world: %lu fps, %lu ms a frame drawing; %lu of %lu instances, %lu draws; %lu of %lu mobys (%lu posed, %lu vertices a frame); %lu cells run, %lu drawn (%lu from their own buffers), %lu shrubs the game left out; %lu triangles clipped",
                  (unsigned long)(frames * 1000 / span), (unsigned long)(spent / frames), (unsigned long)nvis,
                  (unsigned long)g_w.h.instances.count, (unsigned long)g_draws, (unsigned long)mobys_drawn,
                  (unsigned long)c->moby_count, (unsigned long)mobys_posed, (unsigned long)(g_posed_vertices / frames),
                  (unsigned long)cells_run, (unsigned long)g_words_drawn, (unsigned long)g_words_run, (unsigned long)g_shrubs_hidden,
                  (unsigned long)g_clip_tris);
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        if (g_w.lods) {
            _snprintf(line, sizeof line,
                      "world: ties a frame in the first, second and third level of detail: %lu, %lu, %lu (%lu of them changing)",
                      (unsigned long)(g_lod_drawn[0] / frames), (unsigned long)(g_lod_drawn[1] / frames),
                      (unsigned long)(g_lod_drawn[2] / frames), (unsigned long)(g_lod_drawn[3] / frames));
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
        }
        memset(g_lod_drawn, 0, sizeof g_lod_drawn);
        /* Where the time went, at 733 MHz, in tenths of a millisecond a frame. */
        _snprintf(line, sizeof line,
                  "world: chip still on the last frame at %lu of the frames; parts (0.1 ms a frame): sky %lu, level buffers %lu, level clipping %lu, mobys %lu, moby clipping %lu",
                  (unsigned long)g_busy,
                  (unsigned long)(g_part[0] / 73300 / frames), (unsigned long)(g_part[1] / 73300 / frames),
                  (unsigned long)(g_part[2] / 73300 / frames), (unsigned long)(g_part[3] / 73300 / frames),
                  (unsigned long)(g_part[4] / 73300 / frames));
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        _snprintf(line, sizeof line,
                  "world: posing %lu, posed draws %lu (0.1 ms a frame); clipping looked at %lu triangles roughly and %lu exactly a frame",
                  (unsigned long)(g_pose_cycles / 73300 / frames), (unsigned long)(g_posedraw_cycles / 73300 / frames),
                  (unsigned long)(g_clip_rough / frames), (unsigned long)(g_clip_exact / frames));
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        _snprintf(line, sizeof line,
                  "world: drawn directly, a frame: %lu with no block free, %lu fading; %lu blocks, %lu KB, %lu copies and %lu ties' colours made (%lu had no room)",
                  (unsigned long)(g_run_miss[0] / frames), (unsigned long)(g_run_miss[1] / frames),
                  (unsigned long)g_w.block_count, (unsigned long)(g_w.inst_bytes / 1024), (unsigned long)g_block_made,
                  (unsigned long)g_colours_made, (unsigned long)g_colours_plain);
        g_block_made = g_colours_made = g_colours_plain = 0;
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        _snprintf(line, sizeof line,
                  "world: shrubs a frame as the game fades them: %lu past their draw distance, %lu meshes fading, %lu whole, %lu billboards (%lu with no sprite in the level file)%s",
                  (unsigned long)(g_shrub_fades[0] / frames), (unsigned long)(g_shrub_fades[1] / frames),
                  (unsigned long)(g_shrub_fades[2] / frames), (unsigned long)(g_shrub_fades[3] / frames),
                  (unsigned long)(g_shrub_fades[4] / frames), g_shrub_static ? "" : "; the game's shrub data not here");
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        chip_report();
        memset(g_shrub_fades, 0, sizeof g_shrub_fades);
        g_run_miss[0] = g_run_miss[1] = 0;
        g_pose_cycles = g_posedraw_cycles = 0;
        g_clip_rough = g_clip_exact = 0;
        memset(g_part, 0, sizeof g_part);
        g_busy = 0;
        g_posed_vertices = 0;
        report_at = GetTickCount();
        frames = spent = 0;
    }

    /* What the 2D path expects: its own vertex format, no texture, its reversed depth, no fog. */
    D3DDevice_SetRenderState(D3DRS_FOGENABLE, FALSE);
    D3DDevice_SetStreamSource(0, NULL, 0);
    D3DDevice_SetStreamSource(1, NULL, 0);
    D3DDevice_SetIndices(NULL, 0);
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, depth_clip_was);
    /* A moby's fade: nothing of it for the 2D picture, whatever the last one drawn left. */
    D3DDevice_SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu);
    g_tf_faded = 0;
    g_fade = g_fade_set = 0x80;
    D3DDevice_Clear(0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 0.0f, 0);
    D3DDevice_SetVertexShader(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
}

/* ---- The menus' own mobys ----
 *
 * A menu's boxes, the Ratchet and the items they show (openrac_gs_own): drawn at their place among
 * the frame's draws, with the game's camera of that moment, onto the screen (`surface_w` x
 * `surface_h`, a frame of `frame_w` x `frame_h` pixels stretched over it) or into a small picture
 * (its pixels one to one in the target's corner). openrac_xbox_own_begin before the first of a run
 * of them and openrac_xbox_own_end after the last, which leaves what the 2D path expects. The
 * depth buffer, the run's alone, is cleared for it. */
static DWORD g_own_clip_was;
int openrac_xbox_own_begin(int level, const void *place) {
    if (g_w.number != level || !g_w.moby_classes || !make_shaders())
        return 0;
    if (!g_ring_open) {
        ring_begin_frame();
        g_ring_open = 1;
    }
    D3DDevice_SetScissors(1, FALSE, (const D3DRECT *)place);
    D3DDevice_GetRenderState(D3DRS_DEPTHCLIPCONTROL, &g_own_clip_was);
    D3DDevice_Clear(0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    D3DDevice_SetIndices(&g_w.index_header, 0);
    record_start();
    D3DDevice_SetRenderState(D3DRS_FOGENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    D3DDevice_SetRenderState(D3DRS_LIGHTING, FALSE);
    forget_state();
    g_shrub_pass = 0;
    g_tint = 0;
    g_fade = 0x80;
    fade_state();
    return 1;
}

void openrac_xbox_own_draw(const openrac_gs_world *w, const openrac_gs_own *o, float surface_w, float surface_h,
                           float frame_w, float frame_h, int on_screen, float ox, float oy) {
    static const float no_fog[4] = {0.0f, 1.0f, 1.0f, 1.0f};
    const float r[3] = {-o->left[0], -o->left[1], -o->left[2]}, *u = o->up, *f = o->forward;
    const float n_plane = 0.05f, f_plane = 2000.0f, q = f_plane / (f_plane - n_plane);
    /* The frame's pixels on the surface: stretched over the screen, one to one in a picture. */
    const float px = on_screen ? surface_w / frame_w : 1.0f, py = on_screen ? surface_h / frame_h : 1.0f;
    const float hw = surface_w * 0.5f, hh = surface_h * 0.5f;
    /* In a widescreen picture the menus are the 4:3 one in its middle (gs_view.cpp, emit). */
    const float narrower = on_screen && openrac_xbox_wide ? 1.0f / OPENRAC_XBOX_WIDER : 1.0f;
    const float ax = narrower * o->focal_x * px / hw, bx = narrower * ((o->width * 0.5f * px + ox) / hw - 1.0f);
    const float ay = o->focal_y * py / hh, by = 1.0f - (o->height * 0.5f * py + oy) / hh;
    float cam[20];
    uint32_t k;
    int i;
    for (k = 0; k < g_w.h.moby_classes.count; ++k)
        if ((int32_t)g_w.moby_classes[k].class_id == o->class_id)
            break;
    if (k == g_w.h.moby_classes.count || g_w.moby_classes[k].mesh >= g_w.h.meshes.count || o->alpha == 0)
        return;
    for (i = 0; i < 3; ++i) {
        cam[i] = ax * r[i] + bx * f[i];
        cam[4 + i] = ay * u[i] + by * f[i];
        cam[8 + i] = q * f[i];
        cam[12 + i] = f[i];
    }
    cam[3] = -dot3(o->eye, cam);
    cam[7] = -dot3(o->eye, cam + 4);
    cam[11] = -dot3(o->eye, cam + 8) - q * n_plane;
    cam[15] = -dot3(o->eye, cam + 12);
    cam[16] = 1.0f;
    cam[17] = n_plane;
    cam[18] = 0.0f;
    cam[19] = -1.0f;
    memcpy(g_cam_rows, cam, sizeof g_cam_rows);
    moby_light(w, &o->light, o->matrix);
    moby_light_set();
    D3DDevice_SetVertexShaderConstant(4, cam, 5);
    D3DDevice_SetVertexShaderConstant(10, no_fog, 1);
    if (g_shader_skin) {
        D3DDevice_SetVertexShaderConstant(84, g_skin_k, 1);
        D3DDevice_SetVertexShaderConstant(85, no_fog, 1);
        D3DDevice_SetVertexShaderConstant(90, cam, 5);
    }
    memcpy(g_shared_k[0], cam, sizeof cam);
    memset(g_shared_k[5], 0, sizeof g_shared_k[5]);
    memcpy(g_shared_k[6], no_fog, sizeof no_fog);
    g_shared_lost = 0;
    g_fade = o->alpha < 0x80 ? o->alpha : 0x80;
    D3DDevice_SetVertexShader(g_shader_moby);
    shader_matrix(o->matrix, NULL);
    if (!(o->palette_joints && g_w.class_vertices && g_w.class_vertices[k]
          && draw_posed(k, (const float(*)[12])w->joints[o->palette_first], o->palette_joints, o->matrix)))
        draw_mesh(&g_w.meshes[g_w.moby_classes[k].mesh], ~0u, 0);
    {
        const float much = shine_of(k, o->matrix) * (float)g_fade * (1.0f / 128.0f);
        if (much > 0.0f) {
            shine_begin();
            draw_shine(k, o->palette_joints ? (const float(*)[12])w->joints[o->palette_first] : NULL, o->palette_joints,
                       o->matrix, r, u, much);
            shine_end();
        }
    }
}

/* Each frame's end: what it put in the ring kept until the chip is past it. */
void openrac_xbox_own_frame(void) {
    if (g_ring_open)
        ring_end_frame(D3DDevice_InsertFence());
    g_ring_open = 0;
}

void openrac_xbox_own_end(void) {
    g_fade = 0x80;
    fade_state();
    D3DDevice_SetStreamSource(0, NULL, 0);
    D3DDevice_SetStreamSource(1, NULL, 0);
    D3DDevice_SetIndices(NULL, 0);
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, g_own_clip_was);
    D3DDevice_Clear(0, NULL, D3DCLEAR_ZBUFFER, 0, 0.0f, 0);
    D3DDevice_SetVertexShader(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
}
