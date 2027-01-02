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

#include <xmmintrin.h>
#include <xtl.h>
#include <xgraphics.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openrac/xbox_wide.h"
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
    openrac_gs_strip_vertex *sv; /* the world's strip vertices: world.strip_vertices points here */
    uint32_t capsv;
    long blank, show; /* its tick's; a movie's, the one to be seen at (pace.c) */
} Frame;

typedef struct Upload {
    uint32_t id;
    int w, h;
    uint32_t *rgba;
    int argb; /* 1: already the chip's order (B low): swizzled as it is; 2: YUY2, a movie's frame */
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
/* Their worlds' quads and joints (and, below, the kept picture's). */
static openrac_gs_quad g_quads_of[3][OPENRAC_GS_QUADS];
static float g_joints_of[3][OPENRAC_GS_JOINTS][12];
/* The picture has nothing to draw: it waits for a frame (fresh_wait). */
static volatile LONG g_idle;
/* When it took its frame, and how long one takes it (from one to where it looks for the next). */
static volatile DWORD g_busy_since, g_busy_ms;
static HANDLE g_fresh_event;
static DWORD g_last_submit;
static Upload *g_uploads;
static uint32_t g_nup, g_capup;
static uint32_t *g_evicts;
static uint32_t g_nev, g_capev;

/* 0: not made, 2: being made, 1: ready. */
static void box_init(void) {
    if (InterlockedCompareExchange((LONG *)&g_box_ready, 2, 0) == 0) {
        InitializeCriticalSection(&g_box);
        g_fresh_event = CreateEvent(NULL, FALSE, FALSE, NULL);
        g_frame_a.world.quads = g_quads_of[0];
        g_frame_a.world.joints = g_joints_of[0];
        g_frame_b.world.quads = g_quads_of[1];
        g_frame_b.world.joints = g_joints_of[1];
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

void openrac_xbox_gs_upload_yuy2(uint32_t id, int width, int height, uint8_t *yuy2) {
    queue_upload(id, width, height, (uint32_t *)yuy2, 2);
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

/* A drawn tick's frame is sent a tick from now: it is worth drawing when the picture will have
 * taken the one waiting by then, going by how long its last few frames took. */
int openrac_xbox_gs_behind(void) {
    DWORD spent, left;
    if (!openrac_xbox_gs_waiting() || g_idle)
        return 0;
    spent = GetTickCount() - g_busy_since;
    left = spent < g_busy_ms ? g_busy_ms - spent : g_busy_ms / 4;
    return left > 12;
}

void openrac_xbox_yield_ms(unsigned ms) {
    Sleep(ms);
}

uint32_t openrac_xbox_gs_drawn(void) {
    return (uint32_t)g_drawn;
}

void openrac_xbox_gs_evict(uint32_t id) {
    uint32_t i;
    box_init();
    EnterCriticalSection(&g_box);
    /* A picture still waiting to be sent goes with it: sent after, nothing would ever let its
     * texture go, and one there was no memory for was kept and tried for ever (boot108: every byte
     * of the console's memory in the end). */
    for (i = 0; i < g_nup;) {
        if (g_uploads[i].id == id) {
            free(g_uploads[i].rgba);
            g_uploads[i] = g_uploads[--g_nup];
        } else {
            ++i;
        }
    }
    if (grow((void **)&g_evicts, &g_capev, g_nev + 1, sizeof(uint32_t)))
        g_evicts[g_nev++] = id;
    LeaveCriticalSection(&g_box);
}

/* The picture the game keeps of its world: asked for; 1 its world is in g_snap_world, 2 the last one
 * drawn will do. The world is kept apart, as its frame may never be drawn (another comes first), and
 * the one drawn last is a tick too old: Ratchet, hidden as the vendor opens, was in it. */
static volatile LONG g_snap_wanted, g_snap_due;
static openrac_gs_world g_snap_world;
static openrac_gs_strip_vertex *g_snap_sv;
static uint32_t g_snap_capsv;

/* Room for `need` strip vertices, what was there not kept: by the thousand, not doubled as grow does
 * (there are four of these, and Gaspar has under a megabyte free). */
static int strip_room(openrac_gs_strip_vertex **sv, uint32_t *cap, uint32_t need) {
    if (need == 0) /* the kept sheets alone: some place all the same, none is for no strips */
        need = 1;
    if (need <= *cap)
        return 1;
    free(*sv);
    *cap = 0;
    need = (need + 1023u) & ~1023u;
    *sv = (openrac_gs_strip_vertex *)malloc(need * sizeof **sv);
    if (!*sv)
        return 0;
    *cap = need;
    return 1;
}

/* A long list to where it is read later and by the other thread: past the processor's small cache, which
 * would read the old bytes there in first and carry the new ones out again after. */
static void copy_far(void *to, const void *from, size_t n) {
    char *d = (char *)to;
    const char *s = (const char *)from;
    if (n >= 1024 && ((uintptr_t)d & 3) == 0) {
        const size_t head = (0u - (uintptr_t)d) & 15u;
        memcpy(d, s, head);
        d += head;
        s += head;
        n -= head;
        for (; n >= 32; n -= 32, d += 32, s += 32) {
            _mm_prefetch(s + 160, _MM_HINT_NTA);
            _mm_stream_ps((float *)d, _mm_loadu_ps((const float *)s));
            _mm_stream_ps((float *)(d + 16), _mm_loadu_ps((const float *)(s + 16)));
        }
        _mm_sfence();
    }
    memcpy(d, s, n);
}

/* A world copied: of its long lists (300 KB in all) only what is in use, and its strips' vertices
 * into the copy's own buffer; or, with `given`, that buffer exchanged for theirs. */
static void world_copy(openrac_gs_world *to, const openrac_gs_world *from, openrac_gs_strip_vertex **sv, uint32_t *cap,
                       openrac_gs_strip_vertex **given, uint32_t *given_cap) {
#define COPY_TO(field) memcpy(at, from_at, (size_t)((const char *)from->field - from_at))
    char *at = (char *)to;
    const char *from_at = (const char *)from;
    openrac_gs_quad *const quads = to->quads ? to->quads : g_quads_of[2];
    float (*const joints)[12] = to->joints ? to->joints : g_joints_of[2];
#define LIST(field, count)                                                                                             \
    do {                                                                                                               \
        COPY_TO(field);                                                                                                \
        copy_far(to->field, from->field, (size_t)(count) * sizeof from->field[0]);                                     \
        at = (char *)to->field + sizeof from->field;                                                                   \
        from_at = (const char *)from->field + sizeof from->field;                                                      \
    } while (0)
    LIST(mobys, from->moby_count < OPENRAC_GS_MOBYS ? from->moby_count : OPENRAC_GS_MOBYS);
    LIST(shrub_alpha, from->shrub_count < OPENRAC_GS_SHRUBS ? from->shrub_count : OPENRAC_GS_SHRUBS);
    LIST(own, from->own_count < OPENRAC_GS_OWN ? from->own_count : OPENRAC_GS_OWN);
    LIST(looks, from->look_count < OPENRAC_GS_LOOKS ? from->look_count : OPENRAC_GS_LOOKS);
    LIST(strips, from->strip_count < OPENRAC_GS_STRIPS ? from->strip_count : OPENRAC_GS_STRIPS);
    LIST(strip_spheres, from->strip_count < OPENRAC_GS_STRIPS ? from->strip_count : OPENRAC_GS_STRIPS);
    LIST(strip_sheets, from->strip_count < OPENRAC_GS_STRIPS ? from->strip_count : OPENRAC_GS_STRIPS);
    memcpy(at, from_at, (size_t)((const char *)(from + 1) - from_at));
#undef LIST
#undef COPY_TO
    /* The particles and the poses, most of it all: taken, and the old ones given back to be written over
     * (gs_hooks.cpp makes both anew for every frame it hands over). */
    if (given) {
        openrac_gs_world *giver = (openrac_gs_world *)from;
        giver->quads = quads;
        giver->joints = joints;
    } else {
        to->quads = quads;
        to->joints = joints;
        copy_far(quads, from->quads, (size_t)(from->quad_count < OPENRAC_GS_QUADS ? from->quad_count : OPENRAC_GS_QUADS) * sizeof *quads);
        copy_far(joints, from->joints, (size_t)(from->joint_count < OPENRAC_GS_JOINTS ? from->joint_count : OPENRAC_GS_JOINTS) * sizeof *joints);
    }
    to->strip_vertices = NULL;
    if (from->strip_count && from->strip_vertices && given && *given == from->strip_vertices) {
        openrac_gs_strip_vertex *was = *sv;
        const uint32_t was_cap = *cap;
        *sv = *given;
        *cap = *given_cap;
        *given = was;
        *given_cap = was_cap;
        to->strip_vertices = *sv;
    } else if (from->strip_count && from->strip_vertices
        && strip_room(sv, cap, from->strip_vertex_count)) {
        copy_far(*sv, from->strip_vertices, from->strip_vertex_count * sizeof(openrac_gs_strip_vertex));
        to->strip_vertices = *sv;
    } else {
        to->strip_count = to->strip_vertex_count = 0;
    }
}

/* The game's strips (water, seas) are sent by its objects' updates. The pause menu stops those some
 * frames before it reads the picture it keeps: the last strips there were are put aside as they stop
 * coming, and go into that picture, or its sea is missing. */
static struct {
    openrac_gs_strip_vertex *sv;
    uint32_t cap, count, vertices, at;
    int level;
    openrac_gs_draw strips[OPENRAC_GS_STRIPS];
    float spheres[OPENRAC_GS_STRIPS][4];
    char sheets[sizeof ((openrac_gs_world *)0)->strip_sheets];
} g_strips_kept;
static uint32_t g_submits;
#define STRIPS_KEPT 30 /* frames */

static void keep_strips(const openrac_gs_world *coming) {
    const openrac_gs_world *last = g_next_fresh ? &g_next.world : &g_now.world;
    ++g_submits;
    if (coming->strip_count || !last->strip_count || !last->strip_vertices || last->world_at < 0
        || !strip_room(&g_strips_kept.sv, &g_strips_kept.cap, last->strip_vertex_count))
        return;
    memcpy(g_strips_kept.sv, last->strip_vertices, last->strip_vertex_count * sizeof *g_strips_kept.sv);
    memcpy(g_strips_kept.strips, last->strips, last->strip_count * sizeof last->strips[0]);
    memcpy(g_strips_kept.spheres, last->strip_spheres, last->strip_count * sizeof last->strip_spheres[0]);
    memcpy(g_strips_kept.sheets, last->strip_sheets, last->strip_count * sizeof last->strip_sheets[0]);
    g_strips_kept.count = last->strip_count;
    g_strips_kept.vertices = last->strip_vertex_count;
    g_strips_kept.level = last->level;
    g_strips_kept.at = g_submits;
}

static void snap_strips(void) {
    if (g_snap_world.strip_count || !g_strips_kept.count || g_strips_kept.level != g_snap_world.level
        || g_submits - g_strips_kept.at > STRIPS_KEPT
        || !strip_room(&g_snap_sv, &g_snap_capsv, g_strips_kept.vertices))
        return;
    memcpy(g_snap_sv, g_strips_kept.sv, g_strips_kept.vertices * sizeof *g_snap_sv);
    memcpy(g_snap_world.strips, g_strips_kept.strips, g_strips_kept.count * sizeof g_strips_kept.strips[0]);
    memcpy(g_snap_world.strip_spheres, g_strips_kept.spheres, g_strips_kept.count * sizeof g_strips_kept.spheres[0]);
    memcpy(g_snap_world.strip_sheets, g_strips_kept.sheets, g_strips_kept.count * sizeof g_snap_world.strip_sheets[0]);
    g_snap_world.strip_count = g_strips_kept.count;
    g_snap_world.strip_vertex_count = g_strips_kept.vertices;
    g_snap_world.strip_vertices = g_snap_sv;
}

static volatile LONG g_show;
void openrac_xbox_gs_show(long blank) {
    InterlockedExchange(&g_show, blank);
}

void openrac_xbox_gs_submit(int width, int height, const openrac_gs_vertex *vertices, uint32_t vertex_count,
                            const openrac_gs_draw *draws, uint32_t draw_count,
                            const openrac_gs_target *targets, uint32_t target_count,
                            const openrac_gs_world *world, openrac_gs_strip_vertex **strips, uint32_t *strips_room) {
    box_init();
    EnterCriticalSection(&g_box);
    if (grow((void **)&g_next.v, &g_next.capv, vertex_count, sizeof(openrac_gs_vertex))
        && grow((void **)&g_next.d, &g_next.capd, draw_count, sizeof(openrac_gs_draw))) {
        g_next.blank = openrac_xbox_pace_blank();
        g_next.show = InterlockedExchange(&g_show, 0);
        g_next.width = width;
        g_next.height = height;
        memcpy(g_next.v, vertices, vertex_count * sizeof(openrac_gs_vertex));
        g_next.nv = vertex_count;
        memcpy(g_next.d, draws, draw_count * sizeof(openrac_gs_draw));
        g_next.nd = draw_count;
        g_next.nt = target_count < 16 ? target_count : 16;
        memcpy(g_next.t, targets, g_next.nt * sizeof(openrac_gs_target));
        if (world)
            keep_strips(world);
        /* The game read its frame back: the first world after that is the one it read. */
        if (g_snap_wanted) {
            static int without;
            if (world && world->valid && world->world_at >= 0) {
                world_copy(&g_snap_world, world, &g_snap_sv, &g_snap_capsv, NULL, NULL);
                snap_strips();
                InterlockedExchange(&g_snap_due, 1);
                InterlockedExchange(&g_snap_wanted, 0);
                without = 0;
            } else if (++without >= 3) { /* none coming: the last one drawn */
                InterlockedExchange(&g_snap_due, 2);
                InterlockedExchange(&g_snap_wanted, 0);
                without = 0;
            }
        }
        if (world)
            world_copy(&g_next.world, world, &g_next.sv, &g_next.capsv, strips, strips_room);
        else
            g_next.world.world_at = -1;
        g_next_fresh = 1;
        g_last_submit = GetTickCount();
    }
    LeaveCriticalSection(&g_box);
    SetEvent(g_fresh_event);
}

/* The game is loading another level: the one drawn is let go, its memory back before the next
 * one's data and program ask for it (Novalis after Veldin ran out: boot107). The render thread does
 * it, at the start of its next picture; waited for, at most 3 s. No frame here still shows it. */
static volatile LONG g_release_wanted;
void openrac_xbox_gs_release_world(void) {
    const DWORD t0 = GetTickCount();
    box_init();
    InterlockedExchange(&g_release_wanted, 1);
    while (g_release_wanted && GetTickCount() - t0 < 3000)
        Sleep(1);
}

/* ---- Memory running short ---- */

uint32_t openrac_xbox_world_give_back(uint32_t bytes); /* world_d3d.c */
void openrac_xbox_world_remake(void);
int openrac_xbox_world_ready(int number);
static volatile LONG g_give_wanted, g_given;
static volatile DWORD g_render_thread;
#define MEMORY_LOW (2u * 1024u * 1024u) /* less free than this at a frame's start: some given back */

/* `bytes` could not be had: the drawing thread lets some of the level's command buffers go, at the
 * start of its next picture, waited for at most a second (the caller may hold what that thread is
 * waiting for). Returns whether any memory came back. */
int openrac_xbox_gs_make_room(size_t bytes) {
    const DWORD t0 = GetTickCount();
    if (g_render_thread == 0 || GetCurrentThreadId() == g_render_thread)
        return 0;
    InterlockedExchange(&g_given, 0);
    InterlockedExchange(&g_give_wanted, (LONG)(bytes + 1024u * 1024u));
    while (g_give_wanted && GetTickCount() - t0 < 1000)
        Sleep(1);
    return g_given != 0;
}

static void memory_keep(void) {
    const LONG wanted = g_give_wanted;
    MEMORYSTATUS ms;
    g_render_thread = GetCurrentThreadId();
    GlobalMemoryStatus(&ms);
    if (wanted || ms.dwAvailPhys < MEMORY_LOW) {
        const uint32_t need = MEMORY_LOW + 512u * 1024u;
        uint32_t bytes = ms.dwAvailPhys < need ? need - (uint32_t)ms.dwAvailPhys : 0;
        if (bytes < (uint32_t)wanted)
            bytes = (uint32_t)wanted;
        InterlockedExchange(&g_given, (LONG)openrac_xbox_world_give_back(bytes));
        InterlockedExchange(&g_give_wanted, 0);
    }
}

/* The first frame of a level just handed over: the game stops here until the level is read and its
 * picture is up, the sound with it. The game went on meanwhile (over a second for Kerwan): the ship
 * came down to its music behind a black screen (boot116). At most 10 s. */
volatile LONG openrac_xbox_sound_hold;
/* The hold starts with the level's program, not with its first frame: the ticks between the two
 * begin the landing's sounds, heard for a moment and cut (boot124). Nothing to be drawn after all
 * (a movie comes first, or the picture never does): let go by the movie or after EXPECT_MS. */
#define EXPECT_MS 8000
void openrac_xbox_log_info(const char *text); /* xbox_main.cpp */
static volatile LONG g_expected;
static DWORD g_expected_at;
void openrac_xbox_gs_expect_level(int level) {
    if (level < 0 || openrac_xbox_world_number() == level)
        return;
    g_expected_at = GetTickCount();
    InterlockedExchange(&g_expected, 1);
    InterlockedExchange(&openrac_xbox_sound_hold, 1);
    openrac_xbox_log_info("sound: held for the level's first picture");
}

void openrac_xbox_gs_expect_nothing(const char *why) {
    char text[96];
    if (!InterlockedExchange(&g_expected, 0))
        return;
    InterlockedExchange(&openrac_xbox_sound_hold, 0);
    snprintf(text, sizeof text, "sound: let go after %u ms (%s)", (unsigned)(GetTickCount() - g_expected_at), why);
    openrac_xbox_log_info(text);
}

void openrac_xbox_gs_expect_check(void) {
    if (g_expected && GetTickCount() - g_expected_at > EXPECT_MS)
        openrac_xbox_gs_expect_nothing("no picture came");
}

void openrac_xbox_gs_await_level(int level) {
    const DWORD t0 = GetTickCount();
    LONG drawn;
    if (level < 0)
        return;
    if (openrac_xbox_world_ready(level)) {
        openrac_xbox_gs_expect_nothing("the picture was there");
        return;
    }
    if (InterlockedExchange(&g_expected, 0))
        openrac_xbox_log_info("sound: the level's first frame handed over");
    InterlockedExchange(&openrac_xbox_sound_hold, 1);
    while (!openrac_xbox_world_ready(level) && GetTickCount() - t0 < 10000)
        Sleep(2);
    drawn = g_drawn;
    while (g_drawn == drawn && GetTickCount() - t0 < 10000)
        Sleep(1);
    InterlockedExchange(&openrac_xbox_sound_hold, 0);
}

/* ---- Textures, by id ---- */

typedef struct Tex {
    uint32_t id; /* 0: free */
    D3DTexture *tex;
    int w, h;
    int at, order; /* its place in the pool (pool_take); order -1: a texture of Direct3D's own */
} Tex;

/* ---- The textures' own memory ----
 *
 * The chip reads a texture from one unbroken piece of memory. Asked of the system one by one as the
 * play went on, they found none a few minutes into Veldin, megabytes free but in crumbs: the words
 * of the messages and the bolt counter came and went, then stayed away (boot107, boot108). They
 * have three blocks of 1 MB from the start, shared out in halves (a buddy allocator). A place let
 * go is given out again only once the chip is done with the frames that read it. */
#define POOL_BLOCKS 3
#define POOL_ORDERS 11 /* 1 KB << 0 .. 1 MB */
#define POOL_UNITS (1 << (POOL_ORDERS - 1))
static uint8_t *g_pool[POOL_BLOCKS];
static uint8_t g_pool_free[POOL_BLOCKS][POOL_UNITS]; /* order + 1 where a free piece starts */
static uint32_t g_pool_used;                         /* KB */
typedef struct Gone {
    int at, order;
    uint32_t frame;
    D3DTexture *header;
} Gone;
static Gone *g_gone;
static uint32_t g_ngone, g_capgone, g_frame_no, g_live, g_outside;

static void pool_make(void) {
    static int tried;
    int i;
    if (tried)
        return;
    tried = 1;
    for (i = 0; i < POOL_BLOCKS; ++i) {
        g_pool[i] = (uint8_t *)XPhysicalAlloc(POOL_UNITS * 1024, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (g_pool[i])
            g_pool_free[i][0] = POOL_ORDERS;
    }
}

static int pool_find(int order) {
    int o, b, u;
    for (o = order; o < POOL_ORDERS; ++o)
        for (b = 0; b < POOL_BLOCKS; ++b)
            for (u = 0; u < POOL_UNITS; u += 1 << o)
                if (g_pool_free[b][u] == o + 1) {
                    g_pool_free[b][u] = 0;
                    while (o > order) { /* the other halves stay free */
                        --o;
                        g_pool_free[b][u + (1 << o)] = (uint8_t)(o + 1);
                    }
                    g_pool_used += 1u << order;
                    return b * POOL_UNITS + u;
                }
    return -1;
}

static void pool_give(int at, int order) {
    const int b = at / POOL_UNITS;
    int u = at % POOL_UNITS;
    g_pool_used -= 1u << order;
    while (order < POOL_ORDERS - 1 && g_pool_free[b][u ^ (1 << order)] == order + 1) {
        g_pool_free[b][u ^ (1 << order)] = 0;
        u &= ~(1 << order);
        ++order;
    }
    g_pool_free[b][u] = (uint8_t)(order + 1);
}

/* The places let go long enough ago, or with `all` every one, free again. */
static void pool_settle(int all) {
    uint32_t i, k = 0;
    if (all && g_ngone)
        D3DDevice_BlockUntilIdle();
    for (i = 0; i < g_ngone; ++i) {
        if (all || g_frame_no - g_gone[i].frame > 4) {
            pool_give(g_gone[i].at, g_gone[i].order);
            free(g_gone[i].header);
        } else {
            g_gone[k++] = g_gone[i];
        }
    }
    g_ngone = k;
}

/* Lets a texture's memory go. */
static void tex_drop(Tex *t) {
    if (!t->tex)
        return;
    D3DDevice_SetTexture(0, NULL); /* the device keeps no hold of its header */
    --g_live;
    if (t->order < 0) {
        --g_outside;
        D3DResource_Release((D3DResource *)t->tex);
    } else if (grow((void **)&g_gone, &g_capgone, g_ngone + 1, sizeof(Gone))) {
        g_gone[g_ngone].at = t->at;
        g_gone[g_ngone].order = t->order;
        g_gone[g_ngone].frame = g_frame_no;
        g_gone[g_ngone++].header = t->tex;
    } else {
        D3DDevice_BlockUntilIdle();
        pool_give(t->at, t->order);
        free(t->tex);
    }
    t->tex = NULL;
}

/* Memory for a w x h texture of 32 bits: from the pool, else of Direct3D's own. */
static int tex_make(Tex *t, int w, int h) {
    const uint32_t kb = ((uint32_t)w * (uint32_t)h * 4 + 1023) / 1024;
    int order = 0, at = -1;
    while ((1u << order) < kb)
        ++order;
    if (order < POOL_ORDERS) {
        at = pool_find(order);
        if (at < 0 && g_ngone) {
            pool_settle(1);
            at = pool_find(order);
        }
    }
    if (at >= 0) {
        t->tex = (D3DTexture *)calloc(1, sizeof(D3DTexture));
        if (!t->tex) {
            pool_give(at, order);
            return 0;
        }
        XGSetTextureHeader(w, h, 1, 0, D3DFMT_A8R8G8B8, 0, t->tex, 0, 0);
        D3DResource_Register((D3DResource *)t->tex, g_pool[at / POOL_UNITS] + (size_t)(at % POOL_UNITS) * 1024);
        t->at = at;
        t->order = order;
    } else {
        if (FAILED(D3DDevice_CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, 0, &t->tex))) {
            t->tex = NULL;
            return 0;
        }
        t->order = -1;
        ++g_outside;
    }
    ++g_live;
    return 1;
}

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
    tex_drop(t);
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

static int picture_upload(const Upload *u);

/* 0: no memory for the texture now (tried again with the next picture). */
static int tex_upload(const Upload *u) {
    Tex *t;
    D3DLOCKED_RECT lr;
    uint32_t n = (uint32_t)u->w * (uint32_t)u->h, i;

    if (u->argb == 2) {
        (void)picture_upload(u); /* or the one before stays */
        return 1;
    }
    /* Swizzled textures are powers of two; gs_view makes no other (a picture of another size
     * would be: no game this builds sends one). */
    if (u->w <= 0 || u->h <= 0 || (u->w & (u->w - 1)) || (u->h & (u->h - 1)))
        return 1;
    if (u->argb && picture_upload(u))
        return 1;
    t = tex_find(u->id, 1);

    if (t->tex && (t->w != u->w || t->h != u->h))
        tex_drop(t);
    if (!t->tex) {
        if (!tex_make(t, u->w, u->h))
            return 0;
        t->w = u->w;
        t->h = u->h;
    }
    const uint32_t *from = u->rgba;
    if (!u->argb) {
        if (!grow((void **)&g_swz, &g_swz_cap, n, 4))
            return 0;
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
    return 1;
}

/* ---- Off-screen targets ---- */

/* The game's small pictures (a menu box's text, the Ratchet or item in one), each a place on one of
 * two 512 x 512 sheets made at the first frame: a sheet each was 1 MB in one piece, and after the
 * second one Veldin's memory had no such piece left (boot105 and before: boxes and words all
 * white). Placed anew each frame, as big as the frame's scissors into them. */
#define SHEETS 2
#define SHEET 512
typedef struct Target {
    uint32_t fbp;
    int used;       /* in this frame's list */
    int x, y, w, h; /* its place on the sheet; w 0: no room */
    int sheet;
    int cleared;
} Target;
static D3DTexture *g_sheet[SHEETS];
static D3DSurface *g_sheet_surf[SHEETS];

/* The whole-screen picture (a movie's frame, the boot screens) the last sheet holds, by its
 * texture id; 0: none. A texture of its own is 1 MB in one piece, which a level leaves the console
 * without: the movies after Veldin were black (boot107). The sheet is there from the start, and
 * linear: the picture goes in as it is, not swizzled. The small pictures take it back. */
static uint32_t g_picture_id;
/* A movie's frame is in the same memory as YUY2, as big as the screen (two bytes a pixel, 600 KB of the
 * sheet's 1 MB); the chip makes the colours as it reads it. Its width and height; 0: not one. */
static D3DTexture g_picture_yuy2;
static int g_picture_w, g_picture_h;
static int picture_upload(const Upload *u) {
    D3DTexture *sheet = g_sheet[SHEETS - 1];
    D3DLOCKED_RECT lr;
    int y;
    if (!sheet)
        return 0;
    if (u->argb == 2) {
        if (u->w * 2 * u->h > SHEET * SHEET * 4 || u->w % 32 != 0)
            return 0;
        lr.pBits = NULL;
        D3DTexture_LockRect(sheet, 0, &lr, NULL, 0); /* (waits for the chip to be done with the one before) */
        if (!lr.pBits)
            return 0;
        memcpy(lr.pBits, u->rgba, (size_t)u->w * u->h * 2);
        D3DTexture_UnlockRect(sheet, 0);
        XGSetTextureHeader(u->w, u->h, 1, 0, D3DFMT_YUY2, 0, &g_picture_yuy2, 0, u->w * 2);
        D3DResource_Register((D3DResource *)&g_picture_yuy2, lr.pBits);
        g_picture_w = u->w;
        g_picture_h = u->h;
        g_picture_id = u->id;
        return 1;
    }
    if (u->w > SHEET || u->h > SHEET)
        return 0;
    g_picture_w = g_picture_h = 0;
    lr.pBits = NULL;
    D3DTexture_LockRect(sheet, 0, &lr, NULL, 0);
    if (!lr.pBits)
        return 0;
    for (y = 0; y < u->h; ++y)
        memcpy((uint8_t *)lr.pBits + (size_t)y * lr.Pitch, u->rgba + (size_t)y * u->w, (size_t)u->w * 4);
    D3DTexture_UnlockRect(sheet, 0);
    g_picture_id = u->id;
    return 1;
}

static Target g_targets[16];

volatile int openrac_xbox_movie_wide;

/* The snapshot (OPENRAC_GS_SNAPSHOT): the screen's picture when the game last read its frame
 * buffer back, copied from the front buffer by the next frame drawn. */
void openrac_xbox_log_info(const char *text); /* xbox_main.cpp */
static D3DTexture *g_snap;
static D3DSurface *g_snap_surf;

/* Around a read back of what is on the screen already (the pause menu's): the last world sent is
 * kept, and the read's own asking (openrac_xbox_gs_snapshot, for each of its tiles) left out. The
 * next world is seen by the menu's camera, somewhere under the level (boot111). */
static int g_snap_shown;
void openrac_xbox_gs_snapshot_shown(int on) {
    g_snap_shown = on;
    if (!on)
        return;
    box_init();
    EnterCriticalSection(&g_box);
    {
        const openrac_gs_world *last = g_next_fresh ? &g_next.world : g_now_p ? &g_now.world : NULL;
        const int whole = last && last->valid && last->world_at >= 0;
        if (whole) {
            world_copy(&g_snap_world, last, &g_snap_sv, &g_snap_capsv, NULL, NULL);
            snap_strips();
        }
        InterlockedExchange(&g_snap_wanted, 0);
        InterlockedExchange(&g_snap_due, whole ? 1 : 2);
    }
    LeaveCriticalSection(&g_box);
}

void openrac_xbox_gs_snapshot(void) {
    if (g_snap_shown)
        return;
    InterlockedExchange(&g_snap_wanted, 1);
}

int openrac_xbox_gs_snapshot_wanted(void) {
    return g_snap_wanted != 0;
}

/* The depth buffer the small pictures' mobys are drawn with (a menu's Ratchet, an item): 512 KB,
 * made at the first frame with the snapshot. */
static D3DSurface *g_small_depth;

/* The picture on the screen now (the last frame shown) into the snapshot. */
/* Made at the first frame and kept: 1.2 MB in one piece, which after a level's command buffers
 * are recorded the console may no longer have (boot90-94's grey pause screen). */
/* The kept picture made black: its memory comes with whatever was in it, and the game may put it up
 * before it has kept one. */
static void snapshot_clear(void) {
    D3DLOCKED_RECT lr;
    lr.pBits = NULL;
    D3DTexture_LockRect(g_snap, 0, &lr, NULL, 0);
    if (lr.pBits)
        memset(lr.pBits, 0, (size_t)lr.Pitch * 480);
    D3DTexture_UnlockRect(g_snap, 0);
}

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
    snapshot_clear();
    {
        int i;
        for (i = 0; i < SHEETS; ++i) {
            if (FAILED(D3DDevice_CreateTexture(SHEET, SHEET, 1, D3DUSAGE_RENDERTARGET, D3DFMT_LIN_A8R8G8B8, 0, &g_sheet[i]))) {
                g_sheet[i] = NULL;
                openrac_xbox_log_info("picture: no memory for a sheet of the menus' small pictures");
                continue;
            }
            g_sheet_surf[i] = D3DTexture_GetSurfaceLevel2(g_sheet[i], 0);
        }
    }
    if (FAILED(D3DDevice_CreateDepthStencilSurface(512, 512, D3DFMT_LIN_D16, D3DMULTISAMPLE_NONE, &g_small_depth))) {
        g_small_depth = NULL;
        openrac_xbox_log_info("picture: no memory for the menus' small pictures' depth");
    }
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

static Target *target_of(uint32_t fbp) {
    int i;
    for (i = 0; i < 16; ++i)
        if (g_targets[i].used && g_targets[i].fbp == fbp && g_targets[i].w)
            return &g_targets[i];
    return NULL;
}

/* This frame's pictures given their places: rows of them, the tallest first. */
static void targets_place(const openrac_gs_target *t, uint32_t nt, const openrac_gs_draw *d, uint32_t nd) {
    int x[SHEETS] = {0}, y[SHEETS] = {0}, row[SHEETS] = {0};
    uint32_t i, k;
    int done[16] = {0};
    memset(g_targets, 0, sizeof g_targets);
    if (nt > 16)
        nt = 16;
    for (k = 0; k < nt; ++k) {
        g_targets[k].fbp = t[k].fbp;
        g_targets[k].used = 1;
    }
    for (i = 0; i < nd; ++i)
        for (k = 0; d[i].target && k < nt; ++k)
            if (g_targets[k].fbp + 1 == d[i].target) {
                const int w = d[i].sx1 + 1 > SHEET ? SHEET : d[i].sx1 + 1, h = d[i].sy1 + 1 > SHEET ? SHEET : d[i].sy1 + 1;
                if (w > g_targets[k].w) g_targets[k].w = w;
                if (h > g_targets[k].h) g_targets[k].h = h;
            }
    for (i = 0; i < nt; ++i) {
        int best = -1, s;
        Target *tg;
        for (k = 0; k < nt; ++k)
            if (!done[k] && (best < 0 || g_targets[k].h > g_targets[best].h
                             || (g_targets[k].h == g_targets[best].h && g_targets[k].w > g_targets[best].w)))
                best = (int)k;
        done[best] = 1;
        tg = &g_targets[best];
        for (s = 0; s < SHEETS; ++s) {
            if (!g_sheet[s])
                continue;
            if (x[s] + tg->w > SHEET) { /* the next row */
                x[s] = 0;
                y[s] += row[s];
                row[s] = 0;
            }
            if (y[s] + tg->h > SHEET)
                continue;
            tg->sheet = s;
            if (s == SHEETS - 1)
                g_picture_id = 0;
            tg->x = x[s];
            tg->y = y[s];
            x[s] += tg->w;
            if (tg->h > row[s])
                row[s] = tg->h;
            break;
        }
        if (s == SHEETS)
            tg->w = 0;
    }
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

/* Pictures cut from a sheet, and the filter.
 *
 * A letter is a 16x16 piece of a font's picture, with other letters right against it. The game sets
 * each piece half a pixel off the PS2's grid, so the PS2 reads the middles of the piece's own texels
 * and nothing past them. The back buffer has more pixels than the PS2's picture: the ones it has at a
 * piece's border read up to half a texel over it, and the filter brought in a line of the letter next
 * to it in the font (thin lines above, below and between the letters of the messages that scroll over
 * the play). So a piece's borders take the texels the PS2's own first and last pixels read. */

/* Whether six vertices are an upright rectangle, as the translator makes one of a sprite. */
static int is_piece(const openrac_gs_vertex *v) {
    return v[0].y == v[1].y && v[0].x == v[2].x && v[1].x == v[3].x && v[0].y == v[3].y && v[2].x == v[4].x
        && v[2].y == v[4].y && v[5].x == v[1].x && v[5].y == v[2].y && v[1].x > v[0].x && v[2].y > v[0].y
        && v[0].u == v[2].u && v[1].u == v[5].u && v[0].v == v[1].v && v[2].v == v[5].v && v[0].q == v[1].q
        && v[0].q == v[2].q && v[0].q == v[5].q;
}

/* The texture coordinates at the PS2's first and last pixels of a piece's side (from p0 to p1), kept to
 * the middles of the piece's own border texels: a page of text scrolls by parts of a pixel, and the
 * filter reaches over the border then too. (1/32 of a texel more, which the chip's pixels are off.) An
 * end that is the picture's own border, and clamped there, stays. n: the picture's texels. pixels:
 * drawn pixel for pixel, as in the menus' panels: those texels at those pixels, not already at the
 * piece's corners half a pixel before (boot139: letters half a texel narrower, and blurred for it, on
 * every tick but the ones where the text stood on whole pixels, which pulsed). */
static void piece_side(float p0, float p1, float t0, float t1, float n, int clamped, int pixels, float *a, float *b) {
    const float first = ceilf(p0), last = ceilf(p1) - 1.0f;
    const float step = (t1 - t0) / (p1 - p0);
    const float in = 0.53125f / n;
    float from = t0 + (first - p0) * step, to = t1 - (p1 - last) * step;
    if (last < first) {
        *a = t0;
        *b = t1;
        return;
    }
    if (t1 - t0 >= 4.0f / n) {
        from = from < t0 + in ? t0 + in : from;
        to = to > t1 - in ? t1 - in : to;
        if (pixels && last > first) {
            const float slope = (to - from) / (last - first);
            from -= (first - p0) * slope;
            to += (p1 - last) * slope;
        }
    }
    *a = clamped && (t0 <= 0.0f || t0 >= 1.0f) ? t0 : from;
    *b = clamped && (t1 <= 0.0f || t1 >= 1.0f) ? t1 : to;
}

/* Whether a draw is all pieces laid texel on pixel: read without the filter, which could only bring in
 * a little of what is next to them (the chip's pixels are 1/32 off the texels' middles). */
static int texel_on_pixel(const openrac_gs_draw *d, const openrac_gs_vertex *v, float w, float h) {
    uint32_t i;
    if (d->lines || d->count < 6 || d->count % 6)
        return 0;
    for (i = 0; i < d->count; i += 6, v += 6) {
        const float du = (v[1].u - v[0].u) * w, dv = (v[2].v - v[0].v) * h;
        const float ou = v[0].u * w - v[0].x, ov = v[0].v * h - v[0].y;
        if (!is_piece(v) || fabsf(du - (v[1].x - v[0].x)) > 0.01f || fabsf(dv - (v[2].y - v[0].y)) > 0.01f)
            return 0;
        /* The pixel's middle on the texel's: half apart, to the whole number. */
        if (fabsf(ou - floorf(ou) - 0.5f) > 0.01f || fabsf(ov - floorf(ov) - 0.5f) > 0.01f)
            return 0;
    }
    return 1;
}

/* The letters that move by parts of a pixel.
 *
 * Between two pixels, a letter's last row should fade out in one row of pixels as it comes in in the
 * next. Its rectangle has no next row: a "y", whose tail is in the last row of its piece, had that
 * row at full strength on one tick and at half on another (seen as a flicker of the tails while the
 * help menus' text goes up; the PS2 does the same). So a letter is drawn as three strips: its own
 * texels, middle to middle, and half a texel more on each side of either end, where its border row
 * fades to nothing. Up and down in the menus' panels, whose text goes up; left to right on the
 * screen itself, where the messages go across. */
static BVertex *g_soft;
static uint32_t g_soft_cap;

static int is_letter(const openrac_gs_vertex *v, const Tex *t) {
    const float texels = (v[1].u - v[0].u) * 256.0f, across = v[1].x - v[0].x;
    return t->w == 256 && t->h == 128 && is_piece(v)
        && (fabsf(texels - across) < 0.01f || (openrac_xbox_wide && fabsf(texels / OPENRAC_XBOX_WIDER - across) < 0.01f))
        && fabsf((v[2].v - v[0].v) * 128.0f - (v[2].y - v[0].y)) < 0.01f && v[2].y - v[0].y > 7.9f
        && v[2].y - v[0].y < 32.1f && texels > 3.9f;
}

/* b: the six vertices as they were filled in (u, v from piece_side), t0 and t1 the piece's own
 * coordinates along the side that is cut; to: eighteen. */
static void soft_piece(const BVertex *b, int across, float t0, float t1, float texel, BVertex *to) {
    const float p0 = across ? b[0].x : b[0].y, p1 = across ? b[1].x : b[2].y;
    const float half = 0.5f * (p1 - p0) * texel / (t1 - t0);
    const float p[4][2] = {{p0 - half, 0.0f}, {p0 + half, 1.0f}, {p1 - half, 1.0f}, {p1 + half, 0.0f}};
    const float in = 0.5f * texel;
    int k, i;
    for (k = 0; k < 3; ++k)
        for (i = 0; i < 6; ++i, ++to) {
            const int far_end = across ? (i == 1 || i == 3 || i == 5) : (i == 2 || i == 4 || i == 5);
            const float *at = p[k + far_end];
            const float t = k == 0 ? t0 + in : k == 2 ? t1 - in : far_end ? t1 - in : t0 + in;
            const uint32_t a = (uint32_t)((float)(b[i].colour >> 24) * at[1] + 0.5f);
            *to = b[i];
            to->colour = (b[i].colour & 0x00FFFFFFu) | (a << 24);
            if (across) {
                to->x = at[0];
                to->u = t;
            } else {
                to->y = at[0];
                to->v = t;
            }
        }
}

static void set_state(const openrac_gs_draw *d, int depth_wanted, int linear, float sx, float sy, int ox, int oy) {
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
            const Target *tg = target_of(d->texture & 0x7FFFFFFFu);
            if (tg) {
                bt = (D3DBaseTexture *)g_sheet[tg->sheet];
                linear_tex = 1;
            }
        } else if (d->texture == g_picture_id) {
            bt = g_picture_w ? (D3DBaseTexture *)&g_picture_yuy2 : (D3DBaseTexture *)g_sheet[SHEETS - 1];
            linear_tex = 1;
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
        D3DDevice_SetTextureStageState(0, D3DTSS_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        D3DDevice_SetTextureStageState(0, D3DTSS_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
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

    if (depth_wanted && (d->depth_test || d->depth_write)) {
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

    sc.x1 = (LONG)(d->sx0 * sx) + ox;
    sc.y1 = (LONG)(d->sy0 * sy) + oy;
    sc.x2 = (LONG)((d->sx1 + 1) * sx) + ox;
    sc.y2 = (LONG)((d->sy1 + 1) * sy) + oy;
    D3DDevice_SetScissors(1, FALSE, &sc);
}

int openrac_xbox_gs_quad_state(const openrac_gs_draw *state) {
    if (state->texture) {
        const Tex *t = tex_find(state->texture, 0);
        if (!t || !t->tex)
            return 0;
    }
    set_state(state, 0, state->linear, 1.0f, 1.0f, 0, 0);
    D3DDevice_SetScissors(0, FALSE, NULL);
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    D3DDevice_SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    D3DDevice_SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    D3DDevice_SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    /* Blended by its own alpha over what is there, where that is none (or a 255th) it changes nothing: not
     * drawn, and the picture not read and written for it (smoke's puffs are mostly their clear edges). */
    if (state->blend && !state->alpha_test && state->a == 0 && state->c == 0 && state->d == 1) {
        D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
        D3DDevice_SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
        D3DDevice_SetRenderState(D3DRS_ALPHAREF, 1);
    }
    return 1;
}

/* An upload there was no memory for, back in the queue for the next picture, unless the texture has
 * been sent anew or let go since. */
static void upload_again(Upload *u) {
    uint32_t i;
    int gone = 0;
    EnterCriticalSection(&g_box);
    for (i = 0; i < g_nup && !gone; ++i)
        gone = g_uploads[i].id == u->id;
    for (i = 0; i < g_nev && !gone; ++i)
        gone = g_evicts[i] == u->id;
    if (!gone && grow((void **)&g_uploads, &g_capup, g_nup + 1, sizeof(Upload))) {
        g_uploads[g_nup++] = *u;
        u->rgba = NULL;
    }
    LeaveCriticalSection(&g_box);
    free(u->rgba);
    u->rgba = NULL;
}

/* The game read its frame buffer back since the last frame: the last frame's world drawn again
 * on its own and kept, as the PS2's buffer held it before the counters and the health went over
 * it (boot105 and before kept what the screen showed, those with it). No world: the screen. */
static void snapshot_draw(const openrac_gs_world *kept) {
    D3DSurface *back, *depth;
    snapshot_make();
    if (g_snap && kept && kept->valid && kept->world_at >= 0) {
        back = D3DDevice_GetBackBuffer2(0);
        depth = D3DDevice_GetDepthStencilSurface2();
        D3DDevice_SetRenderTarget(back, depth);
        D3DDevice_SetScissors(0, FALSE, NULL);
        D3DDevice_Clear(0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 0.0f, 0);
        D3DDevice_BeginScene();
        D3DDevice_SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        D3DDevice_SetRenderState(D3DRS_LIGHTING, FALSE);
        D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
        D3DDevice_SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        D3DDevice_SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        openrac_xbox_world_render(kept);
        D3DDevice_EndScene();
        D3DDevice_CopyRects(back, NULL, 0, g_snap_surf, NULL);
        D3DSurface_Release(back);
        if (depth)
            D3DSurface_Release(depth);
    } else {
        snapshot_take();
    }
}

static void drop_textures(uint32_t *ids, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n; ++i) {
        if (ids[i] == g_picture_id)
            g_picture_id = 0;
        else if (g_tex_cap)
            tex_remove(ids[i]);
    }
    free(ids);
}

/* Nothing new to draw: the last picture stays on the screen, and is not drawn again. Until boot129 it
 * was, over and over, in time the game's thread did not need just then and the next picture might
 * have had. A tenth of a second at most, for the log over the picture and the checks below. */
static void fresh_wait(void) {
    const DWORD t0 = GetTickCount();
    if (g_busy_since != 0) {
        const DWORD took = t0 - g_busy_since;
        g_busy_ms = took > 250 ? 250 : (3 * g_busy_ms + took + 2) / 4;
    }
    g_busy_since = 0;
    if (g_last_submit == 0 || t0 - g_last_submit > 500)
        return;
    InterlockedExchange(&g_idle, 1);
    while (!g_next_fresh && !g_release_wanted && !g_snap_wanted && !g_snap_due && GetTickCount() - t0 < 100)
        WaitForSingleObject(g_fresh_event, 10);
    InterlockedExchange(&g_idle, 0);
}

long openrac_xbox_gs_blank(long *show) {
    long blank = 0;
    *show = 0;
    if (g_now_p) { /* told once: the same picture drawn again is shown as soon as it is done */
        blank = g_now.blank;
        *show = g_now.show;
        g_now.blank = g_now.show = 0;
    }
    return blank;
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
    memory_keep();
    if (g_release_wanted && openrac_xbox_world_number() == 98) {
        /* The flight there, a megabyte, stays: let go, the planet went dark under its name. */
        InterlockedExchange(&g_release_wanted, 0);
    }
    if (g_release_wanted) {
        EnterCriticalSection(&g_box);
        g_frame_a.world.world_at = g_frame_b.world.world_at = -1;
        g_frame_a.world.valid = g_frame_b.world.valid = 0;
        LeaveCriticalSection(&g_box);
        openrac_xbox_world_release();
        InterlockedExchange(&g_release_wanted, 0);
    }
    fresh_wait();
    /* The last world drawn: before the next frame takes its place. */
    if (InterlockedCompareExchange(&g_snap_due, 0, 2) == 2)
        snapshot_draw(g_now_p ? &g_now.world : NULL);
    EnterCriticalSection(&g_box);
    if (g_last_submit == 0 || GetTickCount() - g_last_submit > 30000) {
        LeaveCriticalSection(&g_box);
        return 0;
    }
    /* Frames have come and stopped for a while (the game loading between the intro and the
     * title): black, not the log, which comes back once they have stopped for 30 s. */
    if (GetTickCount() - g_last_submit > 2000 && !g_next_fresh && g_now_p && (g_now.world.world_at >= 0 || !g_now.nd)) {
        LeaveCriticalSection(&g_box);
        D3DDevice_Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
        return 1;
    }
    if (g_next_fresh) {
        Frame *t = g_now_p;
        g_now_p = g_next_p;
        g_next_p = t;
        g_next_fresh = 0;
        g_busy_since = GetTickCount();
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

    snapshot_make();
    pool_make();
    pool_settle(0);
    /* A picture of the world to keep is drawn before the textures let go go: the game may be a frame
     * past that world (Aridia's sand sea, a new texture each frame, was missing from it). */
    const int keep = InterlockedCompareExchange(&g_snap_due, 0, 1) == 1;
    if (!keep)
        drop_textures(evs, nev);
    for (i = 0; i < nup; ++i) {
        if (!tex_upload(&ups[i])) {
            static uint32_t told;
            if (told++ % 100 == 0) {
                char line[120];
                _snprintf(line, sizeof line, "picture: no memory for a %dx%d texture (%lu so far); tried again next frame",
                          ups[i].w, ups[i].h, (unsigned long)told);
                line[sizeof line - 1] = 0;
                openrac_xbox_log_info(line);
            }
            upload_again(&ups[i]);
            continue;
        }
        free(ups[i].rgba);
    }
    free(ups);
    {
        static DWORD told_at;
        if (GetTickCount() - told_at > 10000) {
            MEMORYSTATUS ms;
            char line[200];
            told_at = GetTickCount();
            GlobalMemoryStatus(&ms);
            _snprintf(line, sizeof line,
                      "memory: %lu KB free; 2D textures: %lu, %lu KB of the pool's %d, %lu outside it; %lu waiting to be sent, %lu let go",
                      (unsigned long)(ms.dwAvailPhys / 1024), (unsigned long)g_live, (unsigned long)g_pool_used,
                      POOL_BLOCKS * POOL_UNITS, (unsigned long)g_outside, (unsigned long)g_nup, (unsigned long)g_ngone);
            line[sizeof line - 1] = 0;
            openrac_xbox_log_info(line);
        }
    }

    if (keep) {
        snapshot_draw(&g_snap_world);
        drop_textures(evs, nev);
    }

    /* The play going on for half a second: what was let go of the level for a menu comes back. */
    {
        static uint32_t with_world;
        with_world = g_now.world.world_at >= 0 && g_now.world.valid ? with_world + 1 : 0;
        if (with_world > 30)
            openrac_xbox_world_remake();
    }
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

    targets_place(g_now.t, g_now.nt, g_now.d, g_now.nd);
    D3DDevice_SetRenderTarget(back, depth);
    openrac_xbox_chip_mark(0);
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
    /* The video chip's soft filter over the picture, part of how the game is to look (look_states in
     * world_d3d.c); off for the movies, which are made sharp. The library tells the chip only of a
     * change. */
    {
        int movie = 0;
        for (i = 0; i < g_now.nd && !movie; ++i)
            movie = g_now.d[i].texture && g_now.d[i].texture == g_picture_id;
        D3DDevice_SetSoftDisplayFilter(!movie);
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
            D3DDevice_SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
        }
        if (i == g_now.nd)
            break;
        d = &g_now.d[i];
        const int on_screen = d->target == 0;
        float vx = on_screen ? sx : 1.0f, vy = on_screen ? sy : 1.0f;
        float tu = 1.0f, tv = 1.0f;
        uint32_t k;
        float uo = 0.0f, vo = 0.0f;
        Target *tg = NULL;
        const Tex *uploaded = NULL;
        const BVertex *send = &g_bv[d->first];
        uint32_t send_count = d->count;
        int linear = d->linear;

        /* The draw's target: a small picture's place on its sheet. */
        if (!on_screen) {
            tg = target_of(d->target - 1);
            if (!tg)
                continue;
        }
        if (d->target != cur_target) {
            if (on_screen)
                D3DDevice_SetRenderTarget(back, depth);
            else
                D3DDevice_SetRenderTarget(g_sheet_surf[tg->sheet], NULL);
            cur_target = d->target;
        }
        if (tg && !tg->cleared) {
            const D3DRECT place = {tg->x, tg->y, tg->x + tg->w, tg->y + tg->h};
            D3DDevice_SetScissors(0, FALSE, NULL);
            D3DDevice_Clear(1, &place, D3DCLEAR_TARGET, 0, 0.0f, 0);
            tg->cleared = 1;
        }
        /* A small picture or the snapshot sampled: a linear texture, addressed in texels. */
        if (d->texture == OPENRAC_GS_SNAPSHOT) {
            if (!g_snap)
                continue; /* none taken: the draws over it show on the clear */
            tu = 640.0f;
            tv = 480.0f;
        } else if (d->texture & 0x80000000u) {
            const Target *from = target_of(d->texture & 0x7FFFFFFFu);
            if (!from)
                continue; /* no room for it: nothing, not a white box */
            tu = tv = (float)SHEET;
            uo = (float)from->x;
            vo = (float)from->y;
        } else if (d->texture && d->texture == g_picture_id) {
            tu = tv = (float)SHEET;
            if (g_picture_w) {
                tu = (float)g_picture_w;
                tv = (float)g_picture_h;
                /* As big as the screen: its own pixels, not blended with the next ones. */
                if (g_picture_w == 640 && g_picture_h == 480 && !openrac_xbox_wide) {
                    linear = 0;
                    uo = vo = 0.25f;
                }
            }
        }

        /* A texture that has gone (a movie's, let go while its last frame still shows) or was never
         * made: nothing drawn. The chip went on reading the memory it had, which by then held the
         * next level's textures: the coloured noise between the intro and the title. */
        if (!d->own && d->texture && d->texture != g_picture_id && d->texture != OPENRAC_GS_SNAPSHOT
            && !(d->texture & 0x80000000u)) {
            const Tex *t = g_tex_cap ? tex_find(d->texture, 0) : NULL;
            if (!t || !t->tex)
                continue;
            uploaded = t;
        }

        /* A menu's own moby (or a run of them into the same place). */
        if (d->own) {
            D3DRECT place = {0, 0, 640, 480};
            int ok;
            /* The menus park the panels of the pages not shown past the 4:3 picture's sides. */
            if (openrac_xbox_wide && on_screen) {
                place.x1 = 80;
                place.x2 = 560;
            }
            if (!on_screen) {
                if (!g_small_depth)
                    continue;
                D3DDevice_SetRenderTarget(g_sheet_surf[tg->sheet], g_small_depth);
                place.x1 = tg->x;
                place.y1 = tg->y;
                place.x2 = tg->x + tg->w;
                place.y2 = tg->y + tg->h;
            }
            ok = openrac_xbox_own_begin(g_now.world.level, &place);
            for (; i < g_now.nd && g_now.d[i].own && g_now.d[i].target == d->target; ++i)
                if (ok && g_now.d[i].own <= g_now.world.own_count)
                    openrac_xbox_own_draw(&g_now.world, &g_now.world.own[g_now.d[i].own - 1], on_screen ? 640.0f : 512.0f,
                                          on_screen ? 480.0f : 512.0f, (float)g_now.width, (float)g_now.height, on_screen,
                                          on_screen ? 0.0f : (float)tg->x, on_screen ? 0.0f : (float)tg->y);
            --i;
            if (ok)
                openrac_xbox_own_end();
            if (!on_screen)
                D3DDevice_SetRenderTarget(g_sheet_surf[tg->sheet], NULL);
            D3DDevice_SetVertexShader(BFVF);
            continue;
        }

        const int movie_narrower = openrac_xbox_wide && !openrac_xbox_movie_wide && on_screen && d->texture && d->texture == g_picture_id;
        float farthest = 1.0f;
        for (k = 0; k < d->count; ++k) {
            const openrac_gs_vertex *s = &g_now.v[d->first + k];
            BVertex *b = &g_bv[d->first + k];
            uint32_t c = s->rgba;
            b->x = s->x * vx + (tg ? (float)tg->x : 0.0f);
            /* A movie keeps its 4:3 shape in a widescreen picture, black at its sides. */
            if (movie_narrower)
                b->x = 320.0f + (b->x - 320.0f) / OPENRAC_XBOX_WIDER;
            b->y = s->y * vy + (tg ? (float)tg->y : 0.0f);
            b->z = s->z;
            if (s->z < farthest)
                farthest = s->z;
            b->rhw = s->q != 0.0f ? s->q : 1.0f;
            b->colour = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);
            b->u = s->u * tu + uo;
            b->v = s->v * tv + vo;
        }
        if (linear && uploaded && !d->lines) {
            const openrac_gs_vertex *s = &g_now.v[d->first];
            const float w = (float)uploaded->w, h = (float)uploaded->h;
            if (!on_screen && texel_on_pixel(d, s, w, h))
                linear = 0;
            else {
                uint32_t soft = 0; /* whether the draw has letters, then how many vertices so far */
                for (k = 0; d->blend && d->count % 6 == 0 && k < d->count && !soft; k += 6)
                    soft = is_letter(s + k, uploaded);
                if (soft && grow((void **)&g_soft, &g_soft_cap, d->count * 3, sizeof(BVertex))) {
                    send = g_soft;
                    send_count = 0;
                }
                for (k = 0; k + 6 <= d->count; k += 6) {
                    if (is_piece(s + k)) {
                        BVertex *b = &g_bv[d->first + k];
                        float u0, u1, v0, v1;
                        piece_side(s[k].x, s[k + 1].x, s[k].u, s[k + 1].u, w, d->clamp_u, !on_screen, &u0, &u1);
                        piece_side(s[k].y, s[k + 2].y, s[k].v, s[k + 2].v, h, d->clamp_v, !on_screen, &v0, &v1);
                        b[0].u = b[2].u = b[4].u = u0;
                        b[1].u = b[3].u = b[5].u = u1;
                        b[0].v = b[1].v = b[3].v = v0;
                        b[2].v = b[4].v = b[5].v = v1;
                    }
                    if (send != g_soft)
                        continue;
                    if (is_letter(s + k, uploaded)) {
                        if (on_screen)
                            soft_piece(&g_bv[d->first + k], 1, s[k].u, s[k + 1].u, 1.0f / w, g_soft + send_count);
                        else
                            soft_piece(&g_bv[d->first + k], 0, s[k].v, s[k + 2].v, 1.0f / h, g_soft + send_count);
                        send_count += 18;
                    } else {
                        memcpy(g_soft + send_count, &g_bv[d->first + k], 6 * sizeof(BVertex));
                        send_count += 6;
                    }
                }
            }
        }
        /* The messages over the play (the help desk's, a pickup's) are drawn with the depth test, their
         * box and their words all at the one nearest depth, in order: the words show only where the
         * chip finds that depth equal to the box's. Nothing can be in front of them, so they go
         * without it: the words came and went over their box as the camera moved (boot107), which
         * the emulator, exact about equal depths, does not show. */
        const int yuv = g_picture_w && d->texture && d->texture == g_picture_id;
        set_state(d, on_screen && farthest < 0.99999f, linear, vx, vy, tg ? tg->x : 0, tg ? tg->y : 0);
        if (yuv)
            D3DDevice_SetRenderState(D3DRS_YUVENABLE, TRUE);
        D3DDevice_DrawVerticesUP(d->lines ? D3DPT_LINELIST : D3DPT_TRIANGLELIST, send_count,
                                 send, sizeof(BVertex));
        if (yuv)
            D3DDevice_SetRenderState(D3DRS_YUVENABLE, FALSE);
    }

    if (cur_target != 0)
        D3DDevice_SetRenderTarget(back, depth);
    D3DDevice_SetTexture(0, NULL);
    D3DDevice_SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    D3DDevice_SetScissors(0, FALSE, NULL);
    openrac_xbox_own_frame();
    openrac_xbox_chip_mark(13);
    D3DDevice_EndScene();
    D3DSurface_Release(back);
    if (depth)
        D3DSurface_Release(depth);
    InterlockedIncrement(&g_drawn);
    return 1;
}
