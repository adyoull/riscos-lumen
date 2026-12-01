/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* level: how far a photo is tilted, from its lines (a horizon, a
   building's edges, a door frame), for Straighten's automatic setting.

   The picture is made smaller (800 pixels across at most), its edges found
   (Sobel), and each strong edge votes in a Hough transform for the lines
   through it that are within 15 degrees of level or upright, a tenth of a
   degree apart, only near its own direction. The line with the most votes
   (the longest straight edge) is the tilt; one shorter than a quarter of
   the picture's width (or height, for an upright one) isn't trusted, and
   nothing is said. */
#ifndef LUMEN_LEVEL_H
#define LUMEN_LEVEL_H
#include <stdint.h>

/* lin: 16-bit linear RGB, w x h (the picture before any straightening).
   1 and the tilt in *deg (degrees, clockwise as seen: the line goes down
   to the right; -15 to 15), or 0 if there's no line long enough to go by. */
int level_find (const uint16_t *lin, int w, int h, float *deg);
/* Straighten's setting (recipe P_ANGLE) that levels a tilt found so,
   flipped: the photo is mirrored (P_FLIP). */
float level_straighten (float deg, int flipped);

#endif
