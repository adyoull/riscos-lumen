/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* combine: two photos made into one, the second laid over the first as
   a layer in a paint program is, with a blend mode. For astronomers
   who take the stars out of a picture (StarNet, a DWARF's own
   processing) to work on the nebula or galaxy, then put the stars back:
   the starless picture first, the stars-only one over it with Screen.

   Each photo is used as Lumen shows it, with all its adjustments (a
   FITS picture stretched as its Stretch group says), so each can be
   worked on first: the nebula brought out, the stars made smaller or
   fainter. The result is the first photo's size; a second of another
   size is centred on it (a DWARF's starless FITS is 2 pixels wider than
   its stars-only JPEG). Blending is on the colours as seen (sRGB, 8
   bits), as in a paint program, so it looks as it does there:
     Screen   1 - (1 - a)(1 - b): lightens, never past white; stars on a
              black sky leave the rest as it was. The usual choice.
     Add      a + b (to white): brighter, the stars' cores harder.
     Lighten  the lighter of the two, each colour on its own.
     Subtract a - b (to black): the second taken from the first, as a
              gradient or a glow is.
     Multiply a b: darkens; white leaves it as it was, as a mask does.
     Divide   a / b (to white): white leaves it as it was, darker
              brightens; the second's black leaves white.
   It's saved as a PNG (lossless). It works a little at a time: each
   photo is exported (export.h) to a file beside the result, then the
   two are read a row at a time and blended, so neither need be held
   whole; the two files are removed after. */
#ifndef LUMEN_COMBINE_H
#define LUMEN_COMBINE_H
#include <stddef.h>
#include "recipe.h"

enum { BLEND_SCREEN, BLEND_ADD, BLEND_LIGHTEN, BLEND_SUBTRACT, BLEND_MULTIPLY, BLEND_DIVIDE, BLEND_MODES };

/* A photo to combine: its file, stored size, orientation (EXIF) and
   adjustments, as the library has them. */
typedef struct
{
  const char *path;
  int w, h, orientation;
  const recipe *r;
} combine_photo;

typedef struct combine_job combine_job;

/* base below, over on top, saved to out (a PNG). NULL with a message
   if it can't start. */
combine_job *combine_start (const combine_photo *base, const combine_photo *over, int mode, const char *out, char *err,
                            size_t errlen);
/* Works until now() reaches deadline. 0: more to do; 1: written; -1:
   failed (combine_error says why; nothing is left behind). */
int combine_step (combine_job *j, unsigned (*now) (void), unsigned deadline);
const char *combine_error (const combine_job *j);
int combine_progress (const combine_job *j);   /* 0-100 */
/* Once finished: the result's size, and where the second photo went
   on it (its top left; 0, 0 when the two were the same size). */
void combine_size (const combine_job *j, int *w, int *h, int *ox, int *oy, int *ow, int *oh);
/* Stops (an unfinished result and the work files are removed) and frees. */
void combine_free (combine_job *j);
/* One row's worth of blending, n pixels of 8-bit RGB: over onto base,
   in place. For the tests, and the job itself. */
void combine_blend (unsigned char *base, const unsigned char *over, size_t n, int mode);
const char *combine_mode_name (int mode);

#endif
