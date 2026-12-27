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
/* The loudest the console's output has been since the last call (0 to 1, by the chip's own meter);
 * below 0 when there is no telling. */
float openrac_xbox_audio_heard(void);
/* Whether D:\data\xbox\music\<sector>.xad is there, and its rate and length in frames. */
int openrac_xbox_music_file(uint32_t sector, uint32_t *rate, uint32_t *frames);
/* Each mix, on the sound engine's thread: the tracks to be heard now, then _end, which hands the
 * list to the music's thread (openrac_xbox_music_start): it stops the voices not asked for, starts
 * the new ones and keeps them fed from their files. `position` is in the track's frames, `gain`
 * linear. */
void openrac_xbox_music_start(void);
void openrac_xbox_music_begin(void);
void openrac_xbox_music_want(const void *stream, const void *track, uint32_t sector, double position, int loop,
                             double gain, int paused);
void openrac_xbox_music_end(void);

/* Sound effects on hardware voices (sfx_xbox.c). A tone's decoded 16-bit sample as Xbox ADPCM in
 * physical memory (loops moved onto whole blocks): 1 and the data, or 0. */
int openrac_xbox_sfx_encode(const int16_t *pcm, uint32_t frames, uint32_t loop_start, int looped, void **data,
                            uint32_t *bytes, uint32_t *loop_start_bytes, uint32_t *loop_bytes);
void openrac_xbox_sfx_free(void *data);
/* One 36-byte block of it back to its 64 samples. */
void openrac_xbox_sfx_decode(const uint8_t *in, int16_t *out);
/* Voice `slot` (one per mixer voice): start a sample, change its speed (1 = 48 kHz) and left/right
 * gain (below 0: that side upside down), stop it; _commit hands the changes to the chip. */
void openrac_xbox_sfx_play(int slot, const void *data, uint32_t bytes, uint32_t loop_start_bytes, uint32_t loop_bytes,
                           int looped, float speed, float left, float right);
void openrac_xbox_sfx_set(int slot, float speed, float left, float right);
void openrac_xbox_sfx_stop(int slot);
/* Whether the chip still plays the voice (a sample that does not loop ends by itself). */
int openrac_xbox_sfx_playing(int slot);
void openrac_xbox_sfx_commit(void);
/* Every voice playing paused where it is (1), or let go on (0). */
void openrac_xbox_sfx_hold(int held);
/* Marks this moment (a save of the game's) for the log: the sounds a few seconds about it are told. */
void openrac_xbox_sfx_mark(void);
void openrac_xbox_sfx_told(void (*out)(const char *line));
#ifdef __cplusplus
}
#endif
#endif
