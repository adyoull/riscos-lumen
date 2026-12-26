/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* fits.c: see fits.h. Byte-at-a-time conversion of the big-endian data
   (no unaligned loads); every size checked against the file. */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "simd.h"
#include "fits.h"
#include "mt.h"
#include "fsys.h"

#define BLOCK 2880
#define CARD 80
#define MAX_HEADER_BLOCKS 2000         /* 5.7 MB of header: more is not a picture */
#define MAX_HDUS 16
#define STAT_ROWS 256                  /* rows (pairs, for a mosaic) sampled for the stretch */
#define STAT_BANDS 16                  /* in this many bands of rows next to each other */
#define STAT_COLS 512
/* Rows are read from the file this many bytes at a time (a plane's rows
   next to each other), not a row at a time: on RISC OS every read is a
   call to the filing system, and over a network a round trip to the
   server, so a 3840 x 2160 RGB picture took 6,500 reads and as many
   seeks (most of a minute from a NAS). */
#define READ_BLOCK (512 * 1024)
#define BRIGHT_MEDIAN 0.2              /* a median above this, */
#define STRETCHED_MADN 0.004           /* and a spread wider than this: shown as it is */
#define TARGET_BG 0.25                 /* the auto-stretch puts the sky here */
#define SHADOWS_MADN (-2.8)            /* and clips this many (normalised) MADs below it */

/* --- the header --- */

int fits_is (const unsigned char *buf, size_t len)
{
  return len >= 30 && memcmp (buf, "SIMPLE  =", 9) == 0 && buf[29] == 'T';
}

int fits_has_extension (const char *name)
{
  static const char *const ext[] = { "fits", "fit", "fts" };
  const char *end, *dot = NULL, *q;
  size_t n, k;
  if (!name)
    return 0;
  end = name + strlen (name);
  if (end - name > 4 && end[-4] == ',' && isxdigit ((unsigned char) end[-3]) && isxdigit ((unsigned char) end[-2])
      && isxdigit ((unsigned char) end[-1]))
    end -= 4;                          /* ",xxx": a filetype, as the PC side of IXFS writes it */
  for (q = name; q < end; q++)
    if (*q == '/' || *q == '.')
      dot = q;
  if (!dot)
    return 0;
  n = (size_t) (end - dot - 1);
  for (k = 0; k < sizeof ext / sizeof ext[0]; k++)
    if (n == strlen (ext[k]))
      {
        size_t i;
        for (i = 0; i < n && tolower ((unsigned char) dot[1 + i]) == ext[k][i]; i++)
          ;
        if (i == n)
          return 1;
      }
  return 0;
}

/* One card's keyword (trimmed) and value: a string (quotes removed, ''
   made '), or the text of a number or logical. 1 if it has a value. */
static int card (const char *c, char *key, char *val, size_t vn, int *is_string)
{
  int i, j = 0;
  for (i = 0; i < 8 && c[i] != ' '; i++)
    key[i] = c[i];
  key[i] = '\0';
  val[0] = '\0';
  *is_string = 0;
  if (c[8] != '=' || c[9] != ' ')
    return 0;
  for (i = 10; i < CARD && c[i] == ' '; i++)
    ;
  if (i < CARD && c[i] == '\'')
    {
      *is_string = 1;
      for (i++; i < CARD; i++)
        {
          if (c[i] == '\'')
            {
              if (i + 1 < CARD && c[i + 1] == '\'')
                i++;
              else
                break;
            }
          if ((size_t) j + 1 < vn)
            val[j++] = c[i];
        }
      while (j > 0 && val[j - 1] == ' ')
        j--;
    }
  else
    for (; i < CARD && c[i] != '/' && c[i] != ' '; i++)
      if ((size_t) j + 1 < vn)
        val[j++] = c[i] == 'D' || c[i] == 'd' ? 'E' : c[i];
  val[j] = '\0';
  return 1;
}

/* "+51 30 15.5", "51:30:15.5", "-3.25": degrees, in 1e-7. 0 if unreadable. */
static int angle (const char *s, int *out)
{
  double part[3] = { 0, 0, 0 }, v;
  int n = 0, neg = 0;
  char *e;
  while (*s == ' ')
    s++;
  if (*s == '-' || *s == '+')
    neg = *s++ == '-';
  while (n < 3 && *s)
    {
      part[n] = strtod (s, &e);
      if (e == s)
        break;
      n++;
      s = e;
      while (*s == ' ' || *s == ':')
        s++;
    }
  if (n == 0)
    return 0;
  v = part[0] + part[1] / 60 + part[2] / 3600;
  if (v > 360)
    return 0;
  *out = (int) lround ((neg ? -v : v) * 1e7);
  return 1;
}

static void copy (char *dst, size_t n, const char *src)
{
  snprintf (dst, n, "%s", src);
}

int fits_read_header (FILE *f, fits_hdr *h, char *err, size_t en)
{
  unsigned char block[BLOCK];
  char key[9], val[72];
  long pos = 0, fsize;
  int hdu, s;
  if (fseek (f, 0, SEEK_END) != 0 || (fsize = ftell (f)) < BLOCK)
    {
      snprintf (err, en, "This FITS file is too short");
      return -1;
    }
  for (hdu = 0; hdu < MAX_HDUS; hdu++)
    {
      int naxis = 0, nax[4] = { 0, 0, 0, 0 }, bitpix = 0, simple = 0, ended = 0, nblocks = 0, zimage = 0;
      long pcount = 0, gcount = 1;
      char xtension[24] = "";
      double lat = 0, lon = 0, cd[4] = { 0, 0, 0, 0 }, pc[4] = { 1, 0, 0, 1 }, cdelt[2] = { 0, 0 };
      int has_lat = 0, has_lon = 0, has_roworder = 0, has_cd = 0, has_cdelt = 0, dwarf = 0;
      memset (h, 0, sizeof *h);
      h->bscale = 1;
      h->bottom_up = 1;
      h->hdu = hdu;
      while (!ended)
        {
          int k;
          if (nblocks++ >= MAX_HEADER_BLOCKS || fseek (f, pos, SEEK_SET) != 0 || fread (block, 1, BLOCK, f) != BLOCK)
            {
              snprintf (err, en, hdu ? "No picture in this FITS file" : "This FITS file's header is cut short");
              return -1;
            }
          pos += BLOCK;
          for (k = 0; k < BLOCK / CARD && !ended; k++)
            {
              const char *c = (const char *) block + k * CARD;
              int has = card (c, key, val, sizeof val, &s);
              if (!strcmp (key, "END"))
                ended = 1;
              if (!has)
                continue;
              if (!strcmp (key, "SIMPLE")) simple = val[0] == 'T';
              else if (!strcmp (key, "XTENSION")) copy (xtension, sizeof xtension, val);
              else if (!strcmp (key, "BITPIX")) bitpix = atoi (val);
              else if (!strcmp (key, "NAXIS")) naxis = atoi (val);
              else if (!strncmp (key, "NAXIS", 5) && key[5] >= '1' && key[5] <= '4' && !key[6]) nax[key[5] - '1'] = atoi (val);
              else if (!strcmp (key, "PCOUNT")) pcount = atol (val);
              else if (!strcmp (key, "GCOUNT")) gcount = atol (val);
              else if (!strcmp (key, "ZIMAGE")) zimage = val[0] == 'T';
              else if (!strcmp (key, "BZERO")) h->bzero = atof (val);
              else if (!strcmp (key, "BSCALE")) h->bscale = atof (val);
              else if (!strcmp (key, "ROWORDER")) h->bottom_up = strncmp (val, "TOP-DOWN", 8) != 0, has_roworder = 1;
              else if (!strncmp (key, "CD", 2) && key[2] >= '1' && key[2] <= '2' && key[3] == '_' && key[4] >= '1'
                       && key[4] <= '2' && !key[5])
                cd[(key[2] - '1') * 2 + key[4] - '1'] = atof (val), has_cd = 1;
              else if (!strncmp (key, "PC", 2) && key[2] >= '1' && key[2] <= '2' && key[3] == '_' && key[4] >= '1'
                       && key[4] <= '2' && !key[5])
                pc[(key[2] - '1') * 2 + key[4] - '1'] = atof (val);
              else if (!strcmp (key, "CDELT1")) cdelt[0] = atof (val), has_cdelt |= 1;
              else if (!strcmp (key, "CDELT2")) cdelt[1] = atof (val), has_cdelt |= 2;
              else if (!strcmp (key, "ORIGIN"))
                {
                  dwarf = !strncmp (val, "DWARFLAB", 8);
                  if (!h->creator[0] && dwarf)
                    copy (h->creator, sizeof h->creator, "DWARFLAB");
                }
              else if (!strcmp (key, "BAYERPAT") || !strcmp (key, "COLORTYP"))
                {
                  if (strlen (val) == 4 && strspn (val, "RGB") == 4)
                    copy (h->bayer, sizeof h->bayer, val);
                }
              else if (!strcmp (key, "XBAYROFF")) h->xoff = atoi (val) & 1;
              else if (!strcmp (key, "YBAYROFF")) h->yoff = atoi (val) & 1;
              else if (!strcmp (key, "DATE-OBS")) copy (h->date_obs, sizeof h->date_obs, val);
              else if (!strcmp (key, "OBJECT")) copy (h->object, sizeof h->object, val);
              else if (!strcmp (key, "TELESCOP")) copy (h->telescop, sizeof h->telescop, val);
              else if (!strcmp (key, "INSTRUME")) copy (h->instrume, sizeof h->instrume, val);
              else if (!strcmp (key, "FILTER")) copy (h->filter, sizeof h->filter, val);
              else if (!strcmp (key, "IMAGETYP") || !strcmp (key, "FRAME")) copy (h->imagetyp, sizeof h->imagetyp, val);
              else if (!strcmp (key, "CREATOR") || !strcmp (key, "PROGRAM") || !strcmp (key, "SWCREATE"))
                {
                  if (!h->creator[0])
                    copy (h->creator, sizeof h->creator, val);
                }
              else if (!strcmp (key, "EXPTIME") || !strcmp (key, "EXPOSURE")) h->exptime = atof (val);
              else if (!strcmp (key, "FOCALLEN")) h->focal = atof (val);
              else if (!strcmp (key, "ISOSPEED") || !strcmp (key, "ISO")) h->iso = atoi (val);
              else if (!strcmp (key, "GAIN")) h->gain = atof (val), h->has_gain = 1;
              else if (!strcmp (key, "CCD-TEMP") || !strcmp (key, "CCD_TEMP") || !strcmp (key, "DET-TEMP")) h->ccdtemp = atof (val), h->has_temp = 1;
              else if (!strcmp (key, "STACKCNT") || !strcmp (key, "NCOMBINE")) h->stacked = atoi (val);
              else if (!strcmp (key, "DATAMIN")) h->datamin = atof (val), h->has_range |= 1;
              else if (!strcmp (key, "DATAMAX")) h->datamax = atof (val), h->has_range |= 2;
              else if (!strcmp (key, "SITELAT") || !strcmp (key, "OBSGEO-B") || !strcmp (key, "LAT-OBS"))
                {
                  int a;
                  if (!has_lat && angle (val, &a))
                    lat = a, has_lat = 1;
                }
              else if (!strcmp (key, "SITELONG") || !strcmp (key, "OBSGEO-L") || !strcmp (key, "LONG-OBS"))
                {
                  int a;
                  if (!has_lon && angle (val, &a))
                    lon = a, has_lon = 1;
                }
            }
        }
      if (hdu == 0 && !simple)
        {
          snprintf (err, en, "Not a FITS file");
          return -1;
        }
      h->bitpix = bitpix;
      h->data = pos;
      if (bitpix != 8 && bitpix != 16 && bitpix != 32 && bitpix != -32 && bitpix != -64)
        {
          snprintf (err, en, "This FITS file's data type (BITPIX %d) isn't one Lumen reads", bitpix);
          return -1;
        }
      if (hdu > 0 && !strcmp (xtension, "BINTABLE") && zimage)
        {
          snprintf (err, en, "Lumen can't read compressed FITS files (fpack): unpack it with funpack first");
          return -1;
        }
      if ((hdu == 0 || !strcmp (xtension, "IMAGE")) && naxis >= 2 && nax[0] > 0 && nax[1] > 0)
        {
          long long bytes;
          if (nax[0] > 65535 || nax[1] > 65535)
            {
              snprintf (err, en, "This FITS picture is too big (%d x %d)", nax[0], nax[1]);
              return -1;
            }
          h->w = nax[0];
          h->h = nax[1];
          h->planes = naxis >= 3 && nax[2] == 3 ? 3 : 1;
          if (h->planes == 3 || h->w < 2 || h->h < 2)
            h->bayer[0] = '\0';
          /* Which way up, when ROWORDER doesn't say (a colour mosaic
             keeps the FITS order, as its BAYERPAT is read so). A picture
             whose sky position (WCS) is known is shown as the sky looks,
             not mirrored: with north up, east on the left. FITS's bottom
             first gives that when the CD matrix's determinant is negative;
             most cameras' programs write the top row first, which gives a
             positive one (DWARF's, for one). DWARF's pictures without a
             WCS (mosaics) are top first too. */
          if (!has_roworder && !h->bayer[0])
            {
              double det = 0;
              if (has_cd)
                det = cd[0] * cd[3] - cd[1] * cd[2];
              else if (has_cdelt == 3)
                det = cdelt[0] * cdelt[1] * (pc[0] * pc[3] - pc[1] * pc[2]);
              if (det > 0 || (det == 0 && dwarf))
                h->bottom_up = 0;
            }
          bytes = (long long) h->w * h->h * h->planes * (bitpix < 0 ? -bitpix : bitpix) / 8;
          if (h->data + bytes > fsize)
            {
              snprintf (err, en, "This FITS file is cut short");
              return -1;
            }
          if (has_lat && has_lon && (lat != 0 || lon != 0) && fabs (lat) <= 90e7 && fabs (lon) <= 180e7)
            {
              h->geo = GEO_POS;
              h->lat = (int) lat;
              h->lon = (int) lon;
            }
          return 0;
        }
      /* No picture here: the next HDU, past this one's data. */
      {
        long long n = 0;
        int k;
        if (naxis > 0)
          {
            n = 1;
            for (k = 0; k < naxis && k < 4; k++)
              n *= nax[k] > 0 ? nax[k] : 0;
          }
        n = (n + pcount) * gcount * (bitpix < 0 ? -bitpix : bitpix) / 8;
        n = (n + BLOCK - 1) / BLOCK * BLOCK;
        if (n < 0 || pos + n >= fsize)
          break;
        pos += (long) n;
      }
    }
  snprintf (err, en, "No picture in this FITS file");
  return -1;
}

void fits_encoding (const fits_hdr *h, char *out, size_t n)
{
  const char *type = h->bitpix == 8 ? "8-bit integers" : h->bitpix == 16 ? "16-bit integers"
                   : h->bitpix == 32 ? "32-bit integers" : h->bitpix == -32 ? "32-bit floating point"
                   : "64-bit floating point";
  if (h->planes == 3)
    snprintf (out, n, "FITS, %s, RGB", type);
  else if (h->bayer[0])
    snprintf (out, n, "FITS, %s, colour mosaic (%s)", type, h->bayer);
  else
    snprintf (out, n, "FITS, %s, mono", type);
}

void fits_to_info (const fits_hdr *h, img_info *in)
{
  int Y, M, D, hh = 0, mm = 0, ss = 0;
  memset (in, 0, sizeof *in);
  in->format = IMG_FITS;
  in->width = h->w;
  in->height = h->h;
  in->orientation = 1;
  if (sscanf (h->date_obs, "%4d-%2d-%2dT%2d:%2d:%2d", &Y, &M, &D, &hh, &mm, &ss) >= 3)
    snprintf (in->taken, sizeof in->taken, "%04d:%02d:%02d %02d:%02d:%02d", Y, M, D, hh, mm, ss);
  snprintf (in->model, sizeof in->model, "%.*s", (int) sizeof in->model - 1, h->instrume);
  in->exposure = h->exptime;
  in->iso = h->iso;
  in->focal = h->focal;
  fits_encoding (h, in->encoding, sizeof in->encoding);
  in->geo = h->geo;
  in->lat = h->lat;
  in->lon = h->lon;
}

/* --- the stretch --- */

double fits_mtf (double m, double x)
{
  if (x <= 0)
    return 0;
  if (x >= 1)
    return 1;
  if (m == 0.5)
    return x;
  return (m - 1) * x / ((2 * m - 1) * x - m);
}

int fits_stretch_params (double med, double mad, double *c0, double *m)
{
  return fits_stretch_params_ex (med, mad, 1, 0, c0, m);
}

int fits_stretch_params_ex (double med, double mad, double amount, double black, double *c0, double *m)
{
  double madn = 1.4826 * mad, x0, target;
  *c0 = 0;
  *m = 0.5;
  /* Already stretched: the sky bright and its noise wide. A linear stack
     can have its sky well up the range too, on an offset (a DWARF's
     sits at 0.3, its noise a few steps of 65535 wide, the nebula a few
     dozen steps above): that's stretched, from its sky up. Bright and
     with less than a step of 65535 of noise is a plain colour: as it is. */
  if ((med > BRIGHT_MEDIAN && (madn > STRETCHED_MADN || madn < 1 / 65535.0)) || madn <= 0)
    return -1;
  if (amount < 0) amount = 0;
  if (amount > 1) amount = 1;
  if (black < -1) black = -1;
  if (black > 1) black = 1;
  /* The black point: 2.8 MADs below the sky, 0.8 (darker) to 4.8. */
  *c0 = med + (SHADOWS_MADN + 2 * black) * madn;
  if (*c0 < 0)
    *c0 = 0;
  /* The midtones balance that puts the median at TARGET_BG; with the
     black point higher the sky darker too (to a third at most), lower
     lighter (to half the range at most). */
  x0 = med - *c0;
  if (x0 <= 1e-9)
    x0 = 1e-9;
  target = TARGET_BG * pow (2, -1.5 * black);
  if (target > 0.5)
    target = 0.5;
  if (target < x0)
    target = x0;
  *m = fits_mtf (target, x0);
  /* Less than all of it: the balance part of the way from none (0.5)
     to that, evenly to the eye (geometrically), so a bright Moon needn't
     be blown out. None: only the black point. */
  if (amount < 1)
    {
      double k = sqrt (amount);        /* finer near all of it, where most pictures want it */
      *m = exp ((1 - k) * log (0.5) + k * log (*m));
    }
  return 0;
}

/* --- reading --- */

struct fits_reader
{
  FILE *f;
  fits_hdr h;
  int bpp;                    /* bytes a sample */
  int half, ow, oh;           /* what is read */
  int stretched;
  int nch;                    /* the channels stretched on their own */
  double med[3], mad[3];      /* their median and MAD, 0-1 */
  fits_stats bgst;            /* the sky's gradient (has_bg, bg, bg_ref, med_g, mad_g) */
  int bg_on;                  /* taken away from the rows read (fits_reader_set_gradient) */
  float *bgrow;               /* the gradient along a row (w), in 0-65535 or 0-1 */
  int bgrow_y, bgrow_p, bgrow_f;   /* the row, plane and kind bgrow holds (-1 none) */
  double lo, inv;             /* physical value v: (v - lo) * inv is 0-1 */
  const unsigned char *raw;   /* one file row (in blk) */
  size_t rowlen;              /* bytes in a file row */
  int blk_rows;               /* rows a block holds */
  unsigned char *blk[3];      /* each plane's block of file rows... */
  int blk_y0[3], blk_n[3];    /* ...from file row blk_y0, blk_n of them */
  int blk_last[3];            /* the file row read last, or -1 */
  long reads;                 /* reads from the file (for the tests) */
  FILE *tee;                  /* every block read written here too (a copy in the scratch cache), or NULL */
  unsigned char *teed;        /* planes x h: 1 for each file row written there */
  int tee_bad;
  uint16_t *lut16;            /* 8 and 16-bit data: each value's 0-65535 */
  int lut16_ok;               /* made for lo and inv as they are */
  uint16_t *cache[3];         /* normalised display rows (a mosaic's, and RGB's planes) */
  int cached[3];              /* the display row in each, or -1 */
  uint16_t *planes;           /* an RGB row's three planes, normalised */
  uint16_t *row3;             /* a row read, three values a pixel */
  /* The same at full precision (fits_reader_row_linear): made when first wanted */
  float *cachef[3];
  int cachedf[3];
  float *planesf;
  const uint16_t *dark;       /* a master dark taken away (planes x h x w), or NULL */
  const uint16_t *flat;       /* a master flat's gains (FITS_FLAT_ONE is 1), or NULL */
  unsigned char lut[3][65536];
  int cfa[2][2];              /* the mosaic's colours (0 R, 1 G, 2 B) at the parities of the row and column */
  /* For full-size demosaicking: the neighbours averaged for each parity and channel. */
  signed char nb[2][2][3][4][2];
  int nn[2][2][3];
};

static const float *bg_row (fits_reader *r, int plane, int y, int fl);

static double sample (const fits_reader *r, const unsigned char *p)
{
  switch (r->h.bitpix)
    {
    case 8:
      return p[0];
    case 16:
      return (int16_t) (uint16_t) ((p[0] << 8) | p[1]);
    case 32:
      return (int32_t) ((uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3]);
    case -32:
      {
        uint32_t u = (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
        float v;
        memcpy (&v, &u, 4);
        return v;
      }
    default:
      {
        uint64_t u = 0;
        double v;
        int k;
        for (k = 0; k < 8; k++)
          u = u << 8 | p[k];
        memcpy (&v, &u, 8);
        return v;
      }
    }
}

/* File rows start to start + n - 1 of plane p into its block. */
static int load_block (fits_reader *r, int plane, int start, int n)
{
  size_t len = r->rowlen;
  long off;
  if (n > r->blk_rows)
    n = r->blk_rows;
  if (start + n > r->h.h)
    start = r->h.h - n;
  if (start < 0)
    start = 0, n = n < r->h.h ? n : r->h.h;
  off = r->h.data + (long) (((long long) plane * r->h.h + start) * (long long) len);
  r->blk_n[plane] = 0;
  r->reads++;
  if (fseek (r->f, off, SEEK_SET) != 0 || fread (r->blk[plane], len, (size_t) n, r->f) != (size_t) n)
    return -1;
  r->blk_y0[plane] = start;
  r->blk_n[plane] = n;
  if (r->tee && !r->tee_bad)
    {
      if (fseek (r->tee, off, SEEK_SET) != 0 || fwrite (r->blk[plane], len, (size_t) n, r->tee) != (size_t) n)
        r->tee_bad = 1;                /* (a full disc: no copy kept) */
      else
        memset (r->teed + (size_t) plane * r->h.h + start, 1, (size_t) n);
    }
  return 0;
}

int fits_reader_tee (fits_reader *r, FILE *out)
{
  r->teed = calloc ((size_t) r->h.planes * r->h.h, 1);
  if (!r->teed)
    return -1;
  r->tee = out;
  r->tee_bad = 0;
  return 0;
}

int fits_reader_tee_finish (fits_reader *r)
{
  int p, y;
  if (!r->tee || !r->teed)
    return 0;
  /* Rows the picture didn't need (a mosaic's last row of an odd number,
     read at half size): read now, so the copy is whole. */
  for (p = 0; p < r->h.planes && !r->tee_bad; p++)
    for (y = 0; y < r->h.h && !r->tee_bad; y++)
      if (!r->teed[(size_t) p * r->h.h + y] && load_block (r, p, y, r->blk_rows))
        r->tee_bad = 1;
  for (p = 0; p < 3; p++)
    r->blk_n[p] = 0, r->blk_last[p] = -1;   /* (the rows held are as before; read them again if asked) */
  r->tee = NULL;
  return !r->tee_bad;
}

/* File row fr of plane p: r->raw points at it. A block is read when it
   isn't in the one held, going the way the rows are being read (FITS
   puts the bottom row first, so a picture is often read from the end). */
static int read_raw (fits_reader *r, int plane, int fr)
{
  if (fr < r->blk_y0[plane] || fr >= r->blk_y0[plane] + r->blk_n[plane])
    {
      int down = r->blk_last[plane] >= 0 && fr < r->blk_last[plane];
      if (load_block (r, plane, down ? fr - r->blk_rows + 1 : fr, r->blk_rows))
        return -1;
    }
  r->blk_last[plane] = fr;
  r->raw = r->blk[plane] + (size_t) (fr - r->blk_y0[plane]) * r->rowlen;
  return 0;
}

static int file_row (const fits_reader *r, int y)
{
  return r->h.bottom_up ? r->h.h - 1 - y : y;
}

/* Display row y of plane p, normalised to 0-65535. */
static int read_norm (fits_reader *r, int plane, int y, uint16_t *out)
{
  int x, w = r->h.w;
  const unsigned char *p;
  if (read_raw (r, plane, file_row (r, y)))
    return -1;
  p = r->raw;
  if (r->lut16 && (r->h.bitpix == 16 || r->h.bitpix == 8))
    {
      /* Each of the type's values worked out once. */
      const uint16_t *lut = r->lut16;
      if (!r->lut16_ok)
        {
          int k, n = r->h.bitpix == 8 ? 256 : 65536;
          for (k = 0; k < n; k++)
            {
              double s = r->h.bitpix == 8 ? k : (int16_t) (uint16_t) k;
              double v = (r->h.bzero + r->h.bscale * s - r->lo) * r->inv;
              r->lut16[k] = v != v || v <= 0 ? 0 : v >= 1 ? 65535 : (uint16_t) (v * 65535 + 0.5);
            }
          r->lut16_ok = 1;
        }
      if (r->h.bitpix == 8)
        for (x = 0; x < w; x++)
          out[x] = lut[p[x]];
      else
        for (x = 0; x < w; x++, p += 2)
          out[x] = lut[(p[0] << 8) | p[1]];
    }
  else if (r->h.bitpix == -32)
    {
      /* Single precision is plenty for 16 bits out. */
      float a = (float) (r->h.bscale * r->inv * 65535), b = (float) ((r->h.bzero - r->lo) * r->inv * 65535) + 0.5f;
      for (x = 0; x < w; x++, p += 4)
        {
          uint32_t u = (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
          float f;
          memcpy (&f, &u, 4);
          f = f * a + b;
          out[x] = f != f || f < 1 ? 0 : f >= 65535 ? 65535 : (uint16_t) f;
        }
    }
  else
    for (x = 0; x < w; x++, p += r->bpp)
      {
        double v = (r->h.bzero + r->h.bscale * sample (r, p) - r->lo) * r->inv;
        out[x] = v != v || v <= 0 ? 0 : v >= 1 ? 65535 : (uint16_t) (v * 65535 + 0.5);
      }
  if (r->dark || r->flat)
    {
      /* The master dark taken away, with a small pedestal so the noise
         below it isn't cut off at black; then the flat's gain. */
      size_t o = ((size_t) plane * r->h.h + (size_t) y) * w;
      const uint16_t *d = r->dark ? r->dark + o : NULL, *g = r->flat ? r->flat + o : NULL;
      for (x = 0; x < w; x++)
        {
          int v = out[x] - (d ? d[x] : 0);
          if (g)
            v = (int) (((long long) v * g[x] + FITS_FLAT_ONE / 2) / FITS_FLAT_ONE);
          if (d)
            v += FITS_DARK_PEDESTAL;
          out[x] = (uint16_t) (v < 0 ? 0 : v > 65535 ? 65535 : v);
        }
    }
  if (r->bg_on)
    {
      const float *g = bg_row (r, plane, y, 0);
      for (x = 0; g && x < w; x++)
        {
          float v = out[x] - g[x] + 0.5f;
          out[x] = (uint16_t) (v < 0 ? 0 : v > 65535 ? 65535 : v);
        }
    }
  return 0;
}

int fits_reader_raw_row (fits_reader *r, int plane, int y, uint16_t *out)
{
  const uint16_t *dark = r->dark, *flat = r->flat;
  int rc, bg = r->bg_on;
  if (plane < 0 || plane >= r->h.planes || y < 0 || y >= r->h.h)
    return -1;
  r->dark = r->flat = NULL;
  r->bg_on = 0;
  rc = read_norm (r, plane, y, out);
  r->dark = dark;
  r->flat = flat;
  r->bg_on = bg;
  return rc;
}

void fits_reader_set_flat (fits_reader *r, const uint16_t *gain)
{
  int k;
  r->flat = gain;
  for (k = 0; k < 3; k++)
    r->cached[k] = r->cachedf[k] = -1;
}

void fits_reader_set_dark (fits_reader *r, const uint16_t *dark)
{
  int k;
  r->dark = dark;
  for (k = 0; k < 3; k++)
    r->cached[k] = r->cachedf[k] = -1; /* rows read before are without it */
}

void fits_reader_range (const fits_reader *r, double *lo, double *hi)
{
  *lo = r->lo;
  *hi = r->lo + 1 / r->inv;
}

void fits_reader_set_range (fits_reader *r, double lo, double hi)
{
  int k;
  if (hi <= lo)
    return;
  r->lo = lo;
  r->inv = 1 / (hi - lo);
  r->lut16_ok = 0;
  for (k = 0; k < 3; k++)
    r->cached[k] = r->cachedf[k] = -1;
}

/* Display row y (mirrored at the edges, keeping the mosaic's parity) of
   plane 0, from the cache. A row read replaces the one furthest from
   centre, so the rows within one of it stay. */
static const uint16_t *row_of (fits_reader *r, int y, int centre)
{
  int k, far = 0, farthest = -1;
  if (y < 0)
    y = -y;
  if (y >= r->h.h)
    y = 2 * r->h.h - 2 - y;
  if (y < 0)
    y = 0;
  for (k = 0; k < 3; k++)
    if (r->cached[k] == y)
      return r->cache[k];
  for (k = 0; k < 3; k++)
    {
      int d = r->cached[k] < 0 ? 1 << 30 : abs (r->cached[k] - centre);
      if (d > farthest)
        farthest = d, far = k;
    }
  r->cached[far] = -1;
  if (read_norm (r, 0, y, r->cache[far]))
    return NULL;
  r->cached[far] = y;
  return r->cache[far];
}

static int cmp_d (const void *a, const void *b)
{
  double x = *(const double *) a, y = *(const double *) b;
  return x < y ? -1 : x > y;
}

/* The k-th smallest of v[0..n-1] (reordering them): Hoare's selection,
   in linear time on the whole. */
static double nth (double *v, size_t n, size_t k)
{
  size_t lo = 0, hi = n - 1;
  while (lo < hi)
    {
      double pivot = v[lo + (hi - lo) / 2];
      size_t i = lo, j = hi;
      while (i <= j)
        {
          while (v[i] < pivot)
            i++;
          while (v[j] > pivot)
            j--;
          if (i <= j)
            {
              double t = v[i];
              v[i] = v[j];
              v[j] = t;
              i++;
              if (j == 0)
                break;
              j--;
            }
        }
      if (k <= j)
        hi = j;
      else if (k >= i)
        lo = i;
      else
        break;
    }
  return v[k];
}

/* The median and MAD of a 0-65535 histogram, as 0-1. */
static void hist_stats (const uint32_t *hist, uint32_t total, double *med, double *mad)
{
  uint32_t *dev = calloc (65536, sizeof *dev);   /* (not static: worker threads, MT) */
  uint32_t acc = 0;
  int i, m = 0;
  *med = *mad = 0;
  if (!dev)
    return;
  for (i = 0; i < 65536; i++)
    if ((acc += hist[i]) * 2 >= total)
      {
        m = i;
        break;
      }
  for (i = 0; i < 65536; i++)
    dev[abs (i - m)] += hist[i];
  acc = 0;
  for (i = 0; i < 65536; i++)
    if ((acc += dev[i]) * 2 >= total)
      break;
  *med = m / 65535.0;
  *mad = (i < 65536 ? i : 0) / 65535.0;
  /* A smooth picture whose values are only a few steps apart (a stack
     of hundreds of frames saved as 16-bit integers, its stars taken out)
     has more than half its pixels at the median: a MAD of 0 would leave
     it unstretched, a flat grey. Take each step as spread over its width
     (the deviation 0 over half a step), which gives the MAD between. */
  if (i == 0 && dev[0] > 0)
    *mad = 0.5 * (total / 2.0) / dev[0] / 65535.0;
  free (dev);
}

/* --- the sky's gradient --- */

#define BG_GX 24                       /* cells across... */
#define BG_GY 16                       /* ...and down, each a median of the samples in it */

static void bg_terms (double u, double v, double t[FITS_BG_TERMS])
{
  t[0] = 1; t[1] = u; t[2] = v; t[3] = u * u; t[4] = u * v; t[5] = v * v;
}

static double bg_eval (const float *c, double u, double v)
{
  double t[FITS_BG_TERMS], s = 0;
  int k;
  bg_terms (u, v, t);
  for (k = 0; k < FITS_BG_TERMS; k++)
    s += c[k] * t[k];
  return s;
}

float fits_bg_at (const fits_stats *st, int c, double x, double y, int w, int h)
{
  if (!st->has_bg || c < 0 || c > 2)
    return 0;
  return (float) (bg_eval (st->bg[c], w > 1 ? 2 * x / (w - 1) - 1 : 0, h > 1 ? 2 * y / (h - 1) - 1 : 0) - st->bg_ref[c]);
}

/* Least squares for a few unknowns: a (n x n) and b solved in place, 0 or
   -1 if singular. */
static int solve (double *a, double *b, int n)
{
  int i, j, k;
  for (i = 0; i < n; i++)
    {
      int p = i;
      for (k = i + 1; k < n; k++)
        if (fabs (a[k * n + i]) > fabs (a[p * n + i]))
          p = k;
      if (fabs (a[p * n + i]) < 1e-12)
        return -1;
      if (p != i)
        {
          double t;
          for (j = 0; j < n; j++)
            t = a[i * n + j], a[i * n + j] = a[p * n + j], a[p * n + j] = t;
          t = b[i], b[i] = b[p], b[p] = t;
        }
      for (k = i + 1; k < n; k++)
        {
          double m = a[k * n + i] / a[i * n + i];
          for (j = i; j < n; j++)
            a[k * n + j] -= m * a[i * n + j];
          b[k] -= m * b[i];
        }
    }
  for (i = n - 1; i >= 0; i--)
    {
      double s = b[i];
      for (j = i + 1; j < n; j++)
        s -= a[i * n + j] * b[j];
      b[i] = s / a[i * n + i];
    }
  return 0;
}

static double median_of (double *v, size_t n)
{
  return n ? nth (v, n, (n - 1) / 2) : 0;
}

/* The gradient from the samples (values 0-1, each with its colour and
   place): each cell's median (stars are too few in a cell to move it),
   the cells much brighter than the sky's left out (a nebula, a galaxy),
   a smooth surface fitted to the rest, and those it fits worst left out
   again, twice. Then each colour's median and MAD without it. */
static void bg_fit (fits_reader *r, const double *val, const unsigned char *chan, const uint16_t *sx,
                    const uint16_t *sy, size_t n, int nch)
{
  fits_stats *st = &r->bgst;
  int w = r->h.w, hh = r->h.h, c, it, cell, ncell = BG_GX * BG_GY;
  double *cv = malloc ((n + BG_GX * BG_GY + 1) * sizeof *cv), cm[BG_GX * BG_GY], cu[BG_GX * BG_GY], cvv[BG_GX * BG_GY];
  size_t *start = calloc ((size_t) ncell * 3 + 1, sizeof *start), *fill = calloc ((size_t) ncell * 3, sizeof *fill);
  size_t i;
  int ok[BG_GX * BG_GY];
  st->has_bg = 0;
  if (!cv || !start || !fill)
    goto done;
  /* The samples grouped by colour and cell (a counting sort). */
  for (i = 0; i < n; i++)
    {
      int gx = sx[i] * BG_GX / (w > 0 ? w : 1), gy = sy[i] * BG_GY / (hh > 0 ? hh : 1);
      if (gx >= BG_GX) gx = BG_GX - 1;
      if (gy >= BG_GY) gy = BG_GY - 1;
      start[(size_t) chan[i] * ncell + (size_t) gy * BG_GX + gx + 1]++;
    }
  for (i = 1; i <= (size_t) ncell * 3; i++)
    start[i] += start[i - 1];
  {
    double *sorted = malloc ((n + 1) * sizeof *sorted);
    if (!sorted)
      goto done;
    for (i = 0; i < n; i++)
      {
        int gx = sx[i] * BG_GX / (w > 0 ? w : 1), gy = sy[i] * BG_GY / (hh > 0 ? hh : 1);
        size_t k;
        if (gx >= BG_GX) gx = BG_GX - 1;
        if (gy >= BG_GY) gy = BG_GY - 1;
        k = (size_t) chan[i] * ncell + (size_t) gy * BG_GX + gx;
        sorted[start[k] + fill[k]++] = val[i];
      }
    for (c = 0; c < nch; c++)
      {
        int nok = 0;
        double m, d, a[FITS_BG_TERMS * FITS_BG_TERMS], b[FITS_BG_TERMS];
        for (cell = 0; cell < ncell; cell++)
          {
            size_t k = (size_t) c * ncell + cell, cn = start[k + 1] - start[k];
            ok[cell] = cn >= 8;
            cm[cell] = ok[cell] ? median_of (sorted + start[k], cn) : 0;
            cu[cell] = 2.0 * ((cell % BG_GX) + 0.5) / BG_GX - 1;
            cvv[cell] = 2.0 * ((cell / BG_GX) + 0.5) / BG_GY - 1;
            if (ok[cell])
              cv[nok++] = cm[cell];
          }
        if (nok < 12)
          {
            free (sorted);
            goto done;
          }
        /* Cells far brighter than the sky's are something in it. */
        m = median_of (cv, (size_t) nok);
        for (i = 0; i < (size_t) nok; i++)
          cv[i] = 0;
        nok = 0;
        for (cell = 0; cell < ncell; cell++)
          if (ok[cell])
            cv[nok++] = fabs (cm[cell] - m);
        d = 1.4826 * median_of (cv, (size_t) nok);
        for (cell = 0; cell < ncell; cell++)
          if (ok[cell] && cm[cell] > m + 3 * d + 1e-6)
            ok[cell] = 0;
        for (it = 0; it < 3; it++)
          {
            int p, q, used = 0;
            memset (a, 0, sizeof a);
            memset (b, 0, sizeof b);
            for (cell = 0; cell < ncell; cell++)
              if (ok[cell])
                {
                  double t[FITS_BG_TERMS];
                  bg_terms (cu[cell], cvv[cell], t);
                  for (p = 0; p < FITS_BG_TERMS; p++)
                    {
                      for (q = 0; q < FITS_BG_TERMS; q++)
                        a[p * FITS_BG_TERMS + q] += t[p] * t[q];
                      b[p] += t[p] * cm[cell];
                    }
                  used++;
                }
            if (used < 12 || solve (a, b, FITS_BG_TERMS))
              {
                free (sorted);
                goto done;
              }
            for (p = 0; p < FITS_BG_TERMS; p++)
              st->bg[c][p] = (float) b[p];
            if (it == 2)
              break;
            /* The cells it fits worst left out. */
            nok = 0;
            for (cell = 0; cell < ncell; cell++)
              if (ok[cell])
                cv[nok++] = fabs (cm[cell] - bg_eval (st->bg[c], cu[cell], cvv[cell]));
            d = 1.4826 * median_of (cv, (size_t) nok);
            for (cell = 0; cell < ncell; cell++)
              if (ok[cell])
                {
                  double res = cm[cell] - bg_eval (st->bg[c], cu[cell], cvv[cell]);
                  if (res > 2.5 * d + 1e-7 || res < -4 * d - 1e-7)
                    ok[cell] = 0;
                }
          }
        /* The sky's level kept: the surface's median over the picture. */
        for (cell = 0; cell < ncell; cell++)
          cv[cell] = bg_eval (st->bg[c], cu[cell], cvv[cell]);
        st->bg_ref[c] = (float) median_of (cv, (size_t) ncell);
      }
    free (sorted);
  }
  st->has_bg = 1;
  /* Each colour's median and MAD with it taken away. */
  for (c = 0; c < nch; c++)
    {
      size_t k = 0, j;
      double md, dv;
      for (i = 0; i < n; i++)
        if (chan[i] == c)
          {
            double v = val[i] - fits_bg_at (st, c, sx[i], sy[i], w, hh);
            cv[k++] = v < 0 ? 0 : v > 1 ? 1 : v;
          }
      md = median_of (cv, k);
      for (j = 0; j < k; j++)
        cv[j] = fabs (cv[j] - md);
      dv = median_of (cv, k);
      st->med_g[c] = md;
      st->mad_g[c] = dv > 0 ? dv : r->mad[c];
    }
done:
  free (cv);
  free (start);
  free (fill);
}

void fits_reader_set_gradient (fits_reader *r, int on)
{
  int k;
  on = on && r->bgst.has_bg;
  if (on == r->bg_on)
    return;
  r->bg_on = on;
  r->bgrow_y = -1;
  for (k = 0; k < 3; k++)
    r->cached[k] = r->cachedf[k] = -1; /* rows read before are without it */
}

/* The gradient along display row y of plane p, scaled (65535 for
   read_norm, 1 for read_normf): bgrow[x]. For a mosaic each pixel's own
   colour's. */
static const float *bg_row (fits_reader *r, int plane, int y, int fl)
{
  int x, w = r->h.w;
  if (!r->bgrow && !(r->bgrow = malloc ((size_t) w * sizeof *r->bgrow)))
    return NULL;
  if (r->bgrow_y == y && r->bgrow_p == plane && r->bgrow_f == fl)
    return r->bgrow;
  for (x = 0; x < w; x++)
    {
      int c = r->h.planes == 3 ? plane : r->h.bayer[0] ? r->cfa[y & 1][x & 1] : 0;
      r->bgrow[x] = fits_bg_at (&r->bgst, c, x, y, w, r->h.h) * (fl ? 1.0f : 65535.0f);
    }
  r->bgrow_y = y;
  r->bgrow_p = plane;
  r->bgrow_f = fl;
  return r->bgrow;
}

/* Samples the picture: its range (for floating point and 32-bit data),
   then each channel's median and MAD, and the stretch made from them. */
static int measure (fits_reader *r, char *err, size_t en)
{
  const fits_hdr *h = &r->h;
  int nch = h->planes == 3 || h->bayer[0] ? 3 : 1;
  int step_x = h->w > STAT_COLS * 2 ? h->w / STAT_COLS : 2;
  /* STAT_ROWS rows (pairs of rows for a mosaic) in STAT_BANDS bands
     spread down the picture, each band one read: as good a sample of the
     sky as rows spread evenly, in a few reads instead of hundreds. A
     small picture is read whole. */
  int unit = h->bayer[0] ? 2 : 1, band = STAT_ROWS / STAT_BANDS * unit, nb = STAT_BANDS, b;
  size_t cap;
  double *vals;
  unsigned char *chan;
  uint16_t *sx, *sy;          /* each sample's place (display coordinates) */
  uint32_t *hist, tot[3] = { 0, 0, 0 };
  size_t n = 0, i;
  double mn = HUGE_VAL, mx = -HUGE_VAL, med[3], mad[3], c0[3], m[3];
  int x, p, c, stretch = 1;
  if (band > (r->blk_rows & ~1))
    band = r->blk_rows >= 2 ? r->blk_rows & ~1 : 1;
  if ((long long) band * nb >= h->h)
    band = r->blk_rows, nb = (h->h + band - 1) / band;
  cap = ((size_t) band * nb + 2) * ((size_t) h->w / step_x + 2) * 2 * (h->planes == 3 ? 3 : 1);
  vals = malloc (cap * sizeof *vals);
  chan = malloc (cap);
  sx = malloc (cap * sizeof *sx);
  sy = malloc (cap * sizeof *sy);
  hist = calloc ((size_t) nch * 65536, sizeof *hist);
  if (!vals || !chan || !hist || !sx || !sy)
    {
      free (vals); free (chan); free (hist); free (sx); free (sy);
      snprintf (err, en, "Not enough memory to read this FITS picture");
      return -1;
    }
  for (p = 0; p < h->planes; p++)
    for (b = 0; b < nb; b++)
      {
        int start = nb > 1 ? (int) ((long long) (h->h - band) * b / (nb - 1)) : 0, dy;
        if (start < 0)
          start = 0;
        start &= ~1;                   /* a mosaic's rows in their pairs */
        if (load_block (r, p, start, band))
          continue;
        for (dy = 0; dy < r->blk_n[p]; dy++)
          {
            int yy = file_row (r, r->blk_y0[p] + dy);   /* as shown, for the mosaic's colours */
            r->raw = r->blk[p] + (size_t) dy * r->rowlen;
            for (x = 0; x < h->w && n + 2 <= cap; x += step_x)
              {
                int dx;
                for (dx = 0; dx < (h->bayer[0] ? 2 : 1); dx++)
                  {
                    int xx = (x & ~1) + dx;
                    double v;
                    if (xx >= h->w)
                      continue;
                    v = h->bzero + h->bscale * sample (r, r->raw + (size_t) xx * r->bpp);
                    if (v != v)
                      continue;
                    vals[n] = v;
                    sx[n] = (uint16_t) (xx < 65535 ? xx : 65535);
                    sy[n] = (uint16_t) (yy < 65535 ? yy : 65535);
                    chan[n++] = (unsigned char) (h->planes == 3 ? p : h->bayer[0] ? r->cfa[yy & 1][xx & 1] : 0);
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                  }
              }
          }
      }
  if (!n)
    {
      free (vals); free (chan); free (hist); free (sx); free (sy);
      snprintf (err, en, "This FITS picture's data can't be read");
      return -1;
    }
  /* The range: an integer type's own (from 0 when nothing is below it);
     floating point's 0-1 if that's where it is, else what's there. */
  if (h->bitpix == 8 || h->bitpix == 16)
    {
      double tlo = h->bitpix == 8 ? 0 : -32768, thi = h->bitpix == 8 ? 255 : 32767;
      double plo = h->bzero + h->bscale * tlo, phi = h->bzero + h->bscale * thi;
      if (plo > phi) { double t = plo; plo = phi; phi = t; }
      r->lo = mn < 0 ? plo : 0;
      if (r->lo < plo)
        r->lo = plo;
      r->inv = phi > r->lo ? 1 / (phi - r->lo) : 1;
    }
  else
    {
      double lo, hi;
      if (h->has_range == 3 && h->datamax > h->datamin)
        lo = h->datamin, hi = h->datamax;
      else if (h->bitpix < 0 && mn >= -1e-3 && mx <= 1 + 1e-3)
        lo = 0, hi = 1;
      else
        {
          /* The 99.99th percentile, not the brightest pixel (a hot one):
             from a copy (each value's channel is beside it in chan). */
          double *sorted = malloc (n * sizeof *sorted);
          lo = mn < 0 ? mn : 0;
          if (sorted)
            {
              memcpy (sorted, vals, n * sizeof *sorted);
              qsort (sorted, n, sizeof *sorted, cmp_d);
              hi = sorted[(size_t) ((n - 1) * 0.9999)];
              free (sorted);
            }
          else
            hi = mx;
          if (hi <= lo)
            hi = mx > lo ? mx : lo + 1;
        }
      r->lo = lo;
      r->inv = 1 / (hi - lo);
    }
  for (i = 0; i < n; i++)
    {
      double v = (vals[i] - r->lo) * r->inv;
      int k = v <= 0 ? 0 : v >= 1 ? 65535 : (int) (v * 65535 + 0.5);
      hist[(size_t) chan[i] * 65536 + (size_t) k]++;
      tot[chan[i]]++;
    }
  for (c = 0; c < nch; c++)
    hist_stats (hist + (size_t) c * 65536, tot[c] ? tot[c] : 1, &med[c], &mad[c]);
  /* And from the values themselves, not rounded to 65536 steps: a
     floating-point stack's sky can be only a few of those steps wide.
     (Where more than half are at the median, the histogram's spread
     stands: see hist_stats.) */
  {
    double *cv = malloc (n * sizeof *cv);
    for (c = 0; cv && c < nch; c++)
      {
        size_t k = 0, j;
        double md, dv;
        for (i = 0; i < n; i++)
          if (chan[i] == c)
            {
              double v = (vals[i] - r->lo) * r->inv;
              cv[k++] = v < 0 ? 0 : v > 1 ? 1 : v;
            }
        if (!k)
          continue;
        md = nth (cv, k, (k - 1) / 2);
        for (j = 0; j < k; j++)
          cv[j] = fabs (cv[j] - md);
        dv = nth (cv, k, (k - 1) / 2);
        med[c] = md;
        if (dv > 0)
          mad[c] = dv;
      }
    free (cv);
  }
  /* The sky's gradient, fitted to the same samples (0-1 of the range). */
  r->nch = nch;
  for (c = 0; c < nch; c++)
    r->med[c] = med[c], r->mad[c] = mad[c];
  for (i = 0; i < n; i++)
    {
      double v = (vals[i] - r->lo) * r->inv;
      vals[i] = v < 0 ? 0 : v > 1 ? 1 : v;
    }
  bg_fit (r, vals, chan, sx, sy, n, nch);
  r->bgrow_y = -1;
  free (vals);
  free (chan);
  free (sx);
  free (sy);
  free (hist);
  /* Each colour stretched on its own, so the sky comes out grey: a
     camera's colours (a DSLR's are mostly green) or a stack's not yet
     colour-calibrated look natural. */
  r->nch = nch;
  for (c = 0; c < nch; c++)
    r->med[c] = med[c], r->mad[c] = mad[c];
  (void) c0; (void) m; (void) stretch;
  {
    fits_look lk = fits_look_default ();
    fits_reader_set_stretch (r, &lk);
  }
  return 0;
}

/* Protect above 0: an arcsinh stretch instead of the midtones balance,
   worked in the sky's noise (u = (v - median) / MADN):
     y = sky + (1 - sky) asinh (u / beta) / asinh (white / beta)
   the sky (u = 0) where the balance would put it, white reached `white`
   MADNs above it (30 at the least, up to 300 with Protect at 100), and
   beta (15 MADN at full Amount) how soon it bends over: nearly a straight
   line from the sky up to beta, then like a logarithm. A bright core
   keeps its shape instead of being squeezed up against white, as the
   balance does to anything a few dozen MADNs up; below the sky it goes
   down smoothly to black, without a clip. Less Amount takes beta and
   white geometrically towards the top of the range (none: near a
   straight line from the sky to the brightest). */
#define ASINH_BETA 15.0
#define ASINH_WHITE_LO 30.0

fits_look fits_look_default (void)
{
  fits_look k = { 1, 0, 0, 0, 0, 0 };
  return k;
}

typedef struct { int asinh; double c0, m, med, imadn, ibeta, lo, inorm; } chan_curve;

/* Each channel's curve. 1 if it is stretched. */
static int stretch_setup (const fits_stats *st0, const fits_look *lk, chan_curve cc[3])
{
  fits_stats eff = *st0;
  const fits_stats *st = &eff;
  int c, stretch = 1, n = st0->nch < 3 ? st0->nch : 3;
  if (lk->gradient && st0->has_bg)
    for (c = 0; c < n; c++)
      eff.med[c] = st0->med_g[c], eff.mad[c] = st0->mad_g[c];   /* the sky without its gradient */
  double mean_mad = 0, amount = lk->amount < 0 ? 0 : lk->amount > 1 ? 1 : lk->amount;
  double protect = lk->protect < 0 ? 0 : lk->protect > 2 ? 2 : lk->protect;   /* (above 1: Core's own, fits_core16) */
  double black = lk->black < -1 ? -1 : lk->black > 1 ? 1 : lk->black;
  memset (cc, 0, 3 * sizeof *cc);
  for (c = 0; c < 3; c++)
    cc[c].m = 0.5;
  for (c = 0; c < n; c++)
    mean_mad += st->mad[c] / n;
  for (c = 0; c < n; c++)
    {
      /* Linked: one noise level for all the colours (their mean), so each
         is stretched alike from its own sky, and a colour isn't paled
         for being noisier (a DWARF's blue). */
      double mad = lk->linked && n > 1 ? mean_mad : st->mad[c];
      if (fits_stretch_params_ex (st->med[c], mad, amount, black, &cc[c].c0, &cc[c].m))
        stretch = 0;
      if (protect > 0)
        {
          double madn = 1.4826 * mad, k = sqrt (amount), umax, white, beta, lo;
          if (madn <= 0)
            continue;
          umax = (1 - st->med[c]) / madn;
          if (umax < 1)
            umax = 1;
          white = ASINH_WHITE_LO * pow (10, protect);
          if (white > umax)
            white = umax;
          white = exp (k * log (white) + (1 - k) * log (umax));
          beta = ASINH_BETA < umax ? ASINH_BETA : umax;
          beta = exp (k * log (beta) + (1 - k) * log (umax));
          lo = TARGET_BG * pow (2, -1.5 * black);
          if (lo > 0.5)
            lo = 0.5;
          cc[c].asinh = 1;
          cc[c].med = st->med[c];
          cc[c].imadn = 1 / madn;
          cc[c].ibeta = 1 / beta;
          cc[c].lo = lo;
          cc[c].inorm = (1 - lo) / asinh (white / beta);
        }
    }
  return stretch;
}

/* One channel's curve, v 0-1 of the range. */
static double curve (const chan_curve *k, double v)
{
  if (k->asinh)
    {
      double y = k->lo + asinh ((v - k->med) * k->imadn * k->ibeta) * k->inorm;
      return y < 0 ? 0 : y > 1 ? 1 : y;
    }
  if (v <= k->c0)
    return 0;
  v = (v - k->c0) / (1 - k->c0);
  if (v >= 1)
    return 1;
  return fits_mtf (k->m, v);
}

#define CORE_WHITE 100.0                /* MADNs above the sky where Core's curve reaches white, at the least, */
#define CORE_RANGE 6.0                  /* and times this at 100 */
#define CORE_MAP 192                     /* its brightness map's longer side, in cells */
#define CORE_DETAIL 2.5                 /* its local contrast at Core 100 */
#define CORE_BLUR 60                     /* the map blurred over its longer side / this (in cells) */

int fits_core16 (const fits_stats *st, const fits_look *lk, int w, int h, const uint16_t *lin16, const float *linf,
                 uint16_t *out)
{
  fits_look ck = *lk;
  chan_curve cc[3];
  float *map, *tmp, *wmap;
  int mw, mh, cell, x, y, c, r, pass;
  double core = lk->core < 0 ? 0 : lk->core > 1 ? 1 : lk->core;
  if (core <= 0 || w <= 0 || h <= 0)
    return 0;
  /* Core's own curve: the arcsinh stretch, white CORE_WHITE MADNs up. */
  ck.amount = 1;
  ck.linked = 1;                       /* its colours alike: a blue core stays blue */
  ck.protect = log10 (CORE_WHITE * pow (CORE_RANGE, core) / 30.0);   /* (stretch_setup: white 30 x 10^protect) */
  if (!stretch_setup (st, &ck, cc))
    return 0;                          /* shown as it is: nothing to do */
  cell = ((w > h ? w : h) + CORE_MAP - 1) / CORE_MAP;
  if (cell < 1)
    cell = 1;
  mw = (w + cell - 1) / cell;
  mh = (h + cell - 1) / cell;
  map = calloc ((size_t) mw * mh, sizeof *map);
  tmp = malloc ((size_t) mw * mh * sizeof *tmp);
  wmap = calloc ((size_t) w * h, sizeof *wmap);   /* (NULL: no detail step, the rest still done) */
  if (!map || !tmp)
    {
      free (map);
      free (tmp);
      free (wmap);
      return -1;
    }
  /* The brightness (as stretched, the brightest colour) of each cell... */
  for (y = 0; y < h; y++)
    for (x = 0; x < w; x++)
      {
        const uint16_t *p = out + ((size_t) y * w + x) * 3;
        unsigned m = p[0] > p[1] ? p[0] : p[1];
        m = m > p[2] ? m : p[2];
        map[(y / cell) * mw + x / cell] += m;
      }
  for (y = 0; y < mh; y++)
    for (x = 0; x < mw; x++)
      {
        int cw = (x + 1) * cell > w ? w - x * cell : cell, ch = (y + 1) * cell > h ? h - y * cell : cell;
        map[y * mw + x] /= 65535.0f * cw * ch;
      }
  /* ...blurred over a few percent of the picture (three box passes each
     way, near a Gaussian): wide enough that Core fades in gently round a
     core, rather than as a ring... */
  r = (mw > mh ? mw : mh) / CORE_BLUR + 1;
  for (pass = 0; pass < 6; pass++)
    {
      int horiz = pass % 2 == 0;
      for (y = 0; y < mh; y++)
        for (x = 0; x < mw; x++)
          {
            double s = 0;
            int k, n = 0;
            for (k = -r; k <= r; k++)
              {
                int xx = horiz ? x + k : x, yy = horiz ? y : y + k;
                if (xx < 0 || yy < 0 || xx >= mw || yy >= mh)
                  continue;
                s += map[yy * mw + xx];
                n++;
              }
            tmp[y * mw + x] = (float) (s / n);
          }
      memcpy (map, tmp, (size_t) mw * mh * sizeof *map);
    }
  /* ...made the weight: none below half way up, all of Core near white. */
  for (x = 0; x < mw * mh; x++)
    {
      double t = (map[x] - 0.35) / 0.3;
      t = t < 0 ? 0 : t > 1 ? 1 : t;
      map[x] = (float) (t * t * (3 - 2 * t));
    }
  /* Each pixel: its weight from the map (bilinear), the two curves mixed. */
  for (y = 0; y < h; y++)
    {
      double fy = (y + 0.5) / cell - 0.5;
      int y0 = fy < 0 ? 0 : (int) fy, y1 = y0 + 1 < mh ? y0 + 1 : y0;
      double ay = fy - y0 < 0 ? 0 : fy - y0;
      for (x = 0; x < w; x++)
        {
          double fx = (x + 0.5) / cell - 0.5, wt;
          int x0 = fx < 0 ? 0 : (int) fx, x1 = x0 + 1 < mw ? x0 + 1 : x0;
          double ax = fx - x0 < 0 ? 0 : fx - x0;
          uint16_t *p = out + ((size_t) y * w + x) * 3;
          wt = (map[y0 * mw + x0] * (1 - ax) + map[y0 * mw + x1] * ax) * (1 - ay)
             + (map[y1 * mw + x0] * (1 - ax) + map[y1 * mw + x1] * ax) * ay;
          if (wt <= 1e-4)
            continue;
          if (wmap)
            wmap[(size_t) y * w + x] = (float) wt;
          for (c = 0; c < 3; c++)
            {
              int ch = c < st->nch ? c : 0;
              size_t i = ((size_t) y * w + x) * 3 + c;
              double v = lin16 ? lin16[i] / 65535.0 : linf[i], a, o;
              a = curve (&cc[ch], v);
              o = p[c] / 65535.0 * (1 - wt) + a * wt;
              p[c] = (uint16_t) (o <= 0 ? 0 : o >= 1 ? 65535 : o * 65535 + 0.5);
            }
        }
    }
  free (map);
  free (tmp);
  /* Then its detail brought out, where Core is: an unsharp mask of its
     lightness, radius about half a percent of the picture (as an
     astrophotographer's local contrast), as strong as Core is there. */
  if (wmap)
    {
      size_t n = (size_t) w * h, i;
      float *yl = malloc (n * sizeof *yl), *bl = malloc (n * sizeof *bl), *t2 = malloc ((size_t) (w > h ? w : h) * sizeof *t2);
      int rr = (w > h ? w : h) / 200 + 1;
      if (yl && bl && t2)
        {
          for (i = 0; i < n; i++)
            yl[i] = (float) ((out[3 * i] * 0.2126 + out[3 * i + 1] * 0.7152 + out[3 * i + 2] * 0.0722) / 65535.0);
          memcpy (bl, yl, n * sizeof *bl);
          for (pass = 0; pass < 6; pass++)
            {
              int horiz = pass % 2 == 0, len = horiz ? w : h, lines = horiz ? h : w, l, j;
              for (l = 0; l < lines; l++)
                {
                  double acc = 0;
                  int cnt = 0;
                  size_t step = horiz ? 1 : (size_t) w, base = horiz ? (size_t) l * w : (size_t) l;
                  for (j = 0; j < rr && j < len; j++)
                    acc += bl[base + j * step], cnt++;
                  for (j = 0; j < len; j++)
                    {
                      if (j + rr < len)
                        acc += bl[base + (j + rr) * step], cnt++;
                      if (j - rr - 1 >= 0)
                        acc -= bl[base + (j - rr - 1) * step], cnt--;
                      t2[j] = (float) (acc / cnt);
                    }
                  for (j = 0; j < len; j++)
                    bl[base + j * step] = t2[j];
                }
            }
          for (i = 0; i < n; i++)
            if (wmap[i] > 0)
              {
                double d = (yl[i] - bl[i]) * CORE_DETAIL * core * wmap[i] * 65535;
                for (c = 0; c < 3; c++)
                  {
                    double o = out[3 * i + c] + d;
                    out[3 * i + c] = (uint16_t) (o <= 0 ? 0 : o >= 65535 ? 65535 : o + 0.5);
                  }
              }
        }
      free (yl);
      free (bl);
      free (t2);
      free (wmap);
    }
  return 0;
}

int fits_stretch_lut (const fits_stats *st, const fits_look *lk, unsigned char lut[3][65536])
{
  chan_curve cc[3];
  int c, stretch = stretch_setup (st, lk, cc);
  for (c = 0; c < 3; c++)
    {
      int ch = c < st->nch ? c : 0, k;
      if (c >= st->nch && c > 0)
        {
          memcpy (lut[c], lut[0], 65536);
          continue;
        }
      for (k = 0; k < 65536; k++)
        {
          double v = k / 65535.0;
          if (stretch)
            v = curve (&cc[ch], v);
          lut[c][k] = (unsigned char) (v * 255 + 0.5);
        }
    }
  return stretch;
}

int fits_stretch_lut16 (const fits_stats *st, const fits_look *lk, uint16_t lut[3][65536])
{
  chan_curve cc[3];
  int c, stretch = stretch_setup (st, lk, cc);
  for (c = 0; c < 3; c++)
    {
      int ch = c < st->nch ? c : 0, k;
      if (c >= st->nch && c > 0)
        {
          memcpy (lut[c], lut[0], 65536 * sizeof lut[0][0]);
          continue;
        }
      for (k = 0; k < 65536; k++)
        {
          double v = k / 65535.0;
          if (stretch)
            v = curve (&cc[ch], v);
          lut[c][k] = (uint16_t) (v * 65535 + 0.5);
        }
    }
  return stretch;
}

int fits_stretch_make (const fits_stats *st, const fits_look *lk, fits_stretch *s)
{
  chan_curve cc[3];
  int c;
  memset (s, 0, sizeof *s);
  s->on = stretch_setup (st, lk, cc);
  for (c = 0; c < 3 && s->on; c++)
    {
      const chan_curve *k = &cc[c < st->nch ? c : 0];
      s->c0[c] = (float) k->c0;
      s->inv[c] = (float) (1 / (1 - k->c0));
      s->m[c] = (float) k->m;
      s->a[c] = (float) (k->m - 1);
      s->b[c] = (float) (2 * k->m - 1);
      if (k->asinh)
        {
          s->protect = 1;
          s->med[c] = (float) k->med;
          s->ia[c] = (float) (k->imadn * k->ibeta);
          s->lo[c] = (float) k->lo;
          s->na[c] = (float) k->inorm;
        }
    }
  return s->on;
}

/* One value: (m - 1) v / ((2m - 1) v - m), v from the black point. */
static inline uint16_t stretch1 (const fits_stretch *s, int c, float x)
{
  float v = (x - s->c0[c]) * s->inv[c], y;
  if (s->protect)                     /* the arcsinh stretch (stretch_setup) */
    {
      y = s->lo[c] + asinhf ((x - s->med[c]) * s->ia[c]) * s->na[c];
      y = y * 65535 + 0.5f;
      return (uint16_t) (y <= 0 ? 0 : y >= 65535 ? 65535 : y);
    }
  if (!(v > 0))
    return 0;
  if (v >= 1)
    return 65535;
  y = s->a[c] * v / (s->b[c] * v - s->m[c]);
  y = y * 65535 + 0.5f;
  return (uint16_t) (y <= 0 ? 0 : y >= 65535 ? 65535 : y);
}

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
/* Four pixels at a time; the division by a reciprocal estimate refined
   twice (within a step of 65536 of the plain code). How many done. */
static size_t stretch_neon (const fits_stretch *s, const float *in, uint16_t *out, size_t n)
{
  size_t i = 0;
  int c;
  float32x4_t zero = vdupq_n_f32 (0), one = vdupq_n_f32 (1), top = vdupq_n_f32 (65535), half = vdupq_n_f32 (0.5f);
  for (; i + 4 <= n; i += 4)
    {
      float32x4x3_t px = vld3q_f32 (in + 3 * i);
      uint16x4x3_t o;
      for (c = 0; c < 3; c++)
        {
          float32x4_t v = vmulq_n_f32 (vsubq_f32 (px.val[c], vdupq_n_f32 (s->c0[c])), s->inv[c]);
          float32x4_t vc = vminq_f32 (vmaxq_f32 (v, zero), one);
          float32x4_t den = vsubq_f32 (vmulq_n_f32 (vc, s->b[c]), vdupq_n_f32 (s->m[c]));
          float32x4_t r = vrecpeq_f32 (den), y;
          r = vmulq_f32 (r, vrecpsq_f32 (den, r));
          r = vmulq_f32 (r, vrecpsq_f32 (den, r));
          y = vmulq_f32 (vmulq_n_f32 (vc, s->a[c]), r);
          y = vminq_f32 (vmaxq_f32 (vaddq_f32 (vmulq_f32 (y, top), half), zero), top);
          o.val[c] = vmovn_u32 (vcvtq_u32_f32 (y));
        }
      vst3_u16 (out + 3 * i, o);
    }
  return i;
}
#pragma GCC pop_options
#endif

void fits_stretch_rowf (const fits_stretch *s, const float *in, uint16_t *out, size_t n)
{
  size_t i = 0;
  if (!s->on)
    {
      for (i = 0; i < n * 3; i++)
        {
          float y = in[i] * 65535 + 0.5f;
          out[i] = (uint16_t) (y <= 0 ? 0 : y >= 65535 ? 65535 : y);
        }
      return;
    }
#if defined(__arm__)
  if (simd_neon () && !s->protect)
    i = stretch_neon (s, in, out, n);
#endif
  for (; i < n; i++)
    {
      out[3 * i] = stretch1 (s, 0, in[3 * i]);
      out[3 * i + 1] = stretch1 (s, 1, in[3 * i + 1]);
      out[3 * i + 2] = stretch1 (s, 2, in[3 * i + 2]);
    }
}

void fits_reader_stats (const fits_reader *r, fits_stats *st)
{
  int c;
  memset (st, 0, sizeof *st);
  st->nch = r->nch;
  for (c = 0; c < r->nch && c < 3; c++)
    st->med[c] = r->med[c], st->mad[c] = r->mad[c];
  st->has_bg = r->bgst.has_bg;
  memcpy (st->bg, r->bgst.bg, sizeof st->bg);
  memcpy (st->bg_ref, r->bgst.bg_ref, sizeof st->bg_ref);
  memcpy (st->med_g, r->bgst.med_g, sizeof st->med_g);
  memcpy (st->mad_g, r->bgst.mad_g, sizeof st->mad_g);
}

long fits_reader_reads (const fits_reader *r)
{
  return r->reads;
}

void fits_reader_set_stretch (fits_reader *r, const fits_look *lk)
{
  fits_stats st;
  fits_reader_stats (r, &st);
  r->stretched = fits_stretch_lut (&st, lk, r->lut);
}

fits_reader *fits_reader_open (FILE *f, const fits_hdr *h, int half, char *err, size_t en)
{
  fits_reader *r = calloc (1, sizeof *r);
  int k, py, px, ch, w = h->w;
  if (!r)
    {
      snprintf (err, en, "Not enough memory to read this FITS picture");
      return NULL;
    }
  r->f = f;
  r->h = *h;
  r->bpp = (h->bitpix < 0 ? -h->bitpix : h->bitpix) / 8;
  r->half = half && h->bayer[0];
  r->ow = r->half ? w / 2 : w;
  r->oh = r->half ? h->h / 2 : h->h;
  r->rowlen = (size_t) w * r->bpp;
  r->blk_rows = r->rowlen < READ_BLOCK ? (int) (READ_BLOCK / r->rowlen) : 1;
  if (r->blk_rows > h->h)
    r->blk_rows = h->h;
  if (r->blk_rows < 3 && h->h >= 3)
    r->blk_rows = 3;                   /* a mosaic's three rows at once at least */
  for (k = 0; k < 3; k++)
    {
      r->blk_last[k] = -1;
      if (k < h->planes && !(r->blk[k] = malloc (r->rowlen * (size_t) r->blk_rows)))
        break;
    }
  if (h->bitpix == 8 || h->bitpix == 16)
    r->lut16 = malloc (65536 * sizeof *r->lut16);   /* or slower without */
  for (k = 0; k < 3; k++)
    {
      r->cache[k] = malloc ((size_t) w * sizeof (uint16_t));
      r->cached[k] = r->cachedf[k] = -1;
    }
  r->planes = malloc ((size_t) w * 3 * sizeof (uint16_t));
  r->row3 = malloc ((size_t) w * 3 * sizeof (uint16_t));
  if (!r->blk[0] || (h->planes == 3 && (!r->blk[1] || !r->blk[2])) || !r->cache[0] || !r->cache[1] || !r->cache[2] || !r->planes || !r->row3)
    {
      fits_reader_free (r);
      snprintf (err, en, "Not enough memory to read this FITS picture");
      return NULL;
    }
  if (h->bayer[0])
    {
      for (py = 0; py < 2; py++)
        for (px = 0; px < 2; px++)
          {
            char c = h->bayer[((py + h->yoff) & 1) * 2 + ((px + h->xoff) & 1)];
            r->cfa[py][px] = c == 'R' ? 0 : c == 'G' ? 1 : 2;
          }
      /* Bilinear: a missing colour is the average of the nearest
         neighbours that have it (the 3 x 3 around the pixel holds two,
         or four, of each colour it hasn't got). */
      for (py = 0; py < 2; py++)
        for (px = 0; px < 2; px++)
          for (ch = 0; ch < 3; ch++)
            {
              int dy, dx, nn = 0;
              for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++)
                  if ((dy || dx) && r->cfa[(py + dy) & 1][(px + dx) & 1] == ch && nn < 4)
                    {
                      r->nb[py][px][ch][nn][0] = (signed char) dy;
                      r->nb[py][px][ch][nn++][1] = (signed char) dx;
                    }
              r->nn[py][px][ch] = nn;
            }
    }
  if (measure (r, err, en))
    {
      fits_reader_free (r);
      return NULL;
    }
  return r;
}

void fits_reader_size (const fits_reader *r, int *w, int *h)
{
  *w = r->ow;
  *h = r->oh;
}

int fits_reader_stretched (const fits_reader *r)
{
  return r->stretched;
}

/* Row y as three 0-65535 linear values a pixel (grey: the same three). */
static int row16 (fits_reader *r, int y, uint16_t *o)
{
  int x, w = r->h.w;
  if (r->h.planes == 3)
    {
      int p;
      for (p = 0; p < 3; p++)
        if (read_norm (r, p, y, r->planes + (size_t) p * w))
          return -1;
      for (x = 0; x < w; x++, o += 3)
        {
          o[0] = r->planes[x];
          o[1] = r->planes[w + x];
          o[2] = r->planes[2 * w + x];
        }
      return 0;
    }
  if (!r->h.bayer[0])
    {
      const uint16_t *s = row_of (r, y, y);
      if (!s)
        return -1;
      for (x = 0; x < w; x++, o += 3)
        o[0] = o[1] = o[2] = s[x];
      return 0;
    }
  if (r->half)
    {
      /* One pixel for each 2 x 2: its red, its blue, its two greens' average. */
      const uint16_t *a = row_of (r, 2 * y, 2 * y), *b = a ? row_of (r, 2 * y + 1, 2 * y) : NULL;
      if (!b)
        return -1;
      for (x = 0; x < r->ow; x++, o += 3)
        {
          unsigned v[3] = { 0, 0, 0 }, n[3] = { 0, 0, 0 };
          int dy, dx, c;
          for (dy = 0; dy < 2; dy++)
            for (dx = 0; dx < 2; dx++)
              {
                c = r->cfa[dy][dx];
                v[c] += (dy ? b : a)[2 * x + dx];
                n[c]++;
              }
          for (c = 0; c < 3; c++)
            o[c] = (uint16_t) (n[c] ? (v[c] + n[c] / 2) / n[c] : 0);
        }
      return 0;
    }
  {
    const uint16_t *rows[3];
    int py = y & 1;
    rows[0] = row_of (r, y - 1, y);
    rows[1] = row_of (r, y, y);
    rows[2] = row_of (r, y + 1, y);
    if (!rows[0] || !rows[1] || !rows[2])
      return -1;
    for (x = 0; x < w; x++, o += 3)
      {
        int px = x & 1, ch;
        for (ch = 0; ch < 3; ch++)
          {
            unsigned v;
            if (r->cfa[py][px] == ch)
              v = rows[1][x];
            else
              {
                int k, nn = r->nn[py][px][ch];
                unsigned sum = 0;
                for (k = 0; k < nn; k++)
                  {
                    int xx = x + r->nb[py][px][ch][k][1];
                    if (xx < 0)
                      xx = 1;
                    else if (xx >= w)
                      xx = w - 2;
                    sum += rows[1 + r->nb[py][px][ch][k][0]][xx];
                  }
                v = nn ? (sum + (unsigned) nn / 2) / (unsigned) nn : 0;
              }
            o[ch] = (uint16_t) v;
          }
      }
  }
  return 0;
}

int fits_reader_row (fits_reader *r, int y, unsigned char *o)
{
  int x;
  if (row16 (r, y, r->row3))
    return -1;
  for (x = 0; x < r->ow; x++, o += 3)
    {
      o[0] = r->lut[0][r->row3[3 * x]];
      o[1] = r->lut[1][r->row3[3 * x + 1]];
      o[2] = r->lut[2][r->row3[3 * x + 2]];
    }
  return 0;
}

int fits_reader_row16 (fits_reader *r, int y, uint16_t *o)
{
  return row16 (r, y, o);
}

/* --- at full precision: as read_norm, row_of and row16, in floats (no
   rounding to 65536 steps: a floating-point stack's faint sky keeps all
   its levels) */

/* Display row y of plane p, 0-1 of the range (clamped). */
static int read_normf (fits_reader *r, int plane, int y, float *out)
{
  int x, w = r->h.w;
  const unsigned char *p;
  if (read_raw (r, plane, file_row (r, y)))
    return -1;
  p = r->raw;
  if (r->h.bitpix == -32)
    {
      float a = (float) (r->h.bscale * r->inv), b = (float) ((r->h.bzero - r->lo) * r->inv);
      for (x = 0; x < w; x++, p += 4)
        {
          uint32_t u = (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
          float f;
          memcpy (&f, &u, 4);
          f = f * a + b;
          out[x] = f != f || f <= 0 ? 0 : f >= 1 ? 1 : f;
        }
    }
  else
    for (x = 0; x < w; x++, p += r->bpp)
      {
        double v = (r->h.bzero + r->h.bscale * sample (r, p) - r->lo) * r->inv;
        out[x] = v != v || v <= 0 ? 0 : v >= 1 ? 1 : (float) v;
      }
  if (r->dark || r->flat)
    {
      size_t o = ((size_t) plane * r->h.h + (size_t) y) * w;
      const uint16_t *d = r->dark ? r->dark + o : NULL, *g = r->flat ? r->flat + o : NULL;
      for (x = 0; x < w; x++)
        {
          float v = out[x] - (d ? d[x] * (1.0f / 65535) : 0);
          if (g)
            v *= g[x] * (1.0f / FITS_FLAT_ONE);
          if (d)
            v += FITS_DARK_PEDESTAL * (1.0f / 65535);
          out[x] = v < 0 ? 0 : v > 1 ? 1 : v;
        }
    }
  if (r->bg_on)
    {
      const float *g = bg_row (r, plane, y, 1);
      for (x = 0; g && x < w; x++)
        {
          float v = out[x] - g[x];
          out[x] = v < 0 ? 0 : v > 1 ? 1 : v;
        }
    }
  return 0;
}

static const float *row_off (fits_reader *r, int y, int centre)
{
  int k, far = 0, farthest = -1;
  if (y < 0)
    y = -y;
  if (y >= r->h.h)
    y = 2 * r->h.h - 2 - y;
  if (y < 0)
    y = 0;
  for (k = 0; k < 3; k++)
    if (r->cachedf[k] == y)
      return r->cachef[k];
  for (k = 0; k < 3; k++)
    {
      int d = r->cachedf[k] < 0 ? 1 << 30 : abs (r->cachedf[k] - centre);
      if (d > farthest)
        farthest = d, far = k;
    }
  r->cachedf[far] = -1;
  if (read_normf (r, 0, y, r->cachef[far]))
    return NULL;
  r->cachedf[far] = y;
  return r->cachef[far];
}

static int rowf (fits_reader *r, int y, float *o)
{
  int x, w = r->h.w, k;
  if (!r->cachef[0] || !r->cachef[2] || !r->planesf)
    {
      for (k = 0; k < 3; k++)
        if (!r->cachef[k])
          r->cachef[k] = malloc ((size_t) w * sizeof (float));
      if (!r->planesf)
        r->planesf = malloc ((size_t) w * 3 * sizeof (float));
      if (!r->cachef[0] || !r->cachef[1] || !r->cachef[2] || !r->planesf)
        return -1;                     /* (and again next time, not with one missing) */
    }
  if (r->h.planes == 3)
    {
      int p;
      for (p = 0; p < 3; p++)
        if (read_normf (r, p, y, r->planesf + (size_t) p * w))
          return -1;
      for (x = 0; x < w; x++, o += 3)
        {
          o[0] = r->planesf[x];
          o[1] = r->planesf[w + x];
          o[2] = r->planesf[2 * w + x];
        }
      return 0;
    }
  if (!r->h.bayer[0])
    {
      const float *s = row_off (r, y, y);
      if (!s)
        return -1;
      for (x = 0; x < w; x++, o += 3)
        o[0] = o[1] = o[2] = s[x];
      return 0;
    }
  if (r->half)
    {
      const float *a = row_off (r, 2 * y, 2 * y), *b = a ? row_off (r, 2 * y + 1, 2 * y) : NULL;
      if (!b)
        return -1;
      for (x = 0; x < r->ow; x++, o += 3)
        {
          float v[3] = { 0, 0, 0 };
          int n[3] = { 0, 0, 0 }, dy, dx, c;
          for (dy = 0; dy < 2; dy++)
            for (dx = 0; dx < 2; dx++)
              {
                c = r->cfa[dy][dx];
                v[c] += (dy ? b : a)[2 * x + dx];
                n[c]++;
              }
          for (c = 0; c < 3; c++)
            o[c] = n[c] ? v[c] / n[c] : 0;
        }
      return 0;
    }
  {
    const float *rows[3];
    int py = y & 1;
    rows[0] = row_off (r, y - 1, y);
    rows[1] = row_off (r, y, y);
    rows[2] = row_off (r, y + 1, y);
    if (!rows[0] || !rows[1] || !rows[2])
      return -1;
    for (x = 0; x < w; x++, o += 3)
      {
        int px = x & 1, ch;
        for (ch = 0; ch < 3; ch++)
          {
            if (r->cfa[py][px] == ch)
              o[ch] = rows[1][x];
            else
              {
                int nn = r->nn[py][px][ch];
                float sum = 0;
                for (k = 0; k < nn; k++)
                  {
                    int xx = x + r->nb[py][px][ch][k][1];
                    if (xx < 0)
                      xx = 1;
                    else if (xx >= w)
                      xx = w - 2;
                    sum += rows[1 + r->nb[py][px][ch][k][0]][xx];
                  }
                o[ch] = nn ? sum / nn : 0;
              }
          }
      }
  }
  return 0;
}

int fits_reader_row_linear (fits_reader *r, int y, float *o)
{
  return rowf (r, y, o);
}

void fits_reader_free (fits_reader *r)
{
  int k;
  if (!r)
    return;
  for (k = 0; k < 3; k++)
    free (r->blk[k]);
  free (r->teed);
  free (r->lut16);
  for (k = 0; k < 3; k++)
    free (r->cache[k]), free (r->cachef[k]);
  free (r->planesf);
  free (r->bgrow);
  free (r->planes);
  free (r->row3);
  free (r);
}

/* --- writing --- */

struct fits_writer
{
  FILE *f;
  char path[1024];
  int w, h, planes, bitpix, bad;
  long data;
  unsigned char *buf;
};

static void put_card (FILE *f, const char *c, int *n)
{
  char b[81];
  snprintf (b, sizeof b, "%-80.80s", c);
  fwrite (b, 1, 80, f);
  (*n)++;
}

fits_writer *fits_writer_open (const char *path, int w, int h, int planes, int bitpix, const char *const *cards,
                               char *err, size_t en)
{
  fits_writer *wr;
  char c[100];
  int n = 0;
  if (w < 1 || h < 1 || (planes != 1 && planes != 3) || (bitpix != 16 && bitpix != -32))
    {
      snprintf (err, en, "Can't write a FITS picture like that");
      return NULL;
    }
  wr = calloc (1, sizeof *wr);
  if (!wr || !(wr->buf = malloc ((size_t) w * 4)))
    {
      free (wr);
      snprintf (err, en, "Not enough memory to write the FITS file");
      return NULL;
    }
  snprintf (wr->path, sizeof wr->path, "%s", path);
  wr->w = w; wr->h = h; wr->planes = planes; wr->bitpix = bitpix;
  wr->f = fopen (path, "wb");
  if (wr->f)
    mt_file_buffer (wr->f, 0, 1);
  if (!wr->f)
    {
      free (wr->buf);
      free (wr);
      snprintf (err, en, "Can't write %s", path);
      return NULL;
    }
  put_card (wr->f, "SIMPLE  =                    T / conforms to the FITS standard", &n);
  snprintf (c, sizeof c, "BITPIX  = %20d", bitpix); put_card (wr->f, c, &n);
  snprintf (c, sizeof c, "NAXIS   = %20d", planes == 3 ? 3 : 2); put_card (wr->f, c, &n);
  snprintf (c, sizeof c, "NAXIS1  = %20d", w); put_card (wr->f, c, &n);
  snprintf (c, sizeof c, "NAXIS2  = %20d", h); put_card (wr->f, c, &n);
  if (planes == 3)
    {
      snprintf (c, sizeof c, "NAXIS3  = %20d", 3);
      put_card (wr->f, c, &n);
    }
  if (bitpix == 16)
    {
      put_card (wr->f, "BZERO   =              32768.0", &n);
      put_card (wr->f, "BSCALE  =                  1.0", &n);
    }
  put_card (wr->f, "ROWORDER= 'BOTTOM-UP'", &n);
  for (; cards && *cards; cards++)
    put_card (wr->f, *cards, &n);
  put_card (wr->f, "END", &n);
  while (n % 36)
    put_card (wr->f, "", &n);
  wr->data = (long) n * CARD;
  /* The file at its full size at once (padded to whole blocks), so rows
     can be written in any order inside it. */
  {
    long long end = wr->data + (long long) w * h * planes * (bitpix == 16 ? 2 : 4);
    end = (end + BLOCK - 1) / BLOCK * BLOCK;
    if (end > 0x7FFFFFFFLL || fseek (wr->f, (long) end - 1, SEEK_SET) != 0 || fputc (0, wr->f) == EOF
        || fflush (wr->f) != 0)       /* now, so a full disc is found before the work */
      {
        fclose (wr->f);
        fsys_remove_unfinished (path);
        free (wr->buf);
        free (wr);
        snprintf (err, en, "Can't make the FITS file (is the disc full?)");
        return NULL;
      }
  }
  return wr;
}

int fits_writer_row (fits_writer *wr, int y, const float *v)
{
  int p, x, bpp = wr->bitpix == 16 ? 2 : 4;
  size_t len = (size_t) wr->w * bpp;
  if (y < 0 || y >= wr->h)
    return -1;
  for (p = 0; p < wr->planes; p++)
    {
      long off = wr->data + (long) (((long long) p * wr->h + (wr->h - 1 - y)) * (long long) len);
      unsigned char *o = wr->buf;
      for (x = 0; x < wr->w; x++)
        {
          float f = v[(size_t) x * wr->planes + p];
          if (f != f)
            f = 0;
          if (bpp == 2)
            {
              int u = f <= 0 ? 0 : f >= 1 ? 65535 : (int) (f * 65535 + 0.5f);
              u -= 32768;
              *o++ = (unsigned char) ((unsigned) u >> 8);
              *o++ = (unsigned char) u;
            }
          else
            {
              uint32_t u;
              memcpy (&u, &f, 4);
              *o++ = (unsigned char) (u >> 24);
              *o++ = (unsigned char) (u >> 16);
              *o++ = (unsigned char) (u >> 8);
              *o++ = (unsigned char) u;
            }
        }
      if (fseek (wr->f, off, SEEK_SET) != 0 || fwrite (wr->buf, 1, len, wr->f) != len)
        {
          wr->bad = 1;
          return -1;
        }
    }
  return 0;
}

int fits_writer_close (fits_writer *wr)
{
  int bad;
  if (!wr)
    return -1;
  if (fclose (wr->f))
    wr->bad = 1;
  bad = wr->bad;
  if (bad)
    fsys_remove_unfinished (wr->path);
  free (wr->buf);
  free (wr);
  return bad ? -1 : 0;
}
