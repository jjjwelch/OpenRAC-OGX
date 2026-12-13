// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// common/process.cpp for the original Xbox: there is one process, the title, so its memory is
// what the console no longer has free, and its processor time is the time since it started.

#include "common/stats.h"

#include "openrac/xbox_sys.h"

namespace openrac::stats {

ProcessMemory process_memory() {
    ProcessMemory m;
    xbox_memory_status s{};

    s.length = sizeof s;
    GlobalMemoryStatus(&s);
    m.resident = static_cast<std::uint64_t>(s.total_phys - s.avail_phys);
    return m;
}

double process_cpu_seconds() {
    std::int64_t count = 0;
    std::int64_t frequency = 0;

    if (!QueryPerformanceFrequency(&frequency) || frequency <= 0 || !QueryPerformanceCounter(&count)) {
        return 0.0;
    }
    return static_cast<double>(count) / static_cast<double>(frequency);
}

}  // namespace openrac::stats
