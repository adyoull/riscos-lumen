/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* combine.c: see combine.h. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <png.h>
#include "combine.h"
#include "export.h"
#include "fsys.h"

enum { PH_BASE, PH_OVER, PH_OPEN, PH_BLEND, PH_DONE };

typedef struct
{
  FILE *f;
  png_structp png;
  png_infop info;
  int w, h;
} png_in;

struct combine_job
{
  combine_photo ph[2];
  recipe rc[2];
  char path[2][1100];
  char out[1100], tmp[2][1100];
  int mode, phase, wrote_tmp[2], wrote_out;
  exporter *e;                         /* being exported here (ek: which) */
  int ek;
  export_bg *bg[2];                    /* or on a worker thread (mt.h) */
  int got[2];                          /* exported */
  png_in in[2];
  FILE *fo;
  png_structp po;
  png_infop pi;
  int w, h, ox, oy, ow, oh, y;
  unsigned char *row, *orow;
  char err[300];
};

static const char *const names[BLEND_MODES] = { "Screen", "Add", "Lighten", "Subtract", "Multiply", "Divide" };

const char *combine_mode_name (int mode)
{
  return mode >= 0 && mode < BLEND_MODES ? names[mode] : "";
}

void combine_blend (unsigned char *base, const unsigned char *over, size_t n, int mode)
{
  size_t i;
  for (i = 0; i < n * 3; i++)
    {
      unsigned a = base[i], b = over[i], v;
      switch (mode)
        {
        case BLEND_ADD:
          v = a + b > 255 ? 255 : a + b;
          break;
        case BLEND_LIGHTEN:
          v = a > b ? a : b;
          break;
        case BLEND_SUBTRACT:
          v = a > b ? a - b : 0;
          break;
        case BLEND_MULTIPLY:
          v = (a * b + 127) / 255;
          break;
        case BLEND_DIVIDE:
          v = b == 0 ? (a ? 255 : 0) : (a * 255 + b / 2) / b;
          v = v > 255 ? 255 : v;
          break;
        default:
          v = 255 - ((255 - a) * (255 - b) + 127) / 255;
          break;
        }
      base[i] = (unsigned char) v;
    }
}

static void png_fail (png_structp p, png_const_charp msg)
{
  combine_job *j = png_get_error_ptr (p);
  snprintf (j->err, sizeof j->err, "PNG: %s", msg);
  png_longjmp (p, 1);
}

static void png_quiet (png_structp p, png_const_charp msg)
{
  (void) p; (void) msg;
}

combine_job *combine_start (const combine_photo *base, const combine_photo *over, int mode, const char *out, char *err,
                            size_t errlen)
{
  combine_job *j;
  int k;
  if (!base || !over || !base->path || !over->path || !out)
    {
      snprintf (err, errlen, "Two photos are needed");
      return NULL;
    }
  if (!strcmp (base->path, over->path) && base->r && over->r && !memcmp (base->r, over->r, sizeof *base->r))
    {
      snprintf (err, errlen, "Those are the same photo: choose two");
      return NULL;
    }
  j = calloc (1, sizeof *j);
  if (!j)
    {
      snprintf (err, errlen, "Not enough memory");
      return NULL;
    }
  j->mode = mode >= 0 && mode < BLEND_MODES ? mode : BLEND_SCREEN;
  snprintf (j->out, sizeof j->out, "%s", out);
  for (k = 0; k < 2; k++)
    {
      const combine_photo *p = k ? over : base;
      j->ph[k] = *p;
      snprintf (j->path[k], sizeof j->path[k], "%s", p->path);
      j->ph[k].path = j->path[k];
      if (p->r)
        j->rc[k] = *p->r;
      else
        recipe_default (&j->rc[k]);
      j->ph[k].r = &j->rc[k];
      /* The work files beside the result (on the same disc). */
      snprintf (j->tmp[k], sizeof j->tmp[k], "%s_%c", out, k ? 'b' : 'a');
    }
  j->phase = PH_BASE;
  return j;
}

static int start_export (combine_job *j, int k)
{
  export_opts o;
  char e[300];
  memset (&o, 0, sizeof o);
  o.format = EXPORT_PNG;
  o.max_side = 0;
  o.out_sharpen = EXPORT_SHARP_NONE;
  j->e = export_start (j->ph[k].path, j->ph[k].w, j->ph[k].h, j->ph[k].orientation, j->ph[k].r, j->tmp[k], &o, e, sizeof e);
  if (!j->e)
    {
      snprintf (j->err, sizeof j->err, "%s: %s", fsys_leaf (j->ph[k].path), e);
      return -1;
    }
  j->wrote_tmp[k] = 1;
  return 0;
}

/* The two exports: each on a worker thread when there are any (both at
   once if the two photos together aren't too big), else here, one after
   the other. -1 failed, 0 going, 1 both done. */
#define BOTH_PIXELS (30LL * 1000 * 1000)
static int exports_step (combine_job *j)
{
  int k;
  for (k = 0; k < 2; k++)
    {
      if (j->got[k])
        continue;
      if (j->bg[k])
        {
          int r = export_bg_done (j->bg[k]);
          if (!r)
            continue;
          if (r < 0)
            {
              snprintf (j->err, sizeof j->err, "%s: %s", fsys_leaf (j->ph[k].path),
                        export_error (export_bg_exporter (j->bg[k])));
              return -1;
            }
          export_bg_free (j->bg[k]);
          j->bg[k] = NULL;
          j->got[k] = 1;
          continue;
        }
      if (j->e)
        {
          int r;
          if (j->ek != k)
            continue;
          r = export_step (j->e, 16);
          if (r < 0)
            {
              snprintf (j->err, sizeof j->err, "%s: %s", fsys_leaf (j->ph[k].path), export_error (j->e));
              return -1;
            }
          if (r > 0)
            {
              export_free (j->e);
              j->e = NULL;
              j->got[k] = 1;
            }
          return 0;
        }
      /* Not started. The second waits for the first, unless the first is
         on a worker and there's room for both. */
      if (k == 1 && !j->got[0]
          && (!j->bg[0] || (long long) j->ph[0].w * j->ph[0].h + (long long) j->ph[1].w * j->ph[1].h > BOTH_PIXELS))
        return 0;
      if (start_export (j, k))
        return -1;
      if ((j->bg[k] = export_in_background (j->e)) != NULL)
        j->e = NULL;
      else
        j->ek = k;
      return 0;
    }
  return j->got[0] && j->got[1];
}

static int open_in (combine_job *j, png_in *p, const char *path)
{
  p->f = fopen (path, "rb");
  if (!p->f)
    {
      snprintf (j->err, sizeof j->err, "Can't read back %s", fsys_leaf (path));
      return -1;
    }
  p->png = png_create_read_struct (PNG_LIBPNG_VER_STRING, j, png_fail, png_quiet);
  p->info = p->png ? png_create_info_struct (p->png) : NULL;
  if (!p->info)
    {
      snprintf (j->err, sizeof j->err, "Not enough memory");
      return -1;
    }
  if (setjmp (png_jmpbuf (p->png)))
    return -1;
  png_init_io (p->png, p->f);
  png_read_info (p->png, p->info);
  png_set_strip_16 (p->png);
  png_set_strip_alpha (p->png);
  png_set_gray_to_rgb (p->png);
  png_set_palette_to_rgb (p->png);
  png_read_update_info (p->png, p->info);
  p->w = (int) png_get_image_width (p->png, p->info);
  p->h = (int) png_get_image_height (p->png, p->info);
  if (png_get_rowbytes (p->png, p->info) != (size_t) p->w * 3 || png_get_interlace_type (p->png, p->info) != PNG_INTERLACE_NONE)
    {
      snprintf (j->err, sizeof j->err, "Unexpected PNG from the export");
      return -1;
    }
  return 0;
}

static void close_in (png_in *p)
{
  if (p->png)
    png_destroy_read_struct (&p->png, p->info ? &p->info : NULL, NULL);
  if (p->f)
    fclose (p->f);
  memset (p, 0, sizeof *p);
}

static int open_all (combine_job *j)
{
  if (open_in (j, &j->in[0], j->tmp[0]) || open_in (j, &j->in[1], j->tmp[1]))
    return -1;
  j->w = j->in[0].w;
  j->h = j->in[0].h;
  /* The second centred on the first (a pixel or two either way, as a
     DWARF's starless FITS and stars-only JPEG are). */
  j->ox = (j->w - j->in[1].w) / 2;
  j->oy = (j->h - j->in[1].h) / 2;
  j->ow = j->in[1].w;
  j->oh = j->in[1].h;
  j->row = malloc ((size_t) j->w * 3);
  j->orow = malloc ((size_t) j->in[1].w * 3);
  if (!j->row || !j->orow)
    {
      snprintf (j->err, sizeof j->err, "Not enough memory");
      return -1;
    }
  j->fo = fopen (j->out, "wb");
  if (!j->fo)
    {
      snprintf (j->err, sizeof j->err, "Can't write %s (is the disc locked or full?)", fsys_leaf (j->out));
      return -1;
    }
  j->wrote_out = 1;
  j->po = png_create_write_struct (PNG_LIBPNG_VER_STRING, j, png_fail, png_quiet);
  j->pi = j->po ? png_create_info_struct (j->po) : NULL;
  if (!j->pi)
    {
      snprintf (j->err, sizeof j->err, "Not enough memory");
      return -1;
    }
  if (setjmp (png_jmpbuf (j->po)))
    return -1;
  png_init_io (j->po, j->fo);
  png_set_IHDR (j->po, j->pi, (png_uint_32) j->w, (png_uint_32) j->h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                PNG_COMPRESSION_TYPE_BASE, PNG_FILTER_TYPE_BASE);
  png_set_sRGB_gAMA_and_cHRM (j->po, j->pi, PNG_sRGB_INTENT_PERCEPTUAL);
  png_set_compression_level (j->po, 6);
  png_write_info (j->po, j->pi);
  j->y = 0;
  /* The second's rows above the first's top: passed over. */
  {
    int k;
    if (setjmp (png_jmpbuf (j->in[1].png)))
      return -1;
    for (k = 0; k < -j->oy; k++)
      png_read_row (j->in[1].png, j->orow, NULL);
  }
  return 0;
}

/* One row: the base's, with the second's (where it covers) blended over. */
static int read_row (png_structp png, unsigned char *row)
{
  if (setjmp (png_jmpbuf (png)))
    return -1;
  png_read_row (png, row, NULL);
  return 0;
}

static int write_row (png_structp png, const unsigned char *row)
{
  if (setjmp (png_jmpbuf (png)))
    return -1;
  png_write_row (png, (png_bytep) row);
  return 0;
}

static int blend_row (combine_job *j)
{
  int oy = j->y - j->oy;
  if (read_row (j->in[0].png, j->row))
    return -1;
  if (oy >= 0 && oy < j->oh)
    {
      int x0 = j->ox > 0 ? j->ox : 0, sx = j->ox < 0 ? -j->ox : 0;
      int n = j->ow - sx;
      if (x0 + n > j->w)
        n = j->w - x0;
      if (read_row (j->in[1].png, j->orow))
        return -1;
      if (n > 0)
        combine_blend (j->row + (size_t) x0 * 3, j->orow + (size_t) sx * 3, (size_t) n, j->mode);
    }
  if (write_row (j->po, j->row))
    return -1;
  j->y++;
  return 0;
}

static int finish_out (combine_job *j)
{
  if (setjmp (png_jmpbuf (j->po)))
    return -1;
  png_write_end (j->po, j->pi);
  png_destroy_write_struct (&j->po, &j->pi);
  if (fclose (j->fo) != 0)
    {
      j->fo = NULL;
      snprintf (j->err, sizeof j->err, "Can't write %s (is the disc full?)", fsys_leaf (j->out));
      return -1;
    }
  j->fo = NULL;
  fsys_settype (j->out, FT_PNG);
  return 0;
}

static void tidy (combine_job *j, int failed)
{
  int k;
  if (j->e)
    export_free (j->e);
  j->e = NULL;
  for (k = 0; k < 2; k++)
    {
      export_bg_free (j->bg[k]);       /* (one still going is stopped, and its file removed, on its worker) */
      j->bg[k] = NULL;
      close_in (&j->in[k]);
    }
  if (j->po)
    png_destroy_write_struct (&j->po, &j->pi);
  if (j->fo)
    fclose (j->fo);
  j->fo = NULL;
  for (k = 0; k < 2; k++)
    if (j->wrote_tmp[k])
      {
        remove (j->tmp[k]);
        j->wrote_tmp[k] = 0;
      }
  if (failed && j->wrote_out)
    remove (j->out);
  j->wrote_out = 0;
  free (j->row); free (j->orow);
  j->row = j->orow = NULL;
}

int combine_step (combine_job *j, unsigned (*now) (void), unsigned deadline)
{
  if (!j)
    return -1;
  if (j->phase == PH_DONE)
    return 1;
  do
    {
      switch (j->phase)
        {
        case PH_BASE:
        case PH_OVER:
          {
            int r = exports_step (j);
            if (r < 0)
              goto fail;
            if (r > 0)
              j->phase = PH_OPEN;
            else if (j->bg[0] || j->bg[1])
              {
                if (!j->e)
                  return 0;            /* the workers are at it: back to the desktop */
              }
            break;
          }
        case PH_OPEN:
          if (open_all (j))
            goto fail;
          j->phase = PH_BLEND;
          break;
        case PH_BLEND:
          {
            int n;
            for (n = 0; n < 32 && j->y < j->h; n++)
              if (blend_row (j))
                goto fail;
            if (j->y >= j->h)
              {
                if (finish_out (j))
                  goto fail;
                j->wrote_out = 0;      /* kept */
                tidy (j, 0);
                j->phase = PH_DONE;
                return 1;
              }
            break;
          }
        default:
          return 1;
        }
    }
  while (!now || (int) (now () - deadline) < 0);
  return 0;
fail:
  if (!j->err[0])
    snprintf (j->err, sizeof j->err, "Combining failed");
  tidy (j, 1);
  j->phase = PH_DONE;
  j->err[sizeof j->err - 1] = 0;
  return -1;
}

const char *combine_error (const combine_job *j)
{
  return j ? j->err : "";
}

int combine_progress (const combine_job *j)
{
  if (!j)
    return 0;
  switch (j->phase)
    {
    case PH_BASE:
    case PH_OVER: return (j->got[0] + j->got[1]) * 40 + (j->e ? export_progress (j->e) * 40 / 100 : 0);
    case PH_OPEN: return 80;
    case PH_BLEND: return 80 + (j->h ? j->y * 20 / j->h : 0);
    default: return 100;
    }
}

void combine_size (const combine_job *j, int *w, int *h, int *ox, int *oy, int *ow, int *oh)
{
  *w = j->w; *h = j->h;
  *ox = j->ox; *oy = j->oy;
  *ow = j->ow; *oh = j->oh;
}

void combine_free (combine_job *j)
{
  if (!j)
    return;
  if (j->phase != PH_DONE)
    tidy (j, 1);
  free (j);
}
