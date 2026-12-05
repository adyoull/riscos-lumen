/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* denoise.c: see denoise.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "denoise.h"
#include "mt.h"
#include "simd.h"

#define LUM_LAYERS 4
#define COL_LAYERS 5
#define LUM_MAX 14.0                   /* Luminance 100: the finest layer's threshold, levels */
#define COL_MAX 20.0

/* White noise of 1 in each layer of the B3-spline a trous transform. */
static const double layer_noise[7] = { 0.890, 0.201, 0.086, 0.042, 0.021, 0.010, 0.005 };

/* Layer j's threshold at a scale: noise in a picture made smaller is
   averaged down by the scale (and then spreads over the layers as white
   noise does). */
static double threshold (double finest, int j, double scale)
{
  if (scale > 1)
    scale = 1;
  return finest * scale * layer_noise[j] / layer_noise[0];
}

/* The layers worth doing (a threshold of at least a tenth of a level). */
static int layers (double finest, int most, double scale)
{
  int n = 0;
  while (n < most && threshold (finest, n, scale) >= 0.1)
    n++;
  return n;
}

static int reach (int n)
{
  return n > 0 ? 2 * ((1 << n) - 1) : 0;
}

int denoise_margin (int lum, int col, double scale)
{
  int a = lum > 0 ? reach (layers (LUM_MAX * lum / 100, LUM_LAYERS, scale)) : 0;
  int b = col > 0 ? reach (layers (COL_MAX * col / 100, COL_LAYERS, scale)) : 0;
  return a > b ? a : b;
}

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
/* With NEON, 4 at a time, the same sums in the same order (no fused
   multiply-adds), so the same results. Each returns how far it got. */
static int row_neon (const float *r, float *o, int w, int s)
{
  int x = 2 * s;
  float32x4_t four = vdupq_n_f32 (4), six = vdupq_n_f32 (6), sixteenth = vdupq_n_f32 (1.0f / 16);
  for (; x + 4 <= w - 2 * s; x += 4)
    {
      float32x4_t a = vld1q_f32 (r + x - 2 * s), b = vld1q_f32 (r + x - s), c = vld1q_f32 (r + x + s);
      float32x4_t d = vld1q_f32 (r + x + 2 * s), m = vld1q_f32 (r + x);
      float32x4_t t = vaddq_f32 (vaddq_f32 (vaddq_f32 (a, d), vmulq_f32 (four, vaddq_f32 (b, c))), vmulq_f32 (six, m));
      vst1q_f32 (o + x, vmulq_f32 (t, sixteenth));
    }
  return x;
}

static int col_neon (const float *ra, const float *rb, const float *rm, const float *rc, const float *rd, float *o, int w)
{
  int x = 0;
  float32x4_t four = vdupq_n_f32 (4), six = vdupq_n_f32 (6), sixteenth = vdupq_n_f32 (1.0f / 16);
  for (; x + 4 <= w; x += 4)
    {
      float32x4_t t = vaddq_f32 (vaddq_f32 (vaddq_f32 (vld1q_f32 (ra + x), vld1q_f32 (rd + x)),
                                            vmulq_f32 (four, vaddq_f32 (vld1q_f32 (rb + x), vld1q_f32 (rc + x)))),
                                 vmulq_f32 (six, vld1q_f32 (rm + x)));
      vst1q_f32 (o + x, vmulq_f32 (t, sixteenth));
    }
  return x;
}

static size_t shrink_neon (const float *cur, const float *next, float *acc, size_t n, float th)
{
  size_t i = 0;
  float32x4_t t = vdupq_n_f32 (th), nt = vdupq_n_f32 (-th), zero = vdupq_n_f32 (0);
  for (; i + 4 <= n; i += 4)
    {
      float32x4_t d = vsubq_f32 (vld1q_f32 (cur + i), vld1q_f32 (next + i));
      /* d - th over th, d + th under -th, else 0 */
      float32x4_t up = vsubq_f32 (d, t), down = vaddq_f32 (d, t);
      float32x4_t k = vbslq_f32 (vcgtq_f32 (d, t), up, vbslq_f32 (vcltq_f32 (d, nt), down, zero));
      vst1q_f32 (acc + i, vaddq_f32 (vld1q_f32 (acc + i), k));
    }
  return i;
}
#pragma GCC pop_options
#endif

/* One a trous smoothing at step s: the B3 spline (1 4 6 4 1)/16 with
   holes, rows then columns, edges held. in -> out (tmp: w x h). Each pass
   in bands of rows (mt_bands): the columns only once every row is done.
   Each layer's soft threshold too. The same sums whatever the bands. */
typedef struct
{
  const float *in;
  float *out, *tmp, *cur, *next, *acc;
  int w, h, s, neon;
  float th;
  int16_t *ch;
} smooth_job;

static void smooth_rows (void *arg, int y0, int y1, int slot)
{
  smooth_job *j = arg;
  int x, y, w = j->w, s = j->s;
  (void) slot;
  for (y = y0; y < y1; y++)
    {
      const float *r = j->in + (size_t) y * w;
      float *o = j->tmp + (size_t) y * w;
      int from = w, to = w;
#if defined(__arm__)
      if (j->neon && w > 4 * s + 4)
        {
          from = 2 * s;
          to = row_neon (r, o, w, s);
        }
#endif
      for (x = 0; x < w; x++)
        {
          int a, b, c, d;
          if (x == from)
            x = to;
          if (x >= w)
            break;
          a = x - 2 * s; b = x - s; c = x + s; d = x + 2 * s;
          a = a < 0 ? 0 : a; b = b < 0 ? 0 : b; c = c >= w ? w - 1 : c; d = d >= w ? w - 1 : d;
          o[x] = (r[a] + r[d] + 4 * (r[b] + r[c]) + 6 * r[x]) * (1.0f / 16);
        }
    }
}

static void shrink_rows (void *arg, int y0, int y1, int slot);

static void smooth_cols (void *arg, int y0, int y1, int slot)
{
  smooth_job *j = arg;
  int x, y, w = j->w, h = j->h, s = j->s;
  for (y = y0; y < y1; y++)
    {
      int a = y - 2 * s, b = y - s, c = y + s, d = y + 2 * s;
      const float *ra, *rb, *rc, *rd, *rm = j->tmp + (size_t) y * w;
      float *o = j->out + (size_t) y * w;
      a = a < 0 ? 0 : a; b = b < 0 ? 0 : b; c = c >= h ? h - 1 : c; d = d >= h ? h - 1 : d;
      ra = j->tmp + (size_t) a * w; rb = j->tmp + (size_t) b * w; rc = j->tmp + (size_t) c * w; rd = j->tmp + (size_t) d * w;
      x = 0;
#if defined(__arm__)
      if (j->neon)
        x = col_neon (ra, rb, rm, rc, rd, o, w);
#endif
      for (; x < w; x++)
        o[x] = (ra[x] + rd[x] + 4 * (rb[x] + rc[x]) + 6 * rm[x]) * (1.0f / 16);
      if (j->acc)
        shrink_rows (j, y, y + 1, slot);   /* the layer's detail, while the row is to hand */
    }
}

/* Each layer's detail (cur - next), soft-thresholded, added to acc. */
static void shrink_rows (void *arg, int y0, int y1, int slot)
{
  smooth_job *j = arg;
  size_t i = (size_t) y0 * j->w, n = (size_t) y1 * j->w;
  float th = j->th;
  (void) slot;
#if defined(__arm__)
  if (j->neon)
    i += shrink_neon (j->cur + i, j->next + i, j->acc + i, n - i, th);
#endif
  for (; i < n; i++)
    {
      float d = j->cur[i] - j->next[i];
      j->acc[i] += d > th ? d - th : d < -th ? d + th : 0;
    }
}

static void channel_in (void *arg, int y0, int y1, int slot)
{
  smooth_job *j = arg;
  size_t i;
  (void) slot;
  for (i = (size_t) y0 * j->w; i < (size_t) y1 * j->w; i++)
    {
      j->cur[i] = j->ch[i];
      j->acc[i] = 0;
    }
}

static void channel_out (void *arg, int y0, int y1, int slot)
{
  smooth_job *j = arg;
  size_t i;
  (void) slot;
  for (i = (size_t) y0 * j->w; i < (size_t) y1 * j->w; i++)
    {
      float v = j->acc[i] + j->cur[i];
      j->ch[i] = (int16_t) (v < -32768 ? -32768 : v > 32767 ? 32767 : lrintf (v));
    }
}

/* One channel (int16, w x h) through n_layers with the finest threshold
   `finest`: each layer's detail soft-thresholded and kept, added to the
   coarse rest at the end. bufs: four of w x h floats. */
static void shrink_channel (int16_t *ch, int w, int h, double finest, int n_layers, double scale, float *bufs)
{
  size_t n = (size_t) w * h;
  float *t;
  smooth_job j;
  int k;
  j.w = w;
  j.h = h;
  j.ch = ch;
  j.cur = bufs;
  j.next = bufs + n;
  j.tmp = bufs + 2 * n;
  j.acc = bufs + 3 * n;
  j.neon = 0;
#if defined(__arm__)
  j.neon = simd_neon ();
#endif
  mt_bands (channel_in, &j, 0, h, 16);
  for (k = 0; k < n_layers; k++)
    {
      j.th = (float) threshold (finest, k, scale);
      j.s = 1 << k;
      j.in = j.cur;
      j.out = j.next;
      mt_bands (smooth_rows, &j, 0, h, 16);
      mt_bands (smooth_cols, &j, 0, h, 16);   /* and the threshold, row by row */
      t = j.cur; j.cur = j.next; j.next = t;
    }
  mt_bands (channel_out, &j, 0, h, 16);
}

/* The conversions to and from luminance and colour differences, in bands. */
typedef struct
{
  uint32_t *px;
  uint16_t *rgb;
  int16_t *Y, *cb, *cr;
  int w;
} conv_job;

static void to_ycc32 (void *arg, int y0, int y1, int slot)
{
  conv_job *c = arg;
  size_t i;
  (void) slot;
  for (i = (size_t) y0 * c->w; i < (size_t) y1 * c->w; i++)
    {
      uint32_t p = c->px[i];
      int r = (int) (p & 255), g = (int) ((p >> 8) & 255), b = (int) ((p >> 16) & 255);
      int l = (r * 54 + g * 183 + b * 19) >> 8;
      /* Luminance and colour differences, in quarter levels (finer steps). */
      c->Y[i] = (int16_t) (((r * 54 + g * 183 + b * 19) + 32) >> 6);
      c->cb[i] = (int16_t) ((b - l) * 4);
      c->cr[i] = (int16_t) ((r - l) * 4);
    }
}

static void from_ycc32 (void *arg, int y0, int y1, int slot)
{
  conv_job *c = arg;
  size_t i;
  (void) slot;
  for (i = (size_t) y0 * c->w; i < (size_t) y1 * c->w; i++)
    {
      int l4 = c->Y[i], r4 = l4 + c->cr[i], b4 = l4 + c->cb[i], g4, r, g, b;
      g4 = ((l4 << 8) - r4 * 54 - b4 * 19) / 183;
      r = (r4 + 2) >> 2; g = (g4 + 2) >> 2; b = (b4 + 2) >> 2;
      r = r < 0 ? 0 : r > 255 ? 255 : r;
      g = g < 0 ? 0 : g > 255 ? 255 : g;
      b = b < 0 ? 0 : b > 255 ? 255 : b;
      c->px[i] = (uint32_t) r | (uint32_t) g << 8 | (uint32_t) b << 16;
    }
}

static void to_ycc48 (void *arg, int y0, int y1, int slot)
{
  conv_job *c = arg;
  size_t i;
  (void) slot;
  for (i = (size_t) y0 * c->w; i < (size_t) y1 * c->w; i++)
    {
      const uint16_t *p = c->rgb + 3 * i;
      int r = p[0] >> 2, g = p[1] >> 2, b = p[2] >> 2;   /* 0-16383 */
      int l = (r * 54 + g * 183 + b * 19) >> 8;
      c->Y[i] = (int16_t) l;
      c->cb[i] = (int16_t) (b - l);
      c->cr[i] = (int16_t) (r - l);
    }
}

static void from_ycc48 (void *arg, int y0, int y1, int slot)
{
  conv_job *c = arg;
  size_t i;
  (void) slot;
  for (i = (size_t) y0 * c->w; i < (size_t) y1 * c->w; i++)
    {
      int l = c->Y[i], r = l + c->cr[i], b = l + c->cb[i], g;
      uint16_t *p = c->rgb + 3 * i;
      g = ((l << 8) - r * 54 - b * 19) / 183;
      r = r < 0 ? 0 : r > 16383 ? 16383 : r;
      g = g < 0 ? 0 : g > 16383 ? 16383 : g;
      b = b < 0 ? 0 : b > 16383 ? 16383 : b;
      p[0] = (uint16_t) (r << 2 | r >> 12);
      p[1] = (uint16_t) (g << 2 | g >> 12);
      p[2] = (uint16_t) (b << 2 | b >> 12);
    }
}

int denoise32 (uint32_t *px, int w, int h, int lum, int col, double scale)
{
  double tl = LUM_MAX * (lum > 0 ? lum : 0) / 100, tc = COL_MAX * (col > 0 ? col : 0) / 100;
  int nl = lum > 0 ? layers (tl, LUM_LAYERS, scale) : 0, nc = col > 0 ? layers (tc, COL_LAYERS, scale) : 0;
  size_t n = (size_t) w * h;
  int16_t *Y, *cb, *cr;
  float *bufs;
  if ((!nl && !nc) || w <= 0 || h <= 0)
    return 0;
  Y = malloc (n * 2 * 3);
  bufs = malloc (n * sizeof *bufs * 4);
  if (!Y || !bufs)
    {
      free (Y);
      free (bufs);
      return -1;
    }
  cb = Y + n;
  cr = cb + n;
  {
    conv_job c = { px, NULL, Y, cb, cr, w };
    mt_bands (to_ycc32, &c, 0, h, 16);
  }
  if (nl)
    shrink_channel (Y, w, h, tl * 4, nl, scale, bufs);
  if (nc)
    {
      shrink_channel (cb, w, h, tc * 4, nc, scale, bufs);
      shrink_channel (cr, w, h, tc * 4, nc, scale, bufs);
    }
  {
    conv_job c = { px, NULL, Y, cb, cr, w };
    mt_bands (from_ycc32, &c, 0, h, 16);
  }
  free (Y);
  free (bufs);
  return 0;
}

int denoise48 (uint16_t *rgb, int w, int h, int lum, int col, double scale)
{
  /* As denoise32, in 64ths of a level (14 bits, as int16 holds), the
     thresholds the same in levels. */
  double tl = LUM_MAX * (lum > 0 ? lum : 0) / 100, tc = COL_MAX * (col > 0 ? col : 0) / 100;
  int nl = lum > 0 ? layers (tl, LUM_LAYERS, scale) : 0, nc = col > 0 ? layers (tc, COL_LAYERS, scale) : 0;
  size_t n = (size_t) w * h;
  int16_t *Y, *cb, *cr;
  float *bufs;
  if ((!nl && !nc) || w <= 0 || h <= 0)
    return 0;
  Y = malloc (n * 2 * 3);
  bufs = malloc (n * sizeof *bufs * 4);
  if (!Y || !bufs)
    {
      free (Y);
      free (bufs);
      return -1;
    }
  cb = Y + n;
  cr = cb + n;
  {
    conv_job c = { NULL, rgb, Y, cb, cr, w };
    mt_bands (to_ycc48, &c, 0, h, 16);
  }
  /* A level is 16383 / 255 = 64.25 of these. */
  if (nl)
    shrink_channel (Y, w, h, tl * 64.25, nl, scale, bufs);
  if (nc)
    {
      shrink_channel (cb, w, h, tc * 64.25, nc, scale, bufs);
      shrink_channel (cr, w, h, tc * 64.25, nc, scale, bufs);
    }
  {
    conv_job c = { NULL, rgb, Y, cb, cr, w };
    mt_bands (from_ycc48, &c, 0, h, 16);
  }
  free (Y);
  free (bufs);
  return 0;
}

static int cmp_float (const void *a, const void *b)
{
  float x = *(const float *) a, y = *(const float *) b;
  return x < y ? -1 : x > y;
}

/* The median size of the finest layer's detail of one channel (a sample
   of the picture's pixels), as the noise in one pixel. */
static double finest_noise (const uint32_t *px, int w, int h, int which)
{
  int x, y, step = 1, k = 0;
  float *v;
  double m;
  while ((size_t) (w / step) * (h / step) > 200000)
    step++;
  v = malloc (sizeof *v * (size_t) (w / step + 1) * (h / step + 1));
  if (!v)
    return 0;
  for (y = 2; y < h - 2; y += step)
    for (x = 2; x < w - 2; x += step)
      {
        /* The detail at (x, y): the pixel less its B3 blur (step 1). */
        static const int kern[5] = { 1, 4, 6, 4, 1 };
        double s = 0, c = 0;
        int a, b;
        for (b = -2; b <= 2; b++)
          for (a = -2; a <= 2; a++)
            {
              uint32_t p = px[(size_t) (y + b) * w + x + a];
              int r = (int) (p & 255), g = (int) ((p >> 8) & 255), bl = (int) ((p >> 16) & 255);
              int l = (r * 54 + g * 183 + bl * 19) >> 8;
              double val = which == 0 ? l : which == 1 ? bl - l : r - l;
              s += kern[a + 2] * kern[b + 2] * val;
              if (!a && !b)
                c = val;
            }
        v[k++] = (float) fabs (c - s / 256);
      }
  if (!k)
    {
      free (v);
      return 0;
    }
  qsort (v, (size_t) k, sizeof *v, cmp_float);
  m = v[k / 2];
  free (v);
  /* The median of |normal| is 0.6745 sigma; the finest layer holds 0.89 of it. */
  return m / 0.6745 / layer_noise[0];
}

void denoise_estimate (const uint32_t *px, int w, int h, double scale, int *lum, int *col)
{
  double s = scale > 1 ? 1 : scale < 0.05 ? 0.05 : scale, ny, nc, tl, tc;
  *lum = *col = 0;
  if (w < 8 || h < 8)
    return;
  /* The noise there, as it would be at full size; thresholds of about
     three times it in the finest layer. */
  ny = finest_noise (px, w, h, 0) / s;
  nc = (finest_noise (px, w, h, 1) + finest_noise (px, w, h, 2)) / 2 / s;
  tl = 3 * ny * layer_noise[0];
  tc = 3 * nc * layer_noise[0];
  *lum = (int) lround (tl / LUM_MAX * 100 / 5) * 5;
  *col = (int) lround (tc / COL_MAX * 100 / 5) * 5;
  *lum = *lum > 80 ? 80 : *lum;
  *col = *col > 80 ? 80 : *col;
}
