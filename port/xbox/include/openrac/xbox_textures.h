/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * A texture's smaller levels (xbox/platform/texture_levels.c). Pixels are 0xAARRGGBB.
 */
#ifndef OPENRAC_XBOX_TEXTURES_H
#define OPENRAC_XBOX_TEXTURES_H
#include <stddef.h>
#include <stdint.h>
/* How many levels a w x h texture gets, itself among them: up to 4, none under 8 pixels. */
int openrac_texture_levels(int w, int h);
/* DXT1 or DXT5 blocks to pixels, and pixels to blocks. */
void openrac_texture_unpack(const void *from, int dxt5, int w, int h, uint32_t *out);
void openrac_texture_pack(const uint32_t *px, int dxt5, int w, int h, void *to);
/* Whether its alpha cuts a shape out: all or nothing, nearly everywhere. */
int openrac_texture_cut_out(const uint32_t *px, int count);
/* The w x h picture halved each way, in place. */
void openrac_texture_halve(uint32_t *px, int w, int h, int cut);
#endif
