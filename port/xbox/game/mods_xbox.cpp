// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// game/common/mod_library.cpp and mod_scripts.cpp for the original Xbox. A title has no loader for
// shared libraries and the console has no room for Luau, so neither kind of mod can load: each
// load says why and fails, and the rest of the mod system (built-in mods, settings) works as on PC.

#include "mod_library.h"
#include "mod_scripts.h"

namespace openrac::mods::library {

void* open(const std::filesystem::path& path, std::string& error) {
    (void)path;
    error = "library mods cannot load on the original Xbox";
    return nullptr;
}

void* symbol(void* library, const char* name) {
    (void)library;
    (void)name;
    return nullptr;
}

void close(void* library) {
    (void)library;
}

const void* base_of(const void* address) {
    (void)address;
    return nullptr;
}

}  // namespace openrac::mods::library

namespace openrac::mods::scripts {

bool load(
    const Mod& mod,
    const openrac_script_binding* binding,
    const Services& services,
    std::string& reason
) {
    (void)mod;
    (void)binding;
    (void)services;
    reason = "script mods cannot load on the original Xbox";
    return false;
}

void close(openrac_mod* handle) {
    (void)handle;
}

void reset() {}

int state_count() {
    return 0;
}

void set_budget_ms(double ms) {
    (void)ms;
}

}  // namespace openrac::mods::scripts

// No script is ever loaded, so every hooked function runs its original.
extern "C" int openrac_script_dispatch(
    const openrac_script_point* point,
    openrac_script_link* link,
    const openrac_script_value* args,
    openrac_script_value* result
) {
    (void)point;
    (void)link;
    (void)args;
    (void)result;
    return 0;
}
