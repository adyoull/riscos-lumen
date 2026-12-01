/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* sprite: RISC OS sprite files (&FF9), what Paint and the desktop use.

   A sprite file is a sprite area without its first word: the number of
   sprites, the offset to the first and to the free space, then each
   sprite (its size, a 12-character name, its width in words and height,
   the bits used at each end of a row, where the picture and mask start,
   and its mode word). Lumen reads sprites of 1, 2, 4 and 8 bits a pixel
   (with their palette, or the desktop's colours if they have none), 16
   bits (1:5:5:5, 5:6:5 and 4:4:4:4) and 32 bits, in old screen modes
   and new ones, with a mask (a pixel's worth, 1 bit or an 8-bit alpha
   channel); masked pixels are put on Lumen's grey, as a PNG's are. A
   file of several sprites is shown as its biggest. Old modes whose pixels
   aren't square (mode 12's, twice as tall as wide) are made square.

   Lumen writes 32-bit sprites (16 million colours, 90 dpi), which Paint
   and RISC OS 5 show. All the values in a file are checked against its
   size. */
#ifndef LUMEN_SPRITE_H
#define LUMEN_SPRITE_H
#include <stdio.h>
#include <stddef.h>
#include "thumbgen.h"

/* 1 if buf (a file's first bytes, at least SPRITE_PROBE of them) looks
   like a sprite file: a sensible header and first sprite. */
#define SPRITE_PROBE 56
/* Sprite files whose biggest sprite is smaller than this (icons) aren't
   imported as photos. */
#define SPRITE_MIN_SIDE 64
int sprite_is (const unsigned char *buf, size_t len);

typedef struct
{
  int w, h;                   /* the picture as shown (square pixels) */
  int bpp;                    /* 1, 2, 4, 8, 16 or 32 */
  int masked;                 /* has a mask or alpha */
  int nsprites;               /* in the file */
  char name[13];              /* the sprite shown */
  int xdpi, ydpi;             /* as stored */
} sprite_info;

/* The sprite Lumen shows from f (its biggest): its details. 0, or -1
   with a message for people in err. */
int sprite_read_info (FILE *f, sprite_info *si, char *err, size_t n);
/* That sprite as 8-bit RGB (masked pixels on Lumen's grey): img->rgb to
   free. 0, or -1 with a message. */
int sprite_load (FILE *f, rgb_image *img, sprite_info *si, char *err, size_t n);

/* Writing: a 32-bit sprite of w x h, rows given top first (RGB), named
   name (up to 12 characters, made lower case). */
typedef struct sprite_writer sprite_writer;
sprite_writer *sprite_write_start (FILE *f, int w, int h, const char *name, char *err, size_t n);
int sprite_write_row (sprite_writer *sw, const unsigned char *rgb);
/* 0, or -1 if the rows were too few or couldn't be written. Frees it. */
int sprite_write_finish (sprite_writer *sw, char *err, size_t n);
void sprite_write_free (sprite_writer *sw);
/* A whole image saved as a sprite file. 0, or -1 with a message. */
int sprite_save (const rgb_image *img, const char *path, const char *name, char *err, size_t n);

#endif
