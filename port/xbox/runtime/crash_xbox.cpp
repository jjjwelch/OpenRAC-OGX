// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// runtime/crash.cpp for the original Xbox (memory.h's crash handler, write guard and soft faults).
// The Xbox has no signals and no page protection a title can trap on, so a fault in game memory
// stops the console as any title's would (the debug channel shows it on a kit); what this file
// keeps is the report of a C++ exception nobody caught and of std::abort. The write guard and the
// soft faults (OPENRAC_GUARD, OPENRAC_SOFT_FAULTS) are debugging tools of the PC build: here they
// do nothing.

#include "openrac/memory.h"

#include <csignal>
#include <cstdlib>
#include <exception>

#include "common/crash.h"
#include "openrac/xbox_console.h"

namespace openrac::runtime {
namespace {

[[noreturn]] void on_terminate() {
    crash::Text reason;

    reason.str("a C++ exception nobody caught");

    // std::terminate may run with no exception in flight; when there is one, its what() goes in
    // the report.
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            reason.str(": ").str(x.what());
            // NOLINTNEXTLINE(bugprone-empty-catch): any other exception has no text to add
        } catch (...) {
        }
    }

    crash::report(reason.c_str(), crash::Kind::Exception);
    openrac_xbox_console_hold(reason.c_str());
}

void on_abort(int) {
    crash::report("the program aborted", crash::Kind::Signal);
    openrac_xbox_console_hold("the program aborted");
}

}  // namespace

void rearm_soft_faults() {}

const SoftFault* soft_fault_at(unsigned index) {
    (void)index;
    return nullptr;
}

void guard_writes(gaddr address, std::uint32_t bytes, std::uint32_t skip) {
    (void)address;
    (void)bytes;
    (void)skip;
}

void add_own_library(const void* module) {
    (void)module;
}

void remove_own_library(const void* module) {
    (void)module;
}

void install_crash_handler() {
    std::set_terminate(on_terminate);
    std::signal(SIGABRT, on_abort);
}

}  // namespace openrac::runtime
