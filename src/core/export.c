/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* export.c: see export.h. */
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <png.h>
#include "colour.h"
#include "develop.h"
#include "export.h"
#include "rawjob.h"
#include "mt.h"
#include "exifout.h"
#include "xmp.h"
#include "fsys.h"
#include "geometry.h"
#include "sharpen.h"
#include "retouch.h"
#include "denoise.h"
#include "thumbgen.h"
#include "tiffmeta.h"
#include "sprite.h"
#include "fits.h"
#include "layer.h"

#define BAND 16                        /* rows rendered at a time */

typedef struct
{
  struct jpeg_error_mgr pub;
  jmp_buf jb;
  char msg[JMSG_LENGTH_MAX];
} jerr;

struct exporter
{
  export_opts o;
  recipe r;
  char dst[1024], err[200];
  thumbgen *tg;
  rgb_image img;
  geom_plan g;
  develop *dev;
  int y;                               /* next output row */
  int band, margin, sharp;             /* rows written a step; extra rows each side for sharpening */
  int ba;                              /* the band being made: its first row (margin and all) */
  double sigma;
  int osharp;                          /* output sharpening amount, 0 for none */
  int nlum, ncol;                      /* noise reduction */
  double nscale;                       /* the output's scale against the full size */
  double osigma;
  int done, file_open, created;
  /* On a worker thread (mt.h), a JPEG or PNG is made in memory, then
     written by the main thread a slice at a time (export_bg_done): a
     worker's calls to the filing system are served slowly. */
  int mem_out;
  unsigned char *obuf;
  size_t olen, ocap, owritten;
  unsigned long jlen;
  FILE *wf;
  int full_w, full_h;                  /* the original as shown, full size */
  uint16_t *lin;                       /* BAND rows after geometry */
  uint32_t *px;                        /* BAND rows developed */
  unsigned char *row;                  /* one RGB row for the encoder */
  /* 16 bits: a picture read at 16 bits is kept so (linear), and adjusted
     from that; written at 16 bits (TIFF and PNG) from px16. */
  uint16_t *src16;                     /* the picture, linear, when it came at 16 bits */
  int out16;                           /* writing 16 bits a sample */
  uint16_t *px16;                      /* BAND rows developed, as seen */
  uint16_t *row16;                     /* one row for the encoder */
  FILE *f;
  /* JPEG */
  struct jpeg_compress_struct jc;
  jerr je;
  int jc_live;
  /* PNG */
  png_structp png;
  png_infop pinfo;
  /* TIFF */
  tiff_writer *tw;
  sprite_writer *sw;
  fits_writer *fw;                     /* FITS: 32-bit floating point */
  float *rowf;
  uint16_t *mem;                       /* EXPORT_MEMORY: the picture, 16-bit sRGB */
  /* A layer (layer.h): made first, then blended into each band at the end. */
  layer_job *lj;
  layer_canvas lc;
  int lw, lh;                          /* the size it was started for */
  uint16_t *llin;                      /* a band's rows of it, after geometry */
  /* EXIF */
  unsigned char *src_tiff;             /* the original's, copied; NULL if none */
  size_t src_tiff_len;
  img_info known;
  int have_known, replace;             /* replace: EXIFOUT_* (known's date or place instead of the camera's) */
  char history[256];                   /* what the library changed (ImageHistory), "" if nothing */
  char *xmp;                           /* the caption and keywords (and history) as XMP, or NULL */
  size_t xmp_len;
};

#define HEAD_READ (256 * 1024)          /* enough of the original for its EXIF (a NEF's too) */

/* The original's EXIF, kept until the output is opened. */
static void read_source_exif (exporter *e, const char *src)
{
  FILE *f = fopen (src, "rb");
  unsigned char *buf;
  size_t got, off, n;
  if (!f)
    return;
  buf = malloc (HEAD_READ);
  if (!buf)
    {
      fclose (f);
      return;
    }
  got = fread (buf, 1, HEAD_READ, f);
  if (img_probe_named (buf, got, src) == IMG_TIFF)
    {
      /* A TIFF's tags can be anywhere in it: a compact copy of them. */
      tiff_meta m;
      free (buf);
      if (tiff_meta_read (f, &m) == 0 && !m.raw && m.exif)
        {
          e->src_tiff = m.exif;
          e->src_tiff_len = m.exif_len;
          m.exif = NULL;
        }
      if (m.width)
        tiff_meta_free (&m);
      fclose (f);
      return;
    }
  fclose (f);
  if (exif_find_tiff (buf, got, &off, &n) == 0 && n >= 8)
    {
      if (off)
        memmove (buf, buf + off, n);
      e->src_tiff = buf;
      e->src_tiff_len = n;
      return;
    }
  free (buf);
}

void export_set_replace (exporter *e, int replace)
{
  e->replace = replace;
}

void export_set_known (exporter *e, const img_info *known)
{
  e->known = *known;
  e->have_known = 1;
}

void export_set_history (exporter *e, const char *history)
{
  snprintf (e->history, sizeof e->history, "%s", history ? history : "");
}

void export_set_tags (exporter *e, const char *caption, const char *keywords)
{
  char *x = malloc (XMP_MAX);
  free (e->xmp);
  e->xmp = NULL;
  e->xmp_len = 0;
  if (!x)
    return;
  e->xmp_len = xmp_packet_ex (caption, keywords, e->history, x, XMP_MAX);
  if (e->xmp_len)
    e->xmp = x;
  else
    free (x);
}

static void jerr_exit (j_common_ptr c)
{
  jerr *e = (jerr *) c->err;
  (*c->err->format_message) (c, e->msg);
  longjmp (e->jb, 1);
}

static void png_err (png_structp p, png_const_charp msg)
{
  exporter *e = png_get_error_ptr (p);
  snprintf (e->err, sizeof e->err, "PNG: %s", msg);
  png_longjmp (p, 1);
}

static void png_warn (png_structp p, png_const_charp msg)
{
  (void) p; (void) msg;
}

static int longer (int w, int h) { return w > h ? w : h; }

void export_plan_size (int w, int h, const recipe *r, int max_side, int *ow, int *oh)
{
  geom_plan g;
  geom_plan_make (&g, r, w, h, 1, 0, 0);
  *ow = g.ow;
  *oh = g.oh;
  if (max_side > 0 && longer (g.ow, g.oh) > max_side)
    {
      if (g.ow >= g.oh)
        {
          *ow = max_side;
          *oh = (int) lround ((double) g.oh * max_side / g.ow);
        }
      else
        {
          *oh = max_side;
          *ow = (int) lround ((double) g.ow * max_side / g.oh);
        }
      if (*ow < 1) *ow = 1;
      if (*oh < 1) *oh = 1;
    }
}

void export_plan_opts (int w, int h, const recipe *r, const export_opts *o, int *ow, int *oh)
{
  export_plan_size (w, h, r, o->max_side, ow, oh);
  if (o->box_w > 0 && o->box_h > 0 && (*ow > o->box_w || *oh > o->box_h))
    {
      /* The largest that fits both ways, the shape kept. */
      double s = (double) o->box_w / *ow, t = (double) o->box_h / *oh;
      if (t < s)
        s = t;
      *ow = (int) lround (*ow * s);
      *oh = (int) lround (*oh * s);
      if (*ow < 1) *ow = 1;
      if (*oh < 1) *oh = 1;
      if (*ow > o->box_w) *ow = o->box_w;
      if (*oh > o->box_h) *oh = o->box_h;
    }
}

exporter *export_start (const char *src, int src_w, int src_h, int orientation,
                        const recipe *r, const char *dst, const export_opts *o,
                        char *err, size_t errlen)
{
  exporter *e = calloc (1, sizeof *e);
  int decode_side, ow, oh, full_w = src_w, full_h = src_h;
  if (!e || !(e->dev = malloc (sizeof *e->dev)))
    {
      free (e);
      snprintf (err, errlen, "Not enough memory");
      return NULL;
    }
  e->o = *o;
  if (e->o.quality < 1) e->o.quality = 1;
  if (e->o.quality > 100) e->o.quality = 100;
  e->r = *r;
  snprintf (e->dst, sizeof e->dst, "%s", dst);
  if (orientation >= 5)                /* turned a quarter: as shown */
    {
      full_w = src_h;
      full_h = src_w;
    }
  e->full_w = full_w;
  e->full_h = full_h;
  /* Decode only as large as the output needs: the output's scale relative
     to the full-size picture, applied to the original's longer side. */
  decode_side = 1 << 30;               /* all of it (and a plug-in's full size can be kept in the scratch cache) */
  if ((e->o.max_side > 0 || (e->o.box_w > 0 && e->o.box_h > 0)) && full_w > 0 && full_h > 0)
    {
      int fw, fh;
      export_plan_size (full_w, full_h, r, 0, &fw, &fh);
      export_plan_opts (full_w, full_h, r, &e->o, &ow, &oh);
      if (longer (ow, oh) < longer (fw, fh))
        decode_side = (int) ceil ((double) longer (src_w, src_h) * longer (ow, oh) / longer (fw, fh)) + 2;
    }
  if (decode_side < 1)
    decode_side = 1 << 30;
  rawjob_set_raw_noise ((int) r->v[P_NOISE_RAW]);   /* a raw photo's own noise reduction, in the plug-in */
  {
    fits_look lk = thumbgen_fits_look (r);
    thumbgen_set_fits_look (&lk);       /* a FITS picture's stretch */
  }
  e->out16 = (e->o.bits16 && (e->o.format == EXPORT_TIFF || e->o.format == EXPORT_PNG)) || e->o.format == EXPORT_FITS
             || e->o.format == EXPORT_MEMORY;
  e->tg = thumbgen_start_ex (src, NULL, decode_side, orientation, THUMBGEN_DEEP | (mt_workers () ? THUMBGEN_PRELOAD : 0),
                             err, errlen);
  thumbgen_set_fits_look (NULL);
  rawjob_set_raw_noise (0);
  if (!e->tg)
    {
      free (e->dev);
      free (e);
      return NULL;
    }
  develop_prepare (e->dev, r);
  /* A layer: started now (here on the main thread, where a plug-in can be
     asked), at the size the photo will be decoded at, near enough; made
     to fit exactly when it's taken. */
  if (recipe_layer_shown (r) && e->o.format != EXPORT_MEMORY)
    {
      int cw = full_w, ch = full_h;
      if (cw > 0 && ch > 0 && decode_side < (1 << 30))
        {
          double sc = (double) decode_side / longer (src_w, src_h);
          if (sc < 1)
            {
              cw = (int) floor (full_w * sc + 0.5);
              ch = (int) floor (full_h * sc + 0.5);
            }
        }
      if (cw > 0 && ch > 0)
        {
          e->lw = cw;
          e->lh = ch;
          if (!(e->lj = layer_start (r, full_w, full_h, cw, ch, err, errlen)))
            {
              export_free (e);
              return NULL;
            }
        }
    }
  if (e->o.format != EXPORT_MEMORY)
    read_source_exif (e, src);
  return e;
}

/* The EXIF block for the output, into exif (EXIFOUT_MAX bytes); its length, 0 for none. */
static size_t make_exif (exporter *e, unsigned char *exif)
{
  return exif_for_export_ex (e->src_tiff, e->src_tiff_len, e->have_known ? &e->known : NULL, e->have_known ? e->replace : 0,
                          e->have_known && e->replace ? e->history : NULL, e->g.ow, e->g.oh,
                          e->o.software, colour_has_profile (e->o.colour) ? 0xFFFF : 1, exif,
                          EXIFOUT_MAX);
}

/* open_output's buffers: allocated for each file, not static (exports
   run on worker threads, MT). */
typedef struct
{
  unsigned char exif[6 + EXIFOUT_MAX];
  char sw[80], cs[80];
  unsigned char icc[COLOUR_ICC_MAX];
  unsigned char app1[sizeof XMP_NAMESPACE + XMP_MAX];
} out_scratch;

static int open_output_ (exporter *e, out_scratch *z);

/* PNG into memory (mem_out). */
static void png_mem_write (png_structp p, png_bytep data, size_t n)
{
  exporter *e = png_get_io_ptr (p);
  if (e->olen + n > e->ocap)
    {
      size_t cap = e->ocap ? e->ocap * 2 : 1u << 20;
      unsigned char *b;
      while (cap < e->olen + n)
        cap *= 2;
      if (!(b = realloc (e->obuf, cap)))
        png_error (p, "Not enough memory");
      e->obuf = b;
      e->ocap = cap;
    }
  memcpy (e->obuf + e->olen, data, n);
  e->olen += n;
}

static void png_mem_flush (png_structp p) { (void) p; }

static int open_output (exporter *e)
{
  out_scratch *z = malloc (sizeof *z);
  int r;
  if (!z)
    {
      snprintf (e->err, sizeof e->err, "Not enough memory");
      return -1;
    }
  r = open_output_ (e, z);
  free (z);
  return r;
}

static int open_output_ (exporter *e, out_scratch *z)
{
  unsigned char *exif = z->exif;
  size_t exif_len;
  if (e->o.format == EXPORT_MEMORY)
    {
      if (!(e->mem = malloc ((size_t) e->g.ow * e->g.oh * 3 * sizeof *e->mem)))
        {
          snprintf (e->err, sizeof e->err, "Not enough memory");
          return -1;
        }
      return 0;
    }
  if (e->o.format == EXPORT_FITS)
    {
      /* RGB, floating point, the values as seen (sRGB, 0-1): what Siril
         and other astronomy programs read without losing anything. */
      char *sw = z->sw, *cs = z->cs;
      const char *cards[4];
      int n = 0;
      if (e->o.software[0])
        {
          /* A quote in a FITS string is written twice. */
          char q[64];
          size_t i, k = 0;
          for (i = 0; e->o.software[i] && k < sizeof q - 3; i++)
            {
              if (e->o.software[i] == '\'')
                q[k++] = '\'';
              q[k++] = e->o.software[i];
            }
          q[k] = 0;
          snprintf (sw, sizeof z->sw, "CREATOR = '%s'", q);
          cards[n++] = sw;
        }
      snprintf (cs, sizeof z->cs, "COLORSPC= '%s'", colour_name (e->o.colour));
      cards[n++] = cs;
      cards[n] = NULL;
      e->fw = fits_writer_open (e->dst, e->g.ow, e->g.oh, 3, -32, cards, e->err, sizeof e->err);
      if (e->fw)
        e->created = 1;                /* (removed if it isn't finished) */
      e->rowf = malloc ((size_t) e->g.ow * 3 * sizeof *e->rowf);
      if (!e->fw || !e->rowf)
        {
          if (!e->err[0])
            snprintf (e->err, sizeof e->err, "Not enough memory");
          return -1;
        }
      e->created = 1;
      return 0;
    }
  exif_len = make_exif (e, exif + 6);
  memcpy (exif, "Exif\0\0", 6);
  if (e->mem_out && e->o.format != EXPORT_JPEG && e->o.format != EXPORT_PNG)
    e->mem_out = 0;
  if (!e->mem_out)
    {
      e->f = fopen (e->dst, "wb");
      if (!e->f)
        {
          snprintf (e->err, sizeof e->err, "Can't write %s", e->dst);
          return -1;
        }
      mt_file_buffer (e->f, 0, 1);     /* (with workers, the file written in a few calls: mt.h) */
      e->file_open = 1;
      e->created = 1;
    }
  if (e->o.format == EXPORT_JPEG)
    {
      e->jc.err = jpeg_std_error (&e->je.pub);
      e->je.pub.error_exit = jerr_exit;
      if (setjmp (e->je.jb))
        {
          snprintf (e->err, sizeof e->err, "%s", e->je.msg);
          return -1;
        }
      jpeg_create_compress (&e->jc);
      e->jc_live = 1;
      if (e->mem_out)
        jpeg_mem_dest (&e->jc, &e->obuf, &e->jlen);
      else
        jpeg_stdio_dest (&e->jc, e->f);
      e->jc.image_width = (JDIMENSION) e->g.ow;
      e->jc.image_height = (JDIMENSION) e->g.oh;
      e->jc.input_components = 3;
      e->jc.in_color_space = JCS_RGB;
      jpeg_set_defaults (&e->jc);
      jpeg_set_quality (&e->jc, e->o.quality, TRUE);
      if (e->o.quality >= 90)          /* no colour subsampling at high quality */
        {
          e->jc.comp_info[0].h_samp_factor = 1;
          e->jc.comp_info[0].v_samp_factor = 1;
        }
      e->jc.density_unit = 1;          /* 72 dpi, as cameras write */
      e->jc.X_density = 72;
      e->jc.Y_density = 72;
      if (exif_len)
        e->jc.write_JFIF_header = FALSE;   /* EXIF's APP1 comes straight after SOI */
      jpeg_start_compress (&e->jc, TRUE);
      if (exif_len)
        jpeg_write_marker (&e->jc, JPEG_APP0 + 1, exif, (unsigned) (exif_len + 6));
      if (colour_has_profile (e->o.colour))
        {
          /* The profile, in APP2 ICC_PROFILE segments (libjpeg-turbo writes them). */
          unsigned char *icc = z->icc;
          size_t n = colour_icc_profile (e->o.colour, icc, COLOUR_ICC_MAX);
          if (n)
            jpeg_write_icc_profile (&e->jc, icc, (unsigned) n);
        }
      if (e->xmp)
        {
          /* The caption and keywords: APP1, the XMP namespace and the packet. */
          unsigned char *app1 = z->app1;
          memcpy (app1, XMP_NAMESPACE, sizeof XMP_NAMESPACE);
          memcpy (app1 + sizeof XMP_NAMESPACE, e->xmp, e->xmp_len);
          jpeg_write_marker (&e->jc, JPEG_APP0 + 1, app1, (unsigned) (sizeof XMP_NAMESPACE + e->xmp_len));
        }
    }
  else if (e->o.format == EXPORT_SPRITE)
    {
      /* Named after the file (a sprite's name is 12 characters at most). */
      e->sw = sprite_write_start (e->f, e->g.ow, e->g.oh, fsys_leaf (e->dst), e->err, sizeof e->err);
      if (!e->sw)
        return -1;
    }
  else if (e->o.format == EXPORT_TIFF)
    {
      e->tw = tiff_write_start_bits (e->f, e->g.ow, e->g.oh, e->out16 ? 16 : 8, e->err, sizeof e->err);
      if (!e->tw)
        return -1;
      {
        unsigned char *icc = z->icc;
        size_t n = colour_has_profile (e->o.colour) ? colour_icc_profile (e->o.colour, icc, COLOUR_ICC_MAX) : 0;
        tiff_write_extras (e->tw, n ? icc : NULL, n, (const unsigned char *) e->xmp, e->xmp ? e->xmp_len : 0,
                           exif_len ? exif + 6 : NULL, exif_len);
      }
    }
  else
    {
      e->png = png_create_write_struct (PNG_LIBPNG_VER_STRING, e, png_err, png_warn);
      e->pinfo = e->png ? png_create_info_struct (e->png) : NULL;
      if (!e->pinfo)
        {
          snprintf (e->err, sizeof e->err, "Not enough memory");
          return -1;
        }
      if (setjmp (png_jmpbuf (e->png)))
        return -1;
      if (e->mem_out)
        png_set_write_fn (e->png, e, png_mem_write, png_mem_flush);
      else
        png_init_io (e->png, e->f);
      png_set_IHDR (e->png, e->pinfo, (png_uint_32) e->g.ow, (png_uint_32) e->g.oh, e->out16 ? 16 : 8, PNG_COLOR_TYPE_RGB,
                    PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
      if (colour_has_profile (e->o.colour))
        {
          unsigned char *icc = z->icc;
          size_t n = colour_icc_profile (e->o.colour, icc, COLOUR_ICC_MAX);
          if (n)
            png_set_iCCP (e->png, e->pinfo, colour_name (e->o.colour),
                          PNG_COMPRESSION_TYPE_BASE, icc, (png_uint_32) n);
        }
      else
        png_set_sRGB_gAMA_and_cHRM (e->png, e->pinfo, PNG_sRGB_INTENT_PERCEPTUAL);
      png_set_compression_level (e->png, 6);
      if (exif_len)
        png_set_eXIf_1 (e->png, e->pinfo, (png_uint_32) exif_len, exif + 6);
      if (e->xmp)
        {
          png_text t;
          memset (&t, 0, sizeof t);
          t.compression = PNG_ITXT_COMPRESSION_NONE;
          t.key = (char *) "XML:com.adobe.xmp";
          t.text = e->xmp;
          t.itxt_length = e->xmp_len;
          t.lang = (char *) "";
          t.lang_key = (char *) "";
          png_set_text (e->png, e->pinfo, &t, 1);
        }
      png_write_info (e->png, e->pinfo);
    }
  return 0;
}

static int write_rows (exporter *e, int y0, int y1, const uint32_t *band)
{
  volatile int y;
  int x;
  for (y = y0; y < y1; y++)
    {
      const uint32_t *p = band + (size_t) (y - y0) * e->g.ow;
      for (x = 0; x < e->g.ow; x++)
        {
          e->row[3 * x] = (unsigned char) p[x];
          e->row[3 * x + 1] = (unsigned char) (p[x] >> 8);
          e->row[3 * x + 2] = (unsigned char) (p[x] >> 16);
        }
      if (e->o.format != EXPORT_SPRITE)   /* a sprite has no profile: always sRGB */
        colour_row_from_srgb (e->o.colour, e->row, e->g.ow);
      if (e->o.format == EXPORT_SPRITE)
        {
          if (sprite_write_row (e->sw, e->row))
            {
              snprintf (e->err, sizeof e->err, "Can't write %s (is the disc full?)", e->dst);
              return -1;
            }
        }
      else if (e->o.format == EXPORT_JPEG)
        {
          JSAMPROW r = e->row;
          if (setjmp (e->je.jb))
            {
              snprintf (e->err, sizeof e->err, "%s", e->je.msg);
              return -1;
            }
          jpeg_write_scanlines (&e->jc, &r, 1);
        }
      else if (e->o.format == EXPORT_TIFF)
        {
          if (tiff_write_row (e->tw, e->row))
            {
              snprintf (e->err, sizeof e->err, "%s", tiff_write_error (e->tw));
              return -1;
            }
        }
      else
        {
          if (setjmp (png_jmpbuf (e->png)))
            return -1;
          png_write_row (e->png, e->row);
        }
    }
  return 0;
}

/* The same at 16 bits (TIFF and PNG). */
static int write_rows16 (exporter *e, int y0, int y1, const uint16_t *band)
{
  volatile int y;
  int x;
  for (y = y0; y < y1; y++)
    {
      if (e->o.format == EXPORT_MEMORY)
        {
          memcpy (e->mem + (size_t) y * e->g.ow * 3, band + (size_t) (y - y0) * e->g.ow * 3,
                  (size_t) e->g.ow * 3 * sizeof *e->mem);
          continue;
        }
      memcpy (e->row16, band + (size_t) (y - y0) * e->g.ow * 3, (size_t) e->g.ow * 3 * sizeof *e->row16);
      colour_row16_from_srgb (e->o.colour, e->row16, e->g.ow);
      if (e->o.format == EXPORT_FITS)
        {
          for (x = 0; x < e->g.ow * 3; x++)
            e->rowf[x] = e->row16[x] * (1.0f / 65535);
          if (fits_writer_row (e->fw, y, e->rowf))
            {
              snprintf (e->err, sizeof e->err, "Can't write %s (is the disc full?)", e->dst);
              return -1;
            }
        }
      else if (e->o.format == EXPORT_TIFF)
        {
          if (tiff_write_row16 (e->tw, e->row16))
            {
              snprintf (e->err, sizeof e->err, "%s", tiff_write_error (e->tw));
              return -1;
            }
        }
      else
        {
          /* PNG's samples are big-endian. */
          unsigned char *b = (unsigned char *) e->row16;
          for (x = 0; x < e->g.ow * 3; x++)
            {
              uint16_t v = e->row16[x];
              b[2 * x] = (unsigned char) (v >> 8);
              b[2 * x + 1] = (unsigned char) v;
            }
          if (setjmp (png_jmpbuf (e->png)))
            return -1;
          png_write_row (e->png, b);
        }
    }
  return 0;
}

static int finish_output (exporter *e)
{
  int bad = 0;
  if (e->o.format == EXPORT_MEMORY)
    return 0;
  if (e->o.format == EXPORT_FITS)
    {
      fits_writer *fw = e->fw;
      e->fw = NULL;
      if (fits_writer_close (fw))
        {
          snprintf (e->err, sizeof e->err, "Can't write %s (is the disc full?)", e->dst);
          return -1;
        }
      fsys_settype (e->dst, FT_FITS);
      return 0;
    }
  if (e->o.format == EXPORT_JPEG)
    {
      if (setjmp (e->je.jb))
        {
          snprintf (e->err, sizeof e->err, "%s", e->je.msg);
          return -1;
        }
      jpeg_finish_compress (&e->jc);
      jpeg_destroy_compress (&e->jc);
      e->jc_live = 0;
    }
  else if (e->o.format == EXPORT_SPRITE)
    {
      sprite_writer *sw = e->sw;
      e->sw = NULL;
      if (sprite_write_finish (sw, e->err, sizeof e->err))
        return -1;
    }
  else if (e->o.format == EXPORT_TIFF)
    {
      if (tiff_write_finish (e->tw))
        {
          snprintf (e->err, sizeof e->err, "%s", tiff_write_error (e->tw));
          return -1;
        }
      tiff_write_free (e->tw);
      e->tw = NULL;
    }
  else
    {
      if (setjmp (png_jmpbuf (e->png)))
        return -1;
      png_write_end (e->png, e->pinfo);
      png_destroy_write_struct (&e->png, &e->pinfo);
    }
  if (e->mem_out)
    {
      if (e->o.format == EXPORT_JPEG)
        e->olen = e->jlen;
      return 0;                        /* written by the main thread (export_bg_done) */
    }
  bad = fclose (e->f) != 0;
  e->f = NULL;
  e->file_open = 0;
  if (bad)
    {
      snprintf (e->err, sizeof e->err, "Can't write %s (is the disc full?)", e->dst);
      fsys_remove_unfinished (e->dst);
      return -1;
    }
  fsys_settype (e->dst, e->o.format == EXPORT_JPEG ? FT_JPEG : e->o.format == EXPORT_TIFF ? FT_TIFF
                : e->o.format == EXPORT_SPRITE ? FT_SPRITE : FT_PNG);
  return 0;
}

/* A band's rows y0 to y1-1 (counted from its first, e->ba, margin and
   all): put in place (geometry) and developed. Shared out across the
   cores by mt_bands; each row on its own, so the same whoever does it. */
static void export_band (void *ctx, int y0, int y1, int slot)
{
  exporter *e = ctx;
  (void) slot;
  if (e->src16)
    geom_region16 (&e->g, e->src16, e->lin + (size_t) y0 * e->g.ow * 3, 0, e->ba + y0, e->g.ow, y1 - y0);
  else
    geom_rows_rgb8 (&e->g, e->img.rgb, dev_srgb_to_linear (), e->lin, e->ba + y0, e->ba + y1, e->ba);
  if (e->out16)
    develop_rows16 (e->dev, e->lin, e->g.ow, y0, y1, e->px16);
  else
    develop_rows (e->dev, e->lin, e->g.ow, y0, y1, e->px, NULL);
}

/* The layer, once made: the canvas the size the photo was decoded at. */
static int take_layer (exporter *e)
{
  layer_canvas c;
  if (layer_take (e->lj, &c))
    {
      snprintf (e->err, sizeof e->err, "Not enough memory for the overlay");
      return -1;
    }
  layer_free (e->lj);
  e->lj = NULL;
  e->lc = c;
  return 0;
}

int export_step (exporter *e, int rows)
{
  if (e->done)
    return e->done;
  if (e->lj)
    {
      int r = layer_step (e->lj, rows);
      if (r < 0)
        {
          snprintf (e->err, sizeof e->err, "%s", layer_error (e->lj));
          return e->done = -1;
        }
      if (r == 0)
        return 0;
      if (take_layer (e))
        return e->done = -1;
      return 0;
    }
  if (e->tg)
    {
      int r = thumbgen_step (e->tg, rows);
      rgb16_image i16;
      if (r == 0)
        return 0;
      if (r > 0 && thumbgen_deep (e->tg) && thumbgen_take16 (e->tg, &i16) == 0)
        {
          /* Read at 16 bits: kept so, linear, and adjusted from that. */
          dev16_to_linear (i16.rgb, i16.rgb, (size_t) i16.w * i16.h);
          e->src16 = i16.rgb;
          e->img.w = i16.w;
          e->img.h = i16.h;
          e->img.rgb = NULL;
        }
      else if (r < 0 || thumbgen_take (e->tg, &e->img))
        {
          snprintf (e->err, sizeof e->err, "%s", thumbgen_error (e->tg));
          thumbgen_free (e->tg);
          e->tg = NULL;
          return e->done = -1;
        }
      if (e->src16)
        retouch_lin (e->src16, e->img.w, e->img.h, &e->r);
      else
        retouch_rgb8 (e->img.rgb, e->img.w, e->img.h, &e->r);   /* spots, on the photo upright */
      if (e->full_w <= 0 || e->full_h <= 0)
        {
          /* The original's size wasn't known: decoded whole, so this is it
             (sharpening's and noise reduction's radii are scaled by it). */
          e->full_w = e->img.w;
          e->full_h = e->img.h;
        }
      thumbgen_free (e->tg);
      e->tg = NULL;
      {
        int ow, oh, fw, fh;
        export_plan_opts (e->img.w, e->img.h, &e->r, &e->o, &ow, &oh);
        geom_plan_make (&e->g, &e->r, e->img.w, e->img.h, 1, ow, oh);
        /* A layer not started (the photo's size wasn't known): made now,
           at the size it came. */
        if (recipe_layer_shown (&e->r) && !e->lc.px && e->o.format != EXPORT_MEMORY
            && layer_make (&e->r, e->full_w, e->full_h, e->img.w, e->img.h, &e->lc, e->err, sizeof e->err))
          return e->done = -1;
        /* The layer the size the photo came (decoding can round). */
        if (e->lc.px && (e->lc.w != e->img.w || e->lc.h != e->img.h))
          {
            layer_canvas c;
            if (layer_canvas_scale (&e->lc, e->img.w, e->img.h, &c))
              {
                snprintf (e->err, sizeof e->err, "Not enough memory for the overlay");
                return e->done = -1;
              }
            layer_canvas_free (&e->lc);
            e->lc = c;
          }
        /* Highlights & Shadows: the lightness map of the whole picture. */
        if (develop_needs_mask (e->dev))
          {
            dev_lummap *m = malloc (sizeof *m);
            if (!m)
              {
                snprintf (e->err, sizeof e->err, "Not enough memory");
                return e->done = -1;
              }
            if (e->src16)
              dev_lummap_lin (m, e->src16, e->img.w, e->img.h);
            else
              dev_lummap_rgb8 (m, e->img.rgb, e->img.w, e->img.h);
            develop_mask (e->dev, m, &e->g, e->img.w, e->img.h);
            free (m);
          }
        /* Sharpening: its radius is in full-size pixels; the output's
           scale is its size over the full-size output's. */
        e->sharp = (int) e->r.v[P_SHARPEN];
        e->band = BAND;
        e->margin = 0;
        if (e->sharp > 0)
          {
            export_plan_size (e->full_w, e->full_h, &e->r, 0, &fw, &fh);
            e->sigma = sharpen_sigma (&e->r, fw > 0 ? (double) (ow > oh ? ow : oh) / (fw > fh ? fw : fh) : 1);
            e->margin = sharpen_margin (e->sigma);
            e->band = 48;              /* so the margins cost less */
          }
        /* Noise reduction: before sharpening, its radii in full-size pixels. */
        e->nlum = (int) e->r.v[P_NOISE_LUM];
        e->ncol = (int) e->r.v[P_NOISE_COL];
        if (e->nlum > 0 || e->ncol > 0)
          {
            int m;
            export_plan_size (e->full_w, e->full_h, &e->r, 0, &fw, &fh);
            e->nscale = fw > 0 ? (double) (ow > oh ? ow : oh) / (fw > fh ? fw : fh) : 1;
            m = denoise_margin (e->nlum, e->ncol, e->nscale);
            e->margin += m;            /* sharpening reads the denoised rows round it */
            e->band = 48;
          }
        /* Output sharpening: in output pixels, whatever the size. */
        {
          static const int amounts[4] = { 0, 35, 70, 110 };
          int k = e->o.out_sharpen;
          e->osharp = k > 0 && k < 4 ? amounts[k] : 0;
          if (e->osharp)
            {
              /* Each step reads the rows round it as the one before left them:
                 the margins add up (denoise, then sharpen, then this). */
              e->osigma = 0.7;
              e->margin += sharpen_margin (e->osigma);
              e->band = 48;
            }
        }
      }
      /* With band helpers (mt_bands), a band for each to work on at once. */
      e->band *= mt_band_slots ();
      e->lin = malloc ((size_t) e->g.ow * (e->band + 2 * e->margin) * 6);
      if (e->lc.px && !(e->llin = malloc ((size_t) e->g.ow * e->band * 6)))
        {
          snprintf (e->err, sizeof e->err, "Not enough memory for the overlay");
          return e->done = -1;
        }
      if (e->out16)
        {
          e->px16 = malloc ((size_t) e->g.ow * (e->band + 2 * e->margin) * 6);
          e->row16 = malloc ((size_t) e->g.ow * 6);
        }
      else
        {
          e->px = malloc ((size_t) e->g.ow * (e->band + 2 * e->margin) * 4);
          e->row = malloc ((size_t) e->g.ow * 3);
        }
      if (!e->lin || (e->out16 ? !e->px16 || !e->row16 : !e->px || !e->row))
        {
          snprintf (e->err, sizeof e->err, "Not enough memory");
          return e->done = -1;
        }
      if (open_output (e))
        return e->done = -1;
      return 0;
    }
  while (rows > 0 && e->y < e->g.oh)
    {
      int y1 = e->y + e->band < e->g.oh ? e->y + e->band : e->g.oh;
      /* With sharpening, the band is rendered with margin rows above and
         below (as far as the picture goes), sharpened, and its middle written. */
      int a = e->y - e->margin < 0 ? 0 : e->y - e->margin;
      int b = y1 + e->margin > e->g.oh ? e->g.oh : y1 + e->margin;
      develop_region (e->dev, e->g.ow, e->g.oh, 0, a);
      e->ba = a;
      dev_srgb_to_linear ();           /* (its table made here, before the bands) */
      mt_bands (export_band, e, 0, b - a, 8);
      if (e->out16)
        {
          if ((e->nlum > 0 || e->ncol > 0) && denoise48 (e->px16, e->g.ow, b - a, e->nlum, e->ncol, e->nscale))
            {
              snprintf (e->err, sizeof e->err, "Not enough memory");
              return e->done = -1;
            }
          if ((e->sharp > 0 && sharpen48 (e->px16, e->g.ow, b - a, e->sharp, e->sigma))
              || (e->osharp > 0 && sharpen48 (e->px16, e->g.ow, b - a, e->osharp, e->osigma)))
            {
              snprintf (e->err, sizeof e->err, "Not enough memory");
              return e->done = -1;
            }
          if (e->lc.px)
            {
              geom_region16 (&e->g, e->lc.px, e->llin, 0, e->y, e->g.ow, y1 - e->y);
              layer_blend48 (e->px16 + (size_t) (e->y - a) * e->g.ow * 3, e->llin, (size_t) e->g.ow * (y1 - e->y),
                             (int) e->r.v[P_LAYER_MODE], e->r.v[P_LAYER_OPACITY]);
            }
          if (write_rows16 (e, e->y, y1, e->px16 + (size_t) (e->y - a) * e->g.ow * 3))
            return e->done = -1;
          rows -= y1 - e->y;
          e->y = y1;
          continue;
        }
      if ((e->nlum > 0 || e->ncol > 0) && denoise32 (e->px, e->g.ow, b - a, e->nlum, e->ncol, e->nscale))
        {
          snprintf (e->err, sizeof e->err, "Not enough memory");
          return e->done = -1;
        }
      if (e->sharp > 0)
        sharpen32 (e->px, e->g.ow, b - a, e->sharp, e->sigma);
      if (e->osharp > 0)
        sharpen32 (e->px, e->g.ow, b - a, e->osharp, e->osigma);
      if (e->lc.px)
        {
          geom_region16 (&e->g, e->lc.px, e->llin, 0, e->y, e->g.ow, y1 - e->y);
          layer_blend32 (e->px + (size_t) (e->y - a) * e->g.ow, e->llin, (size_t) e->g.ow * (y1 - e->y),
                         (int) e->r.v[P_LAYER_MODE], e->r.v[P_LAYER_OPACITY]);
        }
      if (write_rows (e, e->y, y1, e->px + (size_t) (e->y - a) * e->g.ow))
        return e->done = -1;
      rows -= y1 - e->y;
      e->y = y1;
    }
  if (e->y >= e->g.oh)
    {
      if (finish_output (e))
        return e->done = -1;
      return e->done = 1;
    }
  return 0;
}

int export_progress (const exporter *e)
{
  if (e->done == 1)
    return 100;
  if (e->tg)
    return thumbgen_progress (e->tg) * 40 / 100;   /* decoding: the first 40% */
  return e->g.oh > 0 ? 40 + (int) ((long long) e->y * 60 / e->g.oh) : 40;
}

/* --- on a worker thread (mt.h) */
struct export_bg
{
  exporter *e;
  mt_job *job;                         /* NULL while the original is read into memory here */
  int r;                               /* the worker's export_step answer */
};

static void bg_work (void *arg, mt_job *self)
{
  export_bg *b = arg;
  int r;
  while ((r = export_step (b->e, 32)) == 0)
    if (mt_stopping (self))
      return;
  b->r = r;
}

static void bg_free (void *arg)
{
  export_bg *b = arg;
  export_free (b->e);
  free (b);
}

export_bg *export_in_background (exporter *e)
{
  export_bg *b;
  if (!mt_workers () || export_on_main (e) || !(b = calloc (1, sizeof *b)))
    return NULL;
  b->e = e;
  e->mem_out = 1;                      /* a JPEG or PNG made in memory, written here */
  if (!(e->tg && thumbgen_loading (e->tg)) && !(b->job = mt_run (bg_work, b, bg_free)))
    {
      e->mem_out = 0;
      free (b);
      return NULL;
    }
  return b;
}

/* The main thread's part of writing it: a slice of the file a call. 0
   more to do, 1 written, -1 failed. */
#define WRITE_SLICE (1024 * 1024)
static int write_step (exporter *e)
{
  size_t n;
  if (!e->mem_out || !e->obuf)
    return 1;                          /* written by the worker itself */
  if (!e->wf)
    {
      if (!(e->wf = fopen (e->dst, "wb")))
        {
          snprintf (e->err, sizeof e->err, "Can't write %s", e->dst);
          return -1;
        }
      setvbuf (e->wf, NULL, _IONBF, 0);
    }
  n = e->olen - e->owritten < WRITE_SLICE ? e->olen - e->owritten : WRITE_SLICE;
  if (n && fwrite (e->obuf + e->owritten, 1, n, e->wf) != n)
    {
      snprintf (e->err, sizeof e->err, "Can't write %s (is the disc full?)", e->dst);
      return -1;                       /* (export_free removes it) */
    }
  e->owritten += n;
  if (e->owritten < e->olen)
    return 0;
  n = fclose (e->wf) != 0;
  e->wf = NULL;
  if (n)
    {
      fsys_remove_unfinished (e->dst);
      snprintf (e->err, sizeof e->err, "Can't write %s (is the disc full?)", e->dst);
      return -1;
    }
  free (e->obuf);
  e->obuf = NULL;
  fsys_settype (e->dst, e->o.format == EXPORT_JPEG ? FT_JPEG : FT_PNG);
  return 1;
}

int export_bg_done (export_bg *b)
{
  if (!b->job)
    {
      /* Reading the original into memory, here; then to a worker. */
      int r = export_step (b->e, 16);
      if (r)
        return r < 0 ? -1 : write_step (b->e);   /* (finished here: it wasn't loading after all) */
      if (b->e->tg && thumbgen_loading (b->e->tg))
        return 0;
      b->job = mt_run (bg_work, b, bg_free);   /* (NULL, no memory: tried again next time) */
      return 0;
    }
  if (!mt_done (b->job))
    return 0;
  if (b->r <= 0)
    return -1;
  return write_step (b->e);
}

exporter *export_bg_exporter (const export_bg *b) { return b->e; }

void export_bg_free (export_bg *b)
{
  if (!b)
    return;
  if (b->job && !mt_done (b->job))
    mt_free (b->job);                  /* the worker frees it (and the unfinished file) when it stops */
  else
    {
      mt_free (b->job);
      bg_free (b);
    }
}

int export_on_main (const exporter *e)
{
  return (e->tg && thumbgen_on_main (e->tg)) || (e->lj && layer_on_main (e->lj));
}

int export_phase (const exporter *e)
{
  if (e->tg)
    return thumbgen_raw_waiting (e->tg) ? EXPORT_PLUGIN : EXPORT_READING;
  return EXPORT_WORKING;
}

const char *export_error (const exporter *e)
{
  return e->err;
}

void export_size (const exporter *e, int *w, int *h)
{
  *w = e->g.ow;
  *h = e->g.oh;
}

uint16_t *export_take_memory (exporter *e, int *w, int *h)
{
  uint16_t *m;
  if (!e || e->done != 1 || !e->mem)
    return NULL;
  m = e->mem;
  e->mem = NULL;
  *w = e->g.ow;
  *h = e->g.oh;
  return m;
}

void export_free (exporter *e)
{
  if (!e)
    return;
  free (e->mem);
  layer_free (e->lj);
  layer_canvas_free (&e->lc);
  free (e->llin);
  thumbgen_free (e->tg);
  if (e->jc_live)
    {
      if (setjmp (e->je.jb) == 0)
        jpeg_destroy_compress (&e->jc);
    }
  if (e->png)
    png_destroy_write_struct (&e->png, &e->pinfo);
  tiff_write_free (e->tw);
  sprite_write_free (e->sw);
  if (e->fw)
    fits_writer_close (e->fw);         /* (removed below, unfinished) */
  free (e->rowf);
  if (e->f)
    fclose (e->f);
  if (e->wf)
    {
      fclose (e->wf);                  /* not all written: removed */
      fsys_remove_unfinished (e->dst);
    }
  free (e->obuf);
  if (e->done != 1 && e->created)
    fsys_remove_unfinished (e->dst);
  free (e->img.rgb);
  free (e->src16);
  free (e->px16);
  free (e->row16);
  free (e->lin);
  free (e->px);
  free (e->row);
  free (e->src_tiff);
  free (e->xmp);
  free (e->dev);
  free (e);
}
