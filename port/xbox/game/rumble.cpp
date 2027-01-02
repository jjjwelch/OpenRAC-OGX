// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The controller's motors from what the game does. Ratchet & Clank never drives them; the patterns and
// what they follow (hits taken, shots, the wrench, kills, jumps, rails, the camera's shakes) are Henning
// Berge's rac1-rumble mod's (third_party/rac1-rumble, unchanged), and this is its mod.cpp's part: the
// game's functions watched, and the motors told after each tick of play (platform/pad_xbox.c).

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "openrac/guest.h"
#include "openrac/xbox_pad.h"
#include "xbox/third_party/rac1-rumble/src/game.hpp"

extern "C" {
/* hooks.c, written by hostgen. */
struct openrac_hook_point {
    const char* name;
    const char* symbol;
    const char* signature;
    void** slot;
    void* original;
};
extern const openrac_hook_point openrac_game_hook_points[];
extern const int openrac_game_hook_point_count;
void openrac_xbox_log_info(const char* text);
void openrac_xbox_rumble_tick(std::uint64_t cycles);
}

namespace {

namespace rr = rac1_rumble;

struct Memory {
    template <class T>
    T read(std::uint32_t address) const {
        T value;
        std::memcpy(&value, G(address), sizeof value);
        return value;
    }
};

rumble::Rumble g_rumble;
const rr::Disc g_disc = rr::disc_for(false);
constexpr Memory g_memory;
// A tick this long after the last one (in the processor's cycles: a fifth of a second): there was a menu,
// a scene or a load between them.
constexpr std::uint64_t kApart = 733'000'000u / 5;

void (*g_take_damage)(int);
int (*g_take_ammo)(int, int);
void (*g_wrench)(gaddr);
void (*g_record_death)(gaddr, int, int);
int (*g_enter_state)(int, int);

void take_damage(int amount) {
    g_take_damage(amount);
    g_rumble.hurt(amount);
}

int take_ammo(int item, int amount) {
    const int taken = g_take_ammo(item, amount);
    if (taken != 0) {
        g_rumble.weapon_fired(item >= 0 ? item : g_memory.read<std::int32_t>(g_disc.hero + rr::kItemInHand));
    }
    return taken;
}

void wrench(gaddr moby) {
    const auto before = g_memory.read<std::int32_t>(g_disc.hero + rr::kWrenchHit);
    g_wrench(moby);
    if (before == 0 && g_memory.read<std::int32_t>(g_disc.hero + rr::kWrenchHit) != 0) {
        g_rumble.wrench_hit();
    }
}

void record_death(gaddr moby, int flags, int index) {
    g_record_death(moby, flags, index);
    g_rumble.kill();
}

int enter_state(int asked, int force) {
    const int took = g_enter_state(asked, force);
    if (took != 0 && g_memory.read<std::int32_t>(g_disc.hero + rr::kHeroState) == asked) {
        g_rumble.jumped(asked);
    }
    return took;
}

template <class F>
bool watch(const char* name, F replacement, F& original) {
    for (int i = 0; i < openrac_game_hook_point_count; ++i) {
        const openrac_hook_point& point = openrac_game_hook_points[i];
        if (std::strcmp(point.name, name) == 0) {
            original = reinterpret_cast<F>(point.original);
            *point.slot = reinterpret_cast<void*>(replacement);
            return true;
        }
    }
    return false;
}

void start() {
    g_rumble.set_tick(g_disc.tick_seconds);
    g_rumble.announced();
    const bool all = watch("Hero_TakeDamage", take_damage, g_take_damage) & watch("Weapon_TakeAmmo", take_ammo, g_take_ammo)
                     & watch("Moby_Wrench_Update", wrench, g_wrench)
                     & watch("Moby_RecordDeath", record_death, g_record_death)
                     & watch("Hero_EnterMoveState", enter_state, g_enter_state);
    openrac_xbox_log_info(all ? "vibration: ready" : "vibration: some of the game's events are not watched");
}

}  // namespace

// After each tick of a level in play (game/level_ticks.c), `cycles` the processor's count as it began.
void openrac_xbox_rumble_tick(std::uint64_t cycles) {
    static bool started;
    static std::uint64_t last;
    if (!started) {
        started = true;
        start();
    }
    if (cycles - last > kApart) {
        g_rumble.tick(rumble::Frame{});
    }
    last = cycles;
    const bool playing = GREF(int, OPENRAC_LDATA(0, 0x0015F6A8u)) == 0;
    const rumble::Motors motors =
        g_rumble.tick(rr::read_frame(g_memory, g_disc, playing, OPENRAC_LDATA(0, 0x00166EE0u)));
    openrac_xbox_motors(motors.large, motors.small, playing ? 100 : 0);
}
