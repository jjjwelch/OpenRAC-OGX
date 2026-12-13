/* The Xbox controllers as the game's pads (port/xbox/platform/pad_xbox.c). */
#ifndef OPENRAC_XBOX_PAD_H
#define OPENRAC_XBOX_PAD_H

#ifdef __cplusplus
extern "C" {
#endif

/* Port `port`'s controller as the console's pad: buttons active low in the console's order, the
 * sticks as (right x, right y, left x, left y). Nonzero while a controller is in that port. */
int openrac_xbox_pad(int port, unsigned short* buttons, unsigned char analog[4]);

#ifdef __cplusplus
}
#endif

#endif
