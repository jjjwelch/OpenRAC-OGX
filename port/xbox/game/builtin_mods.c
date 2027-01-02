/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Mods built into the Xbox's game. There is no loading a mod's library on the console (mods_xbox.cpp), so
 * these are compiled in from their own sources, unchanged, and given here the parts of the mod interface
 * (sdk/include/openrac/openrac_mod.h) they use. build_xbox.py names each one's openrac_mod_load.
 *
 *   third_party/ryno-ammo-drops   glawks's RYNO Ammo Drops: ammunition for the R.Y.N.O. in random crates
 */
#include <stdio.h>
#include <string.h>

#include "openrac/guest.h"
#include "openrac/openrac_mod.h"

/* hooks.c, written by hostgen. */
struct openrac_hook_point {
    const char *name;
    const char *symbol;
    const char *signature;
    void **slot;
    void *original;
};
extern const struct openrac_hook_point openrac_game_hook_points[];
extern const int openrac_game_hook_point_count;
void openrac_xbox_log_info(const char *text);

int ryno_ammo_drops_load(const openrac_api *api, openrac_mod *mod);

static void log_line(openrac_mod *mod, int level, const char *text) {
    (void)mod;
    (void)level;
    openrac_xbox_log_info(text);
}

static void fail(openrac_mod *mod, const char *reason) { log_line(mod, 0, reason); }

/* As their manifests have them: all off. */
static int setting_bool(openrac_mod *mod, const char *key) {
    (void)mod;
    (void)key;
    return 0;
}

/* After whatever has the hook already (rumble.cpp's are others). */
static int hook(openrac_mod *mod, const char *name, const char *signature, void *replacement, void **original) {
    int i;

    (void)mod;
    for (i = 0; i < openrac_game_hook_point_count; ++i) {
        const struct openrac_hook_point *point = &openrac_game_hook_points[i];

        if (strcmp(point->name, name) != 0) {
            continue;
        }
        if (strcmp(point->signature, signature) != 0) {
            return OPENRAC_HOOK_SIGNATURE;
        }
        *original = *point->slot != NULL ? *point->slot : point->original;
        *point->slot = replacement;
        return OPENRAC_HOOK_OK;
    }

    return OPENRAC_HOOK_UNKNOWN;
}

static openrac_gaddr data_at(openrac_gaddr address) { return openrac_relocate_data(address); }
static openrac_gaddr level_data_at(int level, openrac_gaddr address) { return openrac_relocate_level_data(level, address); }

/* Once, at the first tick of play (level_ticks.c): nothing has been broken open before it. */
void openrac_xbox_builtin_mods(void) {
    static openrac_api api;

    if (api.size != 0) {
        return;
    }
    api.size = sizeof api;
    api.api_major = OPENRAC_MOD_API_MAJOR;
    api.api_minor = OPENRAC_MOD_API_MINOR;
    api.game = "rac1";
    api.version = "pal";
    api.openrac_version = "";
    api.platform = "xbox-x86";
    api.memory = openrac_guest_base;
    api.log = log_line;
    api.fail = fail;
    api.setting_bool = setting_bool;
    api.hook = hook;
    api.relocate_data = data_at;
    api.relocate_level_data = level_data_at;
    ryno_ammo_drops_load(&api, NULL);
}
