/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* export: writes a version (an original through its recipe) as a new
   JPEG, PNG or TIFF (8 bits a channel, LZW: tiffmeta.h), at full size or smaller, a few rows at a time so the
   desktop stays usable.

   The original is decoded at the size needed (libjpeg's DCT scaling and
   area averaging, as for thumbnails) into 8-bit RGB - the only whole
   picture held, 3 bytes a pixel - and then each band of output rows goes
   through the geometry (in linear light), the develop pipeline and
   straight into the encoder. The original's EXIF goes with it (see
   exifout.h), in a JPEG's APP1 segment, a PNG's eXIf chunk or a TIFF's own tags. The file gets its RISC OS filetype at the
   end; a failed or abandoned export leaves no file behind. */
#ifndef LUMEN_EXPORT_H
#define LUMEN_EXPORT_H
#include <stddef.h>
#include <stdint.h>
#include "recipe.h"
#include "exif.h"

/* A Sprite is a 32-bit RISC OS sprite (sprite.h): sRGB, no metadata. */
enum { EXPORT_JPEG, EXPORT_PNG, EXPORT_TIFF, EXPORT_SPRITE, EXPORT_FITS, EXPORT_MEMORY };
/* EXPORT_MEMORY: no file (dst unused); the picture is kept, 16-bit sRGB
   as seen (3 a pixel), for export_take_memory: a layer (layer.h). */

/* Sharpening for the output, after any in the recipe: none, then for
   screens (low), for most uses (standard) and for print (high). */
enum { EXPORT_SHARP_NONE, EXPORT_SHARP_LOW, EXPORT_SHARP_STANDARD, EXPORT_SHARP_HIGH };

typedef struct
{
  int format;                          /* EXPORT_JPEG, EXPORT_PNG, EXPORT_TIFF, EXPORT_SPRITE or EXPORT_FITS
                                          (32-bit floating point, 0-1 as seen: for astronomy programs) */
  int quality;                         /* JPEG, 1-100 */
  int max_side;                        /* longer side in pixels; 0 = full size */
  char software[32];                   /* EXIF Software, "" for none */
  int box_w, box_h;                    /* fit inside this box (0 x 0: no box); with max_side, both apply */
  int colour;                          /* CS_SRGB, CS_ADOBE or CS_P3 (colour.h): with a profile unless sRGB */
  int out_sharpen;                     /* EXPORT_SHARP_* */
  int bits16;                          /* TIFF and PNG: 16 bits a sample (otherwise 8) */
} export_opts;

typedef struct exporter exporter;

/* src_w x src_h is the original's stored size (for working out how far
   it may be shrunk while decoding). NULL on error, message in err. */
exporter *export_start (const char *src, int src_w, int src_h, int orientation,
                        const recipe *r, const char *dst, const export_opts *o,
                        char *err, size_t errlen);
/* What the library knows of the photo (camera, date, exposure): the EXIF
   written when the original has none of its own to copy (exifout.h). */
void export_set_known (exporter *e, const img_info *known);
/* known's date taken (EXIFOUT_TAKEN) or place (EXIFOUT_PLACE) instead of
   the original's own (the library's, changed with Change date and place). */
void export_set_replace (exporter *e, int replace);
/* The photo's caption and keywords ("a, b"), written as XMP (xmp.h). */
/* What the library changed after the camera (the date or place), said in
   the EXIF's ImageHistory and the XMP's photoshop:History; before
   export_set_tags. */
void export_set_history (exporter *e, const char *history);
void export_set_tags (exporter *e, const char *caption, const char *keywords);
/* Does up to rows rows of work. 0: more to do; 1: written; -1: failed. */
/* 1 if its steps must be on the main thread (a plug-in reads the photo);
   otherwise, once started, export_step may be called to the end on a
   worker thread (mt.h). Started and freed on the main thread. */
int export_on_main (const exporter *e);
/* Its steps to the end on a worker thread, while the main thread goes on:
   NULL if that can't be (no workers, export_on_main, no memory: step it
   here as before). Then export_bg_done: 0 still working, 1 written, -1
   failed (export_error (export_bg_exporter (b)) says why, once done).
   export_bg_free frees the exporter too (stopping it, and removing its
   unfinished file, if it isn't done). */
typedef struct export_bg export_bg;
export_bg *export_in_background (exporter *e);
int export_bg_done (export_bg *b);   /* (main thread: it reads and writes the files) */
exporter *export_bg_exporter (const export_bg *b);
void export_bg_free (export_bg *b);
int export_step (exporter *e, int rows);
int export_progress (const exporter *e);   /* 0-100 */
/* What it is doing: EXPORT_PLUGIN (a raw file's plug-in developing it),
   EXPORT_READING (reading the photo, or the plug-in's picture), or
   EXPORT_WORKING (adjusting, sharpening and writing). */
enum { EXPORT_PLUGIN, EXPORT_READING, EXPORT_WORKING };
int export_phase (const exporter *e);
const char *export_error (const exporter *e);
void export_size (const exporter *e, int *w, int *h);  /* once decoding is done */
/* EXPORT_MEMORY, once written: the picture (the caller frees it) and its
   size; NULL if there's none. */
uint16_t *export_take_memory (exporter *e, int *w, int *h);
/* Frees it; if it hadn't finished, its partial file is removed. */
void export_free (exporter *e);

/* The output size for an original of w x h (as oriented) with recipe r. */
void export_plan_size (int w, int h, const recipe *r, int max_side, int *ow, int *oh);
/* The same with all of o's limits (longer side, and the box). */
void export_plan_opts (int w, int h, const recipe *r, const export_opts *o, int *ow, int *oh);

#endif
