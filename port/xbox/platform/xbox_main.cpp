// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The original Xbox entry point. XAPI's startup (XapiTitleStartup) calls main() with no command
// line, so this main builds the one the port's program expects and runs it: game/common/main.cpp
// is compiled with -Dmain=openrac_main for the Xbox. The disc's files are beside default.xbe
// (D:\ is the folder the title was started from); the player's own files are where every Xbox
// title keeps them: saves in U: (UDATA), settings and logs in T: (TDATA), storage.c.
//
//   <folder>\default.xbe
//   <folder>\data\...          what tools/extractor.py makes from the player's own disc
//
// The program's messages go to the screen and the debug channel; log files to T:\logs.

#include <cstdio>

#include <cstdlib>
#include <cstring>
#include <new>

#include "common/log.h"
#include "openrac/xbox_audio.h"
#include "openrac/xbox_console.h"
#include "openrac/xbox_storage.h"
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
    static char cards_flag[] = "--cards";
    static char cards_dir[260];
    char* argv[] = {program, data_flag, data_dir, cards_flag, cards_dir, keep_going, nullptr};
    const int argc = 6;

    openrac_xbox_console_start();
    static const char hello[] = "openrac-xbox: starting Ratchet & Clank (PAL), data in D:\\data";
    openrac_xbox_console_line(hello, sizeof hello - 1);

    // The saves in U:, each a save game the dashboard lists; the game's own folder, settings and logs in T:
    // (storage.c).
    const bool save_game = openrac_xbox_cards_dir(cards_dir, sizeof cards_dir) != 0;
    char where[320];
    std::snprintf(where, sizeof where, "openrac-xbox: the game's save folder in %s%s, settings and logs in T:\\", cards_dir,
                  save_game ? "" : " (no save game could be made)");
    openrac_xbox_console_line(where, std::strlen(where));
    openrac_xbox_sampler_start();
    openrac_xbox_audio_start();  // the sound: the engine's mix and the music voices (audio_xbox.c)
    const int status = openrac_xbox_guarded_main(openrac_main, argc, argv);

    char line[64];
    std::snprintf(line, sizeof line, "the program returned %d", status);
    openrac_xbox_console_hold(line);
}

// operator new for the port: as the library's, but a request the heap cannot meet is logged with
// its size, the free memory and the caller before std::bad_alloc goes up, since the Xbox has no
// backtrace to say which allocation failed.
// The memory itself: new_cache.cpp (malloc's, with the middle sizes kept for reuse).
extern "C" void* openrac_xbox_take(std::size_t bytes);
extern "C" void openrac_xbox_give(void* p);
extern "C" int openrac_xbox_gs_make_room(std::size_t bytes);

namespace {
[[noreturn]] void out_of_memory(std::size_t size, void* caller) {
    xbox_memory_status status{};
    status.length = sizeof(status);
    GlobalMemoryStatus(&status);
    char text[160];
    std::snprintf(text, sizeof(text),
        "out of memory: %lu bytes asked for by code at %p, %lu KB free",
        static_cast<unsigned long>(size), caller, status.avail_phys / 1024ul);
    openrac::log::error("{}", text);
    throw std::bad_alloc();
}

// The last big requests, for a debugger: how much and by which code.
struct Big {
    std::size_t size;
    void* caller;
    void* at;
};

extern "C" {
Big openrac_xbox_big[64];
unsigned openrac_xbox_big_n;
}

void* allocate(std::size_t size, void* caller) {
    if (size == 0) {
        size = 1;
    }
    for (int tries = 0;; ++tries) {
        if (void* p = openrac_xbox_take(size)) {
            if (size >= 512u * 1024u) {
                openrac_xbox_big[openrac_xbox_big_n++ % 64] = {size, caller, p};
            }
            return p;
        }
        // The level's drawing lists fill what memory there is, and give way.
        if (tries < 4 && openrac_xbox_gs_make_room(size) != 0) {
            continue;
        }
        std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) {
            out_of_memory(size, caller);
        }
        handler();
    }
}
}  // namespace

void* operator new(std::size_t size) { return allocate(size, __builtin_return_address(0)); }
void* operator new[](std::size_t size) { return allocate(size, __builtin_return_address(0)); }
void operator delete(void* p) noexcept { openrac_xbox_give(p); }
void operator delete[](void* p) noexcept { openrac_xbox_give(p); }
void operator delete(void* p, std::size_t) noexcept { openrac_xbox_give(p); }
void operator delete[](void* p, std::size_t) noexcept { openrac_xbox_give(p); }
