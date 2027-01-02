/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox picture's mailbox, between the game thread and the console's render thread. The game
 * thread translates each frame's GS packets (xbox/gfx/gs_view.h, gs_hooks.cpp) and hands over the
 * draw list and any texture it has not sent yet; the render thread (xbox/platform/console.c) draws
 * the newest frame with Direct3D 8 (xbox/platform/gs_d3d.c) at the TV's rate. The layouts match
 * gs_view.h's Vertex, DrawState and Target field by field (gs_hooks.cpp checks the sizes). */

#ifndef OPENRAC_XBOX_GS_H
#define OPENRAC_XBOX_GS_H

#include <stddef.h>
#include <stdint.h>

/* A draw's texture: the picture the screen showed when the game last read its frame buffer back
 * (the pause and vendor menus draw themselves over it), in u and v from 0 to 1. */
#define OPENRAC_GS_SNAPSHOT 0xFFFFFFFFu

#ifdef __cplusplus
extern "C" {
#endif
/* The game read its frame buffer back (sceGsExecStoreImage): the next frame drawn keeps a copy of
 * the picture the screen shows, for the draws of OPENRAC_GS_SNAPSHOT. Any thread. */
void openrac_xbox_gs_snapshot(void);

/* The bytes of Direct3D's queue of commands for the chip (console.c), and what the drawing thread waited
 * for since the last report (platform/d3d_wait.c): [0] room in it, [1] the chip to be at most a picture
 * behind, [2] anything else; how often and for how many ms. The queue's use, a part of a picture a call. */
#define OPENRAC_XBOX_QUEUE (1536u * 1024u)
extern volatile long openrac_xbox_waits[3], openrac_xbox_wait_ms[3];
extern unsigned long openrac_xbox_queue_bytes[16], openrac_xbox_queue_marks, openrac_xbox_queue_dry; /* dry: marks with nothing left in it */
void openrac_xbox_queue_mark(int part);

typedef struct openrac_gs_vertex {
    float x, y, z, u, v, q;
    uint32_t rgba;
} openrac_gs_vertex;

typedef struct openrac_gs_draw {
    uint32_t target;  /* 0 the screen, else an off-screen target's FBP + 1 */
    uint32_t texture; /* 0 none, a texture id, 0x80000000 | a target's FBP, or OPENRAC_GS_SNAPSHOT */
    uint8_t tcc, tfx, linear, clamp_u, clamp_v;
    uint8_t blend, a, b, c, d, fix;
    uint8_t alpha_test, atst, aref;
    uint8_t depth_test, ztst, depth_write;
    uint8_t lines;
    uint32_t fbmsk;
    uint16_t sx0, sy0, sx1, sy1;
    uint32_t first, count;
    uint32_t own; /* not 0: no vertices, the world's own[own - 1] drawn here */
} openrac_gs_draw;

typedef struct openrac_gs_target {
    uint32_t fbp;
    int32_t width, height;
} openrac_gs_target;

/* A frame's world: the level the game has loaded (-1 none), where in the frame's draws it goes
 * (-1: the frame has none), and the game's camera. */
#define OPENRAC_GS_MOBYS 384
#define OPENRAC_GS_JOINTS 3072
#define OPENRAC_GS_SHRUBS 4096
/* What lights a moby (docs/engine/systems/LIGHTING.md, 4): its two light sets (of the frame's
 * light_sets) and the fade between them, its ambient colour (0x80 whole), the colour its glowing
 * parts take instead (glows 0: none), and the light merged from the point lights that reach it. */
typedef struct openrac_gs_light {
    uint8_t set0, set1, fade, glows;
    uint8_t ambient[4], glow[4];
    float point_colour[3], point_direction[3];
} openrac_gs_light;
typedef struct openrac_gs_moby {
    int32_t class_id;
    float matrix[16]; /* column-major, game units, its scale included */
    uint32_t address;  /* its record in the game's memory (the same from frame to frame) */
    uint32_t fade;     /* its distance fade times its alpha, 0x80 whole (MobyProc's), 0 not drawn */
    uint32_t effect;   /* 0: a thing. An explosion's flashes and the like, after everything solid, which
                        * leave no depth: 1 blended at `fade`, 2 added at it */
    uint32_t simpler;  /* 1: so far off that MobyProc draws its class's simpler model, if it has one */
    openrac_gs_light light;
} openrac_gs_moby;
/* What stays the same of a shrub through a level (game/rac1/shrub_proc.h's ShrubStatic): its
 * draw distance (0 hidden), billboard fade distance F and whether its class has a billboard, the
 * billboard's foot (game units) and its width, height and foot height. */
typedef struct openrac_gs_shrub_static {
    float draw_distance, x, y, z, width, height, offset;
    uint8_t fade, billboard, pad[2];
} openrac_gs_shrub_static;

/* A tree or shrub the wind moves (shrub_proc.h's SwayInstance): its number among the level's ties (tie 1) or
 * shrubs, its phase and its sway mode (1 half as much, 2 whole and faster). */
typedef struct openrac_gs_sway {
    uint32_t index, phase;
    uint8_t mode, tie, pad[2];
} openrac_gs_sway;

/* A moby a menu draws with a list of its own (a framed box, the Ratchet or an item it shows): at its
 * place in the frame's draws (openrac_gs_draw's own), on the screen or into the small picture a
 * box then shows. Its joints are joints[palette_first] on, as a world moby's; `width` x `height`
 * the picture it is centred in, the focal lengths in that picture's pixels. */
#define OPENRAC_GS_OWN 48
typedef struct openrac_gs_own {
    int32_t class_id;
    uint32_t alpha; /* 0x80 whole */
    float matrix[16];
    float eye[3], forward[3], left[3], up[3];
    float focal_x, focal_y, width, height;
    uint16_t palette_first, palette_joints;
    openrac_gs_light light;
} openrac_gs_own;

/* A picture the game's draw callbacks put in its world (openrac_game_quad: glows, beams, round
 * shadows, the planet a flight goes to): corners in game units, the strip 0 1 2, 1 2 3; colours
 * 0xAARRGGBB with 0x80 whole; `state` its texture, filter, wrapping and blend. */
#define OPENRAC_GS_QUADS 1024 /* the callbacks' and the particles: at 640 the rain of Oltanis went out as lightning struck */
#define OPENRAC_GS_LOOKS 128  /* different states among them */
typedef struct openrac_gs_quad {
    float corner[4][3];
    uint32_t colour[4];
    float st[4][2];
    float lean[4]; /* per corner: how much nearer its depth is than its place, 1 / part - 1 (0: as it is) */
    uint32_t look; /* which of the world's looks */
} openrac_gs_quad;

/* A character's shadow: capsules on its joints, cast along `direction` onto the ground between the
 * heights `low` and `high` (docs/engine/systems/SHADOWS.md). An end of a capsule: its place and its
 * radius; its segments as the game has them. */
#define OPENRAC_GS_SHADOWS 12
#define OPENRAC_GS_CAPSULES 128
typedef struct openrac_gs_shadow {
    float direction[3], low, high;
    uint32_t first, count;
} openrac_gs_shadow;
typedef struct openrac_gs_capsule {
    float a[4], b[4];
    int32_t segments[2];
} openrac_gs_capsule;

#define OPENRAC_GS_STRIPS 256
typedef struct openrac_gs_strip_vertex {
    float x, y, z;
    uint32_t colour; /* 0xAARRGGBB, 0x80 whole */
    float u, v;
} openrac_gs_strip_vertex;

typedef struct openrac_gs_world {
    int32_t level, world_at, valid;
    float eye[3], forward[3], left[3], up[3];
    float tan_x, tan_y;
    /* The game's 16 directional light sets, each colour A (w: its back factor), direction A, colour
     * B, direction B; have_lights 0: not read (mobys are drawn unlit). */
    uint32_t have_lights;
    float light_sets[16][4][4];
    /* The game's 8 point lights (blasts; LIGHTING.md, 5): colour (1 whole), a back face's part, place,
     * radius (0: none). */
    float points[8][8];
    uint32_t moby_count; /* the mobys the game's moby renderer draws this frame */
    openrac_gs_moby mobys[OPENRAC_GS_MOBYS];
    /* The posed mobys' joint palettes (the game's animation, scene/moby_pose.h's moby_palette):
     * for moby i, palette_joints[i] matrices from joints[palette_first[i]] (0 joints: its bind
     * pose). A joint: the images of the model's x, y and z axes, then its translation, in the
     * class's mesh units; indexed by the game's joint numbers. */
    uint16_t palette_first[OPENRAC_GS_MOBYS];
    uint16_t palette_joints[OPENRAC_GS_MOBYS];
    uint32_t joint_count;
    float (*joints)[12]; /* OPENRAC_GS_JOINTS of them; swapped with the picture's as a frame is handed over */
    /* What the game's shrub renderer (ShrubProc, game/rac1/shrub_proc.h) draws of each shrub this
     * frame, in the level's order (the level file's shrubs, in turn): 0 not drawn (culled, hidden
     * by the game, its class left out), 0x80 drawn whole, between them its fading alpha.
     * shrub_count 0: not known (every shrub is drawn as the level file has it). */
    uint32_t shrub_count;
    uint8_t shrub_alpha[OPENRAC_GS_SHRUBS];
    /* The level's shrubs as ShrubStatic has them, written once a level by the game thread and
     * only read after: shrub_static_count entries (0: not known), in the same order. The render
     * thread works ShrubProc's fades and billboards out from them and its own view. */
    const openrac_gs_shrub_static *shrub_static;
    uint32_t shrub_static_count;
    /* What the wind moves of the level, written once a level as the shrubs above; the game's count of
     * frames, which the wind goes by. */
    const openrac_gs_sway *sway;
    uint32_t sway_count, wind;
    /* The game's fog (UpdateFog, the view context's +0x218): its colour (0x00RRGGBB), the depths
     * it starts and ends at (game units x 1024) and the GS fog value F at each (255: none). */
    uint32_t own_count;
    openrac_gs_own own[OPENRAC_GS_OWN];
    uint32_t quad_count, look_count;
    openrac_gs_quad *quads; /* OPENRAC_GS_QUADS of them; swapped as the joints are */
    openrac_gs_draw looks[OPENRAC_GS_LOOKS];
    /* The game's own triangle strips in its world: water, seas, lava, overlays with scrolling
     * textures (gfx/gs_view.h's Strip). Each its state, `count` vertices from `first`, own 1 when
     * the GS's fog is on it. The vertices are the frame's own copy (gs_d3d.c). */
    uint32_t strip_count, strip_vertex_count;
    openrac_gs_draw strips[OPENRAC_GS_STRIPS];
    float strip_spheres[OPENRAC_GS_STRIPS][4]; /* each one's middle and its reach round it */
    /* One of the kept sheets (xbox_sheets.h) has its number + 1 here and how far its texture has scrolled, and
     * no vertices in the list; the others 0. */
    struct { uint32_t sheet; float du, dv; } strip_sheets[OPENRAC_GS_STRIPS];
    const openrac_gs_strip_vertex *strip_vertices;
    uint32_t shadow_count, capsule_count;
    openrac_gs_shadow shadows[OPENRAC_GS_SHADOWS];
    openrac_gs_capsule capsules[OPENRAC_GS_CAPSULES];
    uint32_t fog_colour;
    float fog_near, fog_far, fog_near_f, fog_far_f;
} openrac_gs_world;

/* The render thread: the world drawn with the hardware's transform (xbox/platform/world_d3d.c),
 * the level loaded first when it changed. */
void openrac_xbox_world_render(const openrac_gs_world *world);
/* The chip's time by the picture's parts: before part `m` + 1 is drawn, after `m` (world_d3d.c). */
void openrac_xbox_chip_mark(int m);
/* One shadow's volumes, closed: every corner they have, 3 floats each, and how many (0: none); and their
 * surface as one triangle strip, 3 floats a vertex (gfx/shadows.cpp). */
uint32_t openrac_xbox_shadow_volume(const openrac_gs_world *w, const openrac_gs_shadow *s, const float **corners,
                                    const float **strip, uint32_t *length);
/* The render thread: the menus' own mobys, a run of them at a time (world_d3d.c). */
int openrac_xbox_own_begin(int level, const void *place); /* a D3DRECT: drawn nowhere else */
void openrac_xbox_own_draw(const openrac_gs_world *w, const openrac_gs_own *o, float surface_w, float surface_h,
                           float frame_w, float frame_h, int on_screen, float ox, float oy);
void openrac_xbox_own_end(void);
void openrac_xbox_own_frame(void);
/* The game thread: whether the loaded level's file has a skin for moby class `class_id` (worth
 * working its joint palette out for; the render thread poses only those). */
int openrac_xbox_gs_snapshot_wanted(void); /* 1: the next world is the one the game reads back */
/* The world pass: the state `state` asks for, tested against the world's depth and not written; 0
 * when its texture is not there (gs_d3d.c). */
int openrac_xbox_gs_quad_state(const openrac_gs_draw *state);
int openrac_xbox_world_skinned(int level, int32_t class_id);
/* Render thread: lets the loaded level go (frames have stopped drawing a world for a while). */
void openrac_xbox_world_idle(void);
/* Render thread: the level loaded, 98 the flight between planets; -1 none. */
int openrac_xbox_world_number(void);
/* Render thread: lets the loaded level go. */
void openrac_xbox_world_release(void);
/* The game thread, before it loads another level: has the render thread let the drawn one go, and
 * waits for it. */
void openrac_xbox_gs_release_world(void);
/* Before the Direct3D device is made: the wait for the chip of d3d_wait.c in place of its own. */
void openrac_xbox_d3d_wait_install(void);

/* The game thread: a texture's texels (RGBA8, R in the low byte, alpha doubled), copied. */
void openrac_xbox_gs_upload(uint32_t id, int width, int height, const uint32_t *rgba);
/* The same, from a malloc'd picture already in the chip's order (B low, A high), which the
 * picture takes and frees. */
void openrac_xbox_gs_upload_argb(uint32_t id, int width, int height, uint32_t *argb);
/* A movie's frame, malloc'd, as brightness and colour (YUY2, at most 640 x 480, a whole number of 32 pixels
 * across): taken and freed. */
void openrac_xbox_gs_upload_yuy2(uint32_t id, int width, int height, uint8_t *yuy2);
/* How many frames the picture has drawn: a producer can wait for its frame to be taken. */
uint32_t openrac_xbox_gs_drawn(void);
/* Whether the last frame submitted is still waiting for the picture to take it: a new one would
 * only replace it, so the producer can skip the work of making one. */
int openrac_xbox_gs_waiting(void);
/* Whether it waits because the picture is still busy with an earlier one: 0 once the picture will
 * take it as soon as it gets the processor. */
int openrac_xbox_gs_behind(void);
/* When each picture is shown (xbox/platform/pace.c): ready, once the device is made; how much later the
 * game's next tick should be, due in `due` seconds and lasting `tick`; the blank the running tick
 * belongs to; before a swap, the wait for the blank a picture of that tick is to be seen at; and how
 * many ticks each of a scene's pictures shows (0: as they come). */
void openrac_xbox_pace_start(void);
double openrac_xbox_pace_tick(double due, double tick);
long openrac_xbox_pace_blank(void);
void openrac_xbox_pace_present(long blank, long show);
/* The blank a movie's frame is to be seen at, `in` seconds from now and `step` after its last; given
 * to openrac_xbox_gs_show before the frame is handed over. */
long openrac_xbox_pace_movie(double in, double step);
void openrac_xbox_gs_show(long blank);
int openrac_xbox_pace_every(void);
/* The blank of the picture just drawn. */
long openrac_xbox_gs_blank(long *show);
/* Gives the processor to the picture's thread for `ms`. */
void openrac_xbox_yield_ms(unsigned ms);

/* Memory for `bytes` could not be had: some of the level's drawing lists are let go. Whether any
 * memory came back. */
int openrac_xbox_gs_make_room(size_t bytes);

/* Waits, the sound held, until `level` is loaded and its first picture drawn. */
void openrac_xbox_gs_await_level(int level);
/* The program of `level` is in: the sound is held from here until openrac_xbox_gs_await_level has
 * its picture up. expect_nothing lets it go (a movie comes first); expect_check, called by the
 * sound's thread, after some seconds with no picture. */
void openrac_xbox_gs_expect_level(int level);
void openrac_xbox_gs_expect_nothing(const char* why);
void openrac_xbox_gs_expect_check(void);
/* The game thread: a texture no frame uses any more. */
void openrac_xbox_gs_evict(uint32_t id);
/* The game thread: a frame's draws in a `width` x `height` frame buffer, copied. The world's strip
 * vertices are not: `strips`, malloc'd with room for `strips_room`, is taken as it is, and an older
 * frame's put in its place. */
void openrac_xbox_gs_submit(int width, int height, const openrac_gs_vertex *vertices, uint32_t vertex_count,
                            const openrac_gs_draw *draws, uint32_t draw_count,
                            const openrac_gs_target *targets, uint32_t target_count,
                            const openrac_gs_world *world, openrac_gs_strip_vertex **strips, uint32_t *strips_room);

/* The render thread: draws the newest frame into the back buffer (between BeginScene and
 * EndScene, which it calls). Returns 0 when the game has drawn no frame in the last 2 seconds,
 * and draws nothing then. */
int openrac_xbox_gs_render(void *device);

#ifdef __cplusplus
}
#endif

#endif
