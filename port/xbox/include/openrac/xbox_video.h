/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The television's signal (xbox/platform/video_signal.c): 720p for the widescreen picture, which stays
 * 640x480 in memory and is spread over it by the video output's own scaler. */
#ifndef OPENRAC_XBOX_VIDEO_H
#define OPENRAC_XBOX_VIDEO_H

/* On the picture's thread, before each picture: puts out the signal openrac_xbox_wide asks for. */
void openrac_xbox_video_signal(void);

#endif
