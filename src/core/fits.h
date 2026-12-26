/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* fits: reads FITS pictures, the format astronomers' cameras and programs
   save (.fits, .fit, .fts): from a dedicated astro camera, a DSLR's
   frames converted by Siril, or a stack.

   A FITS file is text header blocks (80-character cards, KEY = value, in
   2880-byte blocks ending with END) followed by the data, big-endian:
   8, 16 or 32-bit integers (with BZERO and BSCALE) or 32 or 64-bit
   floating point. Lumen reads a 2-D picture (grey, or a camera's raw
   colour mosaic when BAYERPAT says so) or a 3-D one of three planes (red,
   green, blue), in the first HDU that holds one (the primary, or an IMAGE
   extension). Tile-compressed FITS (fpack) isn't read.

   Astronomical pictures are linear: the sky is nearly black and the
   detail is in the faintest levels. The reader stretches them for the
   screen as Siril's and PixInsight's auto-stretch does (a shadows clip and
   a midtones balance from each channel's median and its median absolute
   deviation, each colour on its own so the sky comes out grey). A picture that is already
   stretched (its median above a fifth of the range, and its sky's noise
   more than 0.4% of it wide) is shown as it is, scaled from its range;
   a linear stack on an offset (bright, but its noise a few steps wide)
   is stretched.

   Rows: FITS puts the first row at the bottom. Lumen shows it so unless
   ROWORDER says TOP-DOWN. A colour mosaic's BAYERPAT (with XBAYROFF and
   YBAYROFF) is taken as starting at the top left of the picture as shown,
   which is how Siril and the capture programs give it. */
#ifndef LUMEN_FITS_H
#define LUMEN_FITS_H
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include "exif.h"

typedef struct
{
  int bitpix;                 /* 8, 16, 32, -32, -64 */
  int w, h, planes;           /* planes: 1 or 3 */
  double bzero, bscale;
  long data;                  /* where the data starts in the file */
  int hdu;                    /* 0 the primary, 1... an extension */
  int bottom_up;              /* the first row is the bottom (the FITS default) */
  char bayer[5];              /* "RGGB", "BGGR", "GRBG", "GBRG", or "" */
  int xoff, yoff;             /* the mosaic's offsets (XBAYROFF, YBAYROFF) */
  char date_obs[24];          /* "YYYY-MM-DDThh:mm:ss..." as given, or "" */
  char object[64], telescop[64], instrume[64], filter[32], imagetyp[32], creator[64];
  double exptime;             /* seconds, 0 if not given */
  double focal;               /* mm, 0 if not given */
  double ccdtemp, gain;       /* if has_temp, has_gain */
  int has_temp, has_gain;
  int iso;                    /* ISOSPEED, 0 if not given */
  int stacked;                /* frames stacked (STACKCNT, NCOMBINE), 0 if not said */
  int geo, lat, lon;          /* SITELAT, SITELONG: GEO_POS, 1e-7 degrees */
  double datamin, datamax;    /* if has_range */
  int has_range;
} fits_hdr;

/* 1 if buf, the file's start, is a FITS file ("SIMPLE  =" ... T). */
int fits_is (const unsigned char *buf, size_t len);
/* 1 if the name ends in a FITS extension (fits, fit, fts). */
int fits_has_extension (const char *name);
/* Reads the header of f (any position: it is rewound) and finds the
   picture. 0, or -1 with a message for people in err. */
int fits_read_header (FILE *f, fits_hdr *h, char *err, size_t n);
/* "16-bit integers, colour mosaic (RGGB)", "32-bit floating point, RGB"... */
void fits_encoding (const fits_hdr *h, char *out, size_t n);
/* The details Lumen keeps: size, date taken ("YYYY:MM:DD hh:mm:ss"), the
   camera (INSTRUME), exposure, ISO, focal length and position. */
void fits_to_info (const fits_hdr *h, img_info *in);

/* Reads the picture a row at a time as 8-bit RGB, top row first,
   stretched for the screen. half: a colour mosaic is read as one pixel
   for each 2 x 2 (quicker, for pictures shown smaller than half size);
   fits_reader_size gives the size of what it reads. */
typedef struct fits_reader fits_reader;
fits_reader *fits_reader_open (FILE *f, const fits_hdr *h, int half, char *err, size_t n);
void fits_reader_size (const fits_reader *r, int *w, int *h);
/* Row y (0 the top) into rgb (w * 3 bytes). Quickest taken in order.
   0, or -1 if it couldn't be read. */
int fits_reader_row (fits_reader *r, int y, unsigned char *rgb);
/* Row y as 0-65535 linear values of the data's range, three a pixel
   (grey: the same three), before the stretch: for showing smaller, the
   picture made smaller first and stretched after (fits_stretch_lut). */
int fits_reader_row16 (fits_reader *r, int y, uint16_t *rgb);
/* What the stretch is made from: each channel's median and MAD (0-1). */
typedef struct
{
  int nch;                    /* 1 grey, 3 colour */
  double med[3], mad[3];
  /* The sky's gradient (light pollution, the Moon, a glow from one side):
     a smooth surface fitted to the background in each colour (FITS_BG_TERMS
     terms of a polynomial in u, v = -1..1 across the picture, values 0-1 of
     the range), and the median and MAD once it's taken away. has_bg 0 if
     there was too little sky to fit one. */
  int has_bg;
#define FITS_BG_TERMS 6
  float bg[3][FITS_BG_TERMS], bg_ref[3];
  double med_g[3], mad_g[3];
} fits_stats;
void fits_reader_stats (const fits_reader *r, fits_stats *st);
/* How a picture is stretched (the recipe's Stretch group, 0-1): amount
   and black as fits_stretch_params_ex; protect 0 the midtones balance,
   above 0 an arcsinh stretch whose white is further above the sky the
   higher it is (stretch_setup in fits.c), keeping bright cores; linked:
   one noise level for all the colours, so each is stretched alike. */
typedef struct { double amount, black, protect; int linked; double core; int gradient; } fits_look;
fits_look fits_look_default (void);   /* 1, 0, 0, 0, 0, 0: the full auto-stretch */
/* Gradient (lk->gradient 1): the sky's gradient (fits_stats) taken away,
   the sky kept at its median level. The reader takes it away from every
   row read once told (fits_reader_set_gradient), and the stretch is then
   made from the median and MAD without it. */
void fits_reader_set_gradient (fits_reader *r, int on);
/* The gradient's value (0-1 of the range, less the sky's level) at pixel
   (x, y) of a w x h picture, in colour c: what's taken away. */
float fits_bg_at (const fits_stats *st, int c, double x, double y, int w, int h);
/* Core (lk->core 0-1, 0 none): the bright parts of a picture stretched
   by an arcsinh curve of their own (colours linked, white 100 MADNs above
   the sky, up to 600 at 1), so a bright nebula core keeps its shape and
   colour, the rest as the look stretches it; there its detail is brought
   out too (an unsharp mask of its lightness). Where is bright is judged from the
   picture as stretched, blurred (a couple of percent of its longer side),
   so it's a part of the picture, not a level, that changes. out (w x h,
   16-bit as seen) holds the picture stretched by lk; its linear values
   are lin16 (0-65535) or linf (0-1). 0, or -1 (no memory: out unchanged). */
int fits_core16 (const fits_stats *st, const fits_look *lk, int w, int h, const uint16_t *lin16, const float *linf,
                 uint16_t *out);
/* The stretch as a table from 0-65535 linear values to 8-bit ones for
   each colour. 1 if it is stretched, 0 if shown as it is (already bright). */
int fits_stretch_lut (const fits_stats *st, const fits_look *lk, unsigned char lut[3][65536]);
/* The same to 16 bits. */
int fits_stretch_lut16 (const fits_stats *st, const fits_look *lk, uint16_t lut[3][65536]);
/* The stretch worked on the values themselves (0-1 of the range, as
   fits_reader_row_linear gives them), not through 65536 steps: what the
   16-bit pipeline uses. */
typedef struct { int on, protect; float c0[3], inv[3], a[3], b[3], m[3], med[3], ia[3], lo[3], na[3]; } fits_stretch;
/* 1 if it stretches, 0 if the picture is shown as it is. */
int fits_stretch_make (const fits_stats *st, const fits_look *lk, fits_stretch *s);
/* n pixels (three values each) to 16 bits as seen, 0-65535. */
void fits_stretch_rowf (const fits_stretch *s, const float *in, uint16_t *out, size_t n);
/* How many times the file has been read from (rows are read a block at
   a time). */
long fits_reader_reads (const fits_reader *r);
/* Every block of rows read from now on is also written to out, at the
   same place as in the file (a copy kept in the scratch cache, made while
   the picture is read anyway: the header is the caller's to copy). 0, or
   -1 for no memory. */
int fits_reader_tee (fits_reader *r, FILE *out);
/* Reads the rows not yet written to the copy (normally none), and stops
   writing it: 1 if the copy holds all the data, 0 if not (the disc full,
   say). The reader stays usable. */
int fits_reader_tee_finish (fits_reader *r);
/* Row y as linear values, 0-1 of the data's range, three a pixel
   (grey: the same three; a mosaic demosaicked, or 2 x 2 to a pixel when
   half): for lining up and stacking, which work on the data as it is. */
int fits_reader_row_linear (fits_reader *r, int y, float *rgb);
/* For stacking. The data's own values, 0-65535 of its range, row y
   (0 the top) of a plane, without demosaicking and without a dark:
   what a master dark is made of. */
int fits_reader_raw_row (fits_reader *r, int plane, int y, uint16_t *out);
/* A master dark (planes x h x w values, as fits_reader_raw_row gives,
   rows top first) taken away from every row read from now on, with
   FITS_DARK_PEDESTAL added so the noise isn't cut off at black. NULL:
   none. The reader doesn't copy it. */
#define FITS_DARK_PEDESTAL 512
void fits_reader_set_dark (fits_reader *r, const uint16_t *dark);
/* A master flat, as gains (planes x h x w, FITS_FLAT_ONE is 1): each value
   read from now on, less the dark (or bias), multiplied by its gain, which
   evens out vignetting and dust shadows. NULL: none. Not copied. */
#define FITS_FLAT_ONE 4096
void fits_reader_set_flat (fits_reader *r, const uint16_t *gain);
/* The physical values that are 0 and 1 (0 and 65535) when read: for
   integer data its type's range, for floating point what the picture
   holds. Set every frame of a stack to the first's, so all are read alike. */
void fits_reader_range (const fits_reader *r, double *lo, double *hi);
void fits_reader_set_range (fits_reader *r, double lo, double hi);
/* How much it is stretched (fits_stretch_params_ex's amount and black, and
   fits_stretch_lut's protect): the full auto-stretch until this is called. Before rows are read. */
void fits_reader_set_stretch (fits_reader *r, const fits_look *lk);
/* How it is being shown: 1 stretched (the picture is linear), 0 as it is. */
int fits_reader_stretched (const fits_reader *r);
void fits_reader_free (fits_reader *r);

/* Writing a FITS picture (a stack): planes 1 (grey) or 3 (RGB), bitpix
   16 (unsigned 16-bit, BZERO 32768) or -32 (floating point, 0-1). Rows
   are given top first, and stored bottom first as FITS has them
   (ROWORDER = 'BOTTOM-UP' says so). cards: more header cards, each
   "KEY     = value" (at most 80 characters), NULL-terminated, or NULL. */
typedef struct fits_writer fits_writer;
fits_writer *fits_writer_open (const char *path, int w, int h, int planes, int bitpix, const char *const *cards,
                               char *err, size_t n);
/* Row y (any order): planes values a pixel, 0-1 (NAN: 0). 0, or -1. */
int fits_writer_row (fits_writer *wr, int y, const float *v);
/* Pads the data to a whole block and closes it. 0, or -1 if it couldn't
   be written (the file is then removed). */
int fits_writer_close (fits_writer *wr);

/* The auto-stretch for a channel whose (0-1) median and MAD are med and
   mad: the shadows clip *c0 and the midtones balance *m; 0 if it should
   be stretched, -1 if it shouldn't (already bright, or flat). */
int fits_stretch_params (double med, double mad, double *c0, double *m);
/* The same, controlled: amount 0-1 (how far the sky is brought up
   towards the auto-stretch's level: 1 all the way, 0 not at all, only
   the black point), black -1 to 1 (the black point lower, the sky
   lighter; or higher, the sky darker). */
int fits_stretch_params_ex (double med, double mad, double amount, double black, double *c0, double *m);
/* The midtones transfer function: x (0-1) with midtones balance m. */
double fits_mtf (double m, double x);

#endif
