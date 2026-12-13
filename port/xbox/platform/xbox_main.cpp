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

#include "openrac/xbox_console.h"
#include "openrac/xbox_sys.h"

namespace {
// std::exit (log::fatal, a finished run) ends here: the screen keeps the last lines and the reason.
void hold_at_exit() {
    openrac_xbox_console_hold("the program ended (std::exit)");
}
}  // namespace

int openrac_main(int argc, char** argv);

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
    std::atexit(hold_at_exit);

    const int status = openrac_main(4, argv);

    char line[64];
    std::snprintf(line, sizeof line, "the program returned %d", status);
    openrac_xbox_console_hold(line);
}
