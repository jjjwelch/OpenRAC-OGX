/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox picture: gs_view's frames drawn with Direct3D 8 on the console's render thread
 * (openrac/xbox_gs.h). Fixed function, pre-transformed vertices:
 *
 *   - colour: texel x vertex x 2 (MODULATE2X: the chip's 0x80 vertex colour is 1.0); alpha the
 *     same with the texture's alpha already doubled, or the vertex's alone doubled (TFACTOR white);
 *   - blend: the chip's (A - B) * C + D as factors and an equation (blend_of below), the back
 *     buffer holding the chip's alpha doubled, so DESTALPHA is its Ad;
 *   - alpha test against AREF doubled, the scissor through the Xbox's SetScissors, depth bigger
 *     nearer (cleared to 0, GREATEREQUAL);
 *   - off-screen targets: linear textures rendered into, then sampled (texel coordinates, clamped).
 *
 * The frame buffer's 512 x 448 is stretched to the 640 x 480 back buffer. */

#include <xtl.h>
#include <xgraphics.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_gs.h"

/* ---- The mailbox ---- */

typedef struct Frame {
    int width, height;
    openrac_gs_vertex *v;
    uint32_t nv, capv;
    openrac_gs_draw *d;
    uint32_t nd, capd;
    openrac_gs_target t[16];
    uint32_t nt;
    openrac_gs_world world;
} Frame;

typedef struct Upload {
    uint32_t id;
    int w, h;
    uint32_t *rgba;
    int argb; /* already the chip's order (B low): swizzled as it is */
} Upload;

static volatile LONG g_drawn; /* frames drawn (openrac_xbox_gs_drawn) */

static CRITICAL_SECTION g_box;
static volatile LONG g_box_ready;
/* Two frames, handed over by swapping pointers: a frame holds the world and its joint palettes
 * (some 100 KB), which copied through the stack overflowed the render thread's (boot51-54: a black
 * screen at the first picture). */
static Frame g_frame_a, g_frame_b;
static Frame *g_next_p = &g_frame_a, *g_now_p = &g_frame_b;
#define g_next (*g_next_p)
#define g_now (*g_now_p)
static int g_next_fresh;
static DWORD g_last_submit;
static Upload *g_uploads;
static uint32_t g_nup, g_capup;
static uint32_t *g_evicts;
static uint32_t g_nev, g_capev;

/* 0: not made, 2: being made, 1: ready. */
static void box_init(void) {
    if (InterlockedCompareExchange((LONG *)&g_box_ready, 2, 0) == 0) {
        InitializeCriticalSection(&g_box);
        InterlockedExchange((LONG *)&g_box_ready, 1);
    }
    while (g_box_ready != 1)
        Sleep(1); /* not 0: that gives way only to equal or higher priority (new_cache.cpp) */
}

static int grow(void **p, uint32_t *cap, uint32_t need, size_t item) {
    if (need <= *cap)
        return 1;
    {
        uint32_t c = *cap ? *cap : 256;
        void *q;
        while (c < need)
            c *= 2;
        q = realloc(*p, c * item);
        if (!q)
            return 0;
        *p = q;
        *cap = c;
    }
    return 1;
}

/* Queues a picture for a texture, taking the buffer (malloc'd). A newer picture for the same
 * texture replaces one still waiting: only the latest is worth the chip's time (a movie's frames
 * pile up otherwise while the picture is behind). */
static void queue_upload(uint32_t id, int width, int height, uint32_t *buffer, int argb) {
    uint32_t i;
    box_init();
    EnterCriticalSection(&g_box);
    for (i = 0; i < g_nup; ++i) {
        if (g_uploads[i].id == id) {
            uint32_t *old = g_uploads[i].rgba;
            g_uploads[i].w = width;
            g_uploads[i].h = height;
            g_uploads[i].rgba = buffer;
            g_uploads[i].argb = argb;
            LeaveCriticalSection(&g_box);
            free(old);
            return;
        }
    }
    if (grow((void **)&g_uploads, &g_capup, g_nup + 1, sizeof(Upload))) {
        g_uploads[g_nup].id = id;
        g_uploads[g_nup].w = width;
        g_uploads[g_nup].h = height;
        g_uploads[g_nup].rgba = buffer;
        g_uploads[g_nup].argb = argb;
        ++g_nup;
        buffer = NULL;
    }
    LeaveCriticalSection(&g_box);
    free(buffer);
}

void openrac_xbox_gs_upload(uint32_t id, int width, int height, const uint32_t *rgba) {
    size_t bytes = (size_t)width * (size_t)height * 4;
    uint32_t *copy = (uint32_t *)malloc(bytes);
    if (!copy)
        return;
    memcpy(copy, rgba, bytes);
    queue_upload(id, width, height, copy, 0);
}

void openrac_xbox_gs_upload_argb(uint32_t id, int width, int height, uint32_t *argb) {
    queue_upload(id, width, height, argb, 1);
}

int openrac_xbox_gs_waiting(void) {
    int waiting;
    box_init();
    EnterCriticalSection(&g_box);
    waiting = g_next_fresh;
    /* A producer that skips its frame is still alive: the picture takes no news for 2 s as the
     * game having stopped and leaves the waiting frame untaken, and each then waited on the other
     * (boot62: the log screen instead of Veldin). */
    if (waiting)
        g_last_submit = GetTickCount();
    LeaveCriticalSection(&g_box);
    return waiting;
}

uint32_t openrac_xbox_gs_drawn(void) {
    return (uint32_t)g_drawn;
}

void openrac_xbox_gs_evict(uint32_t id) {
    box_init();
    EnterCriticalSection(&g_box);
    if (grow((void **)&g_evicts, &g_capev, g_nev + 1, sizeof(uint32_t)))
        g_evicts[g_nev++] = id;
    LeaveCriticalSection(&g_box);
}

void openrac_xbox_gs_submit(int width, int height, const openrac_gs_vertex *vertices, uint32_t vertex_count,
                            const openrac_gs_draw *draws, uint32_t draw_count,
                            const openrac_gs_target *targets, uint32_t target_count,
                            const openrac_gs_world *world) {
    box_init();
    EnterCriticalSection(&g_box);
    if (grow((void **)&g_next.v, &g_next.capv, vertex_count, sizeof(openrac_gs_vertex))
        && grow((void **)&g_next.d, &g_next.capd, draw_count, sizeof(openrac_gs_draw))) {
        g_next.width = width;
        g_next.height = height;
        memcpy(g_next.v, vertices, vertex_count * sizeof(openrac_gs_vertex));
        g_next.nv = vertex_count;
        memcpy(g_next.d, draws, draw_count * sizeof(openrac_gs_draw));
        g_next.nd = draw_count;
        g_next.nt = target_count < 16 ? target_count : 16;
        memcpy(g_next.t, targets, g_next.nt * sizeof(openrac_gs_target));
        if (world)
            g_next.world = *world;
        else
            g_next.world.world_at = -1;
        g_next_fresh = 1;
        g_last_submit = GetTickCount();
    }
    LeaveCriticalSection(&g_box);
}

/* ---- Textures, by id ---- */

typedef struct Tex {
    uint32_t id; /* 0: free */
    D3DTexture *tex;
    int w, h;
} Tex;

static Tex *g_tex;
static uint32_t g_tex_cap; /* a power of two */
static uint32_t g_tex_used;

static Tex *tex_find(uint32_t id, int add) {
    uint32_t i;
    if (g_tex_cap == 0 || (add && (g_tex_used + 1) * 2 > g_tex_cap)) {
        /* Grow and rehash. */
        uint32_t old_cap = g_tex_cap, k;
        Tex *old = g_tex;
        g_tex_cap = g_tex_cap ? g_tex_cap * 2 : 1024;
        g_tex = (Tex *)calloc(g_tex_cap, sizeof(Tex));
        g_tex_used = 0;
        for (k = 0; k < old_cap; ++k)
            if (old[k].id) {
                Tex *n = tex_find(old[k].id, 1);
                *n = old[k];
            }
        free(old);
    }
    for (i = (id * 2654435761u) & (g_tex_cap - 1);; i = (i + 1) & (g_tex_cap - 1)) {
        if (g_tex[i].id == id)
            return &g_tex[i];
        if (g_tex[i].id == 0) {
            if (!add)
                return NULL;
            g_tex[i].id = id;
            ++g_tex_used;
            return &g_tex[i];
        }
    }
}

static void tex_remove(uint32_t id) {
    Tex *t = tex_find(id, 0);
    uint32_t i, j;
    if (!t)
        return;
    if (t->tex)
        D3DResource_Release((D3DResource *)t->tex);
    /* Backward-shift deletion keeps the probe chains whole. */
    i = (uint32_t)(t - g_tex);
    t->id = 0;
    t->tex = NULL;
    --g_tex_used;
    for (j = (i + 1) & (g_tex_cap - 1); g_tex[j].id; j = (j + 1) & (g_tex_cap - 1)) {
        Tex moved = g_tex[j];
        g_tex[j].id = 0;
        g_tex[j].tex = NULL;
        --g_tex_used;
        *tex_find(moved.id, 1) = moved;
    }
}

static uint32_t *g_swz;
static uint32_t g_swz_cap;

static void tex_upload(const Upload *u) {
    Tex *t;
    D3DLOCKED_RECT lr;
    uint32_t n = (uint32_t)u->w * (uint32_t)u->h, i;

    /* Swizzled textures are powers of two; gs_view makes no other (a picture of another size
     * would be: no game this builds sends one). */
    if (u->w <= 0 || u->h <= 0 || (u->w & (u->w - 1)) || (u->h & (u->h - 1)))
        return;
    t = tex_find(u->id, 1);

    if (t->tex && (t->w != u->w || t->h != u->h)) {
        D3DResource_Release((D3DResource *)t->tex);
        t->tex = NULL;
    }
    if (!t->tex) {
        if (FAILED(D3DDevice_CreateTexture(u->w, u->h, 1, 0, D3DFMT_A8R8G8B8, 0, &t->tex))) {
            t->tex = NULL;
            return;
        }
        t->w = u->w;
        t->h = u->h;
    }
    const uint32_t *from = u->rgba;
    if (!u->argb) {
        if (!grow((void **)&g_swz, &g_swz_cap, n, 4))
            return;
        /* RGBA (R low) to ARGB (B low). */
        for (i = 0; i < n; ++i) {
            uint32_t c = u->rgba[i];
            g_swz[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
        }
        from = g_swz;
    }
    D3DTexture_LockRect(t->tex, 0, &lr, NULL, 0);
    XGSwizzleRect(from, 0, NULL, lr.pBits, u->w, u->h, NULL, 4);
    D3DTexture_UnlockRect(t->tex, 0);
}

/* ---- Off-screen targets ---- */

typedef struct Target {
    uint32_t fbp;
    int w, h;
    D3DTexture *tex;
    D3DSurface *surf;
    DWORD cleared_frame;
} Target;

static Target g_targets[16];
static DWORD g_frame_no;

/* The snapshot (OPENRAC_GS_SNAPSHOT): the screen's picture when the game last read its frame
 * buffer back, copied from the front buffer by the next frame drawn. */
void openrac_xbox_log_info(const char *text); /* xbox_main.cpp */
static D3DTexture *g_snap;
static D3DSurface *g_snap_surf;
static volatile LONG g_snap_wanted;

void openrac_xbox_gs_snapshot(void) {
    InterlockedExchange(&g_snap_wanted, 1);
}

/* The picture on the screen now (the last frame shown) into the snapshot. */
/* Made at the first frame and kept: 1.2 MB in one piece, which after a level's command buffers
 * are recorded the console may no longer have (boot90-94's grey pause screen). */
static void snapshot_make(void) {
    static int tried;
    if (g_snap || tried)
        return;
    tried = 1;
    if (FAILED(D3DDevice_CreateTexture(640, 480, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &g_snap))) {
        g_snap = NULL;
        openrac_xbox_log_info("picture: no memory for the paused screen's picture");
        return;
    }
    g_snap_surf = D3DTexture_GetSurfaceLevel2(g_snap, 0);
}

static void snapshot_take(void) {
    D3DSurface *front;
    snapshot_make();
    if (!g_snap)
        return;
    front = D3DDevice_GetBackBuffer2(-1);
    if (front) {
        D3DDevice_CopyRects(front, NULL, 0, g_snap_surf, NULL);
        D3DSurface_Release(front);
    }
}

static Target *target_of(uint32_t fbp, int w, int h, int make) {
    int i;
    for (i = 0; i < 16; ++i)
        if (g_targets[i].tex && g_targets[i].fbp == fbp && g_targets[i].w == w && g_targets[i].h == h)
            return &g_targets[i];
    if (!make)
        return NULL;
    for (i = 0; i < 16; ++i)
        if (!g_targets[i].tex) {
            Target *t = &g_targets[i];
            if (FAILED(D3DDevice_CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_LIN_A8R8G8B8, 0, &t->tex))) {
                t->tex = NULL;
                return NULL;
            }
            t->surf = D3DTexture_GetSurfaceLevel2(t->tex, 0);
            t->fbp = fbp;
            t->w = w;
            t->h = h;
            t->cleared_frame = 0;
            return t;
        }
    return NULL;
}

/* ---- Drawing ---- */

typedef struct BVertex {
    float x, y, z, rhw;
    DWORD colour;
    float u, v;
} BVertex;
#define BFVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)

static BVertex *g_bv;
static uint32_t g_bv_cap;

static DWORD factor_of(uint8_t c, int inverse) {
    switch (c) {
    case 0: return inverse ? D3DBLEND_INVSRCALPHA : D3DBLEND_SRCALPHA;
    case 1: return inverse ? D3DBLEND_INVDESTALPHA : D3DBLEND_DESTALPHA;
    default: return inverse ? D3DBLEND_INVCONSTANTALPHA : D3DBLEND_CONSTANTALPHA;
    }
}

/* The chip's (A - B) * C + D (A, B, D: 0 Cs, 1 Cd, 2 zero) as D3D's src * S op dst * D. */
static void set_blend(const openrac_gs_draw *d) {
    DWORD src = D3DBLEND_ONE, dst = D3DBLEND_ZERO, op = D3DBLENDOP_ADD;
    int on = d->blend;
    uint8_t a = d->a, b = d->b, c = d->c, dd = d->d;

    if (on) {
        if (a == 0 && b == 1 && dd == 1) {         /* (Cs - Cd) C + Cd */
            src = factor_of(c, 0);
            dst = factor_of(c, 1);
        } else if (a == 0 && b == 2 && dd == 1) {  /* Cs C + Cd */
            src = factor_of(c, 0);
            dst = D3DBLEND_ONE;
        } else if (a == 0 && b == 2 && dd == 2) {  /* Cs C */
            src = factor_of(c, 0);
            dst = D3DBLEND_ZERO;
        } else if (a == 1 && b == 0 && dd == 0) {  /* (Cd - Cs) C + Cs */
            src = factor_of(c, 1);
            dst = factor_of(c, 0);
        } else if (a == 2 && b == 0 && dd == 1) {  /* Cd - Cs C */
            src = factor_of(c, 0);
            dst = D3DBLEND_ONE;
            op = D3DBLENDOP_REVSUBTRACT;
        } else if (a == 1 && b == 2 && dd == 0) {  /* Cd C + Cs */
            src = D3DBLEND_ONE;
            dst = factor_of(c, 0);
        } else if (a == b && dd == 1) {            /* Cd */
            src = D3DBLEND_ZERO;
            dst = D3DBLEND_ONE;
        } else if (a == 1 && b == 2 && dd == 1) {  /* Cd (C + 1): brightened */
            src = D3DBLEND_DESTCOLOR;
            dst = D3DBLEND_ONE;
        } else {
            on = 0;
        }
    }
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, on);
    if (on) {
        D3DDevice_SetRenderState(D3DRS_SRCBLEND, src);
        D3DDevice_SetRenderState(D3DRS_DESTBLEND, dst);
        D3DDevice_SetRenderState(D3DRS_BLENDOP, op);
        if (c == 2) {
            DWORD fix = d->fix * 2u > 255u ? 255u : d->fix * 2u;
            D3DDevice_SetRenderState(D3DRS_BLENDCOLOR, (fix << 24) | 0xFFFFFFu);
        }
    }
}

static const DWORD kAlphaFunc[8] = {D3DCMP_NEVER, D3DCMP_ALWAYS, D3DCMP_LESS, D3DCMP_LESSEQUAL,
                                    D3DCMP_EQUAL, D3DCMP_GREATEREQUAL, D3DCMP_GREATER, D3DCMP_NOTEQUAL};
static const DWORD kDepthFunc[4] = {D3DCMP_NEVER, D3DCMP_ALWAYS, D3DCMP_GREATEREQUAL, D3DCMP_GREATER};

static void set_state(const openrac_gs_draw *d, int on_screen, float sx, float sy) {
    D3DRECT sc;
    DWORD write = 0;

    /* Texture and combiners. */
    if (d->texture) {
        D3DBaseTexture *bt = NULL;
        int linear_tex = 0;
        if (d->texture == OPENRAC_GS_SNAPSHOT) {
            bt = (D3DBaseTexture *)g_snap;
            linear_tex = 1;
        } else if (d->texture & 0x80000000u) {
            int i;
            for (i = 0; i < 16; ++i)
                if (g_targets[i].tex && g_targets[i].fbp == (d->texture & 0x7FFFFFFFu)) {
                    bt = (D3DBaseTexture *)g_targets[i].tex;
                    linear_tex = 1;
                }
        } else {
            Tex *t = tex_find(d->texture, 0);
            if (t)
                bt = (D3DBaseTexture *)t->tex;
        }
        D3DDevice_SetTexture(0, bt);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, d->tfx == 1 ? D3DTOP_SELECTARG1 : D3DTOP_MODULATE2X);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        if (d->tcc) {
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, d->tfx == 1 ? D3DTOP_SELECTARG1 : D3DTOP_MODULATE2X);
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        } else {
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE2X);
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
        }
        D3DDevice_SetTextureStageState(0, D3DTSS_MAGFILTER, d->linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        D3DDevice_SetTextureStageState(0, D3DTSS_MINFILTER, d->linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSU, (d->clamp_u || linear_tex) ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
        D3DDevice_SetTextureStageState(0, D3DTSS_ADDRESSV, (d->clamp_v || linear_tex) ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
    } else {
        D3DDevice_SetTexture(0, NULL);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        D3DDevice_SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE2X);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        D3DDevice_SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
    }

    set_blend(d);

    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, d->alpha_test);
    if (d->alpha_test) {
        DWORD ref = d->aref * 2u > 255u ? 255u : d->aref * 2u;
        D3DDevice_SetRenderState(D3DRS_ALPHAFUNC, kAlphaFunc[d->atst & 7]);
        D3DDevice_SetRenderState(D3DRS_ALPHAREF, ref);
    }

    if (on_screen && (d->depth_test || d->depth_write)) {
        D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
        D3DDevice_SetRenderState(D3DRS_ZFUNC, d->depth_test ? kDepthFunc[d->ztst & 3] : D3DCMP_ALWAYS);
        D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, d->depth_write);
    } else {
        D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    }

    if ((d->fbmsk & 0x00FFFFFFu) != 0x00FFFFFFu)
        write |= D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE;
    if ((d->fbmsk & 0xFF000000u) == 0)
        write |= D3DCOLORWRITEENABLE_ALPHA;
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, write);

    sc.x1 = (LONG)(d->sx0 * sx);
    sc.y1 = (LONG)(d->sy0 * sy);
    sc.x2 = (LONG)((d->sx1 + 1) * sx);
    sc.y2 = (LONG)((d->sy1 + 1) * sy);
    D3DDevice_SetScissors(1, FALSE, &sc);
}

int openrac_xbox_gs_render(void *device) {
    uint32_t nup = 0, nev = 0, i;
    Upload *ups = NULL;
    uint32_t *evs = NULL;
    D3DSurface *back, *depth;
    uint32_t cur_target = 0;
    float sx, sy;
    (void)device;

    box_init();
    EnterCriticalSection(&g_box);
    if (g_last_submit == 0 || GetTickCount() - g_last_submit > 30000) {
        LeaveCriticalSection(&g_box);
        return 0;
    }
    /* Frames have come and stopped for a while (the game loading between the intro and the
     * title): black, not the log, which comes back once they have stopped for 30 s. */
    if (GetTickCount() - g_last_submit > 2000) {
        LeaveCriticalSection(&g_box);
        D3DDevice_Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
        return 1;
    }
    if (g_next_fresh) {
        Frame *t = g_now_p;
        g_now_p = g_next_p;
        g_next_p = t;
        g_next_fresh = 0;
    }
    ups = g_uploads;
    nup = g_nup;
    g_uploads = NULL;
    g_nup = g_capup = 0;
    evs = g_evicts;
    nev = g_nev;
    g_evicts = NULL;
    g_nev = g_capev = 0;
    LeaveCriticalSection(&g_box);

    for (i = 0; i < nev; ++i)
        tex_remove(evs[i]);
    free(evs);
    for (i = 0; i < nup; ++i) {
        tex_upload(&ups[i]);
        free(ups[i].rgba);
    }
    free(ups);

    ++g_frame_no;
    back = D3DDevice_GetBackBuffer2(0);
    depth = D3DDevice_GetDepthStencilSurface2();

    /* The frame buffer's pixels to the back buffer's. */
    sx = 640.0f / (float)(g_now.width > 0 ? g_now.width : 512);
    sy = 480.0f / (float)(g_now.height > 0 ? g_now.height : 448);

    /* Back-buffer vertices for the whole frame (screen draws scaled; target draws as they are). */
    if (!grow((void **)&g_bv, &g_bv_cap, g_now.nv, sizeof(BVertex))) {
        D3DSurface_Release(back);
        if (depth)
            D3DSurface_Release(depth);
        return 1;
    }

    snapshot_make();
    /* The game read its frame buffer back since the last frame: what the screen shows now kept. */
    if (InterlockedExchange(&g_snap_wanted, 0))
        snapshot_take();
    D3DDevice_SetRenderTarget(back, depth);
    D3DDevice_Clear(0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 0.0f, 0);
    D3DDevice_BeginScene();
    D3DDevice_SetVertexShader(BFVF);
    D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    D3DDevice_SetRenderState(D3DRS_LIGHTING, FALSE);
    D3DDevice_SetRenderState(D3DRS_TEXTUREFACTOR, 0xFFFFFFFFu);
    D3DDevice_SetRenderState(D3DRS_DITHERENABLE, FALSE);
    D3DDevice_SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

    {
        /* About 1.5 s of frames with no world (the intro movies): the level's memory goes back. */
        static uint32_t without_world;
        if (g_now.world.world_at >= 0)
            without_world = 0;
        else if (++without_world == 90 && 0)
            openrac_xbox_world_idle(); /* off: loading the title's scene a second time (back from
                                        * the demo movie) froze the Xbox (boot60, boot63); the
                                        * scene stays until a level replaces it */
    }
    for (i = 0; i <= g_now.nd; ++i) {
        const openrac_gs_draw *d;
        /* The world, where the frame's draws put it (after its clear). */
        if (g_now.world.world_at >= 0 && (uint32_t)g_now.world.world_at == i) {
            if (cur_target != 0) {
                D3DDevice_SetRenderTarget(back, depth);
                cur_target = 0;
            }
            openrac_xbox_world_render(&g_now.world);
        }
        if (i == g_now.nd)
            break;
        d = &g_now.d[i];
        const int on_screen = d->target == 0;
        float vx = on_screen ? sx : 1.0f, vy = on_screen ? sy : 1.0f;
        float tu = 1.0f, tv = 1.0f;
        uint32_t k;
        Target *tg = NULL;

        /* The draw's target. */
        if (d->target != cur_target) {
            if (on_screen) {
                D3DDevice_SetRenderTarget(back, depth);
            } else {
                uint32_t j;
                for (j = 0; j < g_now.nt; ++j)
                    if (g_now.t[j].fbp + 1 == d->target)
                        tg = target_of(g_now.t[j].fbp, g_now.t[j].width, g_now.t[j].height, 1);
                if (!tg)
                    continue;
                D3DDevice_SetRenderTarget(tg->surf, NULL);
                if (tg->cleared_frame != g_frame_no) {
                    D3DDevice_Clear(0, NULL, D3DCLEAR_TARGET, 0, 0.0f, 0);
                    tg->cleared_frame = g_frame_no;
                }
            }
            cur_target = d->target;
        }
        /* A target or the snapshot sampled: a linear texture, addressed in texels. */
        if (d->texture == OPENRAC_GS_SNAPSHOT) {
            if (!g_snap)
                continue; /* none taken: the draws over it show on the clear */
            tu = 640.0f;
            tv = 480.0f;
        } else if (d->texture & 0x80000000u) {
            uint32_t j;
            for (j = 0; j < 16; ++j)
                if (g_targets[j].tex && g_targets[j].fbp == (d->texture & 0x7FFFFFFFu)) {
                    tu = (float)g_targets[j].w;
                    tv = (float)g_targets[j].h;
                }
        }

        set_state(d, on_screen, vx, vy);
        for (k = 0; k < d->count; ++k) {
            const openrac_gs_vertex *s = &g_now.v[d->first + k];
            BVertex *b = &g_bv[d->first + k];
            uint32_t c = s->rgba;
            b->x = s->x * vx;
            b->y = s->y * vy;
            b->z = s->z;
            b->rhw = s->q != 0.0f ? s->q : 1.0f;
            b->colour = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
            b->u = s->u * tu;
            b->v = s->v * tv;
        }
        D3DDevice_DrawVerticesUP(d->lines ? D3DPT_LINELIST : D3DPT_TRIANGLELIST, d->count,
                                 &g_bv[d->first], sizeof(BVertex));
    }

    if (cur_target != 0)
        D3DDevice_SetRenderTarget(back, depth);
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    D3DDevice_SetScissors(0, FALSE, NULL);
    D3DDevice_EndScene();
    D3DSurface_Release(back);
    if (depth)
        D3DSurface_Release(depth);
    InterlockedIncrement(&g_drawn);
    return 1;
}
