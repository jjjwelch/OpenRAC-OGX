/* The original Xbox build's on-screen console (port/xbox/platform/console.c). */
#ifndef OPENRAC_XBOX_CONSOLE_H
#define OPENRAC_XBOX_CONSOLE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the console's thread, which owns Direct3D and draws the latest lines. */
void openrac_xbox_console_start(void);
/* Adds `length` bytes of text (one or more lines) to the screen and to the debug channel. */
void openrac_xbox_console_line(const char* text, size_t length);
/* Shows `why` (or that the program ended) and waits for BACK or START, then goes back to the
 * dashboard. Never returns. */
__attribute__((noreturn)) void openrac_xbox_console_hold(const char* why);

/* The game's progress for the status line: frames run, and the loaded level (-1: the menus). */
void openrac_xbox_console_status(unsigned long frame, int level);
/* Turns the log over the game's picture on or off (both thumbsticks clicked, pad_xbox.c). */
void openrac_xbox_console_toggle(void);
/* A line over the picture for four seconds (kept by its pointer). */
void openrac_xbox_console_say(const char *text);

/* The sampling profiler (sampler.c): started on the game's thread, reported when frames stop. */
void openrac_xbox_sampler_start(void);
int openrac_xbox_sampler_report(char* out, size_t size);
/* Appends the samples since the last call to a file (the profile, for the PC to symbolise). */
void openrac_xbox_sampler_dump(const char* path, unsigned long frame);
/* The render thread sampled too (called on it), and its samples appended to their own file. */
void openrac_xbox_sampler_watch_render(void);
void openrac_xbox_sampler_dump_render(const char* path, unsigned long frame);

/* Runs body(argc, argv) under the hard-fault handler: a fault shows its code, address, registers
 * and callers on the screen and waits there, instead of stopping the console silently. */
int openrac_xbox_guarded_main(int (*body)(int, char**), int argc, char** argv);

#ifdef __cplusplus
}
#endif

#endif
