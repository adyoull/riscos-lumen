/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* stack.c: see stack.h. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fits.h"
#include "fsys.h"
#include "mt.h"
#include "stack.h"

#define BAND 16                        /* output rows stacked together */
#define MAX_STARS 300
#define MAX_FRAMES 256
#define KAPPA 3.0f                     /* sigma clipping: values this many sigma from the median are left out */

enum { P_BIAS, P_DARK, P_FLATSCAN, P_FLAT, P_STARS, P_MATCH, P_OPEN, P_WARP, P_COMBINE, P_DONE, P_FAILED };
#define FLAT_SCAN_STEP 16              /* every 16th row read to find a flat's level */

typedef struct
{
  stack_frame rep;
  fits_hdr h;
  FILE *f;
  fits_reader *r;
  astro_star *stars;
  int nstars;
  double med[3];              /* its sky in each colour (0-1) */
  astro_xform t;              /* the reference's pixels to this frame's */
  float *win;                 /* rows win_y0... of the frame, linear RGB */
  int win_y0, win_rows, win_cap;
  float *band;                /* its band moved onto the reference */
  int dark_g;                 /* the master dark it has (-1 none) */
} sframe;

/* A frame's exposure, gain and temperature: from its header, or from its
   name (a DWARF's darks: dark_exp_15/000000_gain_50_bin_1_12C_stack_7). */
typedef struct
{
  double exp, gain, temp;
  int has_exp, has_gain, has_temp;
} fsetting;

#define MAX_GROUPS 32

struct stack_job
{
  int phase;
  char err[2400], out[1024], creator[64];
  int nl, nd;
  sframe *fr;
  char (*dark_path)[1024];
  fits_hdr h0;
  int w, h, planes, mosaic, out_planes;
  double lo, hi;              /* every frame read on the first one's scale */
  /* the master darks: the darks in groups of one exposure, gain and
     temperature; a master made of each group some light needs */
  int ng, gcur, gneed, gdone, inexact;
  int *dgroup;                /* each dark's group */
  fsetting gset[MAX_GROUPS];
  int gused[MAX_GROUPS], gcount[MAX_GROUPS];
  uint16_t *gdark[MAX_GROUPS];
  int gk[MAX_FRAMES];         /* the darks of the group being made (indexes) */
  int gnk;
  FILE **df;
  fits_reader **dr;
  uint16_t *drows;
  int dark_row;               /* plane * h + row */
  /* stars: the frame being looked at */
  int k;
  int sub;                    /* 0 open it, 1 its rows, 2 its stars */
  float *plane, *rowbuf, *samples;
  int pw, ph, py;
  size_t ns, scap;
  astro_finder *finder;
  /* stacking */
  int ref, used, y0, wf;      /* the band's first row; the frame being moved */
  int cy;                     /* the row being combined */
  fits_writer *wr;
  float *outrow;              /* the rows combined at once (mt_band_slots of them) */
  long long clipped, values;
  long long sclipped[MT_MAX + 1], svalues[MT_MAX + 1];   /* each band slot's, added up after */
  double exptime;
  /* bias and flats: a master bias (each pixel the bias frames' median),
     taken from the flats (and from the lights when there are no darks);
     a master flat (each pixel the median of the flats, each brought to
     the same level first), kept as each pixel's gain */
  int nf, nb;
  char (*flat_path)[1024], (*bias_path)[1024];
  uint16_t *mbias, *mflat;
  int bk;                     /* the bias or flat being scanned */
  int brow;                   /* plane * h + row being made */
  FILE **bf;
  fits_reader **br;
  uint16_t *brows;
  double *fscale;             /* each flat's level (its mean, less the bias) */
  int bopen;                  /* the readers are open */
};

static void fail (stack_job *j, const char *fmt, const char *a, const char *b)
{
  snprintf (j->err, sizeof j->err, fmt, a ? a : "", b ? b : "");
  j->phase = P_FAILED;
}

static const char *leaf (const char *path)
{
  return fsys_leaf (path);             /* the filing system's idea of a leafname */
}

/* The header of a frame, checked against the first. */
static int frame_header (const char *path, fits_hdr *h, char *err, size_t n)
{
  FILE *f = fopen (path, "rb");
  char e[200];
  if (!f)
    {
      snprintf (err, n, "Can't open %s", path);
      return -1;
    }
  if (fits_read_header (f, h, e, sizeof e))
    {
      snprintf (err, n, "%s isn't a FITS frame Lumen can stack (%s). Stacking works on FITS frames.", leaf (path), e);
      fclose (f);
      return -1;
    }
  fclose (f);
  return 0;
}

static int same_kind (const fits_hdr *a, const fits_hdr *b)
{
  return a->w == b->w && a->h == b->h && a->planes == b->planes && !strcmp (a->bayer, b->bayer);
}

static void describe_kind (const fits_hdr *h, char *out, size_t n)
{
  snprintf (out, n, "%d x %d, %s", h->w, h->h, h->planes == 3 ? "RGB" : h->bayer[0] ? "colour mosaic" : "grey");
}

static double name_number (const char *leafname, const char *key, int *found)
{
  const char *p = strstr (leafname, key);
  char *end;
  double v;
  *found = 0;
  if (!p)
    return 0;
  v = strtod (p + strlen (key), &end);
  if (end == p + strlen (key))
    return 0;
  *found = 1;
  return v;
}

static void setting_of (const char *path, const fits_hdr *h, fsetting *s)
{
  char name[1024], *q;
  int f;
  memset (s, 0, sizeof *s);
  if (h->exptime > 0)
    s->exp = h->exptime, s->has_exp = 1;
  if (h->has_gain)
    s->gain = h->gain, s->has_gain = 1;
  if (h->has_temp)
    s->temp = h->ccdtemp, s->has_temp = 1;
  /* The name: the leaf and the directory it's in, in one */
  snprintf (name, sizeof name, "%s", path);
  for (q = name; *q; q++)
    if (*q == '.' || *q == '/' || *q == ':' || *q == '\\')
      *q = '_';
  if (!s->has_exp)
    {
      s->exp = name_number (name, "exp_", &f);
      s->has_exp = f && s->exp > 0;
    }
  if (!s->has_gain)
    {
      s->gain = name_number (name, "gain_", &f);
      s->has_gain = f;
    }
  if (!s->has_temp)
    {
      /* "_12C_" or "_-3C_" */
      for (q = name; *q; q++)
        if (*q == '_' && (q[1] == '-' || (q[1] >= '0' && q[1] <= '9')))
          {
            char *end;
            double v = strtod (q + 1, &end);
            if (end > q + 1 && *end == 'C' && (end[1] == '_' || end[1] == '\0'))
              {
                s->temp = v;
                s->has_temp = 1;
                break;
              }
          }
    }
}

static int same_setting (const fsetting *a, const fsetting *b)
{
  if (a->has_exp != b->has_exp || a->has_gain != b->has_gain || a->has_temp != b->has_temp)
    return 0;
  if (a->has_exp && fabs (a->exp - b->exp) > 0.01 * (a->exp > b->exp ? a->exp : b->exp))
    return 0;
  if (a->has_gain && fabs (a->gain - b->gain) > 0.5)
    return 0;
  if (a->has_temp && fabs (a->temp - b->temp) >= 0.5)
    return 0;
  return 1;
}

/* How far a dark group is from a light: 0 the same; exposure counts most,
   then gain, then temperature (degrees). */
static double setting_distance (const fsetting *l, const fsetting *d)
{
  double v = 0;
  if (l->has_exp && d->has_exp)
    v += 1000 * fabs (log (l->exp / d->exp));
  if (l->has_gain && d->has_gain)
    v += 10 * fabs (l->gain - d->gain);
  if (l->has_temp && d->has_temp)
    v += fabs (l->temp - d->temp);
  return v;
}

stack_job *stack_start (const char *const *lights, int nl, const char *const *darks, int nd, const char *out,
                        const char *creator, char *err, size_t en)
{
  return stack_start_ex (lights, nl, darks, nd, NULL, 0, NULL, 0, out, creator, err, en);
}

/* The flats' or bias frames' paths kept, each checked against the lights. */
static int calib_frames (stack_job *j, const char *const *paths, int n, char (**keep)[1024], const char *what,
                         char *err, size_t en)
{
  int k;
  if (!n)
    return 0;
  if (n > MAX_FRAMES)
    {
      snprintf (err, en, "Lumen can use at most %d %s at a time.", MAX_FRAMES, what);
      return -1;
    }
  if (!(*keep = calloc ((size_t) n, sizeof **keep)))
    {
      snprintf (err, en, "Not enough memory to stack these frames.");
      return -1;
    }
  for (k = 0; k < n; k++)
    {
      fits_hdr fh;
      snprintf ((*keep)[k], sizeof (*keep)[k], "%s", paths[k]);
      if (frame_header (paths[k], &fh, err, en))
        return -1;
      if (!same_kind (&fh, &j->h0))
        {
          char a[80], b[80];
          describe_kind (&j->h0, a, sizeof a);
          describe_kind (&fh, b, sizeof b);
          snprintf (err, en, "The %.*s %s isn't the same kind of frame as the lights (%s, not %s).",
                    (int) strlen (what) - 1, what, leaf (paths[k]), b, a);
          return -1;
        }
    }
  return 0;
}

stack_job *stack_start_ex (const char *const *lights, int nl, const char *const *darks, int nd,
                           const char *const *flats, int nf, const char *const *bias, int nb,
                           const char *out, const char *creator, char *err, size_t en)
{
  stack_job *j;
  int k;
  if (nl < 2)
    {
      snprintf (err, en, "Stacking needs at least two light frames.");
      return NULL;
    }
  if (nl > MAX_FRAMES || nd > MAX_FRAMES)
    {
      snprintf (err, en, "Lumen can stack at most %d frames at a time.", MAX_FRAMES);
      return NULL;
    }
  j = calloc (1, sizeof *j);
  if (!j || !(j->fr = calloc ((size_t) nl, sizeof *j->fr))
      || (nd && !(j->dark_path = calloc ((size_t) nd, sizeof *j->dark_path))))
    {
      if (j)
        free (j->fr);
      free (j);
      snprintf (err, en, "Not enough memory to stack these frames.");
      return NULL;
    }
  j->nl = nl;
  j->nd = nd;
  snprintf (j->out, sizeof j->out, "%s", out);
  snprintf (j->creator, sizeof j->creator, "%s", creator ? creator : "Lumen");
  for (k = 0; k < nl; k++)
    {
      sframe *s = &j->fr[k];
      snprintf (s->rep.path, sizeof s->rep.path, "%s", lights[k]);
      if (frame_header (lights[k], &s->h, err, en))
        {
          stack_free (j);
          return NULL;
        }
      if (k && !same_kind (&s->h, &j->fr[0].h))
        {
          char a[80], b[80];
          describe_kind (&j->fr[0].h, a, sizeof a);
          describe_kind (&s->h, b, sizeof b);
          snprintf (err, en, "%s isn't the same kind of frame as %s (%s, not %s). The lights must all come from the same camera, at the same size.",
                    leaf (lights[k]), leaf (lights[0]), b, a);
          stack_free (j);
          return NULL;
        }
    }
  j->h0 = j->fr[0].h;
  j->nf = nf;
  j->nb = nb;
  if (calib_frames (j, flats, nf, &j->flat_path, "flats", err, en)
      || calib_frames (j, bias, nb, &j->bias_path, "bias frames", err, en))
    {
      stack_free (j);
      return NULL;
    }
  if (nd && !(j->dgroup = calloc ((size_t) nd, sizeof *j->dgroup)))
    {
      snprintf (err, en, "Not enough memory to stack these frames.");
      stack_free (j);
      return NULL;
    }
  for (k = 0; k < nl; k++)
    j->fr[k].dark_g = -1;
  for (k = 0; k < nd; k++)
    {
      fits_hdr dh;
      fsetting ds;
      int g;
      snprintf (j->dark_path[k], sizeof j->dark_path[k], "%s", darks[k]);
      if (frame_header (darks[k], &dh, err, en))
        {
          stack_free (j);
          return NULL;
        }
      if (!same_kind (&dh, &j->h0))
        {
          char a[80], b[80];
          describe_kind (&j->h0, a, sizeof a);
          describe_kind (&dh, b, sizeof b);
          snprintf (err, en, "The dark %s isn't the same kind of frame as the lights (%s, not %s).", leaf (darks[k]), b, a);
          stack_free (j);
          return NULL;
        }
      setting_of (darks[k], &dh, &ds);
      for (g = 0; g < j->ng && !same_setting (&j->gset[g], &ds); g++)
        ;
      if (g == j->ng)
        {
          if (j->ng == MAX_GROUPS)
            {
              snprintf (err, en, "The darks are at more than %d different exposures, gains and temperatures: drag in fewer.", MAX_GROUPS);
              stack_free (j);
              return NULL;
            }
          j->gset[j->ng++] = ds;
        }
      j->dgroup[k] = g;
      j->gcount[g]++;
    }
  /* Each light its nearest master dark (the darks all alike: the one). */
  for (k = 0; nd && k < nl; k++)
    {
      fsetting ls;
      int g, best = 0;
      double bd = 1e300;
      setting_of (lights[k], &j->fr[k].h, &ls);
      for (g = 0; g < j->ng; g++)
        {
          double d = setting_distance (&ls, &j->gset[g]);
          if (d < bd)
            bd = d, best = g;
        }
      j->fr[k].dark_g = best;
      j->gused[best] = 1;
      {
        const fsetting *d = &j->gset[best];
        char *o = j->fr[k].rep.dark;
        size_t on = sizeof j->fr[k].rep.dark, l;
        snprintf (o, on, "%s", d->has_exp || d->has_gain || d->has_temp ? "" : "the darks");
        if (d->has_exp)
          l = strlen (o), snprintf (o + l, on - l, "%g s", d->exp);
        if (d->has_gain)
          l = strlen (o), snprintf (o + l, on - l, "%sgain %g", o[0] ? ", " : "", d->gain);
        if (d->has_temp)
          l = strlen (o), snprintf (o + l, on - l, "%s%g C", o[0] ? ", " : "", d->temp);
      }
      if (j->ng > 1 && bd >= 1)
        j->inexact++;
    }
  for (k = 0; k < j->ng; k++)
    j->gneed += j->gused[k];
  j->gcur = -1;
  j->w = j->h0.w;
  j->h = j->h0.h;
  j->planes = j->h0.planes;
  j->mosaic = j->h0.bayer[0] != 0;
  j->out_planes = j->planes == 3 || j->mosaic ? 3 : 1;
  /* Every frame read on the first one's scale. */
  {
    FILE *f = fopen (lights[0], "rb");
    fits_reader *r = f ? fits_reader_open (f, &j->h0, 0, err, en) : NULL;
    if (!r)
      {
        if (f)
          fclose (f);
        else
          snprintf (err, en, "%s can't be opened.", fsys_leaf (lights[0]));
        stack_free (j);
        return NULL;
      }
    fits_reader_range (r, &j->lo, &j->hi);
    fits_reader_free (r);
    fclose (f);
  }
  j->phase = nb ? P_BIAS : nd ? P_DARK : nf ? P_FLATSCAN : P_STARS;
  return j;
}

/* --- the master bias and the master flat --- */

static void calib_close (stack_job *j, int n)
{
  int k;
  for (k = 0; j->br && k < n; k++)
    {
      fits_reader_free (j->br[k]);
      if (j->bf[k])
        fclose (j->bf[k]);
      j->br[k] = NULL;
      j->bf[k] = NULL;
    }
  j->bopen = 0;
}

static int calib_open_one (stack_job *j, const char *path, FILE **f, fits_reader **r, const char *what)
{
  fits_hdr h;
  char e[200];
  *f = fopen (path, "rb");
  if (!*f || fits_read_header (*f, &h, e, sizeof e) || !(*r = fits_reader_open (*f, &h, 0, e, sizeof e)))
    {
      if (!*f)
        snprintf (e, sizeof e, "it can't be opened");
      fail (j, what, leaf (path), e);
      return -1;
    }
  fits_reader_set_range (*r, j->lo, j->hi);
  return 0;
}

/* The colour of pixel (x, y) as shown: 0-2 (a mosaic's site, an RGB
   plane), 0 for grey. */
static int colour_at (const stack_job *j, int plane, int x, int y)
{
  const fits_hdr *h = &j->h0;
  if (h->planes == 3)
    return plane;
  if (h->bayer[0])
    {
      char c = h->bayer[((y + h->yoff) & 1) * 2 + ((x + h->xoff) & 1)];
      return c == 'R' ? 0 : c == 'G' ? 1 : 2;
    }
  return 0;
}

/* Medians of n rows (n x w values) into out, a stretch of x at a time on
   every core: each pixel on its own. sub: taken from each first (a
   bias), or NULL; scale: each row divided by it first (a flat's level,
   out then at 32768 for 1), or NULL. */
typedef struct
{
  const uint16_t *rows, *sub;
  const double *scale;
  uint16_t *out;
  int n, w, chunk;
} median_job;

static void median_part (void *arg, int c0, int c1, int slot)
{
  median_job *m = arg;
  int x, a, b, n = m->n, x0 = c0 * m->chunk, x1 = c1 * m->chunk;
  (void) slot;
  if (x1 > m->w)
    x1 = m->w;
  for (x = x0; x < x1; x++)
    {
      float v[MAX_FRAMES];
      for (a = 0; a < n; a++)
        {
          float u = m->rows[(size_t) a * m->w + x];
          if (m->sub)
            u -= m->sub[x];
          if (m->scale)
            u = u * 32768.0f / (float) m->scale[a];
          for (b = a; b > 0 && v[b - 1] > u; b--)
            v[b] = v[b - 1];
          v[b] = u;
        }
      {
        float md = (n & 1 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2])) + 0.5f;
        m->out[x] = (uint16_t) (md < 0 ? 0 : md > 65535 ? 65535 : md);
      }
    }
}

static void median_row (const uint16_t *rows, int n, int w, const uint16_t *sub, const double *scale, uint16_t *out)
{
  median_job m;
  int parts = mt_band_slots () * 4;
  m.rows = rows; m.sub = sub; m.scale = scale; m.out = out; m.n = n; m.w = w;
  m.chunk = (w + parts - 1) / parts;
  if (m.chunk < 1)
    m.chunk = 1;
  mt_bands (median_part, &m, 0, (w + m.chunk - 1) / m.chunk, 1);
}

/* Opens the n calibration frames of paths for reading together. */
static int calib_open (stack_job *j, char (*paths)[1024], int n, const char *what)
{
  int k;
  if (!j->br)
    {
      int most = j->nb > j->nf ? j->nb : j->nf;
      j->br = calloc ((size_t) most, sizeof *j->br);
      j->bf = calloc ((size_t) most, sizeof *j->bf);
      j->brows = malloc ((size_t) most * j->w * sizeof *j->brows);
      if (!j->br || !j->bf || !j->brows)
        {
          fail (j, "Not enough memory for the master bias and flat.%s%s", NULL, NULL);
          return -1;
        }
    }
  for (k = 0; k < n; k++)
    if (calib_open_one (j, paths[k], &j->bf[k], &j->br[k], what))
      return -1;
  j->bopen = 1;
  j->brow = 0;
  return 0;
}

static int calib_rows (stack_job *j, char (*paths)[1024], int n, int p, int y, const char *what)
{
  int k;
  for (k = 0; k < n; k++)
    if (fits_reader_raw_row (j->br[k], p, y, j->brows + (size_t) k * j->w))
      {
        fail (j, what, leaf (paths[k]), "cut short?");
        return -1;
      }
  return 0;
}

/* The master bias: a row at a time. */
static int bias_step (stack_job *j)
{
  int total = j->planes * j->h;
  if (!j->bopen)
    {
      if (!(j->mbias = malloc ((size_t) total * j->w * sizeof *j->mbias)))
        {
          fail (j, "Not enough memory for the master bias.%s%s", NULL, NULL);
          return -1;
        }
      return calib_open (j, j->bias_path, j->nb, "The bias frame %s can't be read: %s");
    }
  if (calib_rows (j, j->bias_path, j->nb, j->brow / j->h, j->brow % j->h, "The bias frame %s can't be read (%s)"))
    return -1;
  median_row (j->brows, j->nb, j->w, NULL, NULL, j->mbias + (size_t) j->brow * j->w);
  if (++j->brow >= total)
    {
      calib_close (j, j->nb);
      j->phase = j->nd ? P_DARK : j->nf ? P_FLATSCAN : P_STARS;
      j->k = 0;
      j->sub = 0;
    }
  return 0;
}

/* Each flat's level: its mean (less the bias), from every 16th row; one
   flat a step. */
static int flatscan_step (stack_job *j)
{
  FILE *f = NULL;
  fits_reader *r = NULL;
  uint16_t *row;
  double sum = 0;
  long long cnt = 0;
  int p, y, x;
  if (!j->fscale && !(j->fscale = calloc ((size_t) j->nf, sizeof *j->fscale)))
    {
      fail (j, "Not enough memory for the master flat.%s%s", NULL, NULL);
      return -1;
    }
  if (!(row = malloc ((size_t) j->w * sizeof *row)))
    {
      fail (j, "Not enough memory for the master flat.%s%s", NULL, NULL);
      return -1;
    }
  if (calib_open_one (j, j->flat_path[j->bk], &f, &r, "The flat %s can't be read: %s"))
    {
      free (row);
      if (f)
        fclose (f);
      return -1;
    }
  for (p = 0; p < j->planes; p++)
    for (y = FLAT_SCAN_STEP / 2; y < j->h; y += FLAT_SCAN_STEP)
      {
        const uint16_t *b = j->mbias ? j->mbias + ((size_t) p * j->h + y) * j->w : NULL;
        if (fits_reader_raw_row (r, p, y, row))
          {
            fits_reader_free (r);
            fclose (f);
            free (row);
            fail (j, "The flat %s can't be read (%s)", leaf (j->flat_path[j->bk]), "cut short?");
            return -1;
          }
        for (x = 0; x < j->w; x++)
          sum += row[x] - (b ? b[x] : 0), cnt++;
      }
  fits_reader_free (r);
  fclose (f);
  free (row);
  j->fscale[j->bk] = cnt && sum > cnt ? sum / cnt : 1;
  if (j->fscale[j->bk] < 64)
    {
      fail (j, "The flat %s is nearly black: flats need light (a bright, even sky or a light panel)%s", leaf (j->flat_path[j->bk]), NULL);
      return -1;
    }
  if (++j->bk >= j->nf)
    {
      j->bk = 0;
      j->phase = P_FLAT;
    }
  return 0;
}

/* The master flat: each pixel the median of the flats (less the bias,
   each brought to the same level), a row at a time; then each colour's
   mean found and every pixel turned into its gain (mean / value). */
static int flat_step (stack_job *j)
{
  int total = j->planes * j->h;
  if (!j->bopen)
    {
      if (!(j->mflat = malloc ((size_t) total * j->w * sizeof *j->mflat)))
        {
          fail (j, "Not enough memory for the master flat.%s%s", NULL, NULL);
          return -1;
        }
      return calib_open (j, j->flat_path, j->nf, "The flat %s can't be read: %s");
    }
  {
    int p = j->brow / j->h, y = j->brow % j->h;
    if (calib_rows (j, j->flat_path, j->nf, p, y, "The flat %s can't be read (%s)"))
      return -1;
    median_row (j->brows, j->nf, j->w, j->mbias ? j->mbias + (size_t) j->brow * j->w : NULL, j->fscale,
                j->mflat + (size_t) j->brow * j->w);
  }
  if (++j->brow >= total)
    {
      double sum[3] = { 0, 0, 0 }, mean[3];
      long long n[3] = { 0, 0, 0 };
      int p, y, x, c;
      calib_close (j, j->nf);
      for (p = 0; p < j->planes; p++)
        for (y = 0; y < j->h; y++)
          {
            const uint16_t *m = j->mflat + ((size_t) p * j->h + y) * j->w;
            for (x = 0; x < j->w; x++)
              {
                c = colour_at (j, p, x, y);
                sum[c] += m[x];
                n[c]++;
              }
          }
      for (c = 0; c < 3; c++)
        mean[c] = n[c] ? sum[c] / n[c] : 32768;
      for (p = 0; p < j->planes; p++)
        for (y = 0; y < j->h; y++)
          {
            uint16_t *m = j->mflat + ((size_t) p * j->h + y) * j->w;
            for (x = 0; x < j->w; x++)
              {
                double v = m[x], lim = mean[colour_at (j, p, x, y)];
                double g = v > 0.1 * lim ? lim / v : 10;   /* (a dead pixel: kept within reason) */
                m[x] = (uint16_t) (g * FITS_FLAT_ONE + 0.5);
              }
          }
      j->phase = P_STARS;
      j->k = 0;
      j->sub = 0;
    }
  return 0;
}

/* --- the master dark --- */

static void dark_close (stack_job *j)
{
  int k;
  for (k = 0; j->dr && k < j->gnk; k++)
    {
      fits_reader_free (j->dr[k]);
      if (j->df[k])
        fclose (j->df[k]);
      j->dr[k] = NULL;
      j->df[k] = NULL;
    }
  j->gnk = 0;
}

/* The master darks, one group at a time, a row at a time. */
static int dark_step (stack_job *j)
{
  int k, w = j->w, total = j->planes * j->h, nd;
  if (j->gcur < 0 || j->dark_row >= total)
    {
      char e[200];
      /* The next group a light needs. */
      dark_close (j);
      if (j->gcur >= 0)
        j->gdone++;
      do
        j->gcur++;
      while (j->gcur < j->ng && !j->gused[j->gcur]);
      if (j->gcur >= j->ng)
        {
          free (j->dr); free (j->df); free (j->drows);
          j->dr = NULL; j->df = NULL; j->drows = NULL;
          j->phase = j->nf ? P_FLATSCAN : P_STARS;
          j->k = 0;
          j->sub = 0;
          return 0;
        }
      if (!j->dr)
        {
          j->dr = calloc ((size_t) j->nd, sizeof *j->dr);
          j->df = calloc ((size_t) j->nd, sizeof *j->df);
          j->drows = malloc ((size_t) j->nd * w * sizeof *j->drows);
        }
      j->gdark[j->gcur] = malloc ((size_t) total * w * sizeof (uint16_t));
      if (!j->dr || !j->df || !j->drows || !j->gdark[j->gcur])
        {
          fail (j, "Not enough memory for the master dark.%s%s", NULL, NULL);
          return -1;
        }
      for (k = 0; k < j->nd; k++)
        if (j->dgroup[k] == j->gcur)
          {
            fits_hdr h;
            int i = j->gnk;
            j->gk[j->gnk++] = k;
            j->df[i] = fopen (j->dark_path[k], "rb");
            if (!j->df[i] || fits_read_header (j->df[i], &h, e, sizeof e)
                || !(j->dr[i] = fits_reader_open (j->df[i], &h, 0, e, sizeof e)))
              {
                if (!j->df[i])
                  snprintf (e, sizeof e, "it can't be opened");
                fail (j, "The dark %s can't be read: %s", leaf (j->dark_path[k]), e);
                return -1;
              }
            fits_reader_set_range (j->dr[i], j->lo, j->hi);
          }
      j->dark_row = 0;
      return 0;
    }
  /* One row: each pixel the median of the group's darks. */
  {
    int p = j->dark_row / j->h, y = j->dark_row % j->h;
    uint16_t *o = j->gdark[j->gcur] + (size_t) j->dark_row * w;
    nd = j->gnk;
    for (k = 0; k < nd; k++)
      if (fits_reader_raw_row (j->dr[k], p, y, j->drows + (size_t) k * w))
        {
          fail (j, "The dark %s can't be read (cut short?)%s", leaf (j->dark_path[j->gk[k]]), NULL);
          return -1;
        }
    median_row (j->drows, nd, w, NULL, NULL, o);   /* on every core */
  }
  j->dark_row++;
  return 0;
}

/* --- each light's stars --- */

static int open_frame (stack_job *j, sframe *s, int half)
{
  char e[200];
  s->f = fopen (s->rep.path, "rb");
  if (!s->f)
    {
      fail (j, "%s can't be opened%s", leaf (s->rep.path), NULL);
      return -1;
    }
  if (!(s->r = fits_reader_open (s->f, &s->h, half, e, sizeof e)))
    {
      fclose (s->f);
      s->f = NULL;
      fail (j, "%s can't be read: %s", leaf (s->rep.path), e);
      return -1;
    }
  /* Rows are read here and there: unbuffered, each is one read. */
  setvbuf (s->f, NULL, _IONBF, 0);
  fits_reader_set_range (s->r, j->lo, j->hi);
  /* Calibrated: the dark taken away (or the bias, without darks), then
     the flat's gains. */
  if (s->dark_g >= 0 && j->gdark[s->dark_g])
    fits_reader_set_dark (s->r, j->gdark[s->dark_g]);
  else if (j->mbias)
    fits_reader_set_dark (s->r, j->mbias);
  if (j->mflat)
    fits_reader_set_flat (s->r, j->mflat);
  return 0;
}

static void close_frame (sframe *s)
{
  fits_reader_free (s->r);
  s->r = NULL;
  if (s->f)
    fclose (s->f);
  s->f = NULL;
}

static int cmp_d (const void *a, const void *b)
{
  float x = *(const float *) a, y = *(const float *) b;
  return x < y ? -1 : x > y;
}

static int stars_step (stack_job *j)
{
  sframe *s = &j->fr[j->k];
  int x, w = j->w;
  switch (j->sub)
    {
    case 0:
      /* A mosaic read 2 x 2 to a pixel (a hot pixel stays one pixel);
         others binned 2 x 2 here. */
      if (open_frame (j, s, j->mosaic))
        return -1;
      j->pw = w / 2;
      j->ph = j->h / 2;
      j->py = 0;
      j->plane = malloc ((size_t) j->pw * j->ph * sizeof *j->plane);
      j->rowbuf = malloc ((size_t) w * 3 * 2 * sizeof *j->rowbuf);
      j->scap = (size_t) (j->pw / 4 + 1) * (j->ph / 4 + 1);
      j->samples = malloc (j->scap * 3 * sizeof *j->samples);
      j->ns = 0;
      if (!j->plane || !j->rowbuf || !j->samples)
        {
          fail (j, "Not enough memory to look for stars%s%s", NULL, NULL);
          return -1;
        }
      j->sub = 1;
      return 0;
    case 1:
      {
        float *o = j->plane + (size_t) j->py * j->pw;
        if (j->mosaic)
          {
            if (fits_reader_row_linear (s->r, j->py, j->rowbuf))
              goto unreadable;
            for (x = 0; x < j->pw; x++)
              o[x] = (j->rowbuf[3 * x] + j->rowbuf[3 * x + 1] + j->rowbuf[3 * x + 2]) / 3;
          }
        else
          {
            float *a = j->rowbuf, *b = j->rowbuf + (size_t) w * 3;
            if (fits_reader_row_linear (s->r, 2 * j->py, a) || fits_reader_row_linear (s->r, 2 * j->py + 1, b))
              goto unreadable;
            for (x = 0; x < j->pw; x++)
              {
                int c;
                float sum = 0;
                for (c = 0; c < 3; c++)
                  {
                    a[6 * x + c] = (a[6 * x + c] + a[6 * x + 3 + c] + b[6 * x + c] + b[6 * x + 3 + c]) / 4;
                    sum += a[6 * x + c];
                  }
                o[x] = sum / 3;
              }
            /* Its colours where the sampling below looks for them. */
            for (x = 0; x < j->pw; x++)
              memmove (a + 3 * x, a + 6 * x, 3 * sizeof *a);
          }
        if (!(j->py & 3))
          for (x = 0; x < j->pw && j->ns < j->scap; x += 4)
            {
              const float *q = j->rowbuf + 3 * x;
              if (q[0] == q[0] && q[1] == q[1] && q[2] == q[2])
                {
                  j->samples[j->ns] = q[0];
                  j->samples[j->scap + j->ns] = q[1];
                  j->samples[2 * j->scap + j->ns] = q[2];
                  j->ns++;
                }
            }
        if (++j->py >= j->ph)
          {
            astro_plane pl;
            pl.w = j->pw; pl.h = j->ph; pl.px = j->plane; pl.scale = 2;
            close_frame (s);
            j->finder = astro_find_begin (&pl, 0);
            if (!j->finder)
              {
                fail (j, "Not enough memory to look for stars%s%s", NULL, NULL);
                return -1;
              }
            j->sub = 2;
          }
        return 0;
      }
    default:
      if (!astro_find_step (j->finder, 16))
        return 0;
      {
        astro_stats st;
        int c;
        s->stars = malloc (MAX_STARS * sizeof *s->stars);
        if (!s->stars)
          {
            fail (j, "Not enough memory to look for stars%s%s", NULL, NULL);
            return -1;
          }
        s->nstars = astro_find_end (j->finder, s->stars, MAX_STARS, &st);
        if (s->nstars < 0)
          s->nstars = 0;
        s->rep.stars = s->nstars;
        astro_find_free (j->finder);
        j->finder = NULL;
        for (c = 0; c < 3; c++)
          {
            float *v = j->samples + (size_t) c * j->scap;
            qsort (v, j->ns, sizeof *v, cmp_d);
            s->med[c] = j->ns ? v[j->ns / 2] : 0;
          }
        free (j->plane); free (j->rowbuf); free (j->samples);
        j->plane = j->rowbuf = j->samples = NULL;
        j->sub = 0;
        if (++j->k >= j->nl)
          j->phase = P_MATCH;
      }
      return 0;
    }
unreadable:
  fail (j, "%s can't be read (cut short?)%s", leaf (s->rep.path), NULL);
  return -1;
}

/* --- lining up --- */

static int match_all (stack_job *j)
{
  int k, best = 0;
  sframe *r;
  for (k = 1; k < j->nl; k++)
    if (j->fr[k].nstars > j->fr[best].nstars)
      best = k;
  j->ref = best;
  r = &j->fr[best];
  if (r->nstars < 3)
    {
      fail (j, "Too few stars to line the frames up (%s has the most, %s).", leaf (r->rep.path),
            r->nstars == 1 ? "one" : r->nstars == 2 ? "two" : "none");
      return -1;
    }
  r->t = astro_identity ();
  r->rep.used = r->rep.reference = 1;
  r->rep.pairs = r->nstars;
  j->used = 1;
  for (k = 0; k < j->nl; k++)
    {
      sframe *s = &j->fr[k];
      astro_fit fit;
      if (k == best)
        continue;
      if (s->nstars < 3)
        snprintf (s->rep.why, sizeof s->rep.why, "only %d star%s found (cloud, or out of focus?)", s->nstars,
                  s->nstars == 1 ? "" : "s");
      else if (astro_match (r->stars, r->nstars, s->stars, s->nstars, &s->t, &fit))
        snprintf (s->rep.why, sizeof s->rep.why, "its stars don't match the reference's (%d found)", s->nstars);
      else
        {
          s->rep.used = 1;
          s->rep.pairs = fit.pairs;
          s->rep.rms = fit.rms;
          s->rep.angle = fit.angle;
          s->rep.dx = s->t.tx;
          s->rep.dy = s->t.ty;
          j->used++;
        }
    }
  if (j->used < 2)
    {
      fail (j, "None of the other frames could be lined up with %s.%s", leaf (r->rep.path), NULL);
      return -1;
    }
  j->phase = P_OPEN;
  return 0;
}

/* --- stacking --- */

/* The rows of frame s that the band y0..y1-1 needs. */
static void rows_needed (const stack_job *j, const sframe *s, int y0, int y1, int *s0, int *s1)
{
  double lo = 1e30, hi = -1e30;
  int k;
  for (k = 0; k < 4; k++)
    {
      double x = k & 1 ? j->w - 1 : 0, y = k & 2 ? y1 - 1 : y0, u, v;
      astro_apply (&s->t, x, y, &u, &v);
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
  *s0 = (int) floor (lo) - 2;
  *s1 = (int) ceil (hi) + 3;
  if (*s0 < 0) *s0 = 0;
  if (*s1 > j->h) *s1 = j->h;
}

static int open_all (stack_job *j)
{
  int k;
  char cards[12][84];
  const char *cp[13];
  int nc = 0;
  for (k = 0; k < j->nl; k++)
    {
      sframe *s = &j->fr[k];
      double span;
      if (!s->rep.used)
        continue;
      if (open_frame (j, s, 0))
        return -1;
      span = (BAND - 1) * fabs (s->t.a) + (j->w - 1) * fabs (s->t.b) + (BAND - 1) * fabs (s->t.b) + 8;
      s->win_cap = (int) ceil (span) + 1;
      if (s->win_cap > j->h)
        s->win_cap = j->h;
      s->win = malloc ((size_t) s->win_cap * j->w * 3 * sizeof *s->win);
      s->band = malloc ((size_t) BAND * j->w * 3 * sizeof *s->band);
      s->win_rows = 0;
      if (!s->win || !s->band)
        {
          char mb[16];
          snprintf (mb, sizeof mb, "%d", (int) (((size_t) (s->win_cap + BAND) * j->w * 12) >> 20) + 1);
          fail (j, "Not enough memory to stack these frames: each needs about %s MB while stacking. Stack fewer frames at a time, or quit other programs.%s", mb, NULL);
          return -1;
        }
      j->exptime += s->h.exptime;
    }
  j->outrow = malloc ((size_t) (MT_MAX + 1) * j->w * 3 * sizeof *j->outrow);
  if (!j->outrow)
    {
      fail (j, "Not enough memory to stack these frames.%s%s", NULL, NULL);
      return -1;
    }
  {
    const fits_hdr *r = &j->fr[j->ref].h;
    if (r->object[0]) snprintf (cards[nc++], 84, "OBJECT  = '%.60s'", r->object);
    if (r->telescop[0]) snprintf (cards[nc++], 84, "TELESCOP= '%.60s'", r->telescop);
    if (r->instrume[0]) snprintf (cards[nc++], 84, "INSTRUME= '%.60s'", r->instrume);
    if (r->filter[0]) snprintf (cards[nc++], 84, "FILTER  = '%.60s'", r->filter);
    if (r->date_obs[0]) snprintf (cards[nc++], 84, "DATE-OBS= '%.30s'", r->date_obs);
    if (r->focal > 0) snprintf (cards[nc++], 84, "FOCALLEN= %20g", r->focal);
    if (r->iso > 0) snprintf (cards[nc++], 84, "ISOSPEED= %20d", r->iso);
    if (j->exptime > 0) snprintf (cards[nc++], 84, "EXPTIME = %20g / seconds, all frames stacked", j->exptime);
    snprintf (cards[nc++], 84, "STACKCNT= %20d / frames stacked", j->used);
    snprintf (cards[nc++], 84, "IMAGETYP= 'Stacked light'");
    snprintf (cards[nc++], 84, "CREATOR = '%.60s'", j->creator);
    if (r->geo)
      {
        snprintf (cards[nc++], 84, "SITELAT = %20.7f", r->lat / 1e7);
        if (nc < 12)
          snprintf (cards[nc++], 84, "SITELONG= %20.7f", r->lon / 1e7);
      }
    for (k = 0; k < nc; k++)
      cp[k] = cards[k];
    cp[nc] = NULL;
  }
  {
    char e[300];
    j->wr = fits_writer_open (j->out, j->w, j->h, j->out_planes, -32, cp, e, sizeof e);
    if (!j->wr)
      {
        fail (j, "%s%s", e, NULL);
        return -1;
      }
  }
  j->y0 = 0;
  j->wf = 0;
  j->phase = P_WARP;
  return 0;
}

/* Frame s's rows s0..s1-1 in its window: those it has kept, the rest read. */
static int load_window (stack_job *j, sframe *s, int s0, int s1)
{
  size_t stride = (size_t) j->w * 3;
  int y, keep0 = s->win_rows ? s->win_y0 : 0, keep1 = s->win_rows ? s->win_y0 + s->win_rows : 0;
  int lo = s0 > keep0 ? s0 : keep0, hi = s1 < keep1 ? s1 : keep1;
  if (s1 - s0 > s->win_cap)
    s1 = s0 + s->win_cap;
  if (hi > lo)
    memmove (s->win + (size_t) (lo - s0) * stride, s->win + (size_t) (lo - s->win_y0) * stride,
             (size_t) (hi - lo) * stride * sizeof (float));
  /* The rows it hasn't got, in the order they come in the file's reading. */
  for (y = s0; y < s1; y++)
    if (y < lo || y >= hi)
      if (fits_reader_row_linear (s->r, y, s->win + (size_t) (y - s0) * stride))
        return -1;
  s->win_y0 = s0;
  s->win_rows = s1 - s0;
  return 0;
}

/* Moving a frame's band onto the reference, rows shared out across the
   cores (each row on its own). */
typedef struct
{
  const astro_img *src;
  const astro_xform *t;
  astro_img *dst;
} warp_job;

static void warp_part (void *arg, int y0, int y1, int slot)
{
  warp_job *wj = arg;
  (void) slot;
  astro_warp (wj->src, wj->t, wj->dst, y0, y1);
}

static int warp_step (stack_job *j)
{
  int y1 = j->y0 + BAND < j->h ? j->y0 + BAND : j->h;
  sframe *s;
  while (j->wf < j->nl && !j->fr[j->wf].rep.used)
    j->wf++;
  if (j->wf >= j->nl)
    {
      j->phase = P_COMBINE;
      j->cy = j->y0;
      return 0;
    }
  s = &j->fr[j->wf];
  {
    int s0, s1;
    astro_img src, dst;
    rows_needed (j, s, j->y0, y1, &s0, &s1);
    if (s1 <= s0)
      {
        size_t k, n = (size_t) (y1 - j->y0) * j->w * 3;
        for (k = 0; k < n; k++)
          s->band[k] = NAN;
      }
    else
      {
        if (load_window (j, s, s0, s1))
          {
            fail (j, "%s can't be read (cut short?)%s", leaf (s->rep.path), NULL);
            return -1;
          }
        src.w = j->w; src.h = j->h; src.ch = 3; src.px = s->win; src.y0 = s->win_y0; src.rows = s->win_rows;
        dst.w = j->w; dst.h = j->h; dst.ch = 3; dst.px = s->band; dst.y0 = j->y0; dst.rows = y1 - j->y0;
        {
          warp_job wj = { &src, &s->t, &dst };
          mt_bands (warp_part, &wj, j->y0, y1, 2);
        }
      }
  }
  j->wf++;
  return 0;
}

/* One row: each pixel the frames' average, sigma-clipped (Winsorized),
   into out. */
static void combine_row (stack_job *j, int cy, float *outrow, int slot)
{
  int w = j->w, x, c, k, nl = j->nl, oc = j->out_planes;
  size_t off = (size_t) (cy - j->y0) * w * 3;
  const sframe *ref = &j->fr[j->ref];
  long long clipped = 0, values = 0;
  for (x = 0; x < w; x++)
    for (c = 0; c < oc; c++)
      {
        float v[MAX_FRAMES], m, sd, sum = 0, s2 = 0;
        int n = 0, i, a, kept = 0, it;
        for (k = 0; k < nl; k++)
          if (j->fr[k].rep.used)
            {
              float u = j->fr[k].band[off + (size_t) x * 3 + c];
              if (u == u)
                {
                  /* The frame's sky brought to the reference's. */
                  u += (float) (ref->med[c] - j->fr[k].med[c]);
                  for (a = n; a > 0 && v[a - 1] > u; a--)
                    v[a] = v[a - 1];
                  v[a] = u;
                  n++;
                }
            }
        if (!n)
          {
            outrow[(size_t) x * oc + c] = NAN;
            continue;
          }
        m = n & 1 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
        for (i = 0; i < n; i++)
          sum += v[i], s2 += v[i] * v[i];
        sd = n > 1 ? sqrtf (fmaxf (0, (s2 - sum * sum / n) / (n - 1))) : 0;
        /* Winsorized: the outliers pulled in to 1.5 sigma, the spread
           worked out again, until it settles. */
        for (it = 0; it < 5 && n > 2 && sd > 0; it++)
          {
            float lo = m - 1.5f * sd, hi = m + 1.5f * sd, ws = 0, ws2 = 0, nsd;
            for (i = 0; i < n; i++)
              {
                float u = v[i] < lo ? lo : v[i] > hi ? hi : v[i];
                ws += u, ws2 += u * u;
              }
            nsd = 1.134f * sqrtf (fmaxf (0, (ws2 - ws * ws / n) / (n - 1)));
            if (fabsf (nsd - sd) < 5e-4f * sd)
              {
                sd = nsd;
                break;
              }
            sd = nsd;
          }
        sum = 0;
        for (i = 0; i < n; i++)
          if (n < 3 || fabsf (v[i] - m) <= KAPPA * sd)
            sum += v[i], kept++;
        clipped += n - kept;
        values += n;
        outrow[(size_t) x * oc + c] = kept ? sum / kept : m;
      }
  j->sclipped[slot] += clipped;
  j->svalues[slot] += values;
}

static void combine_part (void *arg, int y0, int y1, int slot)
{
  stack_job *j = arg;
  int y;
  for (y = y0; y < y1; y++)
    combine_row (j, y, j->outrow + (size_t) (y - j->cy) * j->w * j->out_planes, slot);
}

/* As many rows as there are cores, combined at once (one row a step
   without MWC: the desktop waits no longer either way). */
static int combine_step (stack_job *j)
{
  int k, nl = j->nl, n = mt_band_slots (), y1, y;
  int band_end = j->y0 + BAND < j->h ? j->y0 + BAND : j->h;
  if (n > MT_MAX + 1)
    n = MT_MAX + 1;
  y1 = j->cy + n < band_end ? j->cy + n : band_end;
  mt_bands (combine_part, j, j->cy, y1, 1);
  for (k = 0; k <= MT_MAX; k++)
    {
      j->clipped += j->sclipped[k];
      j->values += j->svalues[k];
      j->sclipped[k] = j->svalues[k] = 0;
    }
  for (y = j->cy; y < y1; y++)
    if (fits_writer_row (j->wr, y, j->outrow + (size_t) (y - j->cy) * j->w * j->out_planes))
      {
        fail (j, "Can't write %s (is the disc full?)%s", leaf (j->out), NULL);
        return -1;
      }
  j->cy = y1;
  if (j->cy >= band_end)
    {
      j->y0 += BAND;
      j->wf = 0;
      if (j->y0 >= j->h)
        {
          int rc = fits_writer_close (j->wr);
          j->wr = NULL;
          if (rc)
            {
              fail (j, "Can't write %s (is the disc full?)%s", leaf (j->out), NULL);
              return -1;
            }
          for (k = 0; k < nl; k++)
            close_frame (&j->fr[k]);
          j->phase = P_DONE;
        }
      else
        j->phase = P_WARP;
    }
  return 0;
}

int stack_step (stack_job *j, unsigned (*now) (void), unsigned deadline)
{
  do
    {
      int rc = 0;
      switch (j->phase)
        {
        case P_BIAS: rc = bias_step (j); break;
        case P_DARK: rc = dark_step (j); break;
        case P_FLATSCAN: rc = flatscan_step (j); break;
        case P_FLAT: rc = flat_step (j); break;
        case P_STARS: rc = stars_step (j); break;
        case P_MATCH: rc = match_all (j); break;
        case P_OPEN: rc = open_all (j); break;
        case P_WARP: rc = warp_step (j); break;
        case P_COMBINE: rc = combine_step (j); break;
        case P_DONE: return 1;
        default: return -1;
        }
      if (rc < 0 || j->phase == P_FAILED)
        {
          j->phase = P_FAILED;
          if (j->wr)
            {
              fits_writer_close (j->wr);
              j->wr = NULL;
            }
          fsys_remove_unfinished (j->out);
          return -1;
        }
    }
  while ((int) (deadline - now ()) > 0);
  return j->phase == P_DONE ? 1 : 0;
}

const char *stack_error (const stack_job *j)
{
  return j->err;
}

int stack_progress (const stack_job *j, char *what, size_t n)
{
  /* Bias, darks and flats a tenth each, stars four tenths, stacking the rest. */
  double bias = j->nb ? 5 : 0, dark = j->nd ? 10 : 0, flat = j->nf ? 10 : 0, cal = bias + dark + flat;
  double stars = 40, pct = 0;
  switch (j->phase)
    {
    case P_BIAS:
      pct = bias * j->brow / (j->planes * j->h + 1);
      snprintf (what, n, "Stacking: making the master bias from %d frame%s", j->nb, j->nb == 1 ? "" : "s");
      break;
    case P_FLATSCAN:
    case P_FLAT:
      pct = bias + dark + flat * (j->phase == P_FLATSCAN ? 0.2 * j->bk / (j->nf ? j->nf : 1)
                                  : 0.2 + 0.8 * j->brow / (j->planes * j->h + 1));
      snprintf (what, n, "Stacking: making the master flat from %d flat%s", j->nf, j->nf == 1 ? "" : "s");
      break;
    case P_DARK:
      pct = bias + dark * (j->gdone + (double) j->dark_row / (j->planes * j->h + 1)) / (j->gneed ? j->gneed : 1);
      if (j->gneed > 1)
        snprintf (what, n, "Stacking: making master dark %d of %d", j->gdone + 1, j->gneed);
      else
        snprintf (what, n, "Stacking: making the master dark from %d dark%s", j->nd, j->nd == 1 ? "" : "s");
      break;
    case P_STARS:
      pct = cal + stars * (j->k + (j->sub == 1 ? 0.7 * j->py / (j->ph + 1) : j->sub == 2 ? 0.8 : 0)) / j->nl;
      snprintf (what, n, "Stacking: finding the stars in frame %d of %d", j->k + 1, j->nl);
      break;
    case P_MATCH:
    case P_OPEN:
      pct = cal + stars;
      snprintf (what, n, "Stacking: lining up the frames");
      break;
    case P_WARP:
    case P_COMBINE:
      pct = cal + stars + (100 - cal - stars) * j->y0 / j->h;
      snprintf (what, n, "Stacking %d frames: row %d of %d", j->used, j->y0, j->h);
      break;
    case P_DONE:
      pct = 100;
      snprintf (what, n, "Stacked %d frames", j->used);
      break;
    default:
      snprintf (what, n, "Stacking failed");
    }
  return (int) pct;
}

int stack_frames (const stack_job *j, const stack_frame **frames)
{
  static stack_frame *list;
  static int cap;
  int k;
  if (cap < j->nl)
    {
      free (list);
      list = malloc ((size_t) j->nl * sizeof *list);
      cap = list ? j->nl : 0;
    }
  if (!list)
    return 0;
  for (k = 0; k < j->nl; k++)
    list[k] = j->fr[k].rep;
  *frames = list;
  return j->nl;
}

void stack_summary (const stack_job *j, char *out, size_t n)
{
  int left = j->nl - j->used;
  double pct = j->values ? 100.0 * j->clipped / j->values : 0;
  if (j->phase != P_DONE)
    {
      snprintf (out, n, "%s", j->phase == P_FAILED ? j->err : "Not finished.");
      return;
    }
  if (j->nd && j->gneed > 1)
    snprintf (out, n, "%d of %d frames stacked, each with the master dark nearest its exposure, gain and temperature (%d masters from %d darks), lined up to %s; %.1f%% of values left out by sigma clipping.",
              j->used, j->nl, j->gneed, j->nd, leaf (j->fr[j->ref].rep.path), pct);
  else if (j->nd)
    snprintf (out, n, "%d of %d frames stacked, with a master dark from %d dark%s, lined up to %s; %.1f%% of values left out by sigma clipping.",
              j->used, j->nl, j->gcount[j->fr[0].dark_g >= 0 ? j->fr[0].dark_g : 0], j->gcount[j->fr[0].dark_g >= 0 ? j->fr[0].dark_g : 0] == 1 ? "" : "s",
              leaf (j->fr[j->ref].rep.path), pct);
  else
    snprintf (out, n, "%d of %d frames stacked (no darks), lined up to %s; %.1f%% of values left out by sigma clipping.",
              j->used, j->nl, leaf (j->fr[j->ref].rep.path), pct);
  if (j->nb || j->nf)
    {
      size_t len = strlen (out);
      if (j->nb && j->nf)
        snprintf (out + len, n - len, " Calibrated with a master bias from %d frame%s and a master flat from %d flat%s.",
                  j->nb, j->nb == 1 ? "" : "s", j->nf, j->nf == 1 ? "" : "s");
      else if (j->nb)
        snprintf (out + len, n - len, " Calibrated with a master bias from %d frame%s.", j->nb, j->nb == 1 ? "" : "s");
      else
        snprintf (out + len, n - len, " Calibrated with a master flat from %d flat%s.", j->nf, j->nf == 1 ? "" : "s");
    }
  if (left)
    {
      size_t len = strlen (out);
      snprintf (out + len, n - len, " %d left out: see the list.", left);
    }
  if (j->inexact)
    {
      size_t len = strlen (out);
      snprintf (out + len, n - len, " %d frame%s had no dark at %s exposure, gain and temperature: the nearest was used.",
                j->inexact, j->inexact == 1 ? "" : "s", j->inexact == 1 ? "its" : "their");
    }
}

const char *stack_output (const stack_job *j)
{
  return j->out;
}

void stack_free (stack_job *j)
{
  int k;
  if (!j)
    return;
  if (j->wr)
    {
      fits_writer_close (j->wr);
      fsys_remove_unfinished (j->out);
    }
  if (j->phase != P_DONE && j->phase != P_FAILED && j->phase >= P_WARP)
    fsys_remove_unfinished (j->out);
  for (k = 0; j->fr && k < j->nl; k++)
    {
      close_frame (&j->fr[k]);
      free (j->fr[k].stars);
      free (j->fr[k].win);
      free (j->fr[k].band);
    }
  if (j->dr && j->df)
    dark_close (j);
  free (j->dr); free (j->df); free (j->drows);
  for (k = 0; k < MAX_GROUPS; k++)
    free (j->gdark[k]);
  free (j->dgroup);
  astro_find_free (j->finder);
  free (j->plane); free (j->rowbuf); free (j->samples);
  free (j->outrow);
  if (j->bopen)
    calib_close (j, j->nb > j->nf ? j->nb : j->nf);
  free (j->br); free (j->bf); free (j->brows);
  free (j->mbias); free (j->mflat); free (j->fscale);
  free (j->flat_path); free (j->bias_path);
  free (j->dark_path);
  free (j->fr);
  free (j);
}
