/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* thumbgen.c: see thumbgen.h. libjpeg and libpng report errors by
   longjmp; each call into them sits under a setjmp in the same function.
   libtiff returns them, and its messages are caught (not printed). */
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "recipe.h"
#include <png.h>
#include <tiffio.h>
#include "exif.h"
#include "tiffmeta.h"
#include "fits.h"
#include "simd.h"
#include "thumbgen.h"
#include "colour.h"
#include "rawjob.h"
#include "fsys.h"
#include "sprite.h"
#include "mt.h"

/* --- Box-filter downscaler: rows in at the source size, out at the target. */
typedef struct
{
  int sw, sh, tw, th;
  unsigned *sum;               /* tw * 3 sums for the target row being built */
  unsigned *cnt;               /* tw pixel counts */
  int *col;                    /* sw: the target column of each source column */
  int cur;                     /* target row being built */
  unsigned char *out;          /* tw * th * 3 */
  uint32_t *inv;               /* by pixel count (2 and up): 2^32 / count rounded up, 0 not yet found */
  unsigned ninv;
  /* 16 bits a sample (a FITS picture's linear values): out16 instead of
     out, each value added shifted right by shift so the sums fit. */
  uint16_t *out16;
  int shift;
  /* Floats (a FITS picture at full precision): outf, summed in sumf. */
  float *outf, *sumf;
} scaler;

static int scaler_init (scaler *s, int sw, int sh, int max_side)
{
  memset (s, 0, sizeof *s);
  s->sw = sw;
  s->sh = sh;
  if (sw >= sh)
    {
      s->tw = sw > max_side ? max_side : sw;
      s->th = (int) (((long long) sh * s->tw + sw / 2) / sw);
    }
  else
    {
      s->th = sh > max_side ? max_side : sh;
      s->tw = (int) (((long long) sw * s->th + sh / 2) / sh);
    }
  if (s->tw < 1) s->tw = 1;
  if (s->th < 1) s->th = 1;
  s->sum = calloc ((size_t) s->tw * 3, sizeof *s->sum);
  s->cnt = calloc ((size_t) s->tw, sizeof *s->cnt);
  s->out = malloc ((size_t) s->tw * s->th * 3);
  /* Which target column each source column goes into, worked out once: a
     64-bit division for every pixel is a library call on ARM, and was most
     of the time taken. */
  s->col = malloc ((size_t) sw * sizeof *s->col);
  /* The counts a target pixel can have: up to as many source pixels as
     the widest column times the tallest row of them. */
  s->ninv = (unsigned) ((sw / s->tw + 2) * (sh / s->th + 2));
  s->inv = s->ninv <= 65536 ? calloc (s->ninv, sizeof *s->inv) : NULL;
  if (!s->sum || !s->cnt || !s->out || !s->col)
    return -1;
  {
    int x;
    for (x = 0; x < sw; x++)
      s->col[x] = (int) ((long long) x * s->tw / s->sw);
  }
  return 0;
}

static void scaler_flush16 (scaler *s)
{
  int x, k;
  uint16_t *o = s->out16 + (size_t) s->cur * s->tw * 3;
  for (x = 0; x < s->tw; x++)
    {
      unsigned c = s->cnt[x] ? s->cnt[x] : 1;
      double m = (double) (1u << s->shift) / c;
      for (k = 0; k < 3; k++)
        {
          double v = s->sum[3 * x + k] * m + 0.5;
          o[3 * x + k] = (uint16_t) (v >= 65535 ? 65535 : v);
        }
    }
  memset (s->sum, 0, (size_t) s->tw * 3 * sizeof *s->sum);
  memset (s->cnt, 0, (size_t) s->tw * sizeof *s->cnt);
  s->cur++;
}

static void scaler_flushf (scaler *s)
{
  int x, k;
  float *o = s->outf + (size_t) s->cur * s->tw * 3;
  for (x = 0; x < s->tw; x++)
    {
      float m = 1.0f / (s->cnt[x] ? s->cnt[x] : 1);
      for (k = 0; k < 3; k++)
        o[3 * x + k] = s->sumf[3 * x + k] * m;
    }
  memset (s->sumf, 0, (size_t) s->tw * 3 * sizeof *s->sumf);
  memset (s->cnt, 0, (size_t) s->tw * sizeof *s->cnt);
  s->cur++;
}

static void scaler_flush (scaler *s)
{
  int x;
  unsigned char *o;
  if (s->cur >= s->th)
    return;
  if (s->outf)
    {
      scaler_flushf (s);
      return;
    }
  if (s->out16)
    {
      scaler_flush16 (s);
      return;
    }
  o = s->out + (size_t) s->cur * s->tw * 3;
  for (x = 0; x < s->tw; x++)
    {
      unsigned c = s->cnt[x] ? s->cnt[x] : 1;
      if (c == 1)
        {
          o[3 * x] = (unsigned char) s->sum[3 * x];
          o[3 * x + 1] = (unsigned char) s->sum[3 * x + 1];
          o[3 * x + 2] = (unsigned char) s->sum[3 * x + 2];
        }
      else if (c < 4096 && c < s->ninv && s->inv)
        {
          /* Dividing by multiplying (ARMv7 has no divide instruction, and
             a division is a library call): with m = 2^32 / c rounded up,
             (n * m) >> 32 is exactly n / c for n below 2^32 / c, and the
             sums are at most 255 * c. */
          uint64_t m = s->inv[c];
          if (!m)
            m = s->inv[c] = (uint32_t) (((1ull << 32) + c - 1) / c);
          o[3 * x] = (unsigned char) (((s->sum[3 * x] + c / 2) * m) >> 32);
          o[3 * x + 1] = (unsigned char) (((s->sum[3 * x + 1] + c / 2) * m) >> 32);
          o[3 * x + 2] = (unsigned char) (((s->sum[3 * x + 2] + c / 2) * m) >> 32);
        }
      else
        {
          o[3 * x] = (unsigned char) ((s->sum[3 * x] + c / 2) / c);
          o[3 * x + 1] = (unsigned char) ((s->sum[3 * x + 1] + c / 2) / c);
          o[3 * x + 2] = (unsigned char) ((s->sum[3 * x + 2] + c / 2) / c);
        }
    }
  memset (s->sum, 0, (size_t) s->tw * 3 * sizeof *s->sum);
  memset (s->cnt, 0, (size_t) s->tw * sizeof *s->cnt);
  s->cur++;
}

/* Adds source row y (RGB, sw pixels). */
static void scaler_row (scaler *s, int y, const unsigned char *row)
{
  int ty = (int) ((long long) y * s->th / s->sh), x;
  const int *col = s->col;
  unsigned *sum = s->sum, *cnt = s->cnt;
  while (s->cur < ty)
    scaler_flush (s);
  if (s->tw == s->sw && s->th == s->sh)
    {
      /* Full size: the row as it is (what the sums would give). */
      memcpy (s->out + (size_t) y * s->tw * 3, row, (size_t) s->tw * 3);
      s->cur = y + 1;
      return;
    }
  for (x = 0; x < s->sw; x++, row += 3)
    {
      unsigned *p = sum + 3 * col[x];
      p[0] += row[0];
      p[1] += row[1];
      p[2] += row[2];
      cnt[col[x]]++;
    }
}

/* The scaler for 16-bit rows (scaler_row16) instead: out16 instead of out. */
static int scaler_use16 (scaler *s)
{
  unsigned long long most = (unsigned long long) (s->sw / s->tw + 2) * (unsigned long long) (s->sh / s->th + 2);
  s->out16 = malloc ((size_t) s->tw * s->th * 3 * sizeof *s->out16);
  s->shift = 0;
  while ((65535ull >> s->shift) * most > 0xFFFFFFFFull)
    s->shift++;
  return s->out16 ? 0 : -1;
}

/* Adds source row y (RGB, 16 bits a sample, sw pixels). */
static void scaler_row16 (scaler *s, int y, const uint16_t *row)
{
  int ty = (int) ((long long) y * s->th / s->sh), x, sh = s->shift;
  const int *col = s->col;
  unsigned *sum = s->sum, *cnt = s->cnt;
  while (s->cur < ty)
    scaler_flush (s);
  if (s->tw == s->sw && s->th == s->sh)
    {
      memcpy (s->out16 + (size_t) y * s->tw * 3, row, (size_t) s->tw * 3 * sizeof *row);
      s->cur = y + 1;
      return;
    }
  for (x = 0; x < s->sw; x++, row += 3)
    {
      unsigned *p = sum + 3 * col[x];
      p[0] += (unsigned) row[0] >> sh;
      p[1] += (unsigned) row[1] >> sh;
      p[2] += (unsigned) row[2] >> sh;
      cnt[col[x]]++;
    }
}

/* The scaler for float rows (scaler_rowf) instead: outf. */
static int scaler_usef (scaler *s)
{
  s->outf = malloc ((size_t) s->tw * s->th * 3 * sizeof *s->outf);
  s->sumf = calloc ((size_t) s->tw * 3, sizeof *s->sumf);
  free (s->out);
  s->out = NULL;
  return s->outf && s->sumf ? 0 : -1;
}

static void scaler_rowf (scaler *s, int y, const float *row)
{
  int ty = (int) ((long long) y * s->th / s->sh), x;
  const int *col = s->col;
  float *sum = s->sumf;
  unsigned *cnt = s->cnt;
  while (s->cur < ty)
    scaler_flush (s);
  if (s->tw == s->sw && s->th == s->sh)
    {
      memcpy (s->outf + (size_t) y * s->tw * 3, row, (size_t) s->tw * 3 * sizeof *row);
      s->cur = y + 1;
      return;
    }
  for (x = 0; x < s->sw; x++, row += 3)
    {
      float *p = sum + 3 * col[x];
      p[0] += row[0];
      p[1] += row[1];
      p[2] += row[2];
      cnt[col[x]]++;
    }
}

static void scaler_finish (scaler *s)
{
  while (s->cur < s->th)
    scaler_flush (s);
}

static void scaler_free (scaler *s)
{
  free (s->sum);
  free (s->cnt);
  free (s->out);
  free (s->col);
  free (s->inv);
  free (s->out16);
  free (s->outf);
  free (s->sumf);
  s->sum = NULL; s->cnt = NULL; s->out = NULL; s->col = NULL; s->inv = NULL; s->out16 = NULL;
  s->outf = s->sumf = NULL;
}

/* --- libjpeg error handling */
typedef struct
{
  struct jpeg_error_mgr pub;
  jmp_buf jb;
  char msg[JMSG_LENGTH_MAX];
} jerr;

static void jerr_exit (j_common_ptr c)
{
  jerr *e = (jerr *) c->err;
  (*c->err->format_message) (c, e->msg);
  longjmp (e->jb, 1);
}

static void jerr_silent (j_common_ptr c, int level)
{
  (void) c; (void) level;              /* warnings: corrupt data is common; carry on */
}

struct thumbgen
{
  int format;
  int orientation, max_side;
  char dst[1024];
  char err[200];
  char tiff_msg[160];                  /* libtiff's last error */
  /* THUMBGEN_PRELOAD: the whole file, read a slice at a time into
     mem_own, then decoded from there (as mem, below) */
  unsigned char *mem_own;
  size_t mem_got;
  int loading;
  FILE *f;
  scaler sc;
  int y;                               /* next source row */
  unsigned char *row;                  /* one decoded row */
  int cs;                              /* the file's colour space (colour.h): converted to sRGB */
  /* A camera raw file: the plug-in's job, then its picture read as a
     JPEG or a PPM. */
  rawjob *rj;
  const unsigned char *mem;            /* the plug-in's picture handed over in memory (rawjob_memory), or NULL */
  size_t mem_len, mem_pos;
  int is_raw, raw_developed;
  img_info raw_info;
  int done;
  int out_w, out_h;
  /* JPEG */
  struct jpeg_decompress_struct jd;
  jerr je;
  int jd_live, cmyk;
  /* PNG */
  png_structp png;
  png_infop pinfo;
  int interlaced;
  /* TIFF: a row at a time when libtiff can give them (strips of 8 or 16
     bits a sample, RGB, grey or palette), or else its RGBA interface a
     strip's or tile's height of rows at a time. */
  TIFF *tif;
  int tif_simple, tif_bits, tif_spp, tif_photo, tif_alpha, tif_assoc;
  unsigned char *tif_line;
  uint16_t *tif_map[3];
  TIFFRGBAImage rgba;
  int rgba_live, band_rows, band_y, band_n;
  uint32_t *raster;
  /* FITS: made smaller as linear 16-bit values, then stretched (so a
     change to the stretch needn't read the file again: thumbgen_take_fits) */
  fits_reader *fits;
  uint16_t *row16;
  fits_stats fstats;
  fits_look flook;
  /* The copy being made in the scratch cache as it's read (rawjob.h) */
  FILE *tee;
  char tee_tmp[1100], tee_src[1024];
  int tee_ended, tee_whole;            /* read: into the cache when freed */
  long long tee_size;
  /* A sprite: read whole (sprite.c), then given to the scaler a row at a time */
  rgb_image spr;
  /* 16 bits a sample (THUMBGEN_DEEP): kept so through the scaler (out16) */
  int want_deep, deep, ppm16;
  uint16_t *drow;                      /* one row at 16 bits (RGBA, or RGB) */
  uint16_t *deep_out;                  /* finished, turned: as seen, 0-65535 */
  uint16_t (*flut)[65536];             /* a big integer FITS picture's stretch to 16 bits, as read */
  float *rowfl;                        /* a FITS row at full precision (THUMBGEN_DEEP) */
  fits_stretch fst;                    /* its stretch */
  int fbig;                            /* a big one at full size: stretched as read */
};

/* The scaler kept at 16 bits; one row at 16 bits (RGBA). */
static int go_deep (thumbgen *t)
{
  if (scaler_use16 (&t->sc))
    return -1;
  free (t->sc.out);
  t->sc.out = NULL;
  t->drow = malloc ((size_t) t->sc.sw * 4 * sizeof *t->drow);
  if (!t->drow)
    return -1;
  t->deep = 1;
  return 0;
}

/* RGBA to RGB over Lumen's dark grey, at 16 bits (in place). */
static void flatten16 (uint16_t *row, int w)
{
  int x;
  for (x = 0; x < w; x++)
    {
      uint32_t a = row[4 * x + 3], bg = 0x3C3C, na = 65535 - a;
      row[3 * x] = (uint16_t) (((uint64_t) row[4 * x] * a + (uint64_t) bg * na + 32767) / 65535);
      row[3 * x + 1] = (uint16_t) (((uint64_t) row[4 * x + 1] * a + (uint64_t) bg * na + 32767) / 65535);
      row[3 * x + 2] = (uint16_t) (((uint64_t) row[4 * x + 2] * a + (uint64_t) bg * na + 32767) / 65535);
    }
}

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
/* (v * 255 + 32767) / 65535 eight at a time: with x that, x / 65535 is
   exactly (x + (x >> 16) + 1) >> 16 for every 16-bit v. How many done. */
static size_t to8_neon (const uint16_t *in, unsigned char *out, size_t n)
{
  size_t i = 0;
  const uint32x4_t half = vdupq_n_u32 (32768);   /* 32767 + the 1 */
  for (; i + 8 <= n; i += 8)
    {
      uint16x8_t v = vld1q_u16 (in + i);
      uint32x4_t lo = vmlal_n_u16 (vdupq_n_u32 (32767), vget_low_u16 (v), 255);
      uint32x4_t hi = vmlal_n_u16 (vdupq_n_u32 (32767), vget_high_u16 (v), 255);
      lo = vshrq_n_u32 (vaddq_u32 (vaddq_u32 (lo, vshrq_n_u32 (lo, 16)), vdupq_n_u32 (1)), 16);
      hi = vshrq_n_u32 (vaddq_u32 (vaddq_u32 (hi, vshrq_n_u32 (hi, 16)), vdupq_n_u32 (1)), 16);
      vst1_u8 (out + i, vmovn_u16 (vcombine_u16 (vmovn_u32 (lo), vmovn_u32 (hi))));
    }
  (void) half;
  return i;
}

/* A 16-bit PPM row's bytes (big-endian) to samples, eight at a time. */
static int ppm_swap_neon (const unsigned char *b, uint16_t *o, int n)
{
  int i = 0;
  for (; i + 8 <= n; i += 8)
    vst1q_u16 (o + i, vreinterpretq_u16_u8 (vrev16q_u8 (vld1q_u8 (b + 2 * i))));
  return i;
}
#pragma GCC pop_options
#endif

void img_16_to_8 (const uint16_t *in, unsigned char *out, size_t n)
{
  size_t i = 0;
#if defined(__arm__)
  if (simd_neon ())
    i = to8_neon (in, out, n * 3);
#endif
  for (; i < n * 3; i++)
    out[i] = (unsigned char) ((in[i] * 255u + 32767u) / 65535u);
}

/* The copy in the scratch cache: finished (kept if whole) or thrown away. */
static void fits_tee_end (thumbgen *t, int read_all)
{
  int whole;
  if (!t->tee)
    return;
  whole = read_all && fits_reader_tee_finish (t->fits);
  /* As long as the file (its padding, and anything after the picture, is
     never read: zeros). */
  if (whole && t->tee_size > 0)
    {
      long end = fseek (t->tee, 0, SEEK_END) == 0 ? ftell (t->tee) : -1;
      if (end < 0 || (end < t->tee_size && (fseek (t->tee, (long) t->tee_size - 1, SEEK_SET) != 0 || fputc (0, t->tee) == EOF)))
        whole = 0;
    }
  if (fclose (t->tee) != 0)
    whole = 0;
  t->tee = NULL;
  /* Into the cache (or removed) by thumbgen_free: that's on the main
     thread, and the cache is the main thread's (a thumbgen may be read on
     a worker thread, MT). */
  t->tee_ended = 1;
  t->tee_whole = whole;
}

/* Decoding JPEGs at any eighth of their size (not only 1/2, 1/4, 1/8). */
static int eighths = -1;

void thumbgen_eighths (int on)
{
  __atomic_store_n (&eighths, on < 0 ? -1 : on != 0, __ATOMIC_RELEASE);
}

int thumbgen_eighths_on (void)
{
  int e = __atomic_load_n (&eighths, __ATOMIC_ACQUIRE);   /* (worker threads too, MT) */
  if (e < 0)
    {
#ifdef __riscos
      const char *v = getenv ("Lumen$JPEGEighths");
#else
      const char *v = getenv ("LUMEN_JPEG_EIGHTHS");
#endif
      e = v && *v == '1';
      __atomic_store_n (&eighths, e, __ATOMIC_RELEASE);
    }
  return e;
}

/* The scale (m/8) to decode a JPEG whose longer side is longer at, so
   that it is still at least max_side: the smallest that is. */
int thumbgen_jpeg_eighths (int longer, int max_side)
{
  int m;
  for (m = 1; m < 8; m++)
    if ((thumbgen_eighths_on () || (m & (m - 1)) == 0)
        && ((long long) longer * m + 7) / 8 >= max_side)
      return m;
  return 8;
}

static void seterr (thumbgen *t, const char *m)
{
  snprintf (t->err, sizeof t->err, "%s", m);
}

static int start_jpeg (thumbgen *t)
{
  int m;
  t->jd.err = jpeg_std_error (&t->je.pub);
  t->je.pub.error_exit = jerr_exit;
  t->je.pub.emit_message = jerr_silent;
  if (setjmp (t->je.jb))
    {
      seterr (t, t->je.msg);
      return -1;
    }
  jpeg_create_decompress (&t->jd);
  t->jd_live = 1;
  if (t->mem)
    jpeg_mem_src (&t->jd, t->mem, (unsigned long) t->mem_len);
  else
    jpeg_stdio_src (&t->jd, t->f);
  /* Keep the ICC profile (APP2) and EXIF (APP1): the colour space. */
  jpeg_save_markers (&t->jd, JPEG_APP0 + 2, 0xFFFF);
  jpeg_save_markers (&t->jd, JPEG_APP0 + 1, 0xFFFF);
  jpeg_read_header (&t->jd, TRUE);
  {
    JOCTET *icc = NULL;
    unsigned int icc_len = 0;
    jpeg_saved_marker_ptr m;
    t->cs = CS_SRGB;
    if (jpeg_read_icc_profile (&t->jd, &icc, &icc_len) && icc)
      {
        t->cs = colour_from_icc (icc, icc_len, NULL, 0);
        free (icc);
      }
    else
      for (m = t->jd.marker_list; m; m = m->next)
        if (m->marker == JPEG_APP0 + 1 && m->data_length > 6 && memcmp (m->data, "Exif\0\0", 6) == 0)
          t->cs = colour_from_exif (m->data + 6, m->data_length - 6);
  }
  /* The largest DCT reduction that still leaves the longer side >= max_side. */
  m = thumbgen_jpeg_eighths (t->jd.image_width > t->jd.image_height ? (int) t->jd.image_width
                             : (int) t->jd.image_height, t->max_side);
  t->jd.scale_num = (unsigned) m;
  t->jd.scale_denom = 8;
  t->jd.dct_method = JDCT_IFAST;
  t->jd.do_fancy_upsampling = FALSE;
  if (t->jd.jpeg_color_space == JCS_CMYK || t->jd.jpeg_color_space == JCS_YCCK)
    {
      t->jd.out_color_space = JCS_CMYK;
      t->cmyk = 1;
    }
  else
    t->jd.out_color_space = JCS_RGB;
  jpeg_start_decompress (&t->jd);
  t->row = malloc ((size_t) t->jd.output_width * (t->cmyk ? 4 : 3));
  if (!t->row || scaler_init (&t->sc, (int) t->jd.output_width, (int) t->jd.output_height, t->max_side))
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  return 0;
}

static int step_jpeg (thumbgen *t, int rows_in)
{
  volatile int rows = rows_in;
  if (setjmp (t->je.jb))
    {
      seterr (t, t->je.msg);
      return -1;
    }
  while (rows-- > 0 && t->jd.output_scanline < t->jd.output_height)
    {
      JSAMPROW r = t->row;
      jpeg_read_scanlines (&t->jd, &r, 1);
      if (t->cmyk)
        {
          /* Adobe CMYK JPEGs are stored inverted: R = C * K / 255. */
          unsigned x, w = t->jd.output_width;
          for (x = 0; x < w; x++)
            {
              unsigned c = t->row[4 * x], m = t->row[4 * x + 1], ye = t->row[4 * x + 2], k = t->row[4 * x + 3];
              t->row[3 * x] = (unsigned char) (c * k / 255);
              t->row[3 * x + 1] = (unsigned char) (m * k / 255);
              t->row[3 * x + 2] = (unsigned char) (ye * k / 255);
            }
        }
      else
        colour_row_to_srgb (t->cs, t->row, (int) t->jd.output_width);
      scaler_row (&t->sc, t->y++, t->row);
    }
  if (t->jd.output_scanline < t->jd.output_height)
    return 0;
  jpeg_finish_decompress (&t->jd);
  return 1;
}

static void png_err (png_structp p, png_const_charp msg)
{
  thumbgen *t = png_get_error_ptr (p);
  seterr (t, msg);
  png_longjmp (p, 1);
}

static void png_warn (png_structp p, png_const_charp msg)
{
  (void) p; (void) msg;
}

/* --- TIFF (libtiff) */

/* libtiff's messages, for each file on its own (thumbgens run on worker
   threads at the same time, MT): the last error is kept in its thumbgen;
   warnings aren't wanted. Returning 1 keeps libtiff's own handlers out. */
static int tiff_error (TIFF *tif, void *user, const char *module, const char *fmt, va_list ap)
{
  thumbgen *t = user;
  (void) tif; (void) module;
  vsnprintf (t->tiff_msg, sizeof t->tiff_msg, fmt, ap);
  return 1;
}

static int tiff_warning (TIFF *tif, void *user, const char *module, const char *fmt, va_list ap)
{
  (void) tif; (void) user; (void) module; (void) fmt; (void) ap;
  return 1;
}

static void tiff_seterr (thumbgen *t, const char *what)
{
  if (t->tiff_msg[0])
    snprintf (t->err, sizeof t->err, "%s: %s", what, t->tiff_msg);
  else
    seterr (t, what);
}

/* RGBA to RGB over the dark grey Lumen's browser draws behind thumbnails. */
static void flatten (unsigned char *row, int w);

static int start_tiff (thumbgen *t, const char *src)
{
  uint32_t w = 0, h = 0, rps = 0;
  uint16_t bps = 1, spp = 1, photo = 0, planar = 1, sfmt = 1, comp = 1, nextra = 0, *extra = NULL;
  uint32_t icc_len = 0;
  void *icc = NULL;
  char emsg[1024];
  TIFFOpenOptions *opts;
  if (t->f)
    {
      fclose (t->f);
      t->f = NULL;
    }
  t->tiff_msg[0] = '\0';
  opts = TIFFOpenOptionsAlloc ();
  if (opts)
    {
      TIFFOpenOptionsSetErrorHandlerExtR (opts, tiff_error, t);
      TIFFOpenOptionsSetWarningHandlerExtR (opts, tiff_warning, t);
    }
  t->tif = TIFFOpenExt (src, "rm", opts);   /* m: read, not mapped into memory */
  TIFFOpenOptionsFree (opts);
  if (!t->tif)
    {
      tiff_seterr (t, "Can't read this TIFF file");
      return -1;
    }
  TIFFGetField (t->tif, TIFFTAG_IMAGEWIDTH, &w);
  TIFFGetField (t->tif, TIFFTAG_IMAGELENGTH, &h);
  TIFFGetFieldDefaulted (t->tif, TIFFTAG_BITSPERSAMPLE, &bps);
  TIFFGetFieldDefaulted (t->tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
  TIFFGetFieldDefaulted (t->tif, TIFFTAG_PLANARCONFIG, &planar);
  TIFFGetFieldDefaulted (t->tif, TIFFTAG_SAMPLEFORMAT, &sfmt);
  TIFFGetFieldDefaulted (t->tif, TIFFTAG_COMPRESSION, &comp);
  if (!TIFFGetField (t->tif, TIFFTAG_PHOTOMETRIC, &photo))
    photo = spp >= 3 ? PHOTOMETRIC_RGB : PHOTOMETRIC_MINISBLACK;
  if (w == 0 || h == 0 || w > 65535 || h > 65535)
    {
      seterr (t, "This TIFF's size can't be read");
      return -1;
    }
  if (sfmt == SAMPLEFORMAT_IEEEFP || sfmt == SAMPLEFORMAT_COMPLEXIEEEFP || sfmt == SAMPLEFORMAT_COMPLEXINT)
    {
      seterr (t, "Lumen can't read floating-point TIFFs");
      return -1;
    }
  t->cs = CS_SRGB;
  if (TIFFGetField (t->tif, TIFFTAG_ICCPROFILE, &icc_len, &icc) && icc && icc_len)
    t->cs = colour_from_icc (icc, icc_len, NULL, 0);
  if (comp == COMPRESSION_JPEG && photo == PHOTOMETRIC_YCBCR)
    {
      TIFFSetField (t->tif, TIFFTAG_JPEGCOLORMODE, JPEGCOLORMODE_RGB);
      photo = PHOTOMETRIC_RGB;
    }
  TIFFGetFieldDefaulted (t->tif, TIFFTAG_EXTRASAMPLES, &nextra, &extra);
  t->tif_bits = bps;
  t->tif_spp = spp;
  t->tif_photo = photo;
  t->tif_simple = !TIFFIsTiled (t->tif) && planar == PLANARCONFIG_CONTIG && (bps == 8 || bps == 16)
                  && sfmt != SAMPLEFORMAT_INT
                  && ((photo == PHOTOMETRIC_RGB && spp >= 3) || photo == PHOTOMETRIC_MINISBLACK
                      || photo == PHOTOMETRIC_MINISWHITE
                      || (photo == PHOTOMETRIC_PALETTE && bps == 8 && spp == 1));
  if (t->tif_simple)
    {
      int colours = photo == PHOTOMETRIC_RGB ? 3 : 1;
      if (spp > colours && nextra > 0 && extra)
        {
          t->tif_alpha = extra[0] == EXTRASAMPLE_ASSOCALPHA || extra[0] == EXTRASAMPLE_UNASSALPHA;
          t->tif_assoc = extra[0] == EXTRASAMPLE_ASSOCALPHA;
        }
      if (photo == PHOTOMETRIC_PALETTE
          && !TIFFGetField (t->tif, TIFFTAG_COLORMAP, &t->tif_map[0], &t->tif_map[1], &t->tif_map[2]))
        {
          seterr (t, "This TIFF's palette is missing");
          return -1;
        }
      t->tif_line = malloc ((size_t) TIFFScanlineSize (t->tif) + 16);
      if (!t->tif_line)
        {
          seterr (t, "Not enough memory for the TIFF reader");
          return -1;
        }
    }
  else
    {
      if (!TIFFRGBAImageOK (t->tif, emsg) || !TIFFRGBAImageBegin (&t->rgba, t->tif, 0, emsg))
        {
          snprintf (t->err, sizeof t->err, "Lumen can't read this kind of TIFF: %s", emsg);
          return -1;
        }
      t->rgba_live = 1;
      /* Rows top first, as stored: Lumen turns it by its orientation. */
      t->rgba.req_orientation = ORIENTATION_TOPLEFT;
      t->rgba.orientation = ORIENTATION_TOPLEFT;
      if (TIFFIsTiled (t->tif))
        TIFFGetField (t->tif, TIFFTAG_TILELENGTH, &rps);
      else
        TIFFGetFieldDefaulted (t->tif, TIFFTAG_ROWSPERSTRIP, &rps);
      if (rps < 1)
        rps = 1;
      if (rps > h)
        rps = h;
      if (rps < 16 && h >= 16)
        rps = 16;
      if ((uint64_t) rps * w * 4 > 128ull * 1024 * 1024)
        {
          seterr (t, "This TIFF's strips are too big for the memory there is");
          return -1;
        }
      t->band_rows = (int) rps;
      t->raster = _TIFFmalloc ((tmsize_t) rps * w * 4);
      if (!t->raster)
        {
          seterr (t, "Not enough memory for the TIFF reader");
          return -1;
        }
    }
  t->row = malloc ((size_t) w * 4);
  if (!t->row || scaler_init (&t->sc, (int) w, (int) h, t->max_side)
      || (t->want_deep && t->tif_simple && bps == 16 && photo != PHOTOMETRIC_PALETTE && go_deep (t)))
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  return 0;
}

/* A 16-bit line (RGB or grey, perhaps with alpha) to RGB at 16 bits in t->drow. */
static void tiff_line_to_rgb16 (thumbgen *t)
{
  int x, w = t->sc.sw, spp = t->tif_spp, k;
  int colours = t->tif_photo == PHOTOMETRIC_RGB ? 3 : 1;
  const uint16_t *b16 = (const uint16_t *) (const void *) t->tif_line;
  uint16_t *o = t->drow;
  for (x = 0; x < w; x++)
    {
      uint32_t v[4], a = 65535;
      for (k = 0; k < colours + t->tif_alpha && k < 4; k++)
        v[k] = b16[(size_t) x * spp + k];
      if (t->tif_alpha)
        a = v[colours];
      if (colours == 1)
        {
          if (t->tif_photo == PHOTOMETRIC_MINISWHITE)
            v[0] = 65535 - v[0];
          v[1] = v[2] = v[0];
        }
      if (t->tif_assoc && a > 0 && a < 65535)
        for (k = 0; k < 3; k++)
          {
            uint32_t c = (uint32_t) (((uint64_t) v[k] * 65535 + a / 2) / a);
            v[k] = c > 65535 ? 65535 : c;
          }
      o[4 * x] = (uint16_t) v[0];
      o[4 * x + 1] = (uint16_t) v[1];
      o[4 * x + 2] = (uint16_t) v[2];
      o[4 * x + 3] = (uint16_t) a;
    }
  flatten16 (o, w);
}

/* Opaque RGB or grey, 8 or 16 bits: straight to RGB, with NEON where the
   processor has it (16-bit samples narrowed, grey spread to three). The
   pixels done; the plain loop does the rest, giving the same bytes. */
#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
static int tiff_rgb_neon (const unsigned char *in, int bits, int grey, int invert, unsigned char *out, int w)
{
  int x = 0;
  const uint16_t *p16 = (const uint16_t *) (const void *) in;
  if (grey && bits == 16)
    for (; x + 8 <= w; x += 8)
      {
        uint8x8_t g = vshrn_n_u16 (vld1q_u16 (p16 + x), 8);
        uint8x8x3_t o;
        if (invert)
          g = vmvn_u8 (g);
        o.val[0] = o.val[1] = o.val[2] = g;
        vst3_u8 (out + 3 * x, o);
      }
  else if (grey)
    for (; x + 16 <= w; x += 16)
      {
        uint8x16_t g = vld1q_u8 (in + x);
        uint8x16x3_t o;
        if (invert)
          g = vmvnq_u8 (g);
        o.val[0] = o.val[1] = o.val[2] = g;
        vst3q_u8 (out + 3 * x, o);
      }
  else if (bits == 16)
    for (; x + 8 <= w; x += 8)
      {
        uint16x8x3_t v = vld3q_u16 (p16 + 3 * x);
        uint8x8x3_t o;
        o.val[0] = vshrn_n_u16 (v.val[0], 8);
        o.val[1] = vshrn_n_u16 (v.val[1], 8);
        o.val[2] = vshrn_n_u16 (v.val[2], 8);
        vst3_u8 (out + 3 * x, o);
      }
  return x;
}
#pragma GCC pop_options
#endif

/* Opaque RGB (3 samples) or grey (1): to RGB in t->row. 1 if it was one
   of those; 0 to go the general way. */
static int tiff_line_to_rgb (thumbgen *t)
{
  int x = 0, w = t->sc.sw, grey = t->tif_photo != PHOTOMETRIC_RGB;
  int invert = t->tif_photo == PHOTOMETRIC_MINISWHITE;
  const unsigned char *b8 = t->tif_line;
  const uint16_t *b16 = (const uint16_t *) (const void *) t->tif_line;
  unsigned char *o = t->row;
  if (t->tif_alpha || t->tif_photo == PHOTOMETRIC_PALETTE || t->tif_spp != (grey ? 1 : 3))
    return 0;
  if (!grey && t->tif_bits == 8)
    {
      memcpy (o, b8, (size_t) w * 3);
      return 1;
    }
#if defined(__arm__)
  if (simd_neon ())
    x = tiff_rgb_neon (t->tif_line, t->tif_bits, grey, invert, o, w);
#endif
  for (; x < w; x++)
    if (grey)
      {
        unsigned v = t->tif_bits == 16 ? (unsigned) (b16[x] >> 8) : b8[x];
        if (invert)
          v = 255 - v;
        o[3 * x] = o[3 * x + 1] = o[3 * x + 2] = (unsigned char) v;
      }
    else
      {
        o[3 * x] = (unsigned char) (b16[3 * x] >> 8);
        o[3 * x + 1] = (unsigned char) (b16[3 * x + 1] >> 8);
        o[3 * x + 2] = (unsigned char) (b16[3 * x + 2] >> 8);
      }
  return 1;
}

/* One row from libtiff's scanline to RGBA in t->row (alpha, palettes,
   extra samples). */
static void tiff_line_to_rgba (thumbgen *t)
{
  int x, w = t->sc.sw, spp = t->tif_spp;
  int colours = t->tif_photo == PHOTOMETRIC_RGB ? 3 : 1;
  const unsigned char *b8 = t->tif_line;
  const uint16_t *b16 = (const uint16_t *) (const void *) t->tif_line;
  unsigned char *o = t->row;
  for (x = 0; x < w; x++)
    {
      unsigned v[4], a = 255;
      int k;
      for (k = 0; k < colours + t->tif_alpha && k < 4; k++)
        v[k] = t->tif_bits == 16 ? (unsigned) (b16[(size_t) x * spp + k] >> 8) : b8[(size_t) x * spp + k];
      if (t->tif_alpha)
        a = v[colours];
      if (t->tif_photo == PHOTOMETRIC_PALETTE)
        {
          unsigned i = v[0];
          v[0] = t->tif_map[0][i] >> 8;
          v[1] = t->tif_map[1][i] >> 8;
          v[2] = t->tif_map[2][i] >> 8;
        }
      else if (colours == 1)
        {
          if (t->tif_photo == PHOTOMETRIC_MINISWHITE)
            v[0] = 255 - v[0];
          v[1] = v[2] = v[0];
        }
      if (t->tif_assoc && a > 0 && a < 255)
        for (k = 0; k < 3; k++)
          {
            unsigned c = (v[k] * 255 + a / 2) / a;
            v[k] = c > 255 ? 255 : c;
          }
      o[4 * x] = (unsigned char) v[0];
      o[4 * x + 1] = (unsigned char) v[1];
      o[4 * x + 2] = (unsigned char) v[2];
      o[4 * x + 3] = (unsigned char) a;
    }
}

static int step_tiff (thumbgen *t, int rows)
{
  int w = t->sc.sw;
  while (rows-- > 0 && t->y < t->sc.sh)
    {
      if (t->tif_simple)
        {
          if (TIFFReadScanline (t->tif, t->tif_line, (uint32_t) t->y, 0) < 0)
            {
              tiff_seterr (t, "This TIFF file is damaged");
              return -1;
            }
          if (t->deep)
            {
              tiff_line_to_rgb16 (t);
              colour_row16_to_srgb (t->cs, t->drow, w);
              scaler_row16 (&t->sc, t->y++, t->drow);
              continue;
            }
          if (!tiff_line_to_rgb (t))
            {
              tiff_line_to_rgba (t);
              flatten (t->row, w);
            }
        }
      else
        {
          int x;
          const uint32_t *p;
          if (t->y >= t->band_y + t->band_n)
            {
              t->band_y = t->y;
              t->band_n = t->sc.sh - t->y < t->band_rows ? t->sc.sh - t->y : t->band_rows;
              t->rgba.row_offset = t->y;
              t->rgba.col_offset = 0;
              if (!TIFFRGBAImageGet (&t->rgba, t->raster, (uint32_t) w, (uint32_t) t->band_n))
                {
                  tiff_seterr (t, "This TIFF file is damaged");
                  return -1;
                }
            }
          p = t->raster + (size_t) (t->y - t->band_y) * (size_t) w;
          for (x = 0; x < w; x++)
            {
              t->row[4 * x] = (unsigned char) TIFFGetR (p[x]);
              t->row[4 * x + 1] = (unsigned char) TIFFGetG (p[x]);
              t->row[4 * x + 2] = (unsigned char) TIFFGetB (p[x]);
              t->row[4 * x + 3] = (unsigned char) TIFFGetA (p[x]);
            }
          flatten (t->row, w);
        }
      colour_row_to_srgb (t->cs, t->row, w);
      scaler_row (&t->sc, t->y++, t->row);
    }
  return t->y >= t->sc.sh;
}

/* --- PPM (P6, 8 bits): what the raw plug-in develops to */
#define IMG_PPM 4

/* The PPM's bytes: from the file, or from memory. */
static int ppm_getc (thumbgen *t)
{
  if (t->mem)
    return t->mem_pos < t->mem_len ? t->mem[t->mem_pos++] : EOF;
  return getc (t->f);
}

static int ppm_read (thumbgen *t, unsigned char *buf, size_t n)
{
  if (t->mem)
    {
      if (t->mem_len - t->mem_pos < n)
        return -1;
      memcpy (buf, t->mem + t->mem_pos, n);
      t->mem_pos += n;
      return 0;
    }
  return fread (buf, n, 1, t->f) == 1 ? 0 : -1;
}

static int ppm_number (thumbgen *t)
{
  int c, n = 0;
  do
    {
      c = ppm_getc (t);
      if (c == '#')
        while (c != '\n' && c != EOF)
          c = ppm_getc (t);
    }
  while (c == ' ' || c == '\n' || c == '\r' || c == '\t');
  if (c < '0' || c > '9')
    return -1;
  while (c >= '0' && c <= '9')
    {
      n = n * 10 + (c - '0');
      if (n > 1 << 20)
        return -1;
      c = ppm_getc (t);
    }
  return n;                            /* the one whitespace after it is read too */
}

static int start_ppm (thumbgen *t)
{
  int w, h, maxval;
  if (ppm_getc (t) != 'P' || ppm_getc (t) != '6')
    {
      seterr (t, "Not a picture the raw plug-in made");
      return -1;
    }
  w = ppm_number (t);
  h = ppm_number (t);
  maxval = ppm_number (t);
  if (w <= 0 || h <= 0 || (maxval != 255 && maxval != 65535))
    {
      seterr (t, "Not a picture the raw plug-in made");
      return -1;
    }
  t->ppm16 = maxval == 65535;          /* 16 bits a sample, big-endian (LumenRaw 1.6) */
  t->row = malloc ((size_t) w * 3 * (t->ppm16 ? 2 : 1));
  if (!t->row || scaler_init (&t->sc, w, h, t->max_side)
      || (t->ppm16 && (t->want_deep ? go_deep (t) : !(t->drow = malloc ((size_t) w * 4 * sizeof *t->drow)))))
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  return 0;
}

/* A 16-bit PPM row (big-endian) at bytes into t->drow, then to the scaler
   at 16 bits, or narrowed to 8. */
static void ppm_row16 (thumbgen *t, const unsigned char *b)
{
  int i = 0, n = t->sc.sw * 3;
#if defined(__arm__)
  if (simd_neon ())
    i = ppm_swap_neon (b, t->drow, n);
#endif
  for (; i < n; i++)
    t->drow[i] = (uint16_t) (b[2 * i] << 8 | b[2 * i + 1]);
  if (t->deep)
    scaler_row16 (&t->sc, t->y++, t->drow);
  else
    {
      img_16_to_8 (t->drow, t->row, (size_t) t->sc.sw);
      scaler_row (&t->sc, t->y++, t->row);
    }
}

static int step_ppm (thumbgen *t, int rows)
{
  while (rows-- > 0 && t->y < t->sc.sh)
    {
      if (t->ppm16)
        {
          size_t n = (size_t) t->sc.sw * 6;
          if (t->mem && t->mem_len - t->mem_pos >= n)
            {
              ppm_row16 (t, t->mem + t->mem_pos);
              t->mem_pos += n;
              continue;
            }
          /* (t->row is big enough for a 16-bit row's bytes) */
          if (ppm_read (t, t->row, n))
            {
              seterr (t, "The raw plug-in's picture is cut short");
              return -1;
            }
          ppm_row16 (t, t->row);       /* (all read into drow before t->row is written) */
          continue;
        }
      if (t->mem && t->mem_len - t->mem_pos >= (size_t) t->sc.sw * 3)
        {
          /* straight from the plug-in's memory, no copy */
          scaler_row (&t->sc, t->y++, t->mem + t->mem_pos);
          t->mem_pos += (size_t) t->sc.sw * 3;
          continue;
        }
      if (ppm_read (t, t->row, (size_t) t->sc.sw * 3))
        {
          seterr (t, "The raw plug-in's picture is cut short");
          return -1;
        }
      scaler_row (&t->sc, t->y++, t->row);
    }
  return t->y >= t->sc.sh;
}

/* The raw job finished: its picture is read like any other file. */
static int start_raw_picture (thumbgen *t)
{
  unsigned char head[4];
  rawjob_details (t->rj, &t->raw_info);
  t->orientation = t->raw_info.orientation;   /* the plug-in's, as the catalogue will have it */
  if ((t->mem = rawjob_memory (t->rj, &t->mem_len)) != NULL)
    {
      /* handed over in memory: always a PPM */
      t->mem_pos = 0;
      t->format = IMG_PPM;
      return start_ppm (t);
    }
  t->f = fopen (rawjob_image (t->rj), "rb");
  if (t->f)
    setvbuf (t->f, NULL, _IOFBF, 64 * 1024);
  if (!t->f)
    {
      seterr (t, "Can't open the raw plug-in's picture");
      return -1;
    }
  if (fread (head, 1, sizeof head, t->f) != sizeof head)
    head[0] = 0;
  rewind (t->f);
  if (head[0] == 'P' && head[1] == '6')
    {
      t->format = IMG_PPM;
      return start_ppm (t);
    }
  t->format = img_probe (head, sizeof head);
  if (t->format != IMG_JPEG)
    {
      seterr (t, "The raw plug-in's picture isn't one Lumen reads");
      return -1;
    }
  return start_jpeg (t);
}

int thumbgen_raw_developed (const thumbgen *t) { return t->is_raw && t->raw_developed; }

int thumbgen_raw_details (const thumbgen *t, img_info *info)
{
  if (!t->is_raw || !t->raw_info.width)
    return 0;
  *info = t->raw_info;
  return 1;
}

/* PNG from memory (THUMBGEN_PRELOAD). */
static void png_mem_read (png_structp p, png_bytep out, size_t n)
{
  thumbgen *t = png_get_io_ptr (p);
  if (n > t->mem_len - t->mem_pos)
    png_error (p, "The file ends early");
  memcpy (out, t->mem + t->mem_pos, n);
  t->mem_pos += n;
}

static int start_png (thumbgen *t)
{
  png_uint_32 w, h;
  int depth, ctype, ilace;
  t->png = png_create_read_struct (PNG_LIBPNG_VER_STRING, t, png_err, png_warn);
  if (!t->png || !(t->pinfo = png_create_info_struct (t->png)))
    {
      seterr (t, "Not enough memory for the PNG reader");
      return -1;
    }
  if (setjmp (png_jmpbuf (t->png)))
    return -1;
  if (t->mem)
    png_set_read_fn (t->png, t, png_mem_read);
  else
    png_init_io (t->png, t->f);
  png_read_info (t->png, t->pinfo);
  png_get_IHDR (t->png, t->pinfo, &w, &h, &depth, &ctype, &ilace, NULL, NULL);
  t->cs = CS_SRGB;
#ifdef PNG_iCCP_SUPPORTED
  {
    png_charp name;
    int comp;
    png_bytep prof;
    png_uint_32 plen;
    if (png_get_iCCP (t->png, t->pinfo, &name, &comp, &prof, &plen) == PNG_INFO_iCCP)
      t->cs = colour_from_icc (prof, plen, NULL, 0);
  }
#endif
  png_set_expand (t->png);
  if (t->want_deep && depth == 16)
    {
      static const int one = 1;
      t->deep = 1;                     /* (go_deep below, once the scaler is made) */
      if (*(const char *) &one)
        png_set_swap (t->png);         /* PNG is big-endian */
    }
  else
    png_set_strip_16 (t->png);
  png_set_gray_to_rgb (t->png);
  if (!(ctype & PNG_COLOR_MASK_ALPHA) && !png_get_valid (t->png, t->pinfo, PNG_INFO_tRNS))
    png_set_filler (t->png, t->deep ? 0xFFFF : 0xFF, PNG_FILLER_AFTER);
  t->interlaced = ilace != PNG_INTERLACE_NONE;
  if (t->interlaced)
    png_set_interlace_handling (t->png);
  png_read_update_info (t->png, t->pinfo);
  t->row = malloc ((size_t) w * 4);
  if (!t->row || scaler_init (&t->sc, (int) w, (int) h, t->max_side) || (t->deep && go_deep (t)))
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  return 0;
}

/* RGBA to RGB over the dark grey Lumen's browser draws behind thumbnails. */
static void flatten (unsigned char *row, int w)
{
  int x;
  for (x = 0; x < w; x++)
    {
      unsigned a = row[4 * x + 3], bg = 0x3C;
      row[3 * x] = (unsigned char) ((row[4 * x] * a + bg * (255 - a) + 127) / 255);
      row[3 * x + 1] = (unsigned char) ((row[4 * x + 1] * a + bg * (255 - a) + 127) / 255);
      row[3 * x + 2] = (unsigned char) ((row[4 * x + 2] * a + bg * (255 - a) + 127) / 255);
    }
}

/* A FITS picture: its header, the stretch for the screen, then a row at
   a time (a colour mosaic read 2 x 2 to a pixel when it's shown at half
   size or less). */
static fits_look fits_lk = { 1, 0, 0, 0, 0, 0 };
#define FITS_LINEAR_MAX (4 * 1024 * 1024)   /* pixels: bigger at full size is stretched as read */

fits_look thumbgen_fits_look (const void *rv)
{
  const recipe *r = rv;
  fits_look k = fits_look_default ();
  if (r)
    {
      k.amount = r->v[P_FITS_AMOUNT] / 100.0;
      k.black = r->v[P_FITS_BLACK] / 100.0;
      k.protect = r->v[P_FITS_PROTECT] / 100.0;
      k.linked = r->v[P_FITS_LINKED] >= 0.5f;
      k.core = r->v[P_FITS_CORE] / 100.0;
      k.gradient = r->v[P_FITS_GRADIENT] >= 0.5f;
    }
  return k;
}

void thumbgen_set_fits_look (const fits_look *lk)
{
  fits_lk = lk ? *lk : fits_look_default ();
}

static int start_fits (thumbgen *t, const char *src)
{
  fits_hdr h;
  int w, hh, longer, ok;
  char cached[1100];
  const char *from = src;
  /* The reader reads big blocks of rows itself (fits.c), often from the
     end back (FITS puts the bottom first): unbuffered, a block is one read.
     A copy kept in the scratch cache is read instead of the file. */
  if (rawjob_cache_fits_find (src, cached, sizeof cached))
    from = cached;
  fclose (t->f);
  t->f = fopen (from, "rb");
  if (!t->f)
    {
      snprintf (t->err, sizeof t->err, "Can't open %s", src);
      return -1;
    }
  setvbuf (t->f, NULL, _IONBF, 0);
  if (fits_read_header (t->f, &h, t->err, sizeof t->err))
    return -1;
  longer = h.w > h.h ? h.w : h.h;
  t->fits = fits_reader_open (t->f, &h, t->max_side > 0 && t->max_side <= longer / 2, t->err, sizeof t->err);
  if (!t->fits)
    return -1;
  if (from == src && (t->tee = rawjob_cache_fits_begin (src, t->tee_tmp, sizeof t->tee_tmp)) != NULL)
    {
      /* Not kept yet: copied into the cache as it's read. The header (and
         anything else before the picture) first. */
      unsigned char buf[16384];
      long done = 0;
      fsys_entry fe;
      snprintf (t->tee_src, sizeof t->tee_src, "%s", src);
      t->tee_size = fsys_stat (src, &fe) == 0 ? fe.size : -1;
      while (done < h.data)
        {
          size_t want = h.data - done < (long) sizeof buf ? (size_t) (h.data - done) : sizeof buf;
          if (fseek (t->f, done, SEEK_SET) != 0 || fread (buf, 1, want, t->f) != want || fwrite (buf, 1, want, t->tee) != want)
            break;
          done += (long) want;
        }
      if (done < h.data || t->tee_size < h.data || fits_reader_tee (t->fits, t->tee))
        fits_tee_end (t, 0);
    }
  fits_reader_set_gradient (t->fits, fits_lk.gradient);
  fits_reader_stats (t->fits, &t->fstats);
  t->flook = fits_lk;
  fits_reader_size (t->fits, &w, &hh);
  if (scaler_init (&t->sc, w, hh, t->max_side))
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  if (t->want_deep && (h.bitpix == 8 || h.bitpix == 16))
    {
      /* Integers of 16 bits or fewer: their values are exact at 16 bits,
         and quicker so. A big picture at its full size is stretched as
         it's read (through a table); otherwise made smaller as linear
         16-bit values and stretched when done. */
      t->row16 = malloc ((size_t) w * 3 * sizeof *t->row16);
      if (t->sc.tw == w && t->sc.th == hh && (long long) w * hh > FITS_LINEAR_MAX && fits_lk.core <= 0)
        {
          t->flut = malloc (sizeof *t->flut * 3);
          ok = t->row16 && t->flut && go_deep (t) == 0;
          if (ok)
            fits_stretch_lut16 (&t->fstats, &fits_lk, t->flut);
        }
      else
        ok = t->row16 && scaler_use16 (&t->sc) == 0;
      t->deep = 1;
    }
  else if (t->want_deep)
    {
      /* Floating point and 32-bit integers, at full precision: each row read as floats. A big picture at its
         full size is stretched as it's read (to 16 bits); otherwise it's
         made smaller as floats and stretched when done, the floats kept
         (thumbgen_take_fits) to stretch again. */
      t->rowfl = malloc ((size_t) w * 3 * sizeof *t->rowfl);
      fits_stretch_make (&t->fstats, &fits_lk, &t->fst);
      t->fbig = t->sc.tw == w && t->sc.th == hh && (long long) w * hh > FITS_LINEAR_MAX && fits_lk.core <= 0;
      ok = t->rowfl && (t->fbig ? go_deep (t) == 0 : scaler_usef (&t->sc) == 0);
      t->deep = 1;
    }
  else if (t->sc.tw == w && t->sc.th == hh && (long long) w * hh > FITS_LINEAR_MAX && fits_lk.core <= 0)
    {
      /* A big picture at its full size (100%, export): stretched as it is
         read, without a second copy at 16 bits. */
      fits_reader_set_stretch (t->fits, &fits_lk);
      t->row = malloc ((size_t) w * 4);
      ok = t->row != NULL;
    }
  else
    {
      t->row16 = malloc ((size_t) w * 3 * sizeof *t->row16);
      ok = t->row16 && scaler_use16 (&t->sc) == 0;
      t->deep = t->want_deep;          /* stretched to 16 bits when it's done */
    }
  if (!ok)
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  return 0;
}

static int step_fits (thumbgen *t, int rows)
{
  while (rows-- > 0 && t->y < t->sc.sh)
    {
      if (t->rowfl)
        {
          if (fits_reader_row_linear (t->fits, t->y, t->rowfl))
            {
              seterr (t, "This FITS file can't be read (cut short?)");
              return -1;
            }
          if (t->fbig)
            {
              fits_stretch_rowf (&t->fst, t->rowfl, t->drow, (size_t) t->sc.sw);
              scaler_row16 (&t->sc, t->y++, t->drow);
            }
          else
            scaler_rowf (&t->sc, t->y++, t->rowfl);
          continue;
        }
      if (t->row16 ? fits_reader_row16 (t->fits, t->y, t->row16) : fits_reader_row (t->fits, t->y, t->row))
        {
          seterr (t, "This FITS file can't be read (cut short?)");
          return -1;
        }
      if (t->flut)
        {
          int i, n = t->sc.sw;
          for (i = 0; i < n; i++)
            {
              t->drow[3 * i] = t->flut[0][t->row16[3 * i]];
              t->drow[3 * i + 1] = t->flut[1][t->row16[3 * i + 1]];
              t->drow[3 * i + 2] = t->flut[2][t->row16[3 * i + 2]];
            }
          scaler_row16 (&t->sc, t->y++, t->drow);
        }
      else if (t->row16)
        scaler_row16 (&t->sc, t->y++, t->row16);
      else
        scaler_row (&t->sc, t->y++, t->row);
    }
  return t->y >= t->sc.sh;
}

/* The picture stretched: out16 (n pixels) through the stretch into rgb. */
static int fits_stretch_into (const fits_stats *st, const fits_look *lk, const uint16_t *px, int w, int h,
                              unsigned char *rgb)
{
  unsigned char (*lut)[65536];
  size_t i, n = (size_t) w * h;
  if (lk->core > 0)
    {
      /* Core: at 16 bits first, then its bright parts (fits_core16). */
      uint16_t (*l16)[65536] = malloc (sizeof *l16 * 3), *o = malloc (n * 3 * sizeof *o);
      if (!l16 || !o)
        {
          free (l16);
          free (o);
          return -1;
        }
      fits_stretch_lut16 (st, lk, l16);
      for (i = 0; i < n * 3; i++)
        o[i] = l16[i % 3][px[i]];
      free (l16);
      fits_core16 (st, lk, w, h, px, NULL, o);
      for (i = 0; i < n * 3; i++)
        rgb[i] = (unsigned char) ((o[i] * 255u + 32767) / 65535);
      free (o);
      return 0;
    }
  lut = malloc (3 * 65536);
  if (!lut)
    return -1;
  fits_stretch_lut (st, lk, lut);
  for (i = 0; i < n; i++, px += 3, rgb += 3)
    {
      rgb[0] = lut[0][px[0]];
      rgb[1] = lut[1][px[1]];
      rgb[2] = lut[2][px[2]];
    }
  free (lut);
  return 0;
}

/* The stretch, a band of rows at a time (mt_bands): each pixel on its
   own, so the same whoever does it. */
typedef struct
{
  const fits_stretch *st;
  const float *in;
  uint16_t *out;
  int w;
} stretch_job;

static void stretch_band (void *arg, int y0, int y1, int slot)
{
  stretch_job *j = arg;
  size_t o = (size_t) y0 * j->w * 3;
  (void) slot;
  fits_stretch_rowf (j->st, j->in + o, j->out + o, (size_t) (y1 - y0) * j->w);
}

int thumbgen_fits_render16 (const fits_linear *fl, const fits_look *lk, rgb16_image *img)
{
  fits_stretch st;
  size_t n = (size_t) fl->w * fl->h;
  if ((lk->gradient && fl->st.has_bg) != fl->bg_on)
    return -1;                         /* read again, with (or without) the gradient taken away */
  img->w = fl->w;
  img->h = fl->h;
  img->rgb = malloc (n * 3 * sizeof *img->rgb);
  if (!img->rgb)
    return -1;
  fits_stretch_make (&fl->st, lk, &st);
  {
    stretch_job j = { &st, fl->px, img->rgb, fl->w };
    mt_bands (stretch_band, &j, 0, fl->h, 8);   /* on every core (mt.h) */
  }
  fits_core16 (&fl->st, lk, fl->w, fl->h, NULL, fl->px, img->rgb);
  if (img_orient16 (img, fl->orientation))
    {
      free (img->rgb);
      img->rgb = NULL;
      return -1;
    }
  return 0;
}

int thumbgen_take_fits (thumbgen *t, fits_linear *fl)
{
  if (!t || t->done != 1 || t->format != IMG_FITS || (!t->sc.out16 && !t->sc.outf))
    return -1;
  fl->w = t->sc.tw;
  fl->h = t->sc.th;
  fl->orientation = t->orientation;
  fl->st = t->fstats;
  fl->bg_on = t->flook.gradient && t->fstats.has_bg;
  if (t->sc.outf)
    {
      fl->px = t->sc.outf;
      t->sc.outf = NULL;               /* the caller frees it now */
    }
  else
    {
      size_t i, n = (size_t) fl->w * fl->h * 3;
      if (!(fl->px = malloc (n * sizeof *fl->px)))
        return -1;
      for (i = 0; i < n; i++)
        fl->px[i] = t->sc.out16[i] * (1.0f / 65535);
    }
  return 0;
}

int thumbgen_fits_render (const fits_linear *fl, const fits_look *lk, rgb_image *img)
{
  rgb16_image i16;
  size_t n = (size_t) fl->w * fl->h;
  if (thumbgen_fits_render16 (fl, lk, &i16))
    return -1;
  img->w = i16.w;
  img->h = i16.h;
  img->rgb = malloc (n * 3);
  if (!img->rgb)
    {
      free (i16.rgb);
      return -1;
    }
  img_16_to_8 (i16.rgb, img->rgb, n);
  free (i16.rgb);
  return 0;
}

void fits_linear_free (fits_linear *fl)
{
  free (fl->px);
  fl->px = NULL;
}

static int start_sprite (thumbgen *t)
{
  sprite_info si;
  if (sprite_load (t->f, &t->spr, &si, t->err, sizeof t->err))
    return -1;
  if (scaler_init (&t->sc, t->spr.w, t->spr.h, t->max_side))
    {
      seterr (t, "Not enough memory for the thumbnail");
      return -1;
    }
  return 0;
}

static int step_sprite (thumbgen *t, int rows)
{
  while (rows-- > 0 && t->y < t->sc.sh)
    {
      scaler_row (&t->sc, t->y, t->spr.rgb + (size_t) t->y * t->spr.w * 3);
      t->y++;
    }
  if (t->y >= t->sc.sh)
    {
      free (t->spr.rgb);
      t->spr.rgb = NULL;
    }
  return t->y >= t->sc.sh;
}

static int step_png (thumbgen *t, int rows_in)
{
  volatile int rows = rows_in;
  if (setjmp (png_jmpbuf (t->png)))
    return -1;
  if (t->interlaced)
    {
      /* Interlaced: read it whole in one step (rare for photos). */
      size_t stride = (size_t) t->sc.sw * 4 * (t->deep ? 2 : 1);
      unsigned char *all = malloc (stride * t->sc.sh);
      png_bytep *ptrs = malloc (sizeof *ptrs * t->sc.sh);
      int y;
      if (!all || !ptrs)
        {
          free (all); free (ptrs);
          seterr (t, "Not enough memory for an interlaced PNG");
          return -1;
        }
      for (y = 0; y < t->sc.sh; y++)
        ptrs[y] = all + stride * y;
      png_read_image (t->png, ptrs);
      for (y = 0; y < t->sc.sh; y++)
        if (t->deep)
          {
            uint16_t *r16 = (uint16_t *) (void *) ptrs[y];
            flatten16 (r16, t->sc.sw);
            colour_row16_to_srgb (t->cs, r16, t->sc.sw);
            scaler_row16 (&t->sc, y, r16);
          }
        else
          {
            flatten (ptrs[y], t->sc.sw);
            colour_row_to_srgb (t->cs, ptrs[y], t->sc.sw);
            scaler_row (&t->sc, y, ptrs[y]);
          }
      free (all);
      free (ptrs);
      t->y = t->sc.sh;
    }
  else
    while (rows-- > 0 && t->y < t->sc.sh)
      {
        if (t->deep)
          {
            png_read_row (t->png, (png_bytep) t->drow, NULL);
            flatten16 (t->drow, t->sc.sw);
            colour_row16_to_srgb (t->cs, t->drow, t->sc.sw);
            scaler_row16 (&t->sc, t->y++, t->drow);
            continue;
          }
        png_read_row (t->png, t->row, NULL);
        flatten (t->row, t->sc.sw);
        colour_row_to_srgb (t->cs, t->row, t->sc.sw);
        scaler_row (&t->sc, t->y++, t->row);
      }
  return t->y >= t->sc.sh;
}

thumbgen *thumbgen_start (const char *src, const char *dst, int max_side,
                          int orientation, char *err, size_t errlen)
{
  return thumbgen_start_ex (src, dst, max_side, orientation, 0, err, errlen);
}

thumbgen *thumbgen_start_ex (const char *src, const char *dst, int max_side, int orientation, int flags,
                             char *err, size_t errlen)
{
  unsigned char head[64];              /* enough for every fingerprint (a sprite file's is 56 bytes) */
  size_t got;
  thumbgen *t = calloc (1, sizeof *t);
  if (!t)
    {
      snprintf (err, errlen, "Not enough memory");
      return NULL;
    }
  t->max_side = max_side;
  t->orientation = orientation;
  t->want_deep = (flags & THUMBGEN_DEEP) != 0;
  snprintf (t->dst, sizeof t->dst, "%s", dst ? dst : "");
  t->f = fopen (src, "rb");
  if (!t->f)
    {
      snprintf (err, errlen, "Can't open %s", src);
      free (t);
      return NULL;
    }
  /* libjpeg asks for 4 KB at a time; a bigger buffer means far fewer
     calls to the filing system (with worker threads, one: mt.h). Read
     into memory first (THUMBGEN_PRELOAD): unbuffered, a slice a step. */
  {
    fsys_entry fe;
    long long size = fsys_stat (src, &fe) == 0 ? fe.size : 0;
    if ((flags & THUMBGEN_PRELOAD) && size > 0 && size < (256LL << 20))
      {
        setvbuf (t->f, NULL, _IONBF, 0);
        t->mem_len = (size_t) size;
      }
    else
      mt_file_buffer (t->f, size, 0);
  }
  got = fread (head, 1, sizeof head, t->f);
  rewind (t->f);
  t->format = img_probe_named (head, got, src);
  if (t->format == IMG_UNKNOWN && rawjob_kind_for (IMG_UNKNOWN, src, head, got) > 0)
    t->format = IMG_PLUGIN;            /* a format plug-in claims it */
  if (t->format == IMG_TIFF && tiff_is_raw (t->f))
    t->format = IMG_RAW;               /* a camera raw file without a raw's name */
  rewind (t->f);
  if (img_is_plugin_format (t->format))
    {
      /* A plug-in does the work (LumenRaw, or a format plug-in): the
         file's own preview for thumbnails, the photo itself for anything
         bigger. */
      fclose (t->f);
      t->f = NULL;
      t->is_raw = 1;
      t->raw_developed = max_side > THUMBGEN_PREVIEW_SIDE;
      t->rj = rawjob_start_kind (rawjob_kind_for (t->format, src, head, got), src, t->raw_developed, max_side, err, errlen);
      if (t->rj)
        return t;
      free (t);
      return NULL;
    }
  if (t->mem_len && (t->format == IMG_JPEG || t->format == IMG_PNG) && (t->mem_own = malloc (t->mem_len)))
    {
      t->mem = t->mem_own;
      t->loading = 1;                  /* read by thumbgen_step, then started */
      return t;
    }
  t->mem_len = 0;
  if (t->format == IMG_UNKNOWN)
    seterr (t, "Not a JPEG, PNG, TIFF, FITS or Sprite file");
  else if ((t->format == IMG_JPEG ? start_jpeg (t) : t->format == IMG_TIFF ? start_tiff (t, src)
            : t->format == IMG_FITS ? start_fits (t, src) : t->format == IMG_SPRITE ? start_sprite (t)
            : start_png (t)) == 0)
    return t;
  snprintf (err, errlen, "%s", t->err);
  thumbgen_free (t);
  return NULL;
}

/* Finished at 16 bits: stretched (a FITS picture kept linear, so it can
   be stretched again: thumbgen_take_fits), turned, and the thumbnail
   written if one was wanted. 1, or -1. */
static int finish_deep (thumbgen *t)
{
  rgb16_image im;
  size_t n = (size_t) t->sc.tw * t->sc.th, i;
  im.w = t->sc.tw;
  im.h = t->sc.th;
  (void) i;
  if (t->format == IMG_FITS && t->sc.outf)
    {
      im.rgb = malloc (n * 3 * sizeof *im.rgb);
      if (!im.rgb)
        {
          seterr (t, "Not enough memory to stretch the FITS picture");
          return -1;
        }
      fits_stretch_rowf (&t->fst, t->sc.outf, im.rgb, n);
      fits_core16 (&t->fstats, &t->flook, im.w, im.h, NULL, t->sc.outf, im.rgb);
    }
  else if (t->format == IMG_FITS && !t->flut && !t->fbig)
    {
      /* Linear 16-bit values (kept for thumbgen_take_fits), through the table.
         (A big picture at full size was stretched as it was read.) */
      uint16_t (*lut)[65536] = malloc (sizeof *lut * 3);
      im.rgb = malloc (n * 3 * sizeof *im.rgb);
      if (!lut || !im.rgb)
        {
          free (lut);
          free (im.rgb);
          seterr (t, "Not enough memory to stretch the FITS picture");
          return -1;
        }
      fits_stretch_lut16 (&t->fstats, &t->flook, lut);
      for (i = 0; i < n; i++)
        {
          im.rgb[3 * i] = lut[0][t->sc.out16[3 * i]];
          im.rgb[3 * i + 1] = lut[1][t->sc.out16[3 * i + 1]];
          im.rgb[3 * i + 2] = lut[2][t->sc.out16[3 * i + 2]];
        }
      free (lut);
      fits_core16 (&t->fstats, &t->flook, im.w, im.h, t->sc.out16, NULL, im.rgb);
    }
  else
    {
      im.rgb = t->sc.out16;
      t->sc.out16 = NULL;
    }
  if (img_orient16 (&im, t->orientation))
    {
      free (im.rgb);
      seterr (t, "Not enough memory to rotate the picture");
      return -1;
    }
  t->deep_out = im.rgb;
  t->out_w = im.w;
  t->out_h = im.h;
  if (t->dst[0])
    {
      rgb_image i8;
      int bad;
      i8.w = im.w;
      i8.h = im.h;
      i8.rgb = malloc (n * 3);
      if (!i8.rgb)
        {
          seterr (t, "Not enough memory for the thumbnail");
          return -1;
        }
      img_16_to_8 (im.rgb, i8.rgb, n);
      bad = img_save_jpeg (&i8, t->dst, 85, t->err, sizeof t->err);
      free (i8.rgb);
      if (bad)
        return -1;
    }
  return 1;
}

/* THUMBGEN_PRELOAD: a slice of the file read; once it's all in, the
   decoder started from memory. 0 more to do (or started), -1 failed. */
#define PRELOAD_SLICE (512 * 1024)
static int load_step (thumbgen *t)
{
  size_t want = t->mem_len - t->mem_got, got;
  if (want > PRELOAD_SLICE)
    want = PRELOAD_SLICE;
  got = fread (t->mem_own + t->mem_got, 1, want, t->f);
  if (got != want)
    {
      seterr (t, "Can't read the file");
      return -1;
    }
  t->mem_got += got;
  if (t->mem_got < t->mem_len)
    return 0;
  fclose (t->f);
  t->f = NULL;
  t->loading = 0;
  return (t->format == IMG_JPEG ? start_jpeg (t) : start_png (t)) == 0 ? 0 : -1;
}

int thumbgen_loading (const thumbgen *t) { return t->loading; }

int thumbgen_step (thumbgen *t, int rows)
{
  int r;
  rgb_image img;
  if (t->done)
    return t->done;
  if (t->loading)
    return load_step (t) == 0 ? 0 : (t->done = -1);
  if (img_is_plugin_format (t->format))
    {
      int j = rawjob_poll (t->rj);
      if (j == 0)
        return 0;
      if (j < 0)
        {
          seterr (t, rawjob_error (t->rj));
          return t->done = -1;
        }
      if (start_raw_picture (t))
        return t->done = -1;
      return 0;
    }
  r = t->format == IMG_JPEG ? step_jpeg (t, rows) : t->format == IMG_PPM ? step_ppm (t, rows)
      : t->format == IMG_TIFF ? step_tiff (t, rows) : t->format == IMG_FITS ? step_fits (t, rows)
      : t->format == IMG_SPRITE ? step_sprite (t, rows) : step_png (t, rows);
  if (r == 0)
    return 0;
  if (r < 0)
    return t->done = -1;
  scaler_finish (&t->sc);
  if (t->format == IMG_FITS)
    fits_tee_end (t, 1);
  if (t->deep)
    return t->done = finish_deep (t);
  if (t->format == IMG_FITS && t->sc.out16
      && fits_stretch_into (&t->fstats, &t->flook, t->sc.out16, t->sc.tw, t->sc.th, t->sc.out))
    {
      seterr (t, "Not enough memory to stretch the FITS picture");
      return t->done = -1;
    }
  img.w = t->sc.tw;
  img.h = t->sc.th;
  img.rgb = t->sc.out;
  if (img_orient (&img, t->orientation))
    {
      seterr (t, "Not enough memory to rotate the thumbnail");
      return t->done = -1;
    }
  t->sc.out = img.rgb;                 /* img_orient may have replaced the buffer */
  t->out_w = img.w;
  t->out_h = img.h;
  if (t->dst[0] && img_save_jpeg (&img, t->dst, 85, t->err, sizeof t->err))
    return t->done = -1;
  return t->done = 1;
}

int thumbgen_colour (const thumbgen *t) { return t->cs; }

const char *thumbgen_error (const thumbgen *t)
{
  return t->err;
}

int thumbgen_deep (const thumbgen *t)
{
  return t && t->done == 1 && t->deep_out != NULL;
}

int thumbgen_take16 (thumbgen *t, rgb16_image *img)
{
  if (!thumbgen_deep (t))
    return -1;
  img->w = t->out_w;
  img->h = t->out_h;
  img->rgb = t->deep_out;
  t->deep_out = NULL;
  return 0;
}

int thumbgen_take (thumbgen *t, rgb_image *img)
{
  if (t->done == 1 && t->deep_out)
    {
      size_t n = (size_t) t->out_w * t->out_h;
      img->rgb = malloc (n * 3);
      if (!img->rgb)
        return -1;
      img_16_to_8 (t->deep_out, img->rgb, n);
      img->w = t->out_w;
      img->h = t->out_h;
      free (t->deep_out);
      t->deep_out = NULL;
      return 0;
    }
  if (t->done != 1 || !t->sc.out)
    return -1;
  img->w = t->out_w;
  img->h = t->out_h;
  img->rgb = t->sc.out;
  t->sc.out = NULL;                    /* the caller frees it now */
  return 0;
}

void thumbgen_size (const thumbgen *t, int *w, int *h)
{
  *w = t->out_w;
  *h = t->out_h;
}

int thumbgen_raw_waiting (const thumbgen *t)
{
  return t && img_is_plugin_format (t->format) && !t->done;
}

void thumbgen_hurry (thumbgen *t)
{
  if (t && t->rj)
    rawjob_hurry (t->rj);
}

int thumbgen_on_main (const thumbgen *t)
{
  /* A plug-in's; and a TIFF, which libtiff reads a strip at a time, each a
     call to the filing system: slow from a worker (mt.h). */
  return t->rj != NULL || t->tif != NULL;
}

void thumbgen_free (thumbgen *t)
{
  if (!t)
    return;
  if (t->jd_live)
    {
      if (setjmp (t->je.jb) == 0)
        jpeg_destroy_decompress (&t->jd);
    }
  if (t->png)
    png_destroy_read_struct (&t->png, t->pinfo ? &t->pinfo : NULL, NULL);
  if (t->rgba_live)
    TIFFRGBAImageEnd (&t->rgba);
  if (t->raster)
    _TIFFfree (t->raster);
  if (t->tif)
    TIFFClose (t->tif);
  free (t->tif_line);
  fits_tee_end (t, 0);                 /* not finished: not kept */
  if (t->tee_ended)
    rawjob_cache_fits_end (t->tee_src, t->tee_tmp, t->tee_whole);
  fits_reader_free (t->fits);
  if (t->f)
    fclose (t->f);
  free (t->mem_own);
  rawjob_free (t->rj);
  scaler_free (&t->sc);
  free (t->row);
  free (t->row16);
  free (t->spr.rgb);
  free (t->drow);
  free (t->deep_out);
  free (t->flut);
  free (t->rowfl);
  free (t);
}

int img_orient16 (rgb16_image *img, int o)
{
  int w = img->w, h = img->h, x, y, nw, nh;
  uint16_t *out;
  if (o <= 1 || o > 8)
    return 0;
  nw = (o >= 5) ? h : w;
  nh = (o >= 5) ? w : h;
  out = malloc ((size_t) w * h * 3 * sizeof *out);
  if (!out)
    return -1;
  for (y = 0; y < h; y++)
    for (x = 0; x < w; x++)
      {
        int dx, dy;
        switch (o)
          {
          case 2: dx = w - 1 - x; dy = y; break;
          case 3: dx = w - 1 - x; dy = h - 1 - y; break;
          case 4: dx = x; dy = h - 1 - y; break;
          case 5: dx = y; dy = x; break;
          case 6: dx = h - 1 - y; dy = x; break;
          case 7: dx = h - 1 - y; dy = w - 1 - x; break;
          default: dx = y; dy = w - 1 - x; break;
          }
        memcpy (out + ((size_t) dy * nw + dx) * 3, img->rgb + ((size_t) y * w + x) * 3, 3 * sizeof *out);
      }
  free (img->rgb);
  img->rgb = out;
  img->w = nw;
  img->h = nh;
  return 0;
}

int img_orient (rgb_image *img, int o)
{
  int w = img->w, h = img->h, x, y, nw, nh;
  unsigned char *out;
  if (o <= 1 || o > 8)
    return 0;
  nw = (o >= 5) ? h : w;
  nh = (o >= 5) ? w : h;
  out = malloc ((size_t) w * h * 3);
  if (!out)
    return -1;
  for (y = 0; y < h; y++)
    for (x = 0; x < w; x++)
      {
        int dx, dy;
        /* EXIF orientation: where stored pixel (x, y) is shown. */
        switch (o)
          {
          case 2: dx = w - 1 - x; dy = y; break;           /* mirrored */
          case 3: dx = w - 1 - x; dy = h - 1 - y; break;   /* 180 */
          case 4: dx = x; dy = h - 1 - y; break;           /* flipped */
          case 5: dx = y; dy = x; break;                   /* transposed */
          case 6: dx = h - 1 - y; dy = x; break;           /* 90 clockwise */
          case 7: dx = h - 1 - y; dy = w - 1 - x; break;   /* transverse */
          default: dx = y; dy = w - 1 - x; break;          /* 8: 90 anticlockwise */
          }
        memcpy (out + ((size_t) dy * nw + dx) * 3, img->rgb + ((size_t) y * w + x) * 3, 3);
      }
  free (img->rgb);
  img->rgb = out;
  img->w = nw;
  img->h = nh;
  return 0;
}

static void png16_err (png_structp p, png_const_charp msg)
{
  char *e = png_get_error_ptr (p);
  snprintf (e, 200, "PNG: %s", msg);
  png_longjmp (p, 1);
}

int img_save_png16 (const rgb16_image *img, const char *path, char *err, size_t errlen)
{
  FILE *volatile f = fopen (path, "wb");
  png_structp p;
  png_infop info;
  unsigned char *volatile row;
  char e[200] = "";
  int y, x, bad;
  if (f)
    mt_file_buffer (f, 0, 1);
  if (!f)
    {
      snprintf (err, errlen, "Can't write %s", path);
      return -1;
    }
  row = malloc ((size_t) img->w * 6);
  p = png_create_write_struct (PNG_LIBPNG_VER_STRING, e, png16_err, NULL);
  info = p ? png_create_info_struct (p) : NULL;
  if (!row || !info)
    {
      if (p)
        png_destroy_write_struct (&p, info ? &info : NULL);
      free (row);
      fclose (f);
      remove (path);
      snprintf (err, errlen, "Not enough memory");
      return -1;
    }
  if (setjmp (png_jmpbuf (p)))
    {
      png_destroy_write_struct (&p, &info);
      free (row);
      fclose (f);
      remove (path);
      snprintf (err, errlen, "%s", e[0] ? e : "PNG: can't write it");
      return -1;
    }
  png_init_io (p, f);
  png_set_IHDR (p, info, (png_uint_32) img->w, (png_uint_32) img->h, 16, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
  png_set_sRGB_gAMA_and_cHRM (p, info, PNG_sRGB_INTENT_PERCEPTUAL);
  png_set_compression_level (p, 3);    /* quick: these are working copies */
  png_write_info (p, info);
  for (y = 0; y < img->h; y++)
    {
      const uint16_t *r = img->rgb + (size_t) y * img->w * 3;
      for (x = 0; x < img->w * 3; x++)
        {
          row[2 * x] = (unsigned char) (r[x] >> 8);
          row[2 * x + 1] = (unsigned char) r[x];
        }
      png_write_row (p, row);
    }
  png_write_end (p, info);
  png_destroy_write_struct (&p, &info);
  free (row);
  bad = fclose (f) != 0;
  if (bad)
    {
      remove (path);
      snprintf (err, errlen, "Can't write %s (is the disc full?)", path);
      return -1;
    }
  return 0;
}

int img_encode_jpeg (const rgb_image *img, int quality, unsigned char **out, unsigned long *len, char *err, size_t errlen)
{
  struct jpeg_compress_struct c;
  jerr e;
  int y;
  *out = NULL;
  *len = 0;
  c.err = jpeg_std_error (&e.pub);
  e.pub.error_exit = jerr_exit;
  if (setjmp (e.jb))
    {
      snprintf (err, errlen, "%s", e.msg);
      jpeg_destroy_compress (&c);
      free (*out);
      *out = NULL;
      return -1;
    }
  jpeg_create_compress (&c);
  jpeg_mem_dest (&c, out, len);
  c.image_width = (JDIMENSION) img->w;
  c.image_height = (JDIMENSION) img->h;
  c.input_components = 3;
  c.in_color_space = JCS_RGB;
  jpeg_set_defaults (&c);
  jpeg_set_quality (&c, quality, TRUE);
  jpeg_start_compress (&c, TRUE);
  for (y = 0; y < img->h; y++)
    {
      JSAMPROW r = img->rgb + (size_t) y * img->w * 3;
      jpeg_write_scanlines (&c, &r, 1);
    }
  jpeg_finish_compress (&c);
  jpeg_destroy_compress (&c);
  return 0;
}

int img_write_file (const char *path, const void *data, size_t len, char *err, size_t errlen)
{
  FILE *f = fopen (path, "wb");
  int bad;
  if (!f)
    {
      snprintf (err, errlen, "Can't write %s", path);
      return -1;
    }
  setvbuf (f, NULL, _IONBF, 0);
  bad = fwrite (data, 1, len, f) != len;
  bad |= fclose (f) != 0;
  if (bad)
    {
      remove (path);
      snprintf (err, errlen, "Can't write %s", path);
      return -1;
    }
  return 0;
}

int img_save_jpeg (const rgb_image *img, const char *path, int quality, char *err, size_t errlen)
{
  struct jpeg_compress_struct c;
  jerr e;
  FILE *volatile f = fopen (path, "wb");
  int y;
  if (!f)
    {
      snprintf (err, errlen, "Can't write %s", path);
      return -1;
    }
  mt_file_buffer (f, 0, 1);
  c.err = jpeg_std_error (&e.pub);
  e.pub.error_exit = jerr_exit;
  if (setjmp (e.jb))
    {
      snprintf (err, errlen, "%s", e.msg);
      jpeg_destroy_compress (&c);
      fclose (f);
      return -1;
    }
  jpeg_create_compress (&c);
  jpeg_stdio_dest (&c, f);
  c.image_width = (JDIMENSION) img->w;
  c.image_height = (JDIMENSION) img->h;
  c.input_components = 3;
  c.in_color_space = JCS_RGB;
  jpeg_set_defaults (&c);
  jpeg_set_quality (&c, quality, TRUE);
  jpeg_start_compress (&c, TRUE);
  for (y = 0; y < img->h; y++)
    {
      JSAMPROW r = img->rgb + (size_t) y * img->w * 3;
      jpeg_write_scanlines (&c, &r, 1);
    }
  jpeg_finish_compress (&c);
  jpeg_destroy_compress (&c);
  if (fclose (f) != 0)
    {
      snprintf (err, errlen, "Can't write %s", path);
      return -1;
    }
  return 0;
}

int img_load_jpeg (const char *path, rgb_image *img, char *err, size_t errlen)
{
  struct jpeg_decompress_struct d;
  jerr e;
  FILE *volatile f = fopen (path, "rb");
  unsigned char *volatile buf = NULL;
  img->rgb = NULL;
  if (!f)
    {
      snprintf (err, errlen, "Can't open %s", path);
      return -1;
    }
  d.err = jpeg_std_error (&e.pub);
  e.pub.error_exit = jerr_exit;
  e.pub.emit_message = jerr_silent;
  if (setjmp (e.jb))
    {
      snprintf (err, errlen, "%s", e.msg);
      jpeg_destroy_decompress (&d);
      fclose (f);
      free (buf);
      return -1;
    }
  jpeg_create_decompress (&d);
  jpeg_stdio_src (&d, f);
  jpeg_read_header (&d, TRUE);
  d.out_color_space = JCS_RGB;
  jpeg_start_decompress (&d);
  buf = malloc ((size_t) d.output_width * d.output_height * 3);
  if (!buf)
    {
      snprintf (err, errlen, "Not enough memory");
      jpeg_destroy_decompress (&d);
      fclose (f);
      return -1;
    }
  while (d.output_scanline < d.output_height)
    {
      JSAMPROW r = buf + (size_t) d.output_scanline * d.output_width * 3;
      jpeg_read_scanlines (&d, &r, 1);
    }
  img->w = (int) d.output_width;
  img->h = (int) d.output_height;
  jpeg_finish_decompress (&d);
  jpeg_destroy_decompress (&d);
  fclose (f);
  img->rgb = buf;
  return 0;
}

int thumbgen_progress (const thumbgen *t)
{
  if (t->done)
    return 100;
  return t->sc.sh > 0 ? (int) ((long long) t->y * 100 / t->sc.sh) : 0;
}
