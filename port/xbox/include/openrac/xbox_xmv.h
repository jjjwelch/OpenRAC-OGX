/* SPDX-License-Identifier: GPL-3.0-or-later
 * The Xbox's XMV movies, streamed a packet at a time (xbox/platform/xmv_movie.c). */
#ifndef OPENRAC_XBOX_XMV_H
#define OPENRAC_XBOX_XMV_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct XmvMovie XmvMovie;
/* Opens the movie (null if it is missing or not an XMV this reads) and starts its sound. */
XmvMovie *openrac_xmv_open(const char *path, int *width, int *height, double *fps);
/* The next frame into `argb` (B low, `pitch` pixels a row): 1, 0 at the end, -1 on a bad file. */
int openrac_xmv_next_frame(XmvMovie *m, uint32_t *argb, int pitch);
/* The next frame decoded but not converted (catching up): as above. */
int openrac_xmv_skip_frame(XmvMovie *m);
int openrac_xmv_has_sound(const XmvMovie *m);
/* The loudest the console put out during it (0 to 1, from two seconds in), and whether the sound had to
 * be begun again; 0 if it has none. */
/* `volume`: what it was played at, in dB. */
int openrac_xmv_sound_report(const XmvMovie *m, float *loudest, int *again, float *volume);
void openrac_xmv_close(XmvMovie *m);
#ifdef __cplusplus
}
#endif
#endif
