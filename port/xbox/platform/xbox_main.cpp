// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The original Xbox entry point. XAPI's startup (XapiTitleStartup) calls main() with no command
// line, so this main builds the one the port's program expects and runs it: game/common/main.cpp
// is compiled with -Dmain=openrac_main for the Xbox. The data folder is beside default.xbe
// (D:\ is the folder the title was started from), so the whole game is one folder on the HDD:
//
//   <folder>\default.xbe
//   <folder>\data\...          what tools/extractor.py makes from the player's own disc
//
// The program's own messages go to the debug channel (OutputDebugString); log files go to
// <folder>\data\logs as on PC.

#include <cstdio>

#include <cstdlib>

#include "common/log.h"
#include "openrac/xbox_console.h"
#include "openrac/xbox_sys.h"

// std::exit from anywhere in the port (log::fatal, a finished run, the program's own quit) arrives
// here: the link redirects OpenRAC's calls of exit to __wrap_exit (build_xbox.py, --wrap=exit).
// RXDK's exit ends in _exit, which on the Xbox spins forever, so the screen would freeze on its last
// lines; this flushes the log files instead and keeps the reason up until BACK or START.
extern "C" [[noreturn]] void __wrap_exit(int status) {
    char line[64];

    std::fflush(nullptr);
    std::snprintf(line, sizeof line, "the program stopped (exit %d)", status);
    openrac_xbox_console_hold(line);
}

int openrac_main(int argc, char** argv);

// The platform's C files log through the port's log (its file, the screen, the debug channel).
extern "C" void openrac_xbox_log_info(const char* text) {
    openrac::log::info("{}", text);
}

int main() {
    // The first argument names the program; the rest are as on PC. Headless for now: the first
    // build runs the game with nothing drawn, to the frame count given, and reports where it got.
    static char program[] = "openrac-rac1-pal";
    static char data_flag[] = "--data";
    static char data_dir[] = "D:\\data";
    static char keep_going[] = "--keep-going";
    char* argv[] = {program, data_flag, data_dir, keep_going, nullptr};

    openrac_xbox_console_start();
    static const char hello[] = "openrac-xbox: starting Ratchet & Clank (PAL), data in D:\\data";
    openrac_xbox_console_line(hello, sizeof hello - 1);

    openrac_xbox_sampler_start();
    const int status = openrac_xbox_guarded_main(openrac_main, 4, argv);

    char line[64];
    std::snprintf(line, sizeof line, "the program returned %d", status);
    openrac_xbox_console_hold(line);
}
