// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// common/system_info.cpp for the original Xbox: the console's fixed facts, and its memory as the
// kernel reports it (64 or 128 MB).

#include "common/system_info.h"

#include <cstdio>

#include "openrac/xbox_sys.h"

namespace openrac::system_info {

namespace {
xbox_memory_status status() {
    xbox_memory_status s{};

    s.length = sizeof s;
    GlobalMemoryStatus(&s);
    return s;
}
}  // namespace

std::string os() {
    const unsigned long standard = XGetVideoStandard();
    const char* video = standard == XBOX_VIDEO_STANDARD_PAL_I
                            ? ((XGetVideoFlags() & XBOX_VIDEO_FLAGS_PAL_60HZ) ? "PAL-60" : "PAL-50")
                            : (standard == 2 ? "NTSC-J" : "NTSC-M");
    return std::string("Xbox (") + video + ")";
}

std::string cpu() {
    return "Intel Pentium III (Coppermine), 733 MHz";
}

std::string memory() {
    char text[48];

    std::snprintf(text, sizeof text, "%lu MB", (status().total_phys + (1ul << 20) - 1) >> 20);
    return text;
}

std::uint64_t memory_bytes() {
    return status().total_phys;
}

std::string cpu_clocks() {
    return "733 MHz";
}

std::string thermal() {
    return {};
}

}  // namespace openrac::system_info
