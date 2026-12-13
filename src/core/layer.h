/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* layer: a photo's layer (recipe.h's recipe_layer), made and blended.

   The other photo is exported into memory (export.h's EXPORT_MEMORY) with
   its own recipe, at the scale the base photo is being worked at, and put
   centred on a canvas the size of the base picture upright (before its
   geometry). Outside the other photo the canvas is the blend's "no
   change" colour (black for Screen, Add, Lighten and Subtract, white for
   Multiply and Divide), so after the base's geometry carries the canvas
   along (geom_rows and the rest, as the photo itself), the canvas can be
   blended everywhere without a mask. Blending is on the colours as seen
   (sRGB), as in a paint program and as Combine does, after the base's
   adjustments.

   Which file and recipe a library id means is the library's business: the
   program sets a resolver (layer_set_resolver) that fills a layer_source. */
#ifndef LUMEN_LAYER_H
#define LUMEN_LAYER_H
#include <stddef.h>
#include <stdint.h>
#include "recipe.h"

typedef struct
{
  char path[1024];
  int w, h, orientation;               /* stored size and EXIF orientation */
  recipe r;                            /* its recipe (its own layer isn't used) */
} layer_source;

/* 0 and src filled, or -1 if the id isn't in the library (or is missing). */
typedef int layer_resolver (void *ctx, long long id, layer_source *src);
void layer_set_resolver (layer_resolver *fn, void *ctx);
int layer_resolve (long long id, layer_source *src);
void *layer_resolver_ctx (void);    /* the ctx it was set with (NULL for none) */

/* The canvas: w x h linear 16-bit RGB; the other photo covers x0..x1-1,
   y0..y1-1, the rest is filled for `fill` (a BLEND_* mode). */
typedef struct
{
  uint16_t *px;
  int w, h, x0, y0, x1, y1, fill;
} layer_canvas;

/* Making one, a little at a time: for a base photo whose full size
   upright is fw x fh, a canvas cw x ch (the base as decoded, upright).
   NULL with a message if it can't start. */
typedef struct layer_job layer_job;
layer_job *layer_start (const recipe *base, int fw, int fh, int cw, int ch, char *err, size_t en);
int layer_on_main (const layer_job *j);     /* its steps must be on the main thread (a plug-in) */
int layer_step (layer_job *j, int rows);    /* 0 more to do, 1 made, -1 failed */
const char *layer_error (const layer_job *j);
/* Once made: the canvas (the caller frees c->px with layer_canvas_free). */
int layer_take (layer_job *j, layer_canvas *c);
void layer_free (layer_job *j);
/* All at once: 0, or -1 with a message. */
int layer_make (const recipe *base, int fw, int fh, int cw, int ch, layer_canvas *c, char *err, size_t en);
void layer_canvas_free (layer_canvas *c);
/* The canvas made smaller (or larger), each pixel its nearest: a canvas
   for a half-size copy of the base. 0, or -1 (no memory). */
int layer_canvas_scale (const layer_canvas *from, int w, int h, layer_canvas *to);
/* Outside the photo filled for mode (done when the mode changes). */
void layer_canvas_fill (layer_canvas *c, int mode);
/* The fill a mode wants: 0 black or 65535 white (linear). */
uint16_t layer_fill_value (int mode);

/* A canvas cw x ch from a small picture of the layer's photo (8-bit sRGB,
   its thumbnail), made tw x th and centred: for thumbnails. 0, or -1. */
int layer_canvas_from_rgb8 (const unsigned char *rgb, int w, int h, int tw, int th, int cw, int ch, int mode,
                            layer_canvas *c);

/* One sample blended, a over b, both 0-255 or both 0-65535 (max). */
unsigned layer_blend_value (unsigned a, unsigned b, int mode, unsigned max);
/* n pixels of the base's finished picture (32bpp &00BBGGRR sprite pixels,
   or 16-bit sRGB 3 a pixel) with n of the layer after geometry (linear
   16-bit), by mode and opacity (0-100). */
void layer_blend32 (uint32_t *px, const uint16_t *lin, size_t n, int mode, float opacity);
void layer_blend48 (uint16_t *px, const uint16_t *lin, size_t n, int mode, float opacity);

#endif
