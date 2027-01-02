/* The Xbox controllers as the game's pads (port/xbox/platform/pad_xbox.c). */
#ifndef OPENRAC_XBOX_PAD_H
#define OPENRAC_XBOX_PAD_H

#ifdef __cplusplus
extern "C" {
#endif

/* Port `port`'s controller as the console's pad: buttons active low in the console's order, the
 * sticks as (right x, right y, left x, left y). Nonzero while a controller is in that port. */
int openrac_xbox_pad(int port, unsigned short* buttons, unsigned char analog[4]);

/* The first controller's motors for the next `ms` milliseconds: the large one 0 to 255, the small one on or
 * off. Still after that, and while the option (xbox_settings.h) is off. */
void openrac_xbox_motors(int large, int small, unsigned ms);
/* Sends it: every few milliseconds on a thread that does not wait for the game (audio_xbox.c). */
void openrac_xbox_motors_run(void);

#ifdef __cplusplus
}
#endif

#endif
