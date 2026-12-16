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

#include <xtl.h>
#include <xgraphics.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_gs.h"

#pragma pack(push, 1)
typedef struct {
    char magic[4];
    uint32_t version, level, background;
    struct { uint32_t count, offset; } textures, vertices, indices, meshes, submeshes, instances, colours,
        moby_classes;
} XlvHeader;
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
    uint8_t alpha, pad;
} XlvSubmesh;
typedef struct {
    uint32_t mesh;
    uint8_t kind, pad[3];
    float matrix[16];
    float centre[3], radius;
    float draw_distance;
    uint32_t first_colour;
} XlvInstance;
typedef struct {
    uint32_t class_id, mesh;
    float scale;
} XlvMobyClass;
#pragma pack(pop)

void openrac_xbox_log_info(const char *text); /* xbox/platform/xbox_main.cpp */

static struct {
    int number;            /* the level loaded, -1 none */
    int failed;            /* the level asked for could not be loaded */
    XlvHeader h;
    D3DTexture **textures; /* per texture, NULL when it failed */
    uint8_t *tex_flags;
    void *vertex_mem, *colour_mem;
    uint16_t *indices;
    XlvMesh *meshes;
    XlvSubmesh *submeshes;
    XlvInstance *instances;
    D3DVertexBuffer *sub_streams;   /* per submesh: its vertices */
    D3DVertexBuffer *colour_streams; /* per instance's submeshes, for instances with colours */
    uint32_t *colour_stream_first;   /* per instance: its first in colour_streams, or ~0 */
    D3DIndexBuffer index_header;
    uint32_t *visible;
    XlvMobyClass *moby_classes;
    D3DVertexBuffer *mesh_colour_streams; /* per submesh: its own vertices' colours (stride 24) */
    /* The push buffer path (the vertex shader's): the static level recorded in cells, each moby
     * class's draws once. */
    struct Cell {
        float centre[3], radius;
        float near_reach;           /* how far its near buffer is drawn from (its draw distances) */
        D3DPushBuffer *far_pb, *near_pb;
    } *cells;
    uint32_t cell_count;
    D3DPushBuffer **class_pbs;      /* per moby class, or NULL */
} g_w = {-1};

/* The vertex shader of the recorded path: the instance's matrix in c0-c2 (rows), the camera's
 * view and projection in c4-c7 (rows of its transpose), 1.0 in c8. */
static DWORD g_shader;
static int g_shader_tried;
static const char kShader[] =
    "xvs.1.1\n"
    "dp4 r0.x, v0, c0\n"
    "dp4 r0.y, v0, c1\n"
    "dp4 r0.z, v0, c2\n"
    "mov r0.w, c8.x\n"
    "dp4 oPos.x, r0, c4\n"
    "dp4 oPos.y, r0, c5\n"
    "dp4 oPos.z, r0, c6\n"
    "dp4 oPos.w, r0, c7\n"
    "mov oD0, v3\n"
    "mov oT0, v9\n";

static DWORD g_decl_colours; /* the vertex shader handle: positions and coordinates, colours apart */

static void log_line(const char *fmt, int a, int b, int c) {
    char line[200];
    _snprintf(line, sizeof line, fmt, a, b, c);
    line[sizeof line - 1] = 0;
    openrac_xbox_log_info(line);
}

static void unload(void) {
    uint32_t i;
    if (g_w.number < 0 && !g_w.textures)
        return;
    D3DDevice_BlockUntilIdle();
    if (g_w.textures) {
        for (i = 0; i < g_w.h.textures.count; ++i)
            if (g_w.textures[i])
                D3DResource_Release((D3DResource *)g_w.textures[i]);
    }
    free(g_w.textures);
    free(g_w.tex_flags);
    if (g_w.vertex_mem)
        XPhysicalFree(g_w.vertex_mem);
    if (g_w.colour_mem)
        XPhysicalFree(g_w.colour_mem);
    free(g_w.indices);
    free(g_w.meshes);
    free(g_w.submeshes);
    free(g_w.instances);
    free(g_w.sub_streams);
    free(g_w.colour_streams);
    free(g_w.colour_stream_first);
    free(g_w.visible);
    free(g_w.moby_classes);
    free(g_w.mesh_colour_streams);
    if (g_w.cells) {
        for (i = 0; i < g_w.cell_count; ++i) {
            if (g_w.cells[i].far_pb)
                D3DResource_Release((D3DResource *)g_w.cells[i].far_pb);
            if (g_w.cells[i].near_pb)
                D3DResource_Release((D3DResource *)g_w.cells[i].near_pb);
        }
        free(g_w.cells);
    }
    if (g_w.class_pbs) {
        for (i = 0; i < g_w.h.moby_classes.count; ++i)
            if (g_w.class_pbs[i])
                D3DResource_Release((D3DResource *)g_w.class_pbs[i]);
        free(g_w.class_pbs);
    }
    memset(&g_w, 0, sizeof g_w);
    g_w.number = -1;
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

static int load(int number) {
    char path[64];
    HANDLE f;
    uint32_t i, n, colour_streams = 0;
    uint16_t *texels = NULL;
    DWORD start = GetTickCount();

    unload();
    _snprintf(path, sizeof path, "D:\\data\\xbox\\level_%02d.xlv", number);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        log_line("world: no D:\\data\\xbox\\level_%02d.xlv (convert it with xbox/tools/make_levels.py)", number, 0, 0);
        return 0;
    }
    if (!read_at(f, 0, &g_w.h, sizeof g_w.h) || memcmp(g_w.h.magic, "OXLV", 4) != 0 || g_w.h.version != 2) {
        log_line("world: level_%02d.xlv is not a level of this version", number, 0, 0);
        CloseHandle(f);
        return 0;
    }

    /* Textures: each read and swizzled into a 16-bit texture of its own. */
    {
        XlvTexture *table = (XlvTexture *)alloc_read(f, g_w.h.textures.offset, g_w.h.textures.count * sizeof(XlvTexture));
        g_w.textures = (D3DTexture **)calloc(g_w.h.textures.count + 1, sizeof(D3DTexture *));
        g_w.tex_flags = (uint8_t *)calloc(g_w.h.textures.count + 1, 1);
        texels = (uint16_t *)malloc(512 * 512 * 2);
        for (i = 0; table && texels && i < g_w.h.textures.count; ++i) {
            const XlvTexture *t = &table[i];
            D3DTexture *tex = NULL;
            D3DLOCKED_RECT lr;
            if (t->width > 512 || t->height > 512 || t->bytes != (uint32_t)t->width * t->height * 2)
                continue;
            if (!read_at(f, t->offset, texels, t->bytes))
                continue;
            if (FAILED(D3DDevice_CreateTexture(t->width, t->height, 1, 0,
                                               t->format == 1 ? D3DFMT_R5G6B5 : D3DFMT_A4R4G4B4, 0, &tex)))
                continue;
            D3DTexture_LockRect(tex, 0, &lr, NULL, 0);
            XGSwizzleRect(texels, 0, NULL, lr.pBits, t->width, t->height, NULL, 2);
            D3DTexture_UnlockRect(tex, 0);
            g_w.textures[i] = tex;
            g_w.tex_flags[i] = t->flags;
        }
        free(table);
        free(texels);
    }

    /* Vertices and the instances' colours: contiguous memory the GPU reads, write-combined as
     * Direct3D's own vertex buffers are. In cached memory every read of the GPU's is snooped in
     * the CPU's cache, which stalled the game's thread (boot20: a level tick went from 16 ms to
     * 40-58 ms once the world was drawn). */
    g_w.vertex_mem = XPhysicalAlloc(g_w.h.vertices.count * 24 + 16, MAXULONG_PTR, 0,
                                    PAGE_READWRITE | PAGE_WRITECOMBINE);
    g_w.colour_mem = XPhysicalAlloc(g_w.h.colours.count * 4 + 16, MAXULONG_PTR, 0,
                                    PAGE_READWRITE | PAGE_WRITECOMBINE);
    g_w.indices = (uint16_t *)alloc_read(f, g_w.h.indices.offset, g_w.h.indices.count * 2);
    g_w.meshes = (XlvMesh *)alloc_read(f, g_w.h.meshes.offset, g_w.h.meshes.count * sizeof(XlvMesh));
    g_w.submeshes = (XlvSubmesh *)alloc_read(f, g_w.h.submeshes.offset, g_w.h.submeshes.count * sizeof(XlvSubmesh));
    g_w.instances = (XlvInstance *)alloc_read(f, g_w.h.instances.offset, g_w.h.instances.count * sizeof(XlvInstance));
    g_w.moby_classes = (XlvMobyClass *)alloc_read(f, g_w.h.moby_classes.offset,
                                                  g_w.h.moby_classes.count * sizeof(XlvMobyClass));
    if (!g_w.vertex_mem || !g_w.colour_mem || !g_w.indices || !g_w.meshes || !g_w.submeshes || !g_w.instances || !g_w.moby_classes
        || !read_at(f, g_w.h.vertices.offset, g_w.vertex_mem, g_w.h.vertices.count * 24)
        || !read_at(f, g_w.h.colours.offset, g_w.colour_mem, g_w.h.colours.count * 4)) {
        CloseHandle(f);
        log_line("world: level %d did not fit or could not be read", number, 0, 0);
        unload();
        return 0;
    }
    CloseHandle(f);

    /* A stream per submesh: its vertices. */
    g_w.sub_streams = (D3DVertexBuffer *)calloc(g_w.h.submeshes.count + 1, sizeof(D3DVertexBuffer));
    for (i = 0; i < g_w.h.submeshes.count; ++i) {
        XGSetVertexBufferHeader(g_w.submeshes[i].vertices * 24, 0, 0, 0, &g_w.sub_streams[i],
                                g_w.submeshes[i].first_vertex * 24);
        D3DResource_Register((D3DResource *)&g_w.sub_streams[i], g_w.vertex_mem);
    }
    /* A colour stream per submesh of each instance that has its own colours. */
    g_w.colour_stream_first = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        g_w.colour_stream_first[i] = ~0u;
        if (in->first_colour != 0xFFFFFFFFu && in->mesh < g_w.h.meshes.count) {
            g_w.colour_stream_first[i] = colour_streams;
            colour_streams += g_w.meshes[in->mesh].submeshes;
        }
    }
    g_w.colour_streams = (D3DVertexBuffer *)calloc(colour_streams + 1, sizeof(D3DVertexBuffer));
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        uint32_t s, at;
        if (g_w.colour_stream_first[i] == ~0u)
            continue;
        at = in->first_colour;
        for (s = 0; s < g_w.meshes[in->mesh].submeshes; ++s) {
            const XlvSubmesh *sub = &g_w.submeshes[g_w.meshes[in->mesh].first_submesh + s];
            D3DVertexBuffer *vb = &g_w.colour_streams[g_w.colour_stream_first[i] + s];
            XGSetVertexBufferHeader(sub->vertices * 4, 0, 0, 0, vb, at * 4);
            D3DResource_Register((D3DResource *)vb, g_w.colour_mem);
            at += sub->vertices;
        }
    }
    XGSetIndexBufferHeader(g_w.h.indices.count * 2, 0, D3DFMT_INDEX16, 0, &g_w.index_header, 0);
    D3DResource_Register((D3DResource *)&g_w.index_header, g_w.indices);
    g_w.visible = (uint32_t *)malloc((g_w.h.instances.count + 1) * 4);
    g_w.number = number;
    n = g_w.h.instances.count;
    log_line("world: level %d loaded, %d instances, in %d ms", number, (int)n, (int)(GetTickCount() - start));
    return 1;
}

/* ---- Drawing ---- */

static float dot3(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static uint32_t cull(const openrac_gs_world *c) {
    const float r[3] = {-c->left[0], -c->left[1], -c->left[2]};
    const float hx = sqrtf(1.0f + c->tan_x * c->tan_x), hy = sqrtf(1.0f + c->tan_y * c->tan_y);
    uint32_t i, n = 0;
    for (i = 0; i < g_w.h.instances.count; ++i)
        if (g_w.instances[i].kind == 3)
            g_w.visible[n++] = i;
    for (i = 0; i < g_w.h.instances.count; ++i) {
        const XlvInstance *in = &g_w.instances[i];
        float d[3], z, x, y;
        if (in->kind == 3 || in->mesh >= g_w.h.meshes.count)
            continue;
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
    int textured, address, alpha_test, blend, zwrite;
} g_set;

static void forget_state(void) {
    g_set.tex = (D3DTexture *)1;
    g_set.textured = g_set.address = g_set.alpha_test = g_set.blend = g_set.zwrite = -1;
}

static uint32_t g_draws; /* draw calls this frame */

/* Draws `mesh`'s submeshes, with the colour streams from `colour_first` (~0: the mesh's own). */
static void draw_mesh(const XlvMesh *mesh, uint32_t colour_first, int sky) {
    uint32_t s;
    for (s = 0; s < mesh->submeshes; ++s) {
        const uint32_t si = mesh->first_submesh + s;
        const XlvSubmesh *sub = &g_w.submeshes[si];
        D3DTexture *tex = (sub->texture >= 0 && (uint32_t)sub->texture < g_w.h.textures.count)
                              ? g_w.textures[sub->texture] : NULL;
        const int textured = tex != NULL;
        const int alpha_test = sub->alpha == 1, blend = sub->alpha == 2 || sky, zwrite = !sky && sub->alpha != 2;

        D3DDevice_SetStreamSource(0, &g_w.sub_streams[si], 24);
        if (colour_first != ~0u)
            D3DDevice_SetStreamSource(1, &g_w.colour_streams[colour_first + s], 4);
        if (tex != g_set.tex) {
            D3DDevice_SetTexture(0, (D3DBaseTexture *)tex);
            g_set.tex = tex;
        }
        if (textured != g_set.textured) {
            D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, textured ? D3DTA_TEXTURE : D3DTA_DIFFUSE);
            D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG2, textured ? D3DTA_DIFFUSE : D3DTA_TFACTOR);
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, textured ? D3DTA_TEXTURE : D3DTA_DIFFUSE);
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, textured ? D3DTA_DIFFUSE : D3DTA_TFACTOR);
            g_set.textured = textured;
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
        if (zwrite != g_set.zwrite) {
            D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, zwrite);
            g_set.zwrite = zwrite;
        }
        D3DDevice_DrawIndexedVertices(D3DPT_TRIANGLELIST, sub->indices, g_w.indices + sub->first_index);
        ++g_draws;
    }
}

void openrac_xbox_world_render(const openrac_gs_world *c) {
    static const DWORD decl[] = {
        D3DVSD_STREAM(0), D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3), D3DVSD_SKIP(1),
        D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
        D3DVSD_STREAM(1), D3DVSD_REG(D3DVSDE_DIFFUSE, D3DVSDT_D3DCOLOR),
        D3DVSD_END()};
    D3DMATRIX view, proj, world;
    DWORD depth_clip_was = 0;
    D3DVIEWPORT8 vp = {0, 0, 640, 480, 0.0f, 1.0f};
    const float n_plane = 0.1f, f_plane = 2000.0f, q = f_plane / (f_plane - n_plane);
    uint32_t v, nvis, mobys_drawn = 0;
    int current_decl = -1;
    DWORD t0 = GetTickCount();
    static DWORD report_at, frames, spent;

    if (!c || !c->valid || c->level < 0)
        return;
    if (g_w.number != c->level) {
        if (g_w.failed == c->level + 1)
            return;
        if (!load(c->level)) {
            g_w.failed = c->level + 1;
            return;
        }
        g_w.failed = 0;
    }
    if (!g_decl_colours && FAILED(D3DDevice_CreateVertexShader(decl, NULL, &g_decl_colours, 0)))
        g_decl_colours = 0;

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
    D3DDevice_Clear(0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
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
    D3DDevice_SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
    D3DDevice_SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
    D3DDevice_SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    D3DDevice_SetIndices(&g_w.index_header, 0);
    D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
    D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE2X);
    forget_state();
    g_draws = 0;
    /* The chip does not clip a triangle at the near plane: one with a corner behind the camera
     * is drawn smeared across the screen (long streaks from buildings near the camera). Such
     * triangles are dropped instead (D3DDCC_CULLPRIMITIVE: any corner outside the depth range),
     * as the PS2's own renderers cull them; not the sky's, which surround the camera. */
    D3DDevice_GetRenderState(D3DRS_DEPTHCLIPCONTROL, &depth_clip_was);

    nvis = cull(c);
    for (v = 0; v < nvis; ++v) {
        const uint32_t ii = g_w.visible[v];
        const XlvInstance *in = &g_w.instances[ii];
        const XlvMesh *mesh = &g_w.meshes[in->mesh];
        const int sky = in->kind == 3;
        const int own_colours = g_w.colour_stream_first[ii] != ~0u && g_decl_colours != 0;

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

    /* The live mobys: each class's mesh, in its bind pose, at the moby's matrix. */
    mobys_drawn = 0;
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, D3DDCC_CULLPRIMITIVE);
    D3DDevice_SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    for (v = 0; v < c->moby_count && v < OPENRAC_GS_MOBYS; ++v) {
        const openrac_gs_moby *m = &c->mobys[v];
        const float d[3] = {m->matrix[12] - c->eye[0], m->matrix[13] - c->eye[1], m->matrix[14] - c->eye[2]};
        uint32_t k;
        if (dot3(d, c->forward) < -5.0f)
            continue;
        for (k = 0; k < g_w.h.moby_classes.count; ++k)
            if ((int32_t)g_w.moby_classes[k].class_id == m->class_id)
                break;
        if (k == g_w.h.moby_classes.count || g_w.moby_classes[k].mesh >= g_w.h.meshes.count)
            continue;
        memcpy(&world, m->matrix, sizeof world);
        D3DDevice_SetTransform(D3DTS_WORLD, &world);
        /* The chip keeps transformed vertices by index between draws: the same mesh again at
         * another matrix (or another mesh at the same stream) could reuse a vertex transformed
         * for the last one, a triangle reaching from there to here. */
        D3DDevice_FlushVertexCache();
        draw_mesh(&g_w.meshes[g_w.moby_classes[k].mesh], ~0u, 0);
        ++mobys_drawn;
    }

    /* Every 10 s: how the world went (the picture's rate, its cost, what it drew). */
    ++frames;
    spent += GetTickCount() - t0;
    if (report_at == 0)
        report_at = GetTickCount();
    if (GetTickCount() - report_at >= 10000) {
        char line[200];
        const DWORD span = GetTickCount() - report_at;
        _snprintf(line, sizeof line,
                  "world: %lu fps, %lu ms a frame drawing; %lu of %lu instances, %lu draws; %lu of %lu mobys",
                  (unsigned long)(frames * 1000 / span), (unsigned long)(spent / frames), (unsigned long)nvis,
                  (unsigned long)g_w.h.instances.count, (unsigned long)g_draws, (unsigned long)mobys_drawn,
                  (unsigned long)c->moby_count);
        line[sizeof line - 1] = 0;
        openrac_xbox_log_info(line);
        report_at = GetTickCount();
        frames = spent = 0;
    }

    /* What the 2D path expects: its own vertex format, no texture, its reversed depth. */
    D3DDevice_SetStreamSource(1, NULL, 0);
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    D3DDevice_SetRenderState(D3DRS_DEPTHCLIPCONTROL, depth_clip_was);
    D3DDevice_Clear(0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 0.0f, 0);
    D3DDevice_SetVertexShader(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
}
