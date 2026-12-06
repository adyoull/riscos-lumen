/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* retouch.c: see retouch.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "retouch.h"
#include "simd.h"
#include "mt.h"

#define PI 3.14159265358979
#define MASK_GRID_MAX 2048             /* a mask's coverage: cells across the longer side, at most */

/* A picture's pixels, w x h, channel values 0..maxv: all of a picture of
   fw x fh (ox = oy = 0), or a part of it, its top left at (ox, oy) (a
   part: retouch_part_make). get and put go by where a pixel is in the
   whole picture (the spots work so); the rest go by where it is in the
   pixels held (lin_px, put_px), and by the whole picture's size and
   places for what is in fractions of it (shapes, grids, how big things
   are). */
typedef struct pic pic;
struct pic
{
  int w, h, maxv;
  int fw, fh, ox, oy;
  double (*get) (const pic *p, int x, int y, int c);
  void (*put) (const pic *p, int x, int y, int c, double v);
  void *img;
  const float *haze;                   /* a part: the whole picture's haze colour (dehaze); NULL: found */
  const unsigned char *spot_on;        /* a part: the spots that reach it (the rest left out); NULL: all */
};

static int clampi (int v, int lo, int hi)
{
  return v < lo ? lo : v > hi ? hi : v;
}

/* (x, y) of the whole picture in the pixels held, kept to them. */
static inline size_t pic_at (const pic *p, int x, int y)
{
  return (size_t) clampi (y - p->oy, 0, p->h - 1) * p->w + clampi (x - p->ox, 0, p->w - 1);
}

static inline int pic_has (const pic *p, int x, int y)
{
  return x >= p->ox && y >= p->oy && x < p->ox + p->w && y < p->oy + p->h;
}

static double get8 (const pic *p, int x, int y, int c)
{
  return ((const unsigned char *) p->img)[pic_at (p, x, y) * 3 + c];
}

static void put8 (const pic *p, int x, int y, int c, double v)
{
  if (pic_has (p, x, y))
    ((unsigned char *) p->img)[pic_at (p, x, y) * 3 + c] = (unsigned char) (v < 0 ? 0 : v > 255 ? 255 : v + 0.5);
}

static double get16 (const pic *p, int x, int y, int c)
{
  return ((const uint16_t *) p->img)[pic_at (p, x, y) * 3 + c];
}

static void put16 (const pic *p, int x, int y, int c, double v)
{
  if (pic_has (p, x, y))
    ((uint16_t *) p->img)[pic_at (p, x, y) * 3 + c] = (uint16_t) (v < 0 ? 0 : v > 65535 ? 65535 : v + 0.5);
}

/* All of a picture. */
static void pic_whole (pic *p, void *img, int w, int h, int maxv)
{
  memset (p, 0, sizeof *p);
  p->w = p->fw = w;
  p->h = p->fh = h;
  p->maxv = maxv;
  p->get = maxv == 255 ? get8 : get16;
  p->put = maxv == 255 ? put8 : put16;
  p->img = img;
}

#define PIC_LONGER(p) ((p)->fw > (p)->fh ? (p)->fw : (p)->fh)

static double smooth (double m)
{
  return m <= 0 ? 0 : m >= 1 ? 1 : m * m * (3 - 2 * m);
}

/* How far (x, y) is from the segment a-b. */
static double seg_dist (double x, double y, double ax, double ay, double bx, double by)
{
  double dx = bx - ax, dy = by - ay, l = dx * dx + dy * dy, t = 0;
  if (l > 0)
    {
      t = ((x - ax) * dx + (y - ay) * dy) / l;
      t = t < 0 ? 0 : t > 1 ? 1 : t;
    }
  dx = ax + t * dx - x;
  dy = ay + t * dy - y;
  return sqrt (dx * dx + dy * dy);
}

/* A path in pixels: n points (n >= 1); how far (x, y) is from it. */
static double path_dist (const double *pts, int n, double x, double y)
{
  int j;
  double best;
  if (n == 1)
    return sqrt ((x - pts[0]) * (x - pts[0]) + (y - pts[1]) * (y - pts[1]));
  best = 1e30;
  for (j = 0; j + 1 < n; j++)
    {
      double d = seg_dist (x, y, pts[2 * j], pts[2 * j + 1], pts[2 * j + 2], pts[2 * j + 3]);
      if (d < best)
        best = d;
    }
  return best;
}

/* The mean of the 3 x 3 pixels round (x, y), each channel. */
static void sample3 (const pic *p, double x, double y, double out[3])
{
  int cx = (int) floor (x + 0.5), cy = (int) floor (y + 0.5), dx, dy, c;
  out[0] = out[1] = out[2] = 0;
  for (dy = -1; dy <= 1; dy++)
    for (dx = -1; dx <= 1; dx++)
      {
        int sx = clampi (cx + dx, 0, p->fw - 1), sy = clampi (cy + dy, 0, p->fh - 1);
        for (c = 0; c < 3; c++)
          out[c] += p->get (p, sx, sy, c);
      }
  for (c = 0; c < 3; c++)
    out[c] /= 9;
}

/* --- spots */

/* A spot's path in pixels (points: room for RECIPE_STROKE_MAX); how many. */
static int spot_path (const pic *p, const recipe *r, const recipe_spot *s, double *pts)
{
  int j, n = s->n >= 2 ? s->n : 1;
  if (n == 1)
    {
      pts[0] = s->x * p->fw;
      pts[1] = s->y * p->fh;
      return 1;
    }
  for (j = 0; j < n; j++)
    {
      pts[2 * j] = r->spt[s->first + j][0] / 10000.0 * p->fw;
      pts[2 * j + 1] = r->spt[s->first + j][1] / 10000.0 * p->fh;
    }
  return n;
}

/* Healing's field: target - source at the edge cells, smoothed through
   the inside cells (Gauss-Seidel, over-relaxed, until it settles). */
typedef struct
{
  int gw, gh, cs, gx0, gy0;
  unsigned char *kind;                 /* 0 neither, 1 inside, 2 edge */
  float *v;                            /* 3 a cell */
} field;

static int heal_field (field *f, const pic *p, const double *pts, int n, double R, double ox, double oy,
                       int x0, int y0, int x1, int y1)
{
  int i, j, c, it, ninside = 0;
  double cs;
  f->cs = (int) floor (R / 5);
  if (f->cs < 1)
    f->cs = 1;
  cs = f->cs;
  f->gx0 = x0 - f->cs;
  f->gy0 = y0 - f->cs;
  f->gw = (x1 - x0 + 1) / f->cs + 3;
  f->gh = (y1 - y0 + 1) / f->cs + 3;
  f->kind = calloc ((size_t) f->gw * f->gh, 1);
  f->v = calloc ((size_t) f->gw * f->gh * 3, sizeof *f->v);
  if (!f->kind || !f->v)
    return -1;
  /* Inside: the cell's middle is within the brush (and half a cell). */
  for (j = 0; j < f->gh; j++)
    for (i = 0; i < f->gw; i++)
      {
        double cx = f->gx0 + (i + 0.5) * cs, cy = f->gy0 + (j + 0.5) * cs;
        if (path_dist (pts, n, cx, cy) < R + 0.5 * cs)
          {
            f->kind[(size_t) j * f->gw + i] = 1;
            ninside++;
          }
      }
  if (!ninside)
    return -1;
  /* The edge: next to the inside, on the picture; its value the mean
     difference over the cell (and round it). */
  for (j = 0; j < f->gh; j++)
    for (i = 0; i < f->gw; i++)
      {
        size_t k = (size_t) j * f->gw + i;
        int a, b, cnt = 0;
        double sum[3] = { 0, 0, 0 };
        if (f->kind[k] == 1)
          continue;
        if (!((i > 0 && f->kind[k - 1] == 1) || (i + 1 < f->gw && f->kind[k + 1] == 1)
              || (j > 0 && f->kind[k - f->gw] == 1) || (j + 1 < f->gh && f->kind[k + f->gw] == 1)))
          continue;
        {
          int bx0 = f->gx0 + i * f->cs - 1, by0 = f->gy0 + j * f->cs - 1, step = f->cs > 4 ? f->cs / 4 : 1;
          for (b = by0; b <= by0 + f->cs + 1; b += step)
            for (a = bx0; a <= bx0 + f->cs + 1; a += step)
              {
                int sx = (int) floor (a + ox + 0.5), sy = (int) floor (b + oy + 0.5);
                if (a < 0 || b < 0 || a >= p->fw || b >= p->fh || sx < 0 || sy < 0 || sx >= p->fw || sy >= p->fh)
                  continue;
                for (c = 0; c < 3; c++)
                  sum[c] += p->get (p, a, b, c) - p->get (p, sx, sy, c);
                cnt++;
              }
        }
        if (!cnt)
          continue;                    /* off the picture: no condition there */
        f->kind[k] = 2;
        for (c = 0; c < 3; c++)
          f->v[k * 3 + c] = (float) (sum[c] / cnt);
      }
  /* Start the inside at the edge's mean, then relax. */
  {
    double mean[3] = { 0, 0, 0 };
    int ne = 0;
    size_t k;
    for (k = 0; k < (size_t) f->gw * f->gh; k++)
      if (f->kind[k] == 2)
        {
          for (c = 0; c < 3; c++)
            mean[c] += f->v[k * 3 + c];
          ne++;
        }
    if (!ne)
      return -1;
    for (k = 0; k < (size_t) f->gw * f->gh; k++)
      if (f->kind[k] == 1)
        for (c = 0; c < 3; c++)
          f->v[k * 3 + c] = (float) (mean[c] / ne);
  }
  for (it = 0; it < 600; it++)
    {
      double most = 0, scale = p->maxv / 255.0;
      for (j = 0; j < f->gh; j++)
        for (i = 0; i < f->gw; i++)
          {
            size_t k = (size_t) j * f->gw + i;
            int nb = 0;
            double s[3] = { 0, 0, 0 };
            if (f->kind[k] != 1)
              continue;
            /* Its neighbours on the grid; one that is neither (off the
               picture) doesn't count: no flow across the picture's edge. */
#define NB(q) do { size_t q_ = (q); if (f->kind[q_]) { for (c = 0; c < 3; c++) s[c] += f->v[q_ * 3 + c]; nb++; } } while (0)
            if (i > 0) NB (k - 1);
            if (i + 1 < f->gw) NB (k + 1);
            if (j > 0) NB (k - f->gw);
            if (j + 1 < f->gh) NB (k + f->gw);
#undef NB
            if (!nb)
              continue;
            for (c = 0; c < 3; c++)
              {
                double old = f->v[k * 3 + c], nv = old + 1.8 * (s[c] / nb - old);
                f->v[k * 3 + c] = (float) nv;
                if (fabs (nv - old) > most)
                  most = fabs (nv - old);
              }
          }
      if (most < 0.02 * scale)
        break;
    }
  return 0;
}

/* The field at pixel (x, y): from the cells round it that have a value. */
static void field_at (const field *f, double x, double y, double out[3])
{
  double gx = (x + 0.5 - f->gx0) / f->cs - 0.5, gy = (y + 0.5 - f->gy0) / f->cs - 0.5, wsum = 0;
  int i0 = (int) floor (gx), j0 = (int) floor (gy), a, b, c;
  double fx = gx - i0, fy = gy - j0;
  out[0] = out[1] = out[2] = 0;
  for (b = 0; b < 2; b++)
    for (a = 0; a < 2; a++)
      {
        int i = i0 + a, j = j0 + b;
        double wgt = (a ? fx : 1 - fx) * (b ? fy : 1 - fy);
        size_t k;
        if (i < 0 || j < 0 || i >= f->gw || j >= f->gh || wgt <= 0)
          continue;
        k = (size_t) j * f->gw + i;
        if (!f->kind[k])
          continue;
        for (c = 0; c < 3; c++)
          out[c] += wgt * f->v[k * 3 + c];
        wsum += wgt;
      }
  if (wsum > 0)
    for (c = 0; c < 3; c++)
      out[c] /= wsum;
}

/* Red eye: inside the circle (its feather fading out), a pixel whose red
   stands well above its green and blue has its red brought down to them,
   and is darkened a little, as a pupil is: what the flash lit inside the
   eye, gone; the iris, the skin and the catchlight are left alone (they
   aren't red enough, or are bright in all three). */
static void apply_redeye (const pic *p, const recipe_spot *s)
{
  int longer = PIC_LONGER (p), x, y, x0, x1, y0, y1;
  double R = s->r * longer, cx = s->x * p->fw, cy = s->y * p->fh, feather = s->f < 0.02f ? 0.02 : s->f;
  double inner = R * (1 - feather), mv = p->maxv;
  if (R < 0.75)
    return;
  x0 = clampi ((int) floor (cx - R), 0, p->fw - 1); x1 = clampi ((int) ceil (cx + R), 0, p->fw - 1);
  y0 = clampi ((int) floor (cy - R), 0, p->fh - 1); y1 = clampi ((int) ceil (cy + R), 0, p->fh - 1);
  for (y = y0; y <= y1; y++)
    for (x = x0; x <= x1; x++)
      {
        double d = sqrt ((x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - cy) * (y + 0.5 - cy)), w, rr, gg, bb, other, red, k;
        if (d >= R)
          continue;
        w = d <= inner ? 1 : smooth ((R - d) / (R - inner));
        rr = p->get (p, x, y, 0) / mv;
        gg = p->get (p, x, y, 1) / mv;
        bb = p->get (p, x, y, 2) / mv;
        other = (gg + bb) / 2;
        if (rr <= other || rr < 0.01)
          continue;
        /* How red, as seen (16-bit pixels are linear: near enough encoded
           by a square root): skin is reddish, but nothing like a flash-lit
           pupil. */
        if (mv != 255)
          red = (sqrt (rr) - sqrt (other)) / sqrt (rr);
        else
          red = (rr - other) / rr;               /* 0 grey, 1 pure red */
        k = w * (red <= 0.45 ? 0 : red >= 0.65 ? 1 : smooth ((red - 0.45) / 0.2));
        if (k <= 0)
          continue;
        rr = rr + (other - rr) * k;
        rr *= 1 - 0.25 * k; gg *= 1 - 0.25 * k; bb *= 1 - 0.25 * k;   /* a pupil is dark */
        p->put (p, x, y, 0, rr * mv);
        p->put (p, x, y, 1, gg * mv);
        p->put (p, x, y, 2, bb * mv);
      }
}

static void apply_spot (const pic *p, const recipe *r, const recipe_spot *s)
{
  double pts[RECIPE_STROKE_MAX * 2];  /* (not static: worker threads, MT) */
  int longer = PIC_LONGER (p), n, x0, x1, y0, y1, x, y, c, bw, bh, j;
  double R = s->r * longer, ox = (s->sx - s->x) * p->fw, oy = (s->sy - s->y) * p->fh;
  double feather = s->f < 0.02f ? 0.02 : s->f, inner;
  unsigned char *m;
  size_t count = 0, at;
  int *where;
  float *patch;
  field f;
  if (s->clone == SPOT_REDEYE)
    {
      apply_redeye (p, s);
      return;
    }
  if (R < 0.75 || (fabs (ox) < 0.5 && fabs (oy) < 0.5))
    return;
  inner = R * (1 - feather);
  n = spot_path (p, r, s, pts);
  {
    double mx0 = 1e30, my0 = 1e30, mx1 = -1e30, my1 = -1e30;
    for (j = 0; j < n; j++)
      {
        mx0 = pts[2 * j] < mx0 ? pts[2 * j] : mx0; mx1 = pts[2 * j] > mx1 ? pts[2 * j] : mx1;
        my0 = pts[2 * j + 1] < my0 ? pts[2 * j + 1] : my0; my1 = pts[2 * j + 1] > my1 ? pts[2 * j + 1] : my1;
      }
    x0 = clampi ((int) floor (mx0 - R), 0, p->fw - 1); x1 = clampi ((int) ceil (mx1 + R), 0, p->fw - 1);
    y0 = clampi ((int) floor (my0 - R), 0, p->fh - 1); y1 = clampi ((int) ceil (my1 + R), 0, p->fh - 1);
  }
  bw = x1 - x0 + 1;
  bh = y1 - y0 + 1;
  /* How much each pixel is painted out: 1 inside, fading to 0 at the
     brush's edge; each segment in turn, the most any gives. */
  if (!(m = calloc ((size_t) bw * bh, 1)))
    return;
  for (j = 0; j < (n > 1 ? n - 1 : 1); j++)
    {
      double ax = pts[2 * j], ay = pts[2 * j + 1];
      double bx = n > 1 ? pts[2 * j + 2] : ax, by = n > 1 ? pts[2 * j + 3] : ay;
      int sx0 = clampi ((int) floor ((ax < bx ? ax : bx) - R), x0, x1), sx1 = clampi ((int) ceil ((ax > bx ? ax : bx) + R), x0, x1);
      int sy0 = clampi ((int) floor ((ay < by ? ay : by) - R), y0, y1), sy1 = clampi ((int) ceil ((ay > by ? ay : by) + R), y0, y1);
      for (y = sy0; y <= sy1; y++)
        for (x = sx0; x <= sx1; x++)
          {
            unsigned char *mp = &m[(size_t) (y - y0) * bw + (x - x0)];
            double d = seg_dist (x + 0.5, y + 0.5, ax, ay, bx, by), v;
            if (d >= R || *mp == 255)
              continue;
            v = 255 * smooth (d <= inner ? 1 : (R - d) / (R - inner));
            if (v > *mp)
              *mp = (unsigned char) (v + 0.5);
          }
    }
  for (at = 0; at < (size_t) bw * bh; at++)
    count += m[at] != 0;
  where = malloc (sizeof *where * (count ? count : 1));
  patch = malloc (sizeof *patch * 3 * (count ? count : 1));
  memset (&f, 0, sizeof f);
  if (!count || !where || !patch || (!s->clone && heal_field (&f, p, pts, n, R, ox, oy, x0, y0, x1, y1)))
    goto out;
  /* The source's pixels first: it may overlap the spot. */
  count = 0;
  for (y = y0; y <= y1; y++)
    for (x = x0; x <= x1; x++)
      if (m[(size_t) (y - y0) * bw + (x - x0)])
        {
          int sx = clampi ((int) floor (x + ox + 0.5), 0, p->fw - 1), sy = clampi ((int) floor (y + oy + 0.5), 0, p->fh - 1);
          where[count] = (y - y0) * bw + (x - x0);
          for (c = 0; c < 3; c++)
            patch[count * 3 + c] = (float) p->get (p, sx, sy, c);
          count++;
        }
  for (at = 0; at < count; at++)
    {
      int px = x0 + where[at] % bw, py = y0 + where[at] / bw;
      double k = m[where[at]] / 255.0, add[3] = { 0, 0, 0 };
      if (!s->clone)
        field_at (&f, px, py, add);
      for (c = 0; c < 3; c++)
        {
          double orig = p->get (p, px, py, c), fill = patch[at * 3 + c] + add[c];
          p->put (p, px, py, c, orig + (fill - orig) * k);
        }
    }
out:
  free (f.kind);
  free (f.v);
  free (where);
  free (patch);
  free (m);
}

/* --- masks */

static float lin_of8[256];             /* sRGB 8-bit to linear 0..1 */
#define SRGB8_STEPS 16384
static unsigned char srgb8[SRGB8_STEPS + 1];   /* linear 0..1 (16384ths) to sRGB 0..255 */

static double srgb_encode (double v)
{
  return 255 * (v <= 0.0031308 ? v * 12.92 : 1.055 * pow (v, 1 / 2.4) - 0.055);
}

static int tables_made;

static void tables (void)
{
  int i;
  if (MT_READY (tables_made))
    return;
  mt_lock ();
  if (tables_made)
    {
      mt_unlock ();
      return;
    }
  for (i = 0; i < 256; i++)
    {
      double v = i / 255.0;
      lin_of8[i] = (float) (v <= 0.04045 ? v / 12.92 : pow ((v + 0.055) / 1.055, 2.4));
    }
  for (i = 0; i <= SRGB8_STEPS; i++)
    {
      double o = srgb_encode ((double) i / SRGB8_STEPS);
      srgb8[i] = (unsigned char) (o > 255 ? 255 : o < 0 ? 0 : o + 0.5);
    }
  /* A pixel a layer leaves as it was comes back as it was. */
  for (i = 0; i < 256; i++)
    srgb8[(int) (lin_of8[i] * SRGB8_STEPS + 0.5f)] = (unsigned char) i;
  MT_SET (tables_made);
  mt_unlock ();
}

/* A pixel's channel in linear light, 0..1, and back (the photo as 8-bit
   sRGB or 16-bit linear): straight from the pixels, no calls through
   the pic's functions (this is where the time goes); back to 8 bits in
   one look in a table fine enough to be within half a level. */
static inline float lin_px (const pic *p, size_t i)
{
  return p->maxv == 255 ? lin_of8[((const unsigned char *) p->img)[i]] : ((const uint16_t *) p->img)[i] * (1.0f / 65535);
}

static inline void put_px (const pic *p, size_t i, float v)
{
  v = v < 0 ? 0 : v > 1 ? 1 : v;
  if (p->maxv != 255)
    ((uint16_t *) p->img)[i] = (uint16_t) (v * 65535 + 0.5f);
  else
    ((unsigned char *) p->img)[i] = srgb8[(int) (v * SRGB8_STEPS + 0.5f)];
}

/* A gradient's or oval's shape, worked out once for a w x h photo (and
   the oval's turn), to be found at any pixel. */
typedef struct
{
  int kind, invert, none;              /* none: nothing (a brush mask's shape, or too small) */
  double ax, ay, dx, dy, l;            /* gradient: from (ax, ay) along (dx, dy); l: its length squared */
  double cx, cy, rx, ry, cs, sn;       /* oval: its centre, half sizes and turn */
  double irx2, iry2, in2, fin;         /* 1 / rx^2, 1 / ry^2, the inner part's e, 1 / the fading part */
} shape;

static void shape_prep (shape *S, const recipe_mask *mk, int w, int h)
{
  memset (S, 0, sizeof *S);
  S->kind = mk->kind;
  S->invert = mk->invert;
  S->none = 1;
  if (mk->kind == MASK_GRADIENT)
    {
      S->ax = mk->x0 * w; S->ay = mk->y0 * h;
      S->dx = mk->x1 * w - S->ax; S->dy = mk->y1 * h - S->ay;
      S->l = S->dx * S->dx + S->dy * S->dy;
      S->none = !(S->l > 1);
    }
  else if (mk->kind == MASK_RADIAL)
    {
      double in = 1 - (mk->f < 0.02f ? 0.02 : mk->f), a = mk->angle * PI / 180;
      S->cx = mk->x0 * w; S->cy = mk->y0 * h;
      S->rx = mk->x1 * w; S->ry = mk->y1 * h;
      /* turned clockwise by angle: (u, v) in the oval's own axes */
      S->cs = mk->angle != 0 ? cos (a) : 1;
      S->sn = mk->angle != 0 ? sin (a) : 0;
      S->in2 = in * in;
      S->fin = 1 / (1 - in);
      if (S->rx > 0.5 && S->ry > 0.5)
        {
          S->none = 0;
          S->irx2 = 1 / (S->rx * S->rx);
          S->iry2 = 1 / (S->ry * S->ry);
        }
    }
}

/* The oval's coverage from e, its (u/rx)^2 + (v/ry)^2: the square root
   only in the fading part. */
static inline float oval_of (const shape *S, float e)
{
  float t;
  if (e <= S->in2)
    return 1;
  if (e >= 1)
    return 0;
  t = (1 - sqrtf (e)) * (float) S->fin;
  return t * t * (3 - 2 * t);
}

static double shape_eval (const shape *S, double x, double y)
{
  double m = 0;
  if (!S->none)
    {
      if (S->kind == MASK_GRADIENT)
        m = 1 - smooth (((x - S->ax) * S->dx + (y - S->ay) * S->dy) / S->l);
      else
        {
          double dx = x - S->cx, dy = y - S->cy, u = dx * S->cs + dy * S->sn, v = -dx * S->sn + dy * S->cs;
          m = oval_of (S, (float) (u * u * S->irx2 + v * v * S->iry2));
        }
    }
  return S->invert ? 1 - m : m;
}

/* The shape along row y, pixels x0..x0+n-1 (their centres), into out:
   a gradient is a straight line's distance, an oval's e a quadratic
   along the row, outside the part of the row it crosses nothing. */
static void shape_row (const shape *S, int y, int x0, int n, float *out)
{
  int x;
  float outside = S->invert ? 1.0f : 0.0f;
  double py = y + 0.5;
  if (S->none)
    {
      for (x = 0; x < n; x++)
        out[x] = outside;
      return;
    }
  if (S->kind == MASK_GRADIENT)
    {
      float t0 = (float) (((x0 + 0.5 - S->ax) * S->dx + (py - S->ay) * S->dy) / S->l), dt = (float) (S->dx / S->l);
      for (x = 0; x < n; x++)
        {
          float t = t0 + dt * x, m = t <= 0 ? 1 : t >= 1 ? 0 : 1 - t * t * (3 - 2 * t);
          out[x] = S->invert ? 1 - m : m;
        }
      return;
    }
  {
    /* e = a d^2 + b d + c, d the distance along the row from the centre */
    double dy = py - S->cy, a = S->cs * S->cs * S->irx2 + S->sn * S->sn * S->iry2;
    double b = 2 * dy * S->cs * S->sn * (S->irx2 - S->iry2);
    double c = dy * dy * (S->sn * S->sn * S->irx2 + S->cs * S->cs * S->iry2), disc = b * b - 4 * a * (c - 1);
    int s0 = n, s1 = -1;
    if (disc > 0)
      {
        double q = sqrt (disc), lo = (-b - q) / (2 * a) + S->cx - 0.5 - x0, hi = (-b + q) / (2 * a) + S->cx - 0.5 - x0;
        s0 = lo <= 0 ? 0 : lo >= n ? n : (int) lo;
        s1 = hi < 0 ? -1 : hi >= n - 1 ? n - 1 : (int) hi + 1;
      }
    for (x = 0; x < s0 && x < n; x++)
      out[x] = outside;
    {
      float fa = (float) a, fb = (float) b, fc = (float) c, d = (float) (x0 + s0 + 0.5 - S->cx);
      for (x = s0; x <= s1; x++, d += 1)
        {
          float m = oval_of (S, (fa * d + fb) * d + fc);
          out[x] = S->invert ? 1 - m : m;
        }
    }
    for (x = s1 + 1 > s0 ? s1 + 1 : s0; x < n; x++)
      out[x] = outside;
  }
}

/* A stroke's own coverage at pixel (x, y) (its brush along its path). */
static double stroke_at (const recipe *r, const recipe_stroke *st, int w, int h, double x, double y)
{
  int longer = w > h ? w : h, j;
  double R = st->r * longer, inner = R * (1 - (st->f < 0.02f ? 0.02 : st->f)), best = 1e30;
  for (j = 0; j < (st->n > 1 ? st->n - 1 : 1); j++)
    {
      int k = st->n > 1 ? j + 1 : j;
      double d = seg_dist (x, y, r->pt[st->first + j][0] / 10000.0 * w, r->pt[st->first + j][1] / 10000.0 * h,
                           r->pt[st->first + k][0] / 10000.0 * w, r->pt[st->first + k][1] / 10000.0 * h);
      if (d < best)
        best = d;
    }
  return best >= R ? 0 : smooth (best <= inner ? 1 : (R - best) / (R - inner));
}

float retouch_mask_at (const recipe *r, int mi, int w, int h, float u, float v)
{
  double x = u * w, y = v * h, m;
  int i;
  if (mi < 0 || mi >= r->nmasks || w <= 0 || h <= 0)
    return 0;
  {
    shape S;
    shape_prep (&S, &r->mask[mi], w, h);
    m = shape_eval (&S, x, y);
  }
  for (i = 0; i < r->nstrokes; i++)
    if (r->stroke[i].mask == mi)
      {
        double s = r->stroke[i].amount * stroke_at (r, &r->stroke[i], w, h, x, y);
        m = r->stroke[i].kind == BRUSH_ERASE ? m * (1 - s) : (s > m ? s : m);
      }
  return (float) m;
}

/* A grid of cells g x g pixels over the picture, gw x gh of them from
   cell (gx0, gy0) (a part of a picture: only the cells over it; cell
   (i, j) covers pixels i * g to (i + 1) * g - 1 of the whole picture);
   for a mask, its coverage (65535 = all). */
typedef struct { int g, gx0, gy0, gw, gh; uint16_t *v; } mgrid;

/* The cells over the pixels held. */
static void grid_over (mgrid *G, const pic *p, int g)
{
  G->g = g < 1 ? 1 : g;
  G->gx0 = p->ox / G->g;
  G->gy0 = p->oy / G->g;
  G->gw = (p->ox + p->w - 1) / G->g - G->gx0 + 1;
  G->gh = (p->oy + p->h - 1) / G->g - G->gy0 + 1;
  G->v = NULL;
}

static int mask_grid (mgrid *G, const recipe *r, int mi, const pic *p)
{
  const recipe_mask *mk = &r->mask[mi];
  int w = p->fw, h = p->fh, longer = w > h ? w : h, i, j, k, g;
  shape S;
  double band = 1e30;                  /* the narrowest part that fades, in pixels */
  shape_prep (&S, mk, w, h);
  /* Cells a quarter of that across are fine enough to blend between. */
  if (!S.none)
    band = S.kind == MASK_GRADIENT ? sqrt (S.l) : (1 - sqrt (S.in2)) * (S.rx < S.ry ? S.rx : S.ry);
  for (k = 0; k < r->nstrokes; k++)
    if (r->stroke[k].mask == mi && r->stroke[k].n > 0 && r->stroke[k].amount > 0)
      {
        double R = r->stroke[k].r * longer * (r->stroke[k].f < 0.02f ? 0.02 : r->stroke[k].f);
        band = R < band ? R : band;
      }
  g = (longer + MASK_GRID_MAX - 1) / MASK_GRID_MAX;
  if (band < 1e29 && (int) (band / 4) > g)
    g = (int) (band / 4);
  grid_over (G, p, g);
  if (!(G->v = malloc (sizeof *G->v * (size_t) G->gw * G->gh)))
    return -1;
  if (S.none)
    {
      uint16_t v = S.invert ? 65535 : 0;
      for (i = 0; i < G->gw * G->gh; i++)
        G->v[i] = v;
    }
  else
    for (j = 0; j < G->gh; j++)
      for (i = 0; i < G->gw; i++)
        G->v[(size_t) j * G->gw + i] = (uint16_t) (65535 * shape_eval (&S, (G->gx0 + i + 0.5) * G->g, (G->gy0 + j + 0.5) * G->g) + 0.5);
  /* The strokes on it, in the order painted. */
  for (k = 0; k < r->nstrokes; k++)
    {
      const recipe_stroke *st = &r->stroke[k];
      double R = st->r * longer, mx0 = 1e30, my0 = 1e30, mx1 = -1e30, my1 = -1e30;
      int q, c0, c1, r0, r1;
      if (st->mask != mi || st->n <= 0 || st->amount <= 0)
        continue;
      for (q = 0; q < st->n; q++)
        {
          double px = r->pt[st->first + q][0] / 10000.0 * w, py = r->pt[st->first + q][1] / 10000.0 * h;
          mx0 = px < mx0 ? px : mx0; mx1 = px > mx1 ? px : mx1;
          my0 = py < my0 ? py : my0; my1 = py > my1 ? py : my1;
        }
      /* (cells of the whole picture's grid, kept to those held) */
      if ((int) ceil ((mx1 + R) / G->g) < G->gx0 || (int) floor ((mx0 - R) / G->g) > G->gx0 + G->gw - 1
          || (int) ceil ((my1 + R) / G->g) < G->gy0 || (int) floor ((my0 - R) / G->g) > G->gy0 + G->gh - 1)
        continue;
      c0 = clampi ((int) floor ((mx0 - R) / G->g), G->gx0, G->gx0 + G->gw - 1);
      c1 = clampi ((int) ceil ((mx1 + R) / G->g), G->gx0, G->gx0 + G->gw - 1);
      r0 = clampi ((int) floor ((my0 - R) / G->g), G->gy0, G->gy0 + G->gh - 1);
      r1 = clampi ((int) ceil ((my1 + R) / G->g), G->gy0, G->gy0 + G->gh - 1);
      {
        /* The distance to the path at each cell: each segment only where
           it reaches (within R), the nearest kept. */
        int bw = c1 - c0 + 1, bh = r1 - r0 + 1, nseg = st->n > 1 ? st->n - 1 : 1, sgi;
        double inner = R * (1 - (st->f < 0.02f ? 0.02 : st->f));
        float *dist = malloc (sizeof *dist * (size_t) bw * bh);
        if (!dist)
          continue;
        for (q = 0; q < bw * bh; q++)
          dist[q] = 1e30f;
        for (sgi = 0; sgi < nseg; sgi++)
          {
            int kk = st->n > 1 ? sgi + 1 : sgi, s0, s1, t0, t1;
            double ax = r->pt[st->first + sgi][0] / 10000.0 * w, ay = r->pt[st->first + sgi][1] / 10000.0 * h;
            double bx = r->pt[st->first + kk][0] / 10000.0 * w, by = r->pt[st->first + kk][1] / 10000.0 * h;
            s0 = clampi ((int) floor (((ax < bx ? ax : bx) - R) / G->g), c0, c1);
            s1 = clampi ((int) ceil (((ax > bx ? ax : bx) + R) / G->g), c0, c1);
            t0 = clampi ((int) floor (((ay < by ? ay : by) - R) / G->g), r0, r1);
            t1 = clampi ((int) ceil (((ay > by ? ay : by) + R) / G->g), r0, r1);
            for (j = t0; j <= t1; j++)
              for (i = s0; i <= s1; i++)
                {
                  double d = seg_dist ((i + 0.5) * G->g, (j + 0.5) * G->g, ax, ay, bx, by);
                  float *dp = &dist[(size_t) (j - r0) * bw + (i - c0)];
                  if (d < *dp)
                    *dp = (float) d;
                }
          }
        for (j = r0; j <= r1; j++)
          for (i = c0; i <= c1; i++)
            {
              double best = dist[(size_t) (j - r0) * bw + (i - c0)], s, m;
              uint16_t *gp = &G->v[(size_t) (j - G->gy0) * G->gw + (i - G->gx0)];
              if (best >= R)
                continue;
              s = st->amount * smooth (best <= inner ? 1 : (R - best) / (R - inner));
              if (s <= 0)
                continue;
              m = *gp / 65535.0;
              m = st->kind == BRUSH_ERASE ? m * (1 - s) : (s > m ? s : m);
              *gp = (uint16_t) (m * 65535 + 0.5);
            }
        free (dist);
      }
    }
  return 0;
}

/* Reading a grid along rows: for each pixel of x0..x0+n-1 its two cells
   across and how far between (found once), and for each row the two
   rows of cells blended (once a row), so a pixel is one blend. */
typedef struct
{
  int g, gy0, gw, gh, n;
  int *i0, *i1;
  float *fx, *line;
} gsampler;

/* For pixels x0..x0+n-1 of the whole picture, of G's grid. */
static int gs_init (gsampler *s, const mgrid *G, int x0, int n)
{
  int x, g = G->g, gw = G->gw, gh = G->gh;
  s->g = g; s->gy0 = G->gy0; s->gw = gw; s->gh = gh; s->n = n;
  s->i0 = malloc (sizeof *s->i0 * (size_t) n);
  s->i1 = malloc (sizeof *s->i1 * (size_t) n);
  s->fx = malloc (sizeof *s->fx * (size_t) n);
  s->line = malloc (sizeof *s->line * (size_t) gw);
  if (!s->i0 || !s->i1 || !s->fx || !s->line)
    return -1;
  for (x = 0; x < n; x++)
    {
      double gx = (x0 + x + 0.5) / g - 0.5 - G->gx0, f;
      int i;
      gx = gx < 0 ? 0 : gx;
      i = (int) gx;
      i = i >= gw ? gw - 1 : i;
      f = gx - i;
      s->i0[x] = i;
      s->i1[x] = i + 1 < gw ? i + 1 : i;
      s->fx[x] = (float) (f > 1 ? 1 : f);
    }
  return 0;
}

static void gs_free (gsampler *s)
{
  free (s->i0); free (s->i1); free (s->fx); free (s->line);
  s->i0 = s->i1 = NULL; s->fx = s->line = NULL;
}

/* Row y's (of the whole picture) two rows of cells and how far between. */
static void gs_rows (const gsampler *s, int y, int *j0, int *j1, float *fy)
{
  double gy = (y + 0.5) / s->g - 0.5 - s->gy0, f;
  int j;
  gy = gy < 0 ? 0 : gy;
  j = (int) gy;
  j = j >= s->gh ? s->gh - 1 : j;
  f = gy - j;
  *j0 = j;
  *j1 = j + 1 < s->gh ? j + 1 : j;
  *fy = (float) (f > 1 ? 1 : f);
}

static void gs_across (const gsampler *s, float *out)
{
  int x;
  for (x = 0; x < s->n; x++)
    {
      float a = s->line[s->i0[x]];
      out[x] = a + (s->line[s->i1[x]] - a) * s->fx[x];
    }
}

/* A mask's grid (65535 = all) along row y, 0..1. */
static void gs_row16 (const gsampler *s, const uint16_t *v, int y, float *out)
{
  int i, j0, j1;
  float fy;
  gs_rows (s, y, &j0, &j1, &fy);
  for (i = 0; i < s->gw; i++)
    {
      float a = v[(size_t) j0 * s->gw + i];
      s->line[i] = (a + (v[(size_t) j1 * s->gw + i] - a) * fy) * (1.0f / 65535);
    }
  gs_across (s, out);
}

static void gs_rowf (const gsampler *s, const float *v, int y, float *out)
{
  int i, j0, j1;
  float fy;
  gs_rows (s, y, &j0, &j1, &fy);
  for (i = 0; i < s->gw; i++)
    {
      float a = v[(size_t) j0 * s->gw + i];
      s->line[i] = a + (v[(size_t) j1 * s->gw + i] - a) * fy;
    }
  gs_across (s, out);
}

/* A mask's coverage of the pixels held, a row at a time: a gradient or
   oval without strokes found at each pixel from its shape, anything else
   from its grid. x0..x1, y0..y1: the part it covers, in the whole
   picture's pixels (none if x1 < x0). */
typedef struct
{
  int direct, x0, x1, y0, y1;
  shape S;
  mgrid G;
  gsampler s;
} cover;

static void cover_free (cover *C)
{
  free (C->G.v);
  C->G.v = NULL;
  gs_free (&C->s);
}

static int cover_make (cover *C, const recipe *r, int mi, const pic *p)
{
  const recipe_mask *mk = &r->mask[mi];
  int i, x, y, w = p->fw, h = p->fh;
  int lx = p->ox, hx_ = p->ox + p->w - 1, ly = p->oy, hy_ = p->oy + p->h - 1;   /* the pixels held */
  memset (C, 0, sizeof *C);
  C->x0 = lx; C->x1 = hx_; C->y0 = ly; C->y1 = hy_;
  C->direct = mk->kind == MASK_GRADIENT || mk->kind == MASK_RADIAL;
  for (i = 0; i < r->nstrokes && C->direct; i++)
    if (r->stroke[i].mask == mi && r->stroke[i].n > 0 && r->stroke[i].amount > 0)
      C->direct = 0;
  if (C->direct)
    {
      shape_prep (&C->S, mk, w, h);
      if (C->S.none && !C->S.invert)
        C->x1 = -1;
      else if (!C->S.none && !C->S.invert && C->S.kind == MASK_RADIAL)
        {
          /* the turned oval's box */
          double hx = sqrt (C->S.rx * C->S.cs * C->S.rx * C->S.cs + C->S.ry * C->S.sn * C->S.ry * C->S.sn);
          double hy = sqrt (C->S.rx * C->S.sn * C->S.rx * C->S.sn + C->S.ry * C->S.cs * C->S.ry * C->S.cs);
          C->x0 = clampi ((int) floor (C->S.cx - hx) - 1, lx, hx_); C->x1 = clampi ((int) ceil (C->S.cx + hx) + 1, lx, hx_);
          C->y0 = clampi ((int) floor (C->S.cy - hy) - 1, ly, hy_); C->y1 = clampi ((int) ceil (C->S.cy + hy) + 1, ly, hy_);
          if (C->S.cx + hx < 0 || C->S.cx - hx > w || C->S.cy + hy < 0 || C->S.cy - hy > h
              || C->S.cx + hx + 1 < lx || C->S.cx - hx - 1 > hx_ || C->S.cy + hy + 1 < ly || C->S.cy - hy - 1 > hy_)
            C->x1 = -1;
        }
      return 0;
    }
  if (mask_grid (&C->G, r, mi, p))
    return -1;
  {
    mgrid *G = &C->G;
    int gx0 = G->gw, gx1 = -1, gy0 = G->gh, gy1 = -1;
    for (y = 0; y < G->gh; y++)
      for (x = 0; x < G->gw; x++)
        if (G->v[(size_t) y * G->gw + x])
          {
            gx0 = x < gx0 ? x : gx0; gx1 = x > gx1 ? x : gx1;
            gy0 = y < gy0 ? y : gy0; gy1 = y > gy1 ? y : gy1;
          }
    if (gx1 < 0)
      {
        C->x1 = -1;
        return 0;
      }
    C->x0 = clampi ((G->gx0 + gx0 - 1) * G->g, lx, hx_); C->x1 = clampi ((G->gx0 + gx1 + 2) * G->g, lx, hx_);
    C->y0 = clampi ((G->gy0 + gy0 - 1) * G->g, ly, hy_); C->y1 = clampi ((G->gy0 + gy1 + 2) * G->g, ly, hy_);
    if (G->g > 1 && gs_init (&C->s, G, C->x0, C->x1 - C->x0 + 1))
      return -1;
  }
  return 0;
}

/* Row y's coverage (of the whole picture), x0..x1, into out. */
static void cover_row (const cover *C, int y, float *out)
{
  int n = C->x1 - C->x0 + 1, x;
  if (C->direct)
    shape_row (&C->S, y, C->x0, n, out);
  else if (C->G.g == 1)
    {
      const uint16_t *v = C->G.v + (size_t) (y - C->G.gy0) * C->G.gw + (C->x0 - C->G.gx0);
      for (x = 0; x < n; x++)
        out[x] = v[x] * (1.0f / 65535);
    }
  else
    gs_row16 (&C->s, C->G.v, y, out);
}

/* The surroundings' lightness for clarity: the grid's cells' lightness,
   blurred (three box passes) by about frac of the longer side (1.5% for
   clarity, 0.3% for texture). */
static float *clarity_map (const pic *p, const mgrid *G, double frac)
{
  int i, j, pass, longer = PIC_LONGER (p), rad;
  float *a = malloc (sizeof *a * (size_t) G->gw * G->gh), *t = malloc (sizeof *t * (size_t) (G->gw > G->gh ? G->gw : G->gh));
  if (!a || !t)
    {
      free (a);
      free (t);
      return NULL;
    }
  for (j = 0; j < G->gh; j++)
    for (i = 0; i < G->gw; i++)
      {
        /* A few pixels of the cell. */
        int x0 = (G->gx0 + i) * G->g, y0 = (G->gy0 + j) * G->g, step = G->g > 2 ? G->g / 2 : 1, x, y, n = 0;
        double s = 0;
        for (y = y0; y < y0 + G->g && y < p->fh; y += step)
          for (x = x0; x < x0 + G->g && x < p->fw; x += step)
            {
              size_t at;
              if (!pic_has (p, x, y))
                continue;
              at = pic_at (p, x, y) * 3;
              float l = 0.2126f * lin_px (p, at) + 0.7152f * lin_px (p, at + 1) + 0.0722f * lin_px (p, at + 2);
              s += l > 0 ? sqrtf (l) : 0;
              n++;
            }
        a[(size_t) j * G->gw + i] = (float) (n ? s / n : 0);
      }
  rad = (int) lround (frac * longer / G->g / 1.7);
  if (rad < 1)
    rad = 1;
  for (pass = 0; pass < 6; pass++)
    {
      int horiz = pass % 2 == 0, len = horiz ? G->gw : G->gh, lines = horiz ? G->gh : G->gw, l, q;
      for (l = 0; l < lines; l++)
        {
          double s = 0;
          int cnt = 0;
#define AT(q_) a[horiz ? (size_t) l * G->gw + (q_) : (size_t) (q_) * G->gw + l]
          for (q = 0; q < rad && q < len; q++)
            {
              s += AT (q);
              cnt++;
            }
          for (q = 0; q < len; q++)
            {
              if (q + rad < len) { s += AT (q + rad); cnt++; }
              if (q - rad - 1 >= 0) { s -= AT (q - rad - 1); cnt--; }
              t[q] = (float) (s / cnt);
            }
          for (q = 0; q < len; q++)
            AT (q) = t[q];
#undef AT
        }
    }
  free (t);
  return a;
}

static int tone_used (const recipe_mask *mk)
{
  return mk->v[M_CONTRAST] != 0 || mk->v[M_HIGHLIGHTS] != 0 || mk->v[M_SHADOWS] != 0 || mk->v[M_CLARITY] != 0
         || mk->v[M_SHARPNESS] != 0;
}

/* Lightness as seen of a row's pixels x0-1 .. x0+bw (clamped), into out. */
static void light_row (const pic *p, int y, int x0, int bw, float *out)
{
  int x;
  y = clampi (y, 0, p->h - 1);
  for (x = -1; x <= bw; x++)
    {
      size_t i = ((size_t) y * p->w + clampi (x0 + x, 0, p->w - 1)) * 3;
      float l = 0.2126f * lin_px (p, i) + 0.7152f * lin_px (p, i + 1) + 0.0722f * lin_px (p, i + 2);
      out[x + 1] = l > 0 ? sqrtf (l) : 0;
    }
}

/* A layer's settings, for its NEON row. */
typedef struct
{
  float kc, kh, ks, kl, kp, ksat;
  int tone;
  const float (*gain)[1025];
} mask_k;

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
/* apply_mask's pixels four at a time, x0 on (to x1): the arithmetic in
   NEON's lanes, done in the same order as the plain code, so the pixels
   are exactly its own; the tables (the gains, 8-bit sRGB and back), the
   square root and the division a lane at a time, as NEON has none it
   could use that are exact. u, c, d: the rows of lightness above, on and
   below (sharpness), NULL without tone. Where it got to. */
static int mask_row_neon (const pic *p, int y, int x0, int x1, const float *mrow, const float *pb_row,
                          const float *u, const float *c, const float *d, const mask_k *K)
{
  int x, i, k;
  const float32x4_t zero = vdupq_n_f32 (0), one = vdupq_n_f32 (1);
  for (x = x0; x + 3 <= x1; x += 4)
    {
      float32x4_t m = vld1q_f32 (mrow + x - x0), ch[3];
      uint32x4_t skip = vcleq_f32 (m, vdupq_n_f32 (1.0f / 65535));
      uint32_t sk[4] __attribute__ ((aligned (16)));
      int32_t gi[4] __attribute__ ((aligned (16)));
      float gv[3][4] __attribute__ ((aligned (16)));
      size_t at = ((size_t) y * p->w + x) * 3;
      uint16x4x3_t raw16;
      vst1q_u32 (sk, skip);
      if (sk[0] && sk[1] && sk[2] && sk[3])
        continue;
      if (p->maxv == 255)
        {
          const unsigned char *b = (const unsigned char *) p->img + at;
          for (i = 0; i < 3; i++)
            for (k = 0; k < 4; k++)
              gv[i][k] = lin_of8[b[k * 3 + i]];
          for (i = 0; i < 3; i++)
            ch[i] = vld1q_f32 (gv[i]);
        }
      else
        {
          raw16 = vld3_u16 ((const uint16_t *) p->img + at);
          for (i = 0; i < 3; i++)
            ch[i] = vmulq_f32 (vcvtq_f32_u32 (vmovl_u16 (raw16.val[i])), vdupq_n_f32 (1.0f / 65535));
        }
      vst1q_s32 (gi, vminq_s32 (vcvtq_s32_f32 (vaddq_f32 (vmulq_n_f32 (m, 1024), vdupq_n_f32 (0.5f))), vdupq_n_s32 (1024)));
      for (i = 0; i < 3; i++)
        {
          for (k = 0; k < 4; k++)
            gv[i][k] = K->gain[i][gi[k]];
          ch[i] = vmulq_f32 (ch[i], vld1q_f32 (gv[i]));
        }
      if (K->tone)
        {
          float32x4_t L = vaddq_f32 (vaddq_f32 (vmulq_n_f32 (ch[0], 0.2126f), vmulq_n_f32 (ch[1], 0.7152f)), vmulq_n_f32 (ch[2], 0.0722f));
          float32x4_t pl, q, omq, np, L2, t;
          float lv[4] __attribute__ ((aligned (16))), fv[4] __attribute__ ((aligned (16)));
          int a = x - x0 + 1;
          uint32x4_t big;
          vst1q_f32 (lv, L);
          for (k = 0; k < 4; k++)
            fv[k] = lv[k] > 0 ? sqrtf (lv[k]) : 0;
          pl = vld1q_f32 (fv);
          q = vminq_f32 (pl, one);
          omq = vsubq_f32 (one, q);
          np = pl;
          if (K->kc != 0)
            {
              t = vmulq_f32 (vmulq_f32 (vmulq_f32 (vmulq_n_f32 (m, K->kc), vsubq_f32 (q, vdupq_n_f32 (0.5f))), vdupq_n_f32 (2)), q);
              np = vaddq_f32 (np, vmulq_f32 (t, omq));
            }
          if (K->kh != 0)
            np = vaddq_f32 (np, vmulq_f32 (vmulq_f32 (vmulq_f32 (vmulq_f32 (vmulq_n_f32 (m, K->kh), q), q), q), omq));
          if (K->ks != 0)
            np = vaddq_f32 (np, vmulq_f32 (vmulq_f32 (vmulq_f32 (vmulq_f32 (vmulq_n_f32 (m, K->ks), q), omq), omq), omq));
          if (pb_row)
            {
              float32x4_t p0 = vld1q_f32 (c + a), pb = vld1q_f32 (pb_row + x - x0);
              t = vmulq_f32 (vmulq_n_f32 (vmulq_f32 (vmulq_n_f32 (m, K->kl), vsubq_f32 (p0, pb)), 4), q);
              np = vaddq_f32 (np, vmulq_f32 (t, omq));
            }
          if (K->kp != 0)
            {
              float32x4_t p0 = vld1q_f32 (c + a), near;
              near = vaddq_f32 (vld1q_f32 (u + a - 1), vld1q_f32 (u + a));
              near = vaddq_f32 (near, vld1q_f32 (u + a + 1));
              near = vaddq_f32 (near, vld1q_f32 (c + a - 1));
              near = vaddq_f32 (near, p0);
              near = vaddq_f32 (near, vld1q_f32 (c + a + 1));
              near = vaddq_f32 (near, vld1q_f32 (d + a - 1));
              near = vaddq_f32 (near, vld1q_f32 (d + a));
              near = vaddq_f32 (near, vld1q_f32 (d + a + 1));
              near = vmulq_n_f32 (near, 1.0f / 9);
              np = vaddq_f32 (np, vmulq_f32 (vmulq_n_f32 (m, K->kp), vsubq_f32 (p0, near)));
            }
          np = vmaxq_f32 (np, zero);
          L2 = vmulq_f32 (np, np);
          big = vcgtq_f32 (L, vdupq_n_f32 (1e-7f));
          {
            float l2v[4] __attribute__ ((aligned (16)));
            float32x4_t f;
            vst1q_f32 (l2v, L2);
            for (k = 0; k < 4; k++)
              fv[k] = lv[k] > 1e-7f ? l2v[k] / lv[k] : 0;
            f = vld1q_f32 (fv);
            for (i = 0; i < 3; i++)
              ch[i] = vbslq_f32 (big, vmulq_f32 (ch[i], f), L2);
          }
        }
      if (K->ksat != 0)
        {
          float32x4_t lum = vaddq_f32 (vaddq_f32 (vmulq_n_f32 (ch[0], 0.2126f), vmulq_n_f32 (ch[1], 0.7152f)), vmulq_n_f32 (ch[2], 0.0722f));
          float32x4_t f = vaddq_f32 (one, vmulq_n_f32 (m, K->ksat));
          for (i = 0; i < 3; i++)
            ch[i] = vaddq_f32 (lum, vmulq_f32 (vsubq_f32 (ch[i], lum), f));
        }
      for (i = 0; i < 3; i++)
        ch[i] = vminq_f32 (vmaxq_f32 (ch[i], zero), one);
      if (p->maxv == 255)
        {
          unsigned char *b = (unsigned char *) p->img + at;
          for (i = 0; i < 3; i++)
            {
              int32_t ix[4] __attribute__ ((aligned (16)));
              vst1q_s32 (ix, vcvtq_s32_f32 (vaddq_f32 (vmulq_n_f32 (ch[i], SRGB8_STEPS), vdupq_n_f32 (0.5f))));
              for (k = 0; k < 4; k++)
                if (!sk[k])
                  b[k * 3 + i] = srgb8[ix[k]];
            }
        }
      else
        {
          uint16x4x3_t out;
          for (i = 0; i < 3; i++)
            {
              uint16x4_t v = vmovn_u32 (vcvtq_u32_f32 (vaddq_f32 (vmulq_n_f32 (ch[i], 65535), vdupq_n_f32 (0.5f))));
              out.val[i] = vbsl_u16 (vmovn_u32 (skip), raw16.val[i], v);
            }
          vst3_u16 ((uint16_t *) p->img + at, out);
        }
    }
  return x;
}
#pragma GCC pop_options
#endif

/* --- range masks: a layer kept to some tones or some colours */

static float smooth01 (float e0, float e1, float x)
{
  float t = (x - e0) / (e1 - e0);
  t = t < 0 ? 0 : t > 1 ? 1 : t;
  return t * t * (3 - 2 * t);
}

int retouch_mask_ranged (const recipe_mask *mk)
{
  return mk->v[M_TONES] != 0 || mk->v[M_HUEW] != 0;
}

/* How much of a pixel (linear r, g, b, 0..1) the layer's range keeps,
   0..1. Tones go by its lightness as seen (the square root of its
   luminance, near enough how light it looks), from 8 below the Tones
   level to 8 above (or the other way, for the darker parts); a colour
   by its hue, all of it within half the width and fading over the next
   half again (at least 10 degrees), and not at all where there's hardly
   any colour (greys). */
float retouch_range_weight (const recipe_mask *mk, float r, float g, float b)
{
  float w = 1, t = mk->v[M_TONES], hw = mk->v[M_HUEW];
  if (t != 0)
    {
      float L = 0.2126f * r + 0.7152f * g + 0.0722f * b, l = L > 0 ? sqrtf (L) * 100 : 0;
      w = t > 0 ? smooth01 (t - 8, t + 8, l) : 1 - smooth01 (100 + t - 8, 100 + t + 8, l);
    }
  if (hw > 0 && w > 0)
    {
      float c[3], mx, mn, h, d, half = hw / 2, soft = half / 2 > 10 ? half / 2 : 10;
      c[0] = r > 0 ? sqrtf (r) : 0;
      c[1] = g > 0 ? sqrtf (g) : 0;
      c[2] = b > 0 ? sqrtf (b) : 0;
      mx = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
      mn = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
      if (mx - mn < 1e-6f)
        return 0;
      if (mx == c[0])
        h = 60 * fmodf ((c[1] - c[2]) / (mx - mn) + 6, 6);
      else if (mx == c[1])
        h = 60 * ((c[2] - c[0]) / (mx - mn) + 2);
      else
        h = 60 * ((c[0] - c[1]) / (mx - mn) + 4);
      d = fabsf (h - mk->v[M_HUE]);
      if (d > 180)
        d = 360 - d;
      w *= 1 - smooth01 (half, half + soft, d);
      w *= smooth01 (0.03f, 0.10f, mx - mn);
    }
  return w;
}

/* A row's coverage, x0..x1, kept to the layer's range (as the pixels are
   now, before this layer changes them). */
static void range_row (const pic *p, const recipe_mask *mk, int y, int x0, int x1, float *m)
{
  int x;
  if (!retouch_mask_ranged (mk))
    return;
  for (x = x0; x <= x1; x++)
    if (m[x - x0] > 0)
      {
        size_t at = ((size_t) y * p->w + x) * 3;
        m[x - x0] *= retouch_range_weight (mk, lin_px (p, at), lin_px (p, at + 1), lin_px (p, at + 2));
      }
}

static void apply_mask (const pic *p, const recipe *r, int mi)
{
  const recipe_mask *mk = &r->mask[mi];
  cover V;
  mgrid C;
  gsampler cs;
  float *cmap = NULL, *rows = NULL, *mrow = NULL;
  int x, y, i, x0, x1, y0, y1, tone = tone_used (mk), bw;
  double T = mk->v[M_TEMP] / 100.0, N = mk->v[M_TINT] / 100.0;
  double wb[3] = { 0.5 * T + 0.25 * N, -0.5 * N, -0.5 * T + 0.25 * N };
  float kc = mk->v[M_CONTRAST] / 100.0f, kh = mk->v[M_HIGHLIGHTS] / 100.0f * 1.2f, ks = mk->v[M_SHADOWS] / 100.0f * 1.2f;
  float kl = mk->v[M_CLARITY] / 100.0f * 0.8f, kp = mk->v[M_SHARPNESS] / 100.0f * 1.2f, ksat = mk->v[M_SATURATION] / 100.0f;
  int k;
  float gain[3][1025];                 /* by coverage, 1024ths */
  memset (&cs, 0, sizeof cs);
  for (k = 0; k < M_EFFECTS && mk->v[k] == 0; k++)
    ;
  if (k == M_EFFECTS)
    return;
  for (i = 0; i < 3; i++)
    for (x = 0; x <= 1024; x++)
      gain[i][x] = (float) pow (2.0, x / 1024.0 * (mk->v[M_EV] + wb[i]));
  if (cover_make (&V, r, mi, p) || V.x1 < 0)
    goto out;
  /* (from here, in the pixels held; the coverage and grids by the whole picture's rows) */
  x0 = V.x0 - p->ox; x1 = V.x1 - p->ox; y0 = V.y0 - p->oy; y1 = V.y1 - p->oy;
  bw = x1 - x0 + 1;
  /* Clarity's surroundings (a blur of about 1.5% of the longer side) on
     a grid of their own, at most 512 cells across: no finer is needed. */
  if (tone && mk->v[M_CLARITY] != 0)
    {
      int longer = PIC_LONGER (p), cg = (longer + 511) / 512;
      grid_over (&C, p, cg);
      if (!(cmap = clarity_map (p, &C, 0.015)) || gs_init (&cs, &C, x0 + p->ox, bw))
        goto out;
    }
  /* Sharpness looks at the next pixels as they were: three rows of their
     lightness, kept ahead of the changes (bw + 2 wide). */
  if (tone && !(rows = malloc (sizeof *rows * 3 * (size_t) (bw + 2))))
    goto out;
  if (!(mrow = malloc (sizeof *mrow * (size_t) bw * (cmap ? 2 : 1))))
    goto out;
#define ROW(yy) (rows + (size_t) (((yy) % 3 + 3) % 3) * (bw + 2))
  if (rows)
    for (y = y0 - 1; y <= y0; y++)
      light_row (p, y, x0, bw, ROW (y));
  for (y = y0; y <= y1; y++)
    {
      float *pb_row = cmap ? mrow + bw : NULL;
      if (rows)
        light_row (p, y + 1, x0, bw, ROW (y + 1));
      /* This row's coverage (and surroundings, for clarity), kept to the
         tones and colours the layer is for. */
      cover_row (&V, y + p->oy, mrow);
      range_row (p, mk, y, x0, x1, mrow);
      if (cmap)
        gs_rowf (&cs, cmap, y + p->oy, pb_row);
      x = x0;
#if defined(__arm__)
      if (simd_neon ())
        {
          mask_k K = { kc, kh, ks, kl, kp, ksat, tone, (const float (*)[1025]) gain };
          x = mask_row_neon (p, y, x0, x1, mrow, pb_row, rows ? ROW (y - 1) : NULL, rows ? ROW (y) : NULL,
                             rows ? ROW (y + 1) : NULL, &K);
        }
#endif
      for (; x <= x1; x++)
        {
          float m = mrow[x - x0], c[3];
          size_t at = ((size_t) y * p->w + x) * 3;
          if (m <= 1.0f / 65535)
            continue;
          {
            int g = (int) (m * 1024 + 0.5f);
            g = g > 1024 ? 1024 : g;
            for (i = 0; i < 3; i++)
              c[i] = lin_px (p, at + i) * gain[i][g];
          }
          if (tone)
            {
              float L = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2], pl = L > 0 ? sqrtf (L) : 0, q = pl > 1 ? 1 : pl, np = pl, L2;
              int a = x - x0 + 1;
              float p0 = ROW (y)[a];
              np += m * kc * (q - 0.5f) * 2 * q * (1 - q);
              np += m * kh * q * q * q * (1 - q);
              np += m * ks * q * (1 - q) * (1 - q) * (1 - q);
              if (pb_row)
                np += m * kl * (p0 - pb_row[x - x0]) * 4 * q * (1 - q);
              if (kp != 0)
                {
                  const float *u = ROW (y - 1), *c0 = ROW (y), *d = ROW (y + 1);
                  float near = (u[a - 1] + u[a] + u[a + 1] + c0[a - 1] + c0[a] + c0[a + 1] + d[a - 1] + d[a] + d[a + 1]) * (1.0f / 9);
                  np += m * kp * (p0 - near);
                }
              np = np < 0 ? 0 : np;
              L2 = np * np;
              if (L > 1e-7f)
                {
                  float f = L2 / L;
                  c[0] *= f; c[1] *= f; c[2] *= f;
                }
              else
                c[0] = c[1] = c[2] = L2;
            }
          if (ksat != 0)
            {
              float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2], f = 1 + ksat * m;
              for (i = 0; i < 3; i++)
                c[i] = lum + (c[i] - lum) * f;
            }
          for (i = 0; i < 3; i++)
            put_px (p, at + i, c[i]);
        }
    }
#undef ROW
out:
  free (mrow);
  free (rows);
  free (cmap);
  gs_free (&cs);
  cover_free (&V);
}

/* --- Presence (texture, clarity, dehaze) and defringe: on the whole
   picture, after the spots and before the layers, in linear light. */

/* A grid of cells g x g over the picture, for the maps below. */
static void grid_of (mgrid *G, const pic *p, double cell)
{
  grid_over (G, p, cell < 1 ? 1 : (int) cell);
}

/* Texture and clarity: each pixel's lightness as seen pushed away from
   its surroundings' (finer for texture, about 0.3% of the longer side;
   wider for clarity, 1.5%), so detail of that size stands out (or, less
   than 0, is smoothed); clarity most in the midtones, as the layers'. */
static void apply_presence (const pic *p, const recipe *r)
{
  float kt = r->v[P_TEXTURE] / 100.0f * 0.9f, kc = r->v[P_CLARITY] / 100.0f * 0.8f;
  int longer = PIC_LONGER (p), x, y;
  mgrid Gc, Gt;
  gsampler sc, st;
  float *mc = NULL, *mt = NULL, *rc = NULL, *rt = NULL;
  if (kt == 0 && kc == 0)
    return;
  memset (&sc, 0, sizeof sc);
  memset (&st, 0, sizeof st);
  if (kc != 0)
    {
      grid_of (&Gc, p, (longer + 511) / 512);
      if (!(mc = clarity_map (p, &Gc, 0.015)) || gs_init (&sc, &Gc, p->ox, p->w)
          || !(rc = malloc (sizeof *rc * (size_t) p->w)))
        goto out;
    }
  if (kt != 0)
    {
      grid_of (&Gt, p, 0.003 * longer / 2);
      if (!(mt = clarity_map (p, &Gt, 0.003)) || gs_init (&st, &Gt, p->ox, p->w)
          || !(rt = malloc (sizeof *rt * (size_t) p->w)))
        goto out;
    }
  for (y = 0; y < p->h; y++)
    {
      if (mc)
        gs_rowf (&sc, mc, y + p->oy, rc);
      if (mt)
        gs_rowf (&st, mt, y + p->oy, rt);
      for (x = 0; x < p->w; x++)
        {
          size_t at = ((size_t) y * p->w + x) * 3;
          float c0 = lin_px (p, at), c1 = lin_px (p, at + 1), c2 = lin_px (p, at + 2);
          float L = 0.2126f * c0 + 0.7152f * c1 + 0.0722f * c2, pl = L > 0 ? sqrtf (L) : 0, q = pl > 1 ? 1 : pl, np = pl;
          if (mc)
            np += kc * (pl - rc[x]) * 4 * q * (1 - q);
          if (mt)
            np += kt * (pl - rt[x]) * (0.5f + 2 * q * (1 - q));
          np = np < 0 ? 0 : np;
          if (L > 1e-7f)
            {
              float f = np * np / L;
              put_px (p, at, c0 * f);
              put_px (p, at + 1, c1 * f);
              put_px (p, at + 2, c2 * f);
            }
        }
    }
out:
  free (mc); free (mt); free (rc); free (rt);
  gs_free (&sc);
  gs_free (&st);
}

/* A box blur of a w x h grid of floats, radius rad, along rows then columns. */
static void box_grid (float *a, int w, int h, int rad, float *t)
{
  int pass;
  for (pass = 0; pass < 2; pass++)
    {
      int horiz = pass == 0, len = horiz ? w : h, lines = horiz ? h : w, l, q;
      for (l = 0; l < lines; l++)
        {
          double s = 0;
          int cnt = 0;
#define AT(q_) a[horiz ? (size_t) l * w + (q_) : (size_t) (q_) * w + l]
          for (q = 0; q < rad && q < len; q++)
            {
              s += AT (q);
              cnt++;
            }
          for (q = 0; q < len; q++)
            {
              if (q + rad < len) { s += AT (q + rad); cnt++; }
              if (q - rad - 1 >= 0) { s -= AT (q - rad - 1); cnt--; }
              t[q] = (float) (s / cnt);
            }
          for (q = 0; q < len; q++)
            AT (q) = t[q];
#undef AT
        }
    }
}

/* Dehaze, by the dark channel (He, Sun and Tang, 2009): haze lifts the
   darkest of a place's three channels towards the haze's own colour, so
   on a grid of up to 256 cells across, each cell's darkest channel (as a
   share of the haze's colour, the brightest of the haziest places), the
   least of it round the cell, says how much haze there is; how much of
   the scene comes through, t, is 1 less that. A guided filter, its
   guide the cells' lightness, makes t follow the scene's edges, and
   worked out again at each pixel from the pixel's own lightness (the
   "fast guided filter"), so no halo is left round a tree against the
   sky. Each pixel is then the scene with the haze taken away:
   (I - A) / t + A. Less than 0 adds haze instead. */
/* Dehaze's cells: each one's colour (a few of its pixels, those held). */
static void haze_cells (const pic *p, const mgrid *G, float *cell)
{
  int i, j, x, y, c;
  for (j = 0; j < G->gh; j++)
    for (i = 0; i < G->gw; i++)
      {
        int x0 = (G->gx0 + i) * G->g, y0 = (G->gy0 + j) * G->g, step = G->g > 2 ? G->g / 2 : 1, m = 0;
        double s[3] = { 0, 0, 0 };
        for (y = y0; y < y0 + G->g && y < p->fh; y += step)
          for (x = x0; x < x0 + G->g && x < p->fw; x += step)
            {
              size_t at;
              if (!pic_has (p, x, y))
                continue;
              at = pic_at (p, x, y) * 3;
              for (c = 0; c < 3; c++)
                s[c] += lin_px (p, at + c);
              m++;
            }
        for (c = 0; c < 3; c++)
          cell[3 * ((size_t) j * G->gw + i) + c] = (float) (m ? s[c] / m : 0);
      }
}

/* The dark channel of the cells, the least round each (2 cells each way), into mP (dk: room). */
static void haze_dark (const float *cell, int gw, int gh, float *dk, float *mP)
{
  int i, j, k, n = gw * gh;
  for (k = 0; k < n; k++)
    {
      const float *v = cell + 3 * (size_t) k;
      dk[k] = v[0] < v[1] ? (v[0] < v[2] ? v[0] : v[2]) : (v[1] < v[2] ? v[1] : v[2]);
    }
  for (j = 0; j < gh; j++)
    for (i = 0; i < gw; i++)
      {
        float m = 1e9f;
        int a, b;
        for (b = j - 2; b <= j + 2; b++)
          for (a = i - 2; a <= i + 2; a++)
            if (a >= 0 && b >= 0 && a < gw && b < gh && dk[(size_t) b * gw + a] < m)
              m = dk[(size_t) b * gw + a];
        mP[(size_t) j * gw + i] = m;
      }
}

/* The haze's colour: the brightest of the haziest 0.5% of cells. -1 for no memory. */
static int haze_colour (const float *cell, const float *mP, int n, float A[3])
{
  int top = n / 200 > 1 ? n / 200 : 1, k, i, c;
  float lim;
  float *sorted = malloc (sizeof *sorted * (size_t) (n > 0 ? n : 1));
  A[0] = A[1] = A[2] = 0;
  if (!sorted)
    return -1;
  memcpy (sorted, mP, sizeof *sorted * (size_t) n);
  /* the top-th largest, by selection (n is small) */
  for (k = 0; k < top; k++)
    {
      int best = k;
      for (i = k + 1; i < n; i++)
        if (sorted[i] > sorted[best])
          best = i;
      lim = sorted[best]; sorted[best] = sorted[k]; sorted[k] = lim;
    }
  lim = sorted[top - 1];
  free (sorted);
  for (k = 0, i = 0; k < n; k++)
    if (mP[k] >= lim)
      {
        float l = 0.2126f * cell[3 * k] + 0.7152f * cell[3 * k + 1] + 0.0722f * cell[3 * k + 2];
        float al = 0.2126f * A[0] + 0.7152f * A[1] + 0.0722f * A[2];
        if (!i || l > al)
          for (c = 0; c < 3; c++)
            A[c] = cell[3 * k + c];
        i++;
      }
  for (c = 0; c < 3; c++)
    A[c] = A[c] < 0.05f ? 0.05f : A[c];
  return 0;
}

static void apply_dehaze (const pic *p, const recipe *r)
{
  double amt = r->v[P_DEHAZE] / 100.0;
  int longer = PIC_LONGER (p), i, j, x, y, n, c, gw, gh, k;
  mgrid G;
  float *cell = NULL, *dk = NULL, *mI = NULL, *mP = NULL, *mIP = NULL, *mII = NULL, *t = NULL, *ra = NULL, *rb = NULL;
  float A[3] = { 0, 0, 0 };
  gsampler sa;
  if (amt == 0)
    return;
  memset (&sa, 0, sizeof sa);
  grid_of (&G, p, (longer + 255) / 256);
  gw = G.gw;
  gh = G.gh;
  n = gw * gh;
  cell = malloc (sizeof *cell * (size_t) n * 3);
  dk = malloc (sizeof *dk * (size_t) n);
  mI = malloc (sizeof *mI * (size_t) n);
  mP = malloc (sizeof *mP * (size_t) n);
  mIP = malloc (sizeof *mIP * (size_t) n);
  mII = malloc (sizeof *mII * (size_t) n);
  t = malloc (sizeof *t * (size_t) (gw > gh ? gw : gh) * 2);
  ra = malloc (sizeof *ra * (size_t) p->w);
  rb = malloc (sizeof *rb * (size_t) p->w);
  if (!cell || !dk || !mI || !mP || !mIP || !mII || !t || !ra || !rb)
    goto out;
  haze_cells (p, &G, cell);
  /* The haze's colour: the whole picture's (a part is given it). */
  if (p->haze)
    for (c = 0; c < 3; c++)
      A[c] = p->haze[c];
  else
    {
      haze_dark (cell, gw, gh, dk, mP);
      if (haze_colour (cell, mP, n, A))
        goto out;
    }

  if (amt < 0)
    {
      /* Haze added: the scene part of the way to the haze's colour. */
      float kh = (float) (-amt * 0.6);
      for (y = 0; y < p->h; y++)
        for (x = 0; x < p->w; x++)
          {
            size_t at = ((size_t) y * p->w + x) * 3;
            for (c = 0; c < 3; c++)
              put_px (p, at + c, lin_px (p, at + c) * (1 - kh) + A[c] * kh);
          }
      goto out;
    }
  /* How much comes through: 1 less the haze (as a share of A), its least round the cell. */
  for (k = 0; k < n; k++)
    {
      const float *v = cell + 3 * (size_t) k;
      float d0 = v[0] / A[0], d1 = v[1] / A[1], d2 = v[2] / A[2];
      dk[k] = d0 < d1 ? (d0 < d2 ? d0 : d2) : (d1 < d2 ? d1 : d2);
    }
  for (j = 0; j < gh; j++)
    for (i = 0; i < gw; i++)
      {
        float m = 1e9f;
        int a, b;
        for (b = j - 2; b <= j + 2; b++)
          for (a = i - 2; a <= i + 2; a++)
            if (a >= 0 && b >= 0 && a < gw && b < gh && dk[(size_t) b * gw + a] < m)
              m = dk[(size_t) b * gw + a];
        mP[(size_t) j * gw + i] = 1 - (float) (0.95 * amt) * (m > 1 ? 1 : m);
      }
  /* The guided filter's a and b (guide: the cells' lightness; radius 4 cells). */
  for (k = 0; k < n; k++)
    {
      const float *v = cell + 3 * (size_t) k;
      float l = 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
      mI[k] = l;
      mIP[k] = l * mP[k];
      mII[k] = l * l;
    }
  box_grid (mI, gw, gh, 4, t);
  box_grid (mIP, gw, gh, 4, t);
  box_grid (mII, gw, gh, 4, t);
  box_grid (mP, gw, gh, 4, t);
  for (k = 0; k < n; k++)
    {
      float var = mII[k] - mI[k] * mI[k], cov = mIP[k] - mI[k] * mP[k];
      float a = cov / (var + 1e-3f);
      mIP[k] = a;                           /* a */
      mII[k] = mP[k] - a * mI[k];           /* b */
    }
  box_grid (mIP, gw, gh, 4, t);
  box_grid (mII, gw, gh, 4, t);
  if (gs_init (&sa, &G, p->ox, p->w))
    goto out;
  for (y = 0; y < p->h; y++)
    {
      gs_rowf (&sa, mIP, y + p->oy, ra);
      gs_rowf (&sa, mII, y + p->oy, rb);
      for (x = 0; x < p->w; x++)
        {
          size_t at = ((size_t) y * p->w + x) * 3;
          float v[3], l, tt;
          for (c = 0; c < 3; c++)
            v[c] = lin_px (p, at + c);
          l = 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
          tt = ra[x] * l + rb[x];
          tt = tt < 0.1f ? 0.1f : tt > 1 ? 1 : tt;
          for (c = 0; c < 3; c++)
            put_px (p, at + c, (v[c] - A[c]) / tt + A[c]);
        }
    }
out:
  free (cell); free (dk); free (mI); free (mP); free (mIP); free (mII); free (t); free (ra); free (rb);
  gs_free (&sa);
}

/* Defringe: the purple (and green) fringes lenses leave along hard edges,
   such as branches against a bright sky. A pixel of those colours where
   the lightness round it (a few pixels: 0.12% of the longer side) jumps
   from dark to light has its colour taken out, as much as Amount, its
   lightness kept. Rows are worked down with the next rows' lightness
   held ahead. */
static void apply_defringe (const pic *p, const recipe *r)
{
  float amt = r->v[P_DEFRINGE] / 100.0f;
  int longer = PIC_LONGER (p), R, x, y, k, nr;
  float *ring = NULL, *hmax = NULL, *hmin = NULL;
  if (amt <= 0)
    return;
  R = (int) lround (0.0015 * longer);
  R = R < 3 ? 3 : R;                   /* a fringe is a few pixels wide: look past it */
  nr = 2 * R + 1;
  ring = malloc (sizeof *ring * (size_t) p->w * nr);
  hmax = malloc (sizeof *hmax * (size_t) p->w * nr);
  hmin = malloc (sizeof *hmin * (size_t) p->w * nr);
  if (!ring || !hmax || !hmin)
    goto out;
#define LROW(yy) (((yy) % nr + nr) % nr)
  /* A row's lightness as seen, and its most and least across 2R + 1. */
  for (y = -R; y < p->h; y++)
    {
      int ry = y + R;                     /* the row read now */
      if (ry < p->h)
        {
          float *L = ring + (size_t) LROW (ry) * p->w, *mx = hmax + (size_t) LROW (ry) * p->w,
                *mn = hmin + (size_t) LROW (ry) * p->w;
          for (x = 0; x < p->w; x++)
            {
              size_t at = ((size_t) ry * p->w + x) * 3;
              float l = 0.2126f * lin_px (p, at) + 0.7152f * lin_px (p, at + 1) + 0.0722f * lin_px (p, at + 2);
              L[x] = l > 0 ? sqrtf (l) : 0;
            }
          for (x = 0; x < p->w; x++)
            {
              float a = 0, b = 1;
              for (k = x - R; k <= x + R; k++)
                {
                  float v = L[clampi (k, 0, p->w - 1)];
                  a = v > a ? v : a;
                  b = v < b ? v : b;
                }
              mx[x] = a;
              mn[x] = b;
            }
        }
      if (y < 0)
        continue;
      for (x = 0; x < p->w; x++)
        {
          size_t at = ((size_t) y * p->w + x) * 3;
          float a = 0, b = 1, edge, c[3], hi, lo, ch, hue, wh, w, Y;
          int yy;
          for (yy = y - R; yy <= y + R; yy++)
            {
              int q = LROW (clampi (yy, 0, p->h - 1));
              float va = hmax[(size_t) q * p->w + x], vb = hmin[(size_t) q * p->w + x];
              a = va > a ? va : a;
              b = vb < b ? vb : b;
            }
          edge = (a - b - 0.12f) / 0.25f;
          if (edge <= 0)
            continue;
          edge = edge > 1 ? 1 : edge;
          for (k = 0; k < 3; k++)
            c[k] = lin_px (p, at + k);
          hi = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
          lo = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
          ch = hi - lo;
          if (ch < 0.01f)
            continue;
          /* the hue, degrees */
          if (hi == c[0])
            hue = 60 * fmodf ((c[1] - c[2]) / ch + 6, 6);
          else if (hi == c[1])
            hue = 60 * ((c[2] - c[0]) / ch + 2);
          else
            hue = 60 * ((c[0] - c[1]) / ch + 4);
          /* purple to magenta (250-330), and green (75-160), fading 20 degrees each side */
          wh = 0;
          if (hue > 230 && hue < 350)
            wh = hue < 250 ? (hue - 230) / 20 : hue > 330 ? (350 - hue) / 20 : 1;
          else if (hue > 55 && hue < 180)
            wh = hue < 75 ? (hue - 55) / 20 : hue > 160 ? (180 - hue) / 20 : 1;
          w = amt * edge * wh;
          if (w <= 0)
            continue;
          Y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
          for (k = 0; k < 3; k++)
            put_px (p, at + k, c[k] + (Y - c[k]) * w);
        }
    }
#undef LROW
out:
  free (ring); free (hmax); free (hmin);
}

int retouch_needed (const recipe *r)
{
  return r->nspots || r->nmasks || r->v[P_TEXTURE] != 0 || r->v[P_CLARITY] != 0 || r->v[P_DEHAZE] != 0
         || r->v[P_DEFRINGE] != 0;
}

/* The spots (if spots), then masks m0..m1-1 that are on. */
static void apply_part (pic *p, const recipe *r, int spots, int m0, int m1)
{
  int i;
  if (spots)
    for (i = 0; i < r->nspots; i++)
      if (!p->spot_on || p->spot_on[i])
        apply_spot (p, r, &r->spot[i]);
  tables ();
  if (spots)
    {
      /* The whole picture's: fringes, haze, then detail. */
      apply_defringe (p, r);
      apply_dehaze (p, r);
      apply_presence (p, r);
    }
  for (i = m0 < 0 ? 0 : m0; i < m1 && i < r->nmasks; i++)
    if (!r->mask[i].off)
      apply_mask (p, r, i);
}

void retouch_rgb8 (unsigned char *rgb, int w, int h, const recipe *r)
{
  pic p;
  pic_whole (&p, rgb, w, h, 255);
  if (retouch_needed (r) && w > 0 && h > 0)
    apply_part (&p, r, 1, 0, r->nmasks);
}

void retouch_lin (uint16_t *lin, int w, int h, const recipe *r)
{
  pic p;
  pic_whole (&p, lin, w, h, 65535);
  if (retouch_needed (r) && w > 0 && h > 0)
    apply_part (&p, r, 1, 0, r->nmasks);
}

/* --- A part of a picture, retouched as the whole would be */

void retouch_whole_find (retouch_whole *wh, const void *img, int maxv, int w, int h)
{
  pic p;
  mgrid G;
  int longer = w > h ? w : h, n;
  float *cell, *dk, *mP;
  memset (wh, 0, sizeof *wh);
  if (!img || w <= 0 || h <= 0)
    return;
  tables ();
  pic_whole (&p, (void *) img, w, h, maxv);
  grid_of (&G, &p, (longer + 255) / 256);
  n = G.gw * G.gh;
  cell = malloc (sizeof *cell * (size_t) n * 3);
  dk = malloc (sizeof *dk * (size_t) n);
  mP = malloc (sizeof *mP * (size_t) n);
  if (cell && dk && mP)
    {
      haze_cells (&p, &G, cell);
      haze_dark (cell, G.gw, G.gh, dk, mP);
      wh->found = haze_colour (cell, mP, n, wh->haze) == 0;
    }
  free (cell);
  free (dk);
  free (mP);
}

/* How far a clarity-like blur of frac of the longer side reaches, in
   pixels (its grid's cells, three box passes each way, and a cell more
   for blending between them). */
static double blur_reach (int longer, int g, double frac)
{
  int rad;
  g = g < 1 ? 1 : g;
  rad = (int) lround (frac * longer / g / 1.7);
  rad = rad < 1 ? 1 : rad;
  return (3.0 * rad + 2) * g;
}

int retouch_part_margin (const recipe *r, int fw, int fh)
{
  int longer = fw > fh ? fw : fh, i;
  double m = 0;
  if (r->v[P_DEFRINGE] > 0)
    {
      int R = (int) lround (0.0015 * longer);
      m += 2 * (R < 3 ? 3 : R) + 2;
    }
  if (r->v[P_DEHAZE] != 0)
    m += 12.0 * ((longer + 255) / 256);     /* the dark channel's 2 cells, the guided filter's 4 and 4, blending */
  if (r->v[P_CLARITY] != 0)
    m += blur_reach (longer, (longer + 511) / 512, 0.015);
  if (r->v[P_TEXTURE] != 0)
    m += blur_reach (longer, (int) (0.003 * longer / 2), 0.003);
  for (i = 0; i < r->nmasks; i++)
    if (!r->mask[i].off)
      {
        if (r->mask[i].v[M_CLARITY] != 0)
          m += blur_reach (longer, (longer + 511) / 512, 0.015);
        if (r->mask[i].v[M_SHARPNESS] != 0 || tone_used (&r->mask[i]))
          m += 2;
      }
  return (int) ceil (m * 1.25) + 8;
}

/* What a spot reads and writes (whole-picture pixels, x0 y0 x1 y1): d its
   own place, its edge round it (healing), s where it's taken from; 0 if
   it takes from nowhere (red eye). */
static int spot_reach (const recipe *r, const recipe_spot *sp, int fw, int fh, double d[4], double s[4])
{
  double pts[RECIPE_STROKE_MAX * 2], R, cs, pad, ox, oy;
  int longer = fw > fh ? fw : fh, n, j;
  pic q;
  memset (&q, 0, sizeof q);
  q.fw = fw;
  q.fh = fh;
  R = sp->r * longer;
  cs = floor (R / 5) < 1 ? 1 : floor (R / 5);
  n = spot_path (&q, r, sp, pts);
  d[0] = d[1] = 1e30;
  d[2] = d[3] = -1e30;
  for (j = 0; j < n; j++)
    {
      d[0] = pts[2 * j] < d[0] ? pts[2 * j] : d[0]; d[2] = pts[2 * j] > d[2] ? pts[2 * j] : d[2];
      d[1] = pts[2 * j + 1] < d[1] ? pts[2 * j + 1] : d[1]; d[3] = pts[2 * j + 1] > d[3] ? pts[2 * j + 1] : d[3];
    }
  pad = R + 3 * cs + 4;
  d[0] -= pad; d[1] -= pad; d[2] += pad; d[3] += pad;
  if (sp->clone == SPOT_REDEYE)
    return 0;
  ox = (sp->sx - sp->x) * fw;
  oy = (sp->sy - sp->y) * fh;
  s[0] = d[0] + ox - 2; s[2] = d[2] + ox + 2;
  s[1] = d[1] + oy - 2; s[3] = d[3] + oy + 2;
  return 1;
}

static int boxes_meet (const double a[4], const double b[4])
{
  return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3];
}

static void box_add (double a[4], const double b[4])
{
  a[0] = b[0] < a[0] ? b[0] : a[0]; a[1] = b[1] < a[1] ? b[1] : a[1];
  a[2] = b[2] > a[2] ? b[2] : a[2]; a[3] = b[3] > a[3] ? b[3] : a[3];
}

int retouch_part_make (retouch_part *out, const void *img, int maxv, int fw, int fh, const recipe *r,
                       const retouch_whole *wh, int x0, int y0, int x1, int y1)
{
  int m = retouch_part_margin (r, fw, fh), i, changed, bpp = maxv == 255 ? 3 : 6, y;
  double R[4];
  unsigned char *on = NULL;
  retouch_whole found;
  pic p;
  memset (out, 0, sizeof *out);
  if (!img || fw <= 0 || fh <= 0)
    return -1;
  x0 = clampi (x0, 0, fw - 1); x1 = clampi (x1, 0, fw - 1);
  y0 = clampi (y0, 0, fh - 1); y1 = clampi (y1, 0, fh - 1);
  if (x1 < x0 || y1 < y0)
    return -1;
  /* What's wanted and what the adjustments there look at round it; then
     every spot that reaches into that, all of it and its source (and the
     spots that reach into those, and so on). */
  R[0] = x0 - m; R[1] = y0 - m; R[2] = x1 + m; R[3] = y1 + m;
  if (r->nspots && !(on = calloc ((size_t) r->nspots, 1)))
    return -1;
  do
    {
      changed = 0;
      for (i = 0; i < r->nspots; i++)
        {
          double d[4], s[4];
          int has = spot_reach (r, &r->spot[i], fw, fh, d, s);
          if (on[i] || !boxes_meet (d, R))
            continue;
          on[i] = 1;
          box_add (R, d);
          if (has)
            box_add (R, s);
          changed = 1;
        }
    }
  while (changed);
  out->x = clampi ((int) floor (R[0]), 0, fw - 1);
  out->y = clampi ((int) floor (R[1]), 0, fh - 1);
  out->w = clampi ((int) ceil (R[2]), 0, fw - 1) - out->x + 1;
  out->h = clampi ((int) ceil (R[3]), 0, fh - 1) - out->y + 1;
  out->maxv = maxv;
  if (!(out->img = malloc ((size_t) out->w * out->h * bpp)))
    {
      free (on);
      return -1;
    }
  for (y = 0; y < out->h; y++)
    memcpy ((unsigned char *) out->img + (size_t) y * out->w * bpp,
            (const unsigned char *) img + ((size_t) (out->y + y) * fw + out->x) * bpp, (size_t) out->w * bpp);
  pic_whole (&p, out->img, out->w, out->h, maxv);
  p.fw = fw;
  p.fh = fh;
  p.ox = out->x;
  p.oy = out->y;
  p.spot_on = on;
  /* The haze's colour is the whole picture's: given, or found now (from
     the picture before the spots and fringes; all of it held: as ever). */
  if (r->v[P_DEHAZE] != 0 && (out->w < fw || out->h < fh))
    {
      if (!wh || !wh->found)
        {
          retouch_whole_find (&found, img, maxv, fw, fh);
          wh = &found;
        }
      if (wh->found)
        p.haze = wh->haze;
    }
  tables ();
  if (retouch_needed (r))
    apply_part (&p, r, 1, 0, r->nmasks);
  free (on);
  return 0;
}

void retouch_part_free (retouch_part *pt)
{
  free (pt->img);
  memset (pt, 0, sizeof *pt);
}

void retouch_lin_part (uint16_t *lin, int w, int h, const recipe *r, int spots, int m0, int m1, int show)
{
  pic p;
  cover V;
  float *row;
  int x, y;
  if (w <= 0 || h <= 0)
    return;
  pic_whole (&p, lin, w, h, 65535);
  if ((spots && retouch_needed (r)) || m0 < m1)
    apply_part (&p, r, spots, m0, m1);
  if (show < 0 || show >= r->nmasks || cover_make (&V, r, show, &p))
    return;
  if (V.x1 >= 0 && (row = malloc (sizeof *row * (size_t) (V.x1 - V.x0 + 1))) != NULL)
    {
      for (y = V.y0; y <= V.y1; y++)
        {
          cover_row (&V, y, row);
          range_row (&p, &r->mask[show], y, V.x0, V.x1, row);
          for (x = V.x0; x <= V.x1; x++)
            {
              float m = row[x - V.x0] * 0.6f;
              uint16_t *px = &lin[((size_t) y * w + x) * 3];
              if (m <= 0)
                continue;
              px[0] = (uint16_t) (px[0] * (1 - m) + 60000 * m + 0.5f);
              px[1] = (uint16_t) (px[1] * (1 - m) + 1500 * m + 0.5f);
              px[2] = (uint16_t) (px[2] * (1 - m) + 1500 * m + 0.5f);
            }
        }
      free (row);
    }
  cover_free (&V);
}

void retouch_lin_show (uint16_t *lin, int w, int h, const recipe *r, int show)
{
  retouch_lin_part (lin, w, h, r, 1, 0, r->nmasks, show);
}

/* --- finding a source */

void retouch_auto_offset (const uint16_t *lin, int w, int h, const float *xy, int n, float r, float *odx, float *ody)
{
  pic p;
  int longer = w > h ? w : h, k, j, ring, ns = 0, nm = 0;
  double R = r * longer, best = -1;
  double sx_[64], sy_[64], sv[64][3], mx_[32], my_[32], mside[32][2];
  *odx = r * 2.5f * (float) longer / w;   /* to the right, if nothing better */
  *ody = 0;
  pic_whole (&p, (void *) lin, w, h, 65535);
  if (w <= 0 || h <= 0 || n <= 0)
    return;
  /* The spot's surroundings: round the circle, or on both sides of the
     path (and past its ends); and points along the middle. */
  if (n == 1)
    for (j = 0; j < 16; j++)
      {
        double a = 2 * PI * j / 16;
        sx_[ns] = xy[0] * w + cos (a) * R * 1.2;
        sy_[ns] = xy[1] * h + sin (a) * R * 1.2;
        ns++;
      }
  else
    {
      int step = n > 28 ? (n + 27) / 28 : 1;
      for (j = 0; j < n && ns + 2 <= 60; j += step)
        {
          int a = j > 0 ? j - 1 : 0, b = j + 1 < n ? j + 1 : n - 1;
          double dx = (xy[2 * b] - xy[2 * a]) * w, dy = (xy[2 * b + 1] - xy[2 * a + 1]) * h, l = sqrt (dx * dx + dy * dy);
          double px = xy[2 * j] * w, py = xy[2 * j + 1] * h;
          if (l <= 0) { dx = 1; dy = 0; l = 1; }
          sx_[ns] = px - dy / l * R * 1.2; sy_[ns] = py + dx / l * R * 1.2; ns++;
          sx_[ns] = px + dy / l * R * 1.2; sy_[ns] = py - dx / l * R * 1.2; ns++;
          if (nm < 30)
            {
              mx_[nm] = px; my_[nm] = py;
              mside[nm][0] = ns - 2; mside[nm][1] = ns - 1;
              nm++;
            }
        }
    }
  for (j = 0; j < ns; j++)
    sample3 (&p, sx_[j], sy_[j], sv[j]);
  /* Candidates round it, two and a half, four and six radii away: the one
     whose own surroundings (and middle) look most like the spot's. */
  for (ring = 0; ring < 3; ring++)
    for (k = 0; k < 16; k++)
      {
        double a = 2 * PI * (k + 0.5 * (ring & 1)) / 16, dist = R * (ring == 0 ? 2.5 : ring == 1 ? 4.0 : 6.0);
        double ox = cos (a) * dist, oy = sin (a) * dist, score = 0;
        int c, off = 0;
        for (j = 0; j < ns && !off; j++)
          {
            double v[3];
            double qx = sx_[j] + ox, qy = sy_[j] + oy;
            if (qx < 0 || qy < 0 || qx > w - 1 || qy > h - 1)
              {
                off = 1;
                break;
              }
            sample3 (&p, qx, qy, v);
            for (c = 0; c < 3; c++)
              score += (v[c] - sv[j][c]) * (v[c] - sv[j][c]);
          }
        if (off)
          continue;                    /* off the picture */
        if (n == 1)
          {
            /* Its middle should be like its own edge (no blemish of its own). */
            double own[3] = { 0, 0, 0 }, mid[3];
            double qx = xy[0] * w + ox, qy = xy[1] * h + oy;
            for (j = 0; j < 16; j++)
              {
                double v[3];
                sample3 (&p, sx_[j] + ox, sy_[j] + oy, v);
                for (c = 0; c < 3; c++)
                  own[c] += v[c] / 16;
              }
            sample3 (&p, qx, qy, mid);
            for (c = 0; c < 3; c++)
              score += 4 * (mid[c] - own[c]) * (mid[c] - own[c]) * 16;
          }
        else
          for (j = 0; j < nm; j++)
            {
              /* Along the middle, like its own two sides. */
              double mid[3], s0[3], s1[3];
              sample3 (&p, mx_[j] + ox, my_[j] + oy, mid);
              sample3 (&p, sx_[(int) mside[j][0]] + ox, sy_[(int) mside[j][0]] + oy, s0);
              sample3 (&p, sx_[(int) mside[j][1]] + ox, sy_[(int) mside[j][1]] + oy, s1);
              for (c = 0; c < 3; c++)
                {
                  double d = mid[c] - (s0[c] + s1[c]) / 2;
                  score += 2 * d * d * ns / (nm ? nm : 1);
                }
            }
        score *= ring == 0 ? 1 : ring == 1 ? 1.15 : 1.3;   /* nearer is a little better */
        if (best < 0 || score < best)
          {
            best = score;
            *odx = (float) (ox / w);
            *ody = (float) (oy / h);
          }
      }
}

void retouch_auto_source (const uint16_t *lin, int w, int h, float x, float y, float r, float *sx, float *sy)
{
  float xy[2] = { x, y }, dx, dy;
  retouch_auto_offset (lin, w, h, xy, 1, r, &dx, &dy);
  *sx = x + dx;
  *sy = y + dy;
}
