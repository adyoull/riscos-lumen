/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* dupes.c: see dupes.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "dupes.h"

uint64_t dupes_hash (const unsigned char *rgb, int w, int h, uint64_t *mask)
{
  /* 9 x 8 cells, each the average grey of the pixels in it. */
  double g[8][9];
  uint64_t bits = 0, sure = 0;
  int cx, cy, x, y, k = 0;
  *mask = 0;
  if (!rgb || w < 9 || h < 8)
    return DUPES_NONE;
  for (cy = 0; cy < 8; cy++)
    for (cx = 0; cx < 9; cx++)
      {
        int x0 = cx * w / 9, x1 = (cx + 1) * w / 9, y0 = cy * h / 8, y1 = (cy + 1) * h / 8;
        double s = 0;
        long n = 0;
        for (y = y0; y < y1; y++)
          for (x = x0; x < x1; x++)
            {
              const unsigned char *p = rgb + ((size_t) y * w + x) * 3;
              s += p[0] * 0.299 + p[1] * 0.587 + p[2] * 0.114;
              n++;
            }
        g[cy][cx] = n ? s / n : 0;
      }
  /* Hardly any change across it (a plain picture, a test card's grey):
     no fingerprint, since every such picture would match every other. */
  {
    double lo = g[0][0], hi = g[0][0];
    for (cy = 0; cy < 8; cy++)
      for (cx = 0; cx < 9; cx++)
        {
          lo = g[cy][cx] < lo ? g[cy][cx] : lo;
          hi = g[cy][cx] > hi ? g[cy][cx] : hi;
        }
    if (hi - lo < 12)
      return DUPES_NONE;
  }
  for (cy = 0; cy < 8; cy++)
    for (cx = 0; cx < 8; cx++, k++)
      {
        double d = g[cy][cx] - g[cy][cx + 1];
        if (d > 0)
          bits |= (uint64_t) 1 << k;
        if (fabs (d) >= DUPES_MARGIN)
          sure |= (uint64_t) 1 << k;
      }
  if (dupes_distance (sure, 0) < DUPES_MIN_BITS)
    return DUPES_NONE;                 /* hardly anything clear-cut */
  *mask = sure;
  return bits;
}

int dupes_distance (uint64_t a, uint64_t b)
{
  uint64_t x = a ^ b;
  int n = 0;
  while (x)
    {
      x &= x - 1;
      n++;
    }
  return n;
}

unsigned dupes_folder (const char *path)
{
  const char *end = path + strlen (path);
  unsigned h = 2166136261u;
  /* the folder: up to the last separator (. on RISC OS, / elsewhere) */
#ifdef __riscos
  while (end > path && end[-1] != '.' && end[-1] != ':')
#else
  while (end > path && end[-1] != '/')
#endif
    end--;
  for (; path < end; path++)
    h = (h ^ (unsigned char) *path) * 16777619u;
  return h;
}

static int find (int *parent, int i)
{
  while (parent[i] != i)
    i = parent[i] = parent[parent[i]];
  return i;
}

/* Whether two photos are the same picture. */
static int same (const dupes_photo *a, const dupes_photo *b)
{
  int d, n;
  uint64_t both = a->mask & b->mask;
  if (!a->have_hash || !b->have_hash || a->hash == DUPES_NONE || b->hash == DUPES_NONE || a->version == b->version)
    return 0;
  /* The bits clear-cut in both, and how many of those differ, as a
     share of 64. */
  if ((n = dupes_distance (both, 0)) < DUPES_MIN_BITS)
    return 0;
  d = dupes_distance ((a->hash ^ b->hash) & both, 0);
  if (d * 64 > DUPES_NEAR * n)
    return 0;
  if (a->taken[0] && b->taken[0])
    {
      if (strcmp (a->taken, b->taken))
        return 0;                      /* a burst, or the same scene again */
      if (a->folder == b->folder && d * 64 > DUPES_SAME_FOLDER * n)
        return 0;                      /* a burst's frames, a second apart or less */
    }
  return 1;
}

int dupes_group (const dupes_photo *p, int n, int *group)
{
  int *parent = malloc (sizeof *parent * (size_t) (n > 0 ? n : 1)), *size, i, j, groups = 0;
  if (!parent)
    return -1;
  if (!(size = calloc ((size_t) (n > 0 ? n : 1), sizeof *size)))
    {
      free (parent);
      return -1;
    }
  for (i = 0; i < n; i++)
    parent[i] = i;
  for (i = 0; i < n; i++)
    for (j = i + 1; j < n; j++)
      if (same (&p[i], &p[j]))
        {
          int a = find (parent, i), b = find (parent, j);
          if (a != b)
            parent[b] = a;
        }
  for (i = 0; i < n; i++)
    size[find (parent, i)]++;
  /* Numbered in the order their first photo comes. */
  for (i = 0; i < n; i++)
    group[i] = -1;
  for (i = 0; i < n; i++)
    {
      int r = find (parent, i);
      if (size[r] < 2)
        continue;
      if (group[r] < 0)
        group[r] = groups++;
      group[i] = group[r];
    }
  free (parent);
  free (size);
  return groups;
}
