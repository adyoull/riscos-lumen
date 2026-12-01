/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* level.c: see level.h. Coordinates have y downwards, so a line's normal
   at phi degrees means a level line at 90 and an upright one at 0; a
   picture turned clockwise by a has its level lines' normals at 90 + a
   and its upright ones' at a. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "level.h"

#define SMALL 800                      /* the longer side worked on */
#define BAND 15.0                      /* degrees either side of level or upright */
#define STEP 0.1                       /* between the angles tried */
#define NEAR 5.0                       /* an edge votes this far either side of its own direction */
#define NA ((int) (2 * BAND / STEP + 1.5))

static const double PI = 3.14159265358979323846;

int level_find (const uint16_t *lin, int w, int h, float *deg)
{
  int sw, sh, x, y, i, k, nr, D, best[2] = { 0, 0 }, at[2] = { 0, 0 }, found = 0;
  double scale;
  float *g = NULL, *mag = NULL, *gx = NULL, *gy = NULL;
  unsigned short *acc = NULL;
  unsigned hist[256];
  float thresh;
  size_t n;
  *deg = 0;
  if (!lin || w < 16 || h < 16)
    return 0;
  scale = (w > h ? w : h) > SMALL ? (double) SMALL / (w > h ? w : h) : 1;
  sw = (int) (w * scale + 0.5);
  sh = (int) (h * scale + 0.5);
  n = (size_t) sw * sh;
  g = malloc (sizeof *g * n);
  mag = malloc (sizeof *mag * n);
  gx = malloc (sizeof *gx * n);
  gy = malloc (sizeof *gy * n);
  D = (int) ceil (sqrt ((double) sw * sw + (double) sh * sh));
  nr = 2 * D + 1;
  acc = calloc ((size_t) 2 * NA * nr, sizeof *acc);
  if (!g || !mag || !gx || !gy || !acc)
    goto out;
  /* The lightness as seen, smaller: each pixel the average of a few of its block's. */
  for (y = 0; y < sh; y++)
    for (x = 0; x < sw; x++)
      {
        int x0 = (int) (x / scale), x1 = (int) ((x + 1) / scale), y0 = (int) (y / scale), y1 = (int) ((y + 1) / scale);
        int stx = (x1 - x0) > 3 ? (x1 - x0) / 3 : 1, sty = (y1 - y0) > 3 ? (y1 - y0) / 3 : 1, a, b, m = 0;
        double s = 0;
        x1 = x1 > x0 ? x1 : x0 + 1;
        y1 = y1 > y0 ? y1 : y0 + 1;
        for (b = y0; b < y1 && b < h; b += sty)
          for (a = x0; a < x1 && a < w; a += stx, m++)
            {
              const uint16_t *p = lin + ((size_t) b * w + a) * 3;
              s += sqrt ((0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 65535.0);
            }
        g[(size_t) y * sw + x] = (float) (m ? s / m : 0);
      }
  /* Edges (Sobel), and the strongest of them: the top 8%, if clear enough. */
  memset (hist, 0, sizeof hist);
  for (y = 0; y < sh; y++)
    for (x = 0; x < sw; x++)
      {
        size_t i0 = (size_t) y * sw + x;
        float a, b, m;
        if (x == 0 || y == 0 || x == sw - 1 || y == sh - 1)
          {
            mag[i0] = 0;
            continue;
          }
#define G(dx, dy) g[i0 + (dy) * sw + (dx)]
        a = (G (1, -1) + 2 * G (1, 0) + G (1, 1)) - (G (-1, -1) + 2 * G (-1, 0) + G (-1, 1));
        b = (G (-1, 1) + 2 * G (0, 1) + G (1, 1)) - (G (-1, -1) + 2 * G (0, -1) + G (1, -1));
#undef G
        gx[i0] = a;
        gy[i0] = b;
        m = sqrtf (a * a + b * b);
        mag[i0] = m;
        k = (int) (m * 64);
        hist[k > 255 ? 255 : k]++;
      }
  {
    size_t want = n * 8 / 100, seen = 0;
    for (k = 255; k > 0 && seen + hist[k] < want; k--)
      seen += hist[k];
    thresh = k / 64.0f;
    if (thresh < 0.15f)
      thresh = 0.15f;                  /* a plain picture has no edges worth the name */
  }
  /* Votes: band 0 level lines (normals 75..105), band 1 upright ones (-15..15). */
  for (y = 1; y < sh - 1; y++)
    for (x = 1; x < sw - 1; x++)
      {
        size_t i0 = (size_t) y * sw + x;
        double phi, lo, hi, base, a;
        int band;
        if (mag[i0] < thresh)
          continue;
        phi = atan2 (gy[i0], gx[i0]) * 180 / PI;   /* the edge's normal */
        if (phi >= 90)
          phi -= 180;
        if (phi < -90)
          phi += 180;                  /* -90 .. 90 */
        if (fabs (phi) <= BAND + NEAR)
          band = 1, base = 0;
        else if (phi >= 90 - BAND - NEAR)
          band = 0, base = 90;
        else if (phi <= -90 + BAND + NEAR)
          band = 0, base = 90, phi += 180;
        else
          continue;
        lo = phi - NEAR < base - BAND ? base - BAND : phi - NEAR;
        hi = phi + NEAR > base + BAND ? base + BAND : phi + NEAR;
        for (a = lo; a <= hi + 1e-9; a += STEP)
          {
            int ai = (int) floor ((a - (base - BAND)) / STEP + 0.5);
            double r = (x + 0.5) * cos (a * PI / 180) + (y + 0.5) * sin (a * PI / 180);
            int ri = (int) floor (r + 0.5) + D;
            unsigned short *c;
            if (ai < 0 || ai >= NA || ri < 0 || ri >= nr)
              continue;
            c = &acc[((size_t) band * NA + ai) * nr + ri];
            if (*c < 65535)
              (*c)++;
          }
      }
  /* The longest line in each band. */
  for (k = 0; k < 2; k++)
    for (i = 0; i < NA; i++)
      {
        const unsigned short *row = acc + ((size_t) k * NA + i) * nr;
        int r;
        for (r = 0; r < nr; r++)
          if (row[r] > best[k])
            best[k] = row[r], at[k] = i;
      }
  {
    double s0 = (double) best[0] / sw, s1 = (double) best[1] / sh;
    int ok0 = best[0] >= sw / 4, ok1 = best[1] >= sh / 4;
    if (ok0 || ok1)
      {
        int k2 = ok0 && (!ok1 || s0 >= s1) ? 0 : 1;
        *deg = (float) (at[k2] * STEP - BAND);   /* the normal's turn from level (or upright): the tilt */
        found = 1;
      }
  }
out:
  free (g); free (mag); free (gx); free (gy); free (acc);
  return found;
}

float level_straighten (float deg, int flipped)
{
  float a = -deg;                      /* turned back the other way */
  return flipped ? -a : a;
}
