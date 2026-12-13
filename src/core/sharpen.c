/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* sharpen.c: see sharpen.h. */
#include <math.h>
#include <stdlib.h>
#include "sharpen.h"
#include "mt.h"
#include "simd.h"

#define KMAX 40                        /* kernel half-width limit (radius 12: 3 sigma) */
#define WSHIFT 10                      /* the kernel's weights sum to 1 << WSHIFT */

double sharpen_sigma (const recipe *r, double scale)
{
  double s = r->v[P_SHARP_RADIUS] * scale;
  return s < 0.35 ? 0.35 : s;          /* below this the kernel is a single tap */
}

int sharpen_margin (double sigma)
{
  int m = (int) ceil (sigma * 3);
  return m < 1 ? 1 : m > KMAX ? KMAX : m;
}

/* A Gaussian of 2m + 1 taps whose weights sum to exactly 1 << WSHIFT (the
   middle one takes the rounding), so the blur is a shift, not a divide. */
static void kernel (int m, double sigma, int *wt)
{
  double g[2 * KMAX + 1], tot = 0;
  int k, sum = 0;
  for (k = -m; k <= m; k++)
    tot += g[k + m] = exp (-(double) k * k / (2 * sigma * sigma));
  for (k = -m; k <= m; k++)
    sum += wt[k + m] = (int) lround (g[k + m] / tot * (1 << WSHIFT));
  wt[m] += (1 << WSHIFT) - sum;
}

/* Across, one row of luminance to its blur * 64, clamping at the edges;
   x0..x1 only (the rest done by the caller). */
static void across_c (const uint8_t *l, uint16_t *t, int w, int m, const int *wt, int x0, int x1)
{
  int x, k;
  for (x = x0; x < x1; x++)
    {
      int acc = 0;
      for (k = -m; k <= m; k++)
        {
          int xx = x + k < 0 ? 0 : x + k >= w ? w - 1 : x + k;
          acc += wt[k + m] * l[xx];
        }
      t[x] = (uint16_t) ((acc * 64 + (1 << (WSHIFT - 1))) >> WSHIFT);
    }
}

/* Down: the blur * 64 of row y, from the across rows. */
static void down_c (const uint16_t *tmp, int w, int h, int y, int m, const int *wt, uint16_t *out)
{
  int x, k;
  for (x = 0; x < w; x++)
    {
      unsigned acc = 0;
      for (k = -m; k <= m; k++)
        {
          int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
          acc += (unsigned) wt[k + m] * tmp[(size_t) yy * w + x];
        }
      out[x] = (uint16_t) ((acc + (1u << (WSHIFT - 1))) >> WSHIFT);
    }
}

#if defined(__arm__)
/* The same two passes with NEON, eight pixels at a time, the same sums. */
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>

static void across_neon (const uint8_t *l, uint16_t *t, int w, int m, const int *wt)
{
  int x = m, k;
  across_c (l, t, w, m, wt, 0, m < w ? m : w);
  for (; x + 8 <= w - m; x += 8)
    {
      uint32x4_t lo = vdupq_n_u32 (0), hi = vdupq_n_u32 (0);
      for (k = -m; k <= m; k++)
        {
          uint16x8_t v = vmovl_u8 (vld1_u8 (l + x + k));
          lo = vmlal_n_u16 (lo, vget_low_u16 (v), (uint16_t) wt[k + m]);
          hi = vmlal_n_u16 (hi, vget_high_u16 (v), (uint16_t) wt[k + m]);
        }
      /* (acc * 64 + half) >> WSHIFT */
      lo = vshrq_n_u32 (vaddq_u32 (vshlq_n_u32 (lo, 6), vdupq_n_u32 (1u << (WSHIFT - 1))), WSHIFT);
      hi = vshrq_n_u32 (vaddq_u32 (vshlq_n_u32 (hi, 6), vdupq_n_u32 (1u << (WSHIFT - 1))), WSHIFT);
      vst1q_u16 (t + x, vcombine_u16 (vmovn_u32 (lo), vmovn_u32 (hi)));
    }
  across_c (l, t, w, m, wt, x < m ? m : x, w);
}

static void down_neon (const uint16_t *tmp, int w, int h, int y, int m, const int *wt, uint16_t *out)
{
  int x = 0, k;
  for (; x + 8 <= w; x += 8)
    {
      uint32x4_t lo = vdupq_n_u32 (0), hi = vdupq_n_u32 (0);
      for (k = -m; k <= m; k++)
        {
          int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
          uint16x8_t v = vld1q_u16 (tmp + (size_t) yy * w + x);
          lo = vmlal_n_u16 (lo, vget_low_u16 (v), (uint16_t) wt[k + m]);
          hi = vmlal_n_u16 (hi, vget_high_u16 (v), (uint16_t) wt[k + m]);
        }
      lo = vshrq_n_u32 (vaddq_u32 (lo, vdupq_n_u32 (1u << (WSHIFT - 1))), WSHIFT);
      hi = vshrq_n_u32 (vaddq_u32 (hi, vdupq_n_u32 (1u << (WSHIFT - 1))), WSHIFT);
      vst1q_u16 (out + x, vcombine_u16 (vmovn_u32 (lo), vmovn_u32 (hi)));
    }
  if (x < w)
    {
      /* The last few: as the plain version, into a scratch row. */
      uint16_t rest[8];
      int n = w - x, i;
      for (i = 0; i < n; i++)
        {
          unsigned acc = 0;
          for (k = -m; k <= m; k++)
            {
              int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
              acc += (unsigned) wt[k + m] * tmp[(size_t) yy * w + x + i];
            }
          rest[i] = (uint16_t) ((acc + (1u << (WSHIFT - 1))) >> WSHIFT);
        }
      for (i = 0; i < n; i++)
        out[x + i] = rest[i];
    }
}
#pragma GCC pop_options
#endif

/* sharpen32 in bands (mt_bands): luminance and the blur across, a band
   of rows at a time; then (when every row has its blur across) the blur
   down and the mask, a band at a time, each band with a row of its own
   for the blur. The same pixels however the rows are shared out. */
typedef struct
{
  uint32_t *px;
  int w, h, m, amount, neon;
  const int *wt;
  uint8_t *lum;
  uint16_t *tmp, *blur;                /* blur: a row for each band slot */
} sharp32_job;

static void sharp32_across (void *arg, int y0, int y1, int slot)
{
  sharp32_job *j = arg;
  int w = j->w, y;
  size_t k;
  (void) slot;
  for (k = (size_t) y0 * w; k < (size_t) y1 * w; k++)
    {
      uint32_t p = j->px[k];
      j->lum[k] = (uint8_t) (((p & 255) * 54 + (p >> 8 & 255) * 183 + (p >> 16 & 255) * 19) >> 8);
    }
  for (y = y0; y < y1; y++)
    {
#if defined(__arm__)
      if (j->neon)
        across_neon (j->lum + (size_t) y * w, j->tmp + (size_t) y * w, w, j->m, j->wt);
      else
#endif
        across_c (j->lum + (size_t) y * w, j->tmp + (size_t) y * w, w, j->m, j->wt, 0, w);
    }
}

static void sharp32_down (void *arg, int y0, int y1, int slot)
{
  sharp32_job *j = arg;
  int w = j->w, x, y;
  uint16_t *blur = j->blur + (size_t) slot * w;
  for (y = y0; y < y1; y++)
    {
#if defined(__arm__)
      if (j->neon)
        down_neon (j->tmp, w, j->h, y, j->m, j->wt, blur);
      else
#endif
        down_c (j->tmp, w, j->h, y, j->m, j->wt, blur);
      for (x = 0; x < w; x++)
        {
          int d, c, adj;
          uint32_t p = j->px[(size_t) y * w + x], out = 0;
          /* luminance * 64 minus its blur * 64 */
          d = j->lum[(size_t) y * w + x] * 64 - blur[x];
          if (d >= -64 && d <= 64)
            continue;                  /* a level or less: leave it */
          adj = d * j->amount / 6400;
          for (c = 0; c < 24; c += 8)
            {
              int v = (int) (p >> c & 255) + adj;
              v = v < 0 ? 0 : v > 255 ? 255 : v;
              out |= (uint32_t) v << c;
            }
          j->px[(size_t) y * w + x] = out;
        }
    }
}

int sharpen32 (uint32_t *px, int w, int h, int amount, double sigma)
{
  sharp32_job j;
  int wt[2 * KMAX + 1];
  if (amount <= 0 || w <= 0 || h <= 0)
    return 0;
  j.px = px;
  j.w = w;
  j.h = h;
  j.m = sharpen_margin (sigma);
  j.amount = amount;
  j.wt = wt;
  j.neon = 0;
#if defined(__arm__)
  j.neon = simd_neon ();
#endif
  j.lum = malloc ((size_t) w * h);
  j.tmp = malloc ((size_t) w * h * sizeof *j.tmp);
  j.blur = malloc ((size_t) w * mt_band_slots () * sizeof *j.blur);
  if (!j.lum || !j.tmp || !j.blur)
    {
      free (j.lum);
      free (j.tmp);
      free (j.blur);
      return -1;
    }
  kernel (j.m, sigma, wt);
  mt_bands (sharp32_across, &j, 0, h, 16);
  mt_bands (sharp32_down, &j, 0, h, 16);
  free (j.lum);
  free (j.tmp);
  free (j.blur);
  return 0;
}

/* sharpen48's two blur passes: luminance (16 bits) across, then down,
   each sum (at most 65535 << WSHIFT) rounded back to 16 bits. The plain
   versions and NEON's (eight at a time) give the same. */
static void across16_c (const uint16_t *l, uint16_t *t, int w, int m, const int *wt, int x0, int x1)
{
  int x, k;
  for (x = x0; x < x1; x++)
    {
      uint32_t acc = 0;
      for (k = -m; k <= m; k++)
        {
          int xx = x + k < 0 ? 0 : x + k >= w ? w - 1 : x + k;
          acc += (uint32_t) wt[k + m] * l[xx];
        }
      t[x] = (uint16_t) ((acc + (1u << (WSHIFT - 1))) >> WSHIFT);
    }
}

static void down16_c (const uint16_t *tmp, int w, int h, int y, int m, const int *wt, uint16_t *out, int x0)
{
  int x, k;
  for (x = x0; x < w; x++)
    {
      uint32_t acc = 0;
      for (k = -m; k <= m; k++)
        {
          int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
          acc += (uint32_t) wt[k + m] * tmp[(size_t) yy * w + x];
        }
      out[x] = (uint16_t) ((acc + (1u << (WSHIFT - 1))) >> WSHIFT);
    }
}

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
static void across16_neon (const uint16_t *l, uint16_t *t, int w, int m, const int *wt)
{
  int x = m, k;
  across16_c (l, t, w, m, wt, 0, m < w ? m : w);
  for (; x + 8 <= w - m; x += 8)
    {
      uint32x4_t lo = vdupq_n_u32 (0), hi = vdupq_n_u32 (0);
      for (k = -m; k <= m; k++)
        {
          uint16x8_t v = vld1q_u16 (l + x + k);
          lo = vmlal_n_u16 (lo, vget_low_u16 (v), (uint16_t) wt[k + m]);
          hi = vmlal_n_u16 (hi, vget_high_u16 (v), (uint16_t) wt[k + m]);
        }
      vst1q_u16 (t + x, vcombine_u16 (vrshrn_n_u32 (lo, WSHIFT), vrshrn_n_u32 (hi, WSHIFT)));
    }
  across16_c (l, t, w, m, wt, x < m ? m : x, w);
}

static void down16_neon (const uint16_t *tmp, int w, int h, int y, int m, const int *wt, uint16_t *out)
{
  int x = 0, k;
  for (; x + 8 <= w; x += 8)
    {
      uint32x4_t lo = vdupq_n_u32 (0), hi = vdupq_n_u32 (0);
      for (k = -m; k <= m; k++)
        {
          int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
          uint16x8_t v = vld1q_u16 (tmp + (size_t) yy * w + x);
          lo = vmlal_n_u16 (lo, vget_low_u16 (v), (uint16_t) wt[k + m]);
          hi = vmlal_n_u16 (hi, vget_high_u16 (v), (uint16_t) wt[k + m]);
        }
      vst1q_u16 (out + x, vcombine_u16 (vrshrn_n_u32 (lo, WSHIFT), vrshrn_n_u32 (hi, WSHIFT)));
    }
  down16_c (tmp, w, h, y, m, wt, out, x);
}
#pragma GCC pop_options
#endif

/* sharpen48 in bands, as sharpen32. */
typedef struct
{
  uint16_t *rgb;
  int w, h, m, amount, neon;
  const int *wt;
  uint16_t *lum, *tmp, *blur;
} sharp48_job;

static void sharp48_across (void *arg, int y0, int y1, int slot)
{
  sharp48_job *j = arg;
  int w = j->w, y;
  size_t k;
  (void) slot;
  for (k = (size_t) y0 * w; k < (size_t) y1 * w; k++)
    {
      const uint16_t *p = j->rgb + k * 3;
      j->lum[k] = (uint16_t) (((uint32_t) p[0] * 54 + (uint32_t) p[1] * 183 + (uint32_t) p[2] * 19) >> 8);
    }
  for (y = y0; y < y1; y++)
    {
#if defined(__arm__)
      if (j->neon)
        across16_neon (j->lum + (size_t) y * w, j->tmp + (size_t) y * w, w, j->m, j->wt);
      else
#endif
        across16_c (j->lum + (size_t) y * w, j->tmp + (size_t) y * w, w, j->m, j->wt, 0, w);
    }
}

static void sharp48_down (void *arg, int y0, int y1, int slot)
{
  sharp48_job *j = arg;
  int w = j->w, x, y;
  uint16_t *blur = j->blur + (size_t) slot * w;
  for (y = y0; y < y1; y++)
    {
#if defined(__arm__)
      if (j->neon)
        down16_neon (j->tmp, w, j->h, y, j->m, j->wt, blur);
      else
#endif
        down16_c (j->tmp, w, j->h, y, j->m, j->wt, blur, 0);
      for (x = 0; x < w; x++)
        {
          /* As sharpen32, in 16-bit steps: a level is 257 of them. */
          int d = (int) j->lum[(size_t) y * w + x] - (int) blur[x], c, adj;
          uint16_t *p = j->rgb + ((size_t) y * w + x) * 3;
          if (d >= -257 && d <= 257)
            continue;
          adj = (int) ((long long) d * j->amount / 100);
          for (c = 0; c < 3; c++)
            {
              int v = p[c] + adj;
              p[c] = (uint16_t) (v < 0 ? 0 : v > 65535 ? 65535 : v);
            }
        }
    }
}

int sharpen48 (uint16_t *rgb, int w, int h, int amount, double sigma)
{
  sharp48_job j;
  int wt[2 * KMAX + 1];
  if (amount <= 0 || w <= 0 || h <= 0)
    return 0;
  j.rgb = rgb;
  j.w = w;
  j.h = h;
  j.m = sharpen_margin (sigma);
  j.amount = amount;
  j.wt = wt;
  j.neon = 0;
#if defined(__arm__)
  j.neon = simd_neon ();
#endif
  j.lum = malloc ((size_t) w * h * sizeof *j.lum);
  j.tmp = malloc ((size_t) w * h * sizeof *j.tmp);
  j.blur = malloc ((size_t) w * mt_band_slots () * sizeof *j.blur);
  if (!j.lum || !j.tmp || !j.blur)
    {
      free (j.lum); free (j.tmp); free (j.blur);
      return -1;
    }
  kernel (j.m, sigma, wt);
  mt_bands (sharp48_across, &j, 0, h, 16);
  mt_bands (sharp48_down, &j, 0, h, 16);
  free (j.lum);
  free (j.tmp);
  free (j.blur);
  return 0;
}
