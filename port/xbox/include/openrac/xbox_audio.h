/* SPDX-License-Identifier: GPL-3.0-or-later
 * The Xbox's sound: the engine's mix to a DirectSound stream (xbox/platform/audio_xbox.c), and the
 * music on hardware voices (xbox/platform/music_xbox.c). */
#ifndef OPENRAC_XBOX_AUDIO_H
#define OPENRAC_XBOX_AUDIO_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Starts the thread that plays the engine's mix (once; later calls do nothing). */
void openrac_xbox_audio_start(void);
/* Whether D:\data\xbox\music\<sector>.xad is there, and its rate and length in frames. */
int openrac_xbox_music_file(uint32_t sector, uint32_t *rate, uint32_t *frames);
/* Each mix, on the sound engine's thread: the tracks to be heard now, then _end, which stops the
 * voices not asked for and keeps the rest fed. `position` is in the track's frames, `gain` linear. */
void openrac_xbox_music_begin(void);
void openrac_xbox_music_want(const void *stream, const void *track, uint32_t sector, double position, int loop,
                             double gain, int paused);
void openrac_xbox_music_end(void);
#ifdef __cplusplus
}
#endif
#endif
