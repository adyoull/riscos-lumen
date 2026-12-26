/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* thumbgen: makes a thumbnail (a small JPEG) from a JPEG or PNG, a few
   rows at a time, so the desktop stays responsive while it works.

     thumbgen *t = thumbgen_start (src, dst, 256, orientation, err, sizeof err);
     while ((r = thumbgen_step (t, 16)) == 0) ... return to the Wimp ...
     thumbgen_free (t);

   JPEGs are decoded with libjpeg's DCT scaling (1/2, 1/4, 1/8; or any
   eighth, see thumbgen_eighths) as close to the thumbnail size as it
   allows, then box-filtered down; PNGs are read
   row by row and box-filtered. The EXIF orientation is applied at the end.
   Photos in Adobe RGB or Display P3 are converted to sRGB (colour.h). */
#ifndef LUMEN_THUMBGEN_H
#define LUMEN_THUMBGEN_H
#include <stddef.h>
#include "exif.h"
#include "fits.h"

typedef struct thumbgen thumbgen;

/* Opens src and reads its header. NULL on error, with a message in err.
   dst NULL: nothing is written; take the pixels with thumbgen_take. */
thumbgen *thumbgen_start (const char *src, const char *dst, int max_side,
                          int orientation, char *err, size_t errlen);
/* As thumbgen_start; flags THUMBGEN_DEEP: a picture with more than 8 bits
   a sample (a 16-bit PNG, TIFF or PPM, or a FITS picture, stretched) is
   kept at 16 bits, for thumbgen_take16 (thumbgen_take still gives 8). */
#define THUMBGEN_DEEP 1
/* THUMBGEN_PRELOAD (with worker threads, mt.h): a JPEG or PNG is read
   into memory first, a slice at a time by thumbgen_step on the main thread
   (thumbgen_loading says while), then decoded from there, so a worker
   that takes it over makes no calls to the filing system: each of a
   worker's goes to core 0, which serves them within a budget, and reading
   that way is several times slower than reading here. */
#define THUMBGEN_PRELOAD 2
thumbgen *thumbgen_start_ex (const char *src, const char *dst, int max_side, int orientation, int flags,
                             char *err, size_t errlen);
/* Decodes up to rows source rows. 0: more to do; 1: finished, dst written;
   -1: failed (message from thumbgen_error). */
int thumbgen_step (thumbgen *t, int rows);
const char *thumbgen_error (const thumbgen *t);
/* The colour space found in the file (colour.h's CS_*); Adobe RGB and
   Display P3 are converted to sRGB as they are decoded. */
int thumbgen_colour (const thumbgen *t);
/* A camera raw file (through the LibRaw plug-in, rawjob.h): 1 and its
   details (size, orientation, camera...) once the plug-in has given them. */
int thumbgen_raw_details (const thumbgen *t, img_info *info);
/* 1 if its steps must be on the main thread (a plug-in does the work:
   rawjob). Otherwise, once started, it may be stepped to the end and
   taken on a worker thread (mt.h); started and freed on the main one. */
int thumbgen_on_main (const thumbgen *t);
/* 1 while THUMBGEN_PRELOAD's reading is still to do (main thread). */
int thumbgen_loading (const thumbgen *t);
/* A camera raw file gives its camera's preview for a picture of at most
   THUMBGEN_PREVIEW_SIDE (thumbnails), and is developed by the plug-in for
   anything bigger (the viewer, 100%, export, print): the preview can look
   quite unlike the raw. 1 if this one is being developed. */
#define THUMBGEN_PREVIEW_SIDE 256
int thumbgen_raw_developed (const thumbgen *t);
/* The thumbnail's size, once finished (after orientation). */
void thumbgen_size (const thumbgen *t, int *w, int *h);
void thumbgen_free (thumbgen *t);
/* A FITS picture's stretch for the screen (a recipe's Stretch group,
   thumbgen_fits_look): set it just before thumbgen_start, and back to
   NULL after. */
void thumbgen_set_fits_look (const fits_look *lk);   /* NULL: back to the full auto-stretch */
/* A recipe's Stretch group as a fits_look (NULL: the default). */
fits_look thumbgen_fits_look (const void *recipe);
/* A camera raw file waiting for the plug-in: its job goes first. */
void thumbgen_hurry (thumbgen *t);
/* A camera raw file whose plug-in job hasn't finished yet (waiting or
   running): 1. */
int thumbgen_raw_waiting (const thumbgen *t);
int thumbgen_progress (const thumbgen *t);   /* 0-100 */

/* Decoding JPEGs at any eighth of their size (3/8 for a 6000-pixel photo
   shown at 1600) rather than only 1/2, 1/4 and 1/8: fewer pixels, but
   libjpeg-turbo has NEON code only for the halvings. Off unless
   Lumen$JPEGEighths (LUMEN_JPEG_EIGHTHS) is 1; 0/1 sets it, -1 goes back
   to the variable. */
void thumbgen_eighths (int on);
int thumbgen_eighths_on (void);
/* The scale m (decoding at m/8) for a JPEG whose longer side is longer. */
int thumbgen_jpeg_eighths (int longer, int max_side);

typedef struct rgb_image rgb_image;
/* Once finished: hands over the image (free img->rgb). 0 on success. */
int thumbgen_take (thumbgen *t, rgb_image *img);

/* An 8-bit RGB image, rows top-down, 3 bytes a pixel, no padding. */
struct rgb_image { int w, h; unsigned char *rgb; };

/* A 16-bit one: sRGB-encoded 0-65535, three a pixel. */
typedef struct { int w, h; uint16_t *rgb; } rgb16_image;
/* Once finished with THUMBGEN_DEEP: 1 if it was kept at 16 bits. */
int thumbgen_deep (const thumbgen *t);
/* Then hands it over (free img->rgb): 0, or -1 if it wasn't kept so (take
   the 8-bit picture instead). Either this or thumbgen_take, not both. */
int thumbgen_take16 (thumbgen *t, rgb16_image *img);
/* As img_orient, at 16 bits. */
int img_orient16 (rgb16_image *img, int orientation);
/* 16 bits to 8, rounded: n pixels into out (n * 3 bytes). */
void img_16_to_8 (const uint16_t *in, unsigned char *out, size_t n);


/* A FITS picture as read, before its stretch: made smaller, linear
   values (0-1 of the data's range, at full precision), three a pixel,
   not yet turned (orientation). */
typedef struct
{
  int w, h, orientation;
  float *px;
  fits_stats st;
  int bg_on;                  /* the sky's gradient was taken away from px (fits_look's gradient) */
} fits_linear;
/* Once a FITS picture is finished: hands over its linear pixels too, so
   it can be stretched again without reading the file (free with
   fits_linear_free). 0, or -1 if it isn't a FITS picture. */
int thumbgen_take_fits (thumbgen *t, fits_linear *fl);
/* fl stretched (amount 0-100, black -100 to 100) and turned, as
   thumbgen_take would have given it read so: img->rgb to free. 0, or -1. */
int thumbgen_fits_render (const fits_linear *fl, const fits_look *lk, rgb_image *img);
void fits_linear_free (fits_linear *fl);
/* thumbgen_fits_render at 16 bits (as seen, 0-65535). */
int thumbgen_fits_render16 (const fits_linear *fl, const fits_look *lk, rgb16_image *img);

/* Loads a (small) JPEG whole, e.g. a thumbnail for display. 0 on success;
   free img->rgb when done. */
int img_load_jpeg (const char *path, rgb_image *img, char *err, size_t errlen);
/* Writes img as a JPEG. 0 on success. */
int img_save_jpeg (const rgb_image *img, const char *path, int quality, char *err, size_t errlen);
/* The same into memory (a buffer from malloc, *out: free it). For a
   worker thread (mt.h), whose own calls to the filing system are slow:
   the main thread writes it, with img_write_file. 0, or -1. */
int img_encode_jpeg (const rgb_image *img, int quality, unsigned char **out, unsigned long *len, char *err, size_t errlen);
int img_write_file (const char *path, const void *data, size_t len, char *err, size_t errlen);
/* Writes img as a 16-bit PNG (sRGB). 0 on success. */
int img_save_png16 (const rgb16_image *img, const char *path, char *err, size_t errlen);
/* Applies EXIF orientation 1-8 in place (may swap w and h). 0 on success. */
int img_orient (rgb_image *img, int orientation);

#endif
