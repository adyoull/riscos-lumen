/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* draw.c: plotting helpers for the redraw loop.
   ColourTrans_SetGCOL (PRM p78): R0 &BBGGRR00, R3 flags (0: foreground),
   R4 GCOL action (0: set). OS_Plot (p442): 4 move, 85 triangle fill,
   101 rectangle fill (both absolute, foreground). Wimp_TextOp 0/1/2
   (p1391-1393). OS_SpriteOp 52 (p514) with a translation table from
   ColourTrans_SelectTable (p76-77), which may say none is needed. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include "resample.h"
#include "ui.h"

#define SPRITE_MODE_32BPP 0x301680B5   /* type 6 (32bpp), 90 x 90 dpi */

static int xeig = 1, yeig = 1;
static int plot_flags;                 /* OS_SpriteOp 52's R5: dither in modes of 256 colours or fewer */
static void *table;                    /* translation table for 32bpp sprites, or NULL */
static int table_known;

/* Smoothed copies of sprites at the size they are shown, so photos are
   never scaled by dropping or repeating pixels (OS_SpriteOp's scaling is
   nearest-neighbour, which looks pixelated, and sparkles when shrinking
   a thumbnail to a third). Kept by the sprite they came from, the least
   recently used going first; draw_forget drops a sprite's copies when its
   pixels change or it is freed. */
#define SMOOTH_LIMIT (24u << 20)       /* bytes of smoothed copies */
#define SMOOTH_BIGGEST (16u << 20)     /* larger than this: plot unsmoothed */
typedef struct smooth
{
  const void *from;
  int dw, dh;
  unsigned *area;
  size_t bytes;
  unsigned used;
  struct smooth *next;
} smooth;
static smooth *smooths;
static size_t smooth_total;
static unsigned smooth_tick;
static int smooth_on = 1;

void draw_init_mode (void)
{
  int v = 1;
  if (_swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 4, &v) == NULL)
    xeig = v;
  if (_swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 5, &v) == NULL)
    yeig = v;
  /* Log2BPP (mode variable 9) 3 or less: 256 colours or fewer. Plotting a
     32bpp photo there without dithering bands badly, so ask SpriteExtend
     to dither (R5 bit 6). */
  plot_flags = 0;
  if (_swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 9, &v) == NULL && v <= 3)
    plot_flags = 1 << 6;
  free (table);
  table = NULL;
  table_known = 0;
  while (smooths)                      /* sizes in pixels have changed */
    draw_forget (smooths->from);
}

void draw_set_smoothing (int on)
{
  smooth_on = on;
}

void draw_forget (const void *sprite)
{
  smooth **p = &smooths;
  while (*p)
    if ((*p)->from == sprite)
      {
        smooth *gone = *p;
        *p = gone->next;
        smooth_total -= gone->bytes;
        free (gone->area);
        free (gone);
      }
    else
      p = &(*p)->next;
}

/* A dw x dh smoothed copy of a w x h 32bpp sprite (its area, holding one
   sprite at offset 16), or NULL to plot the original scaled. */
static const unsigned *smoothed (const void *sprite, int w, int h, int dw, int dh)
{
  smooth *e, **p, **oldest;
  size_t bytes = 16 + 44 + (size_t) dw * dh * 4;
  const unsigned *sp = sprite;
  unsigned *a;
  if (!smooth_on || dw <= 0 || dh <= 0 || bytes > SMOOTH_BIGGEST || (dw == w && dh == h))
    return NULL;
  for (e = smooths; e; e = e->next)
    if (e->from == sprite && e->dw == dw && e->dh == dh)
      {
        e->used = ++smooth_tick;
        return e->area;
      }
  while (smooth_total + bytes > SMOOTH_LIMIT && smooths)
    {
      oldest = &smooths;
      for (p = &smooths; *p; p = &(*p)->next)
        if ((*p)->used < (*oldest)->used)
          oldest = p;
      e = *oldest;
      *oldest = e->next;
      smooth_total -= e->bytes;
      free (e->area);
      free (e);
    }
  e = malloc (sizeof *e);
  a = malloc (bytes);
  if (!e || !a)
    {
      free (e);
      free (a);
      return NULL;
    }
  memcpy (a + 4, sp, 44);              /* the sprite's header, then its new size */
  a[0] = (unsigned) bytes; a[1] = 1; a[2] = 16; a[3] = (unsigned) bytes;
  a[4] = (unsigned) (44 + (size_t) dw * dh * 4);
  a[8] = (unsigned) (dw - 1);
  a[9] = (unsigned) (dh - 1);
  a[12] = 44; a[13] = 44;
  if (resample32 ((const uint32_t *) sp + sp[8] / 4, w, h, (uint32_t *) (a + 15), dw, dh))
    {
      free (e);
      free (a);
      return NULL;
    }
  e->from = sprite;
  e->dw = dw;
  e->dh = dh;
  e->area = a;
  e->bytes = bytes;
  e->used = ++smooth_tick;
  e->next = smooths;
  smooths = e;
  smooth_total += bytes;
  return a;
}

/* Plots w x h sprite at (x, y) filling dw_os x dh_os OS units: a smoothed
   copy at exactly that many pixels, 1:1, when it can. */
static void plot_scaled (const void *area, const void *sprite, int w, int h, int x, int y, int dw_os, int dh_os)
{
  int dw = dw_os >> xeig, dh = dh_os >> yeig, scale[4];
  const unsigned *sm = smoothed (sprite, w, h, dw, dh);
  if (sm)
    {
      _swix (OS_SpriteOp, _INR (0, 7), 52 + 512, sm, sm + 4, x, y, plot_flags, 0, table);
      return;
    }
  scale[0] = dw_os; scale[1] = dh_os;
  scale[2] = w << xeig; scale[3] = h << yeig;
  _swix (OS_SpriteOp, _INR (0, 7), 52 + 512, area, sprite, x, y, plot_flags, scale, table);
}

int draw_xeig (void) { return xeig; }
int draw_yeig (void) { return yeig; }

static void gcol (unsigned rgb)
{
  _swix (ColourTrans_SetGCOL, _IN (0) | _INR (3, 4), rgb, 0, 0);
}

void draw_rect (int x0, int y0, int x1, int y1, unsigned rgb)
{
  gcol (rgb);
  _swix (OS_Plot, _INR (0, 2), 4, x0, y0);
  _swix (OS_Plot, _INR (0, 2), 101, x1, y1);
}

void draw_frame (int x0, int y0, int x1, int y1, unsigned rgb)
{
  int t = 2 << xeig > 4 ? 4 : 2 << xeig;
  draw_rect (x0, y0, x1, y0 + t, rgb);
  draw_rect (x0, y1 - t, x1, y1, rgb);
  draw_rect (x0, y0, x0 + t, y1, rgb);
  draw_rect (x1 - t, y0, x1, y1, rgb);
}

void draw_triangle (int x0, int y0, int x1, int y1, int x2, int y2, unsigned rgb)
{
  gcol (rgb);
  _swix (OS_Plot, _INR (0, 2), 4, x0, y0);
  _swix (OS_Plot, _INR (0, 2), 4, x1, y1);
  _swix (OS_Plot, _INR (0, 2), 85, x2, y2);
}

/* A five-pointed star as ten triangles round its centre. */
void draw_star (int cx, int cy, int r, unsigned rgb)
{
  int px[11], py[11], i;
  gcol (rgb);
  for (i = 0; i <= 10; i++)
    {
      double a = M_PI / 2 + i * M_PI / 5;
      int rr = (i & 1) ? r * 2 / 5 : r;
      px[i] = cx + (int) lround (rr * cos (a));
      py[i] = cy + (int) lround (rr * sin (a));
    }
  for (i = 0; i < 10; i++)
    {
      _swix (OS_Plot, _INR (0, 2), 4, px[i], py[i]);
      _swix (OS_Plot, _INR (0, 2), 4, cx, cy);
      _swix (OS_Plot, _INR (0, 2), 85, px[i + 1], py[i + 1]);
    }
}

void draw_text (int x, int y, const char *s, unsigned fg, unsigned bg)
{
  _swix (Wimp_TextOp, _INR (0, 2), 0, fg, bg);
  /* bit 30: baseline as the system font's, so y is the text's bottom. */
  _swix (Wimp_TextOp, _INR (0, 5), 2 | (1u << 30), s, -1, -1, x, y);
}

int draw_text_width (const char *s)
{
  int w = 0;
  if (_swix (Wimp_TextOp, _INR (0, 2) | _OUT (0), 1, s, 0, &w))
    return (int) strlen (s) * 16;
  return w;
}

static void ensure_table (const void *area, const void *sprite)
{
  int size = 0;
  if (table_known)
    return;
  table_known = 1;
  /* R5 bit 0: R1 is a sprite pointer (R0 a sprite area). */
  if (_swix (ColourTrans_SelectTable, _INR (0, 5) | _OUT (4), area, sprite, -1, -1, 0, 1, &size)
      || size <= 0)
    return;                            /* none needed: true colour to true colour */
  table = malloc ((size_t) size);
  if (table && _swix (ColourTrans_SelectTable, _INR (0, 5), area, sprite, -1, -1, table, 1))
    {
      free (table);
      table = NULL;
    }
}

/* Where draw_sprite_rect puts a w x h sprite in the box. 0 if it can't. */
int draw_fit (int w, int h, int bx0, int by0, int bx1, int by1, int out[4])
{
  int bw = bx1 - bx0, bh = by1 - by0, mul, div, dw, dh;
  out[0] = bx0; out[1] = by0; out[2] = bx1; out[3] = by1;
  if (w <= 0 || h <= 0 || bw <= 0 || bh <= 0)
    return 0;
  if ((long long) bw * h <= (long long) bh * w)
    {
      mul = bw; div = w;
    }
  else
    {
      mul = bh; div = h;
    }
  dw = (int) ((long long) w * mul / div);
  dh = (int) ((long long) h * mul / div);
  out[0] = bx0 + (bw - dw) / 2;
  out[1] = by0 + (bh - dh) / 2;
  out[2] = out[0] + dw;
  out[3] = out[1] + dh;
  return 1;
}

/* Makes the smoothed copy draw_sprite_rect will plot, now, outside the
   redraw: plotting is then a straight copy, quick enough that nothing
   shows being drawn. */
void draw_prepare (const void *sprite, int w, int h, int bx0, int by0, int bx1, int by1)
{
  int out[4];
  if (draw_fit (w, h, bx0, by0, bx1, by1, out))
    smoothed (sprite, w, h, (out[2] - out[0]) >> xeig, (out[3] - out[1]) >> yeig);
}

void draw_sprite_rect (const void *area, const void *sprite, int w, int h,
                       int bx0, int by0, int bx1, int by1, int out[4])
{
  /* Fit the sprite inside the box, keeping its shape, centred both ways.
     The scale is mul/div with mul in OS units and div in source pixels. */
  int bw = bx1 - bx0, bh = by1 - by0, mul, div, dw, dh;
  out[0] = bx0; out[1] = by0; out[2] = bx1; out[3] = by1;
  if (w <= 0 || h <= 0 || bw <= 0 || bh <= 0)
    return;
  ensure_table (area, sprite);
  if ((long long) bw * h <= (long long) bh * w)
    {
      mul = bw; div = w;
    }
  else
    {
      mul = bh; div = h;
    }
  dw = (int) ((long long) w * mul / div);
  dh = (int) ((long long) h * mul / div);
  out[0] = bx0 + (bw - dw) / 2;
  out[1] = by0 + (bh - dh) / 2;
  out[2] = out[0] + dw;
  out[3] = out[1] + dh;
  plot_scaled (area, sprite, w, h, out[0], out[1], dw, dh);
}

void draw_sprite_at (const void *area, const void *sprite, int x, int y)
{
  ensure_table (area, sprite);
  _swix (OS_SpriteOp, _INR (0, 7), 52 + 512, area, sprite, x, y, plot_flags, 0, table);
}

void draw_sprite_masked (const void *area, const void *sprite, int x, int y)
{
  ensure_table (area, sprite);
  _swix (OS_SpriteOp, _INR (0, 7), 52 + 512, area, sprite, x, y, plot_flags | 8, 0, table);
}

void draw_line (int x0, int y0, int x1, int y1, unsigned rgb)
{
  gcol (rgb);
  _swix (OS_Plot, _INR (0, 2), 4, x0, y0);
  _swix (OS_Plot, _INR (0, 2), 5, x1, y1);
}

void draw_circle (int cx, int cy, int r, unsigned rgb)
{
  /* OS_Plot 4 (move) to the centre, then 149: circle outline through a point. */
  gcol (rgb);
  _swix (OS_Plot, _INR (0, 2), 4, cx, cy);
  _swix (OS_Plot, _INR (0, 2), 149, cx + r, cy);
}

static void filled_circle (int cx, int cy, int r, unsigned rgb)
{
  /* OS_Plot 157: a filled circle, centre at the last point, through this one. */
  gcol (rgb);
  _swix (OS_Plot, _INR (0, 2), 4, cx, cy);
  _swix (OS_Plot, _INR (0, 2), 157, cx + r, cy);
}

/* A filled rectangle with rounded corners of radius r. */
void draw_round_rect (int x0, int y0, int x1, int y1, int r, unsigned rgb)
{
  if (r * 2 > x1 - x0) r = (x1 - x0) / 2;
  if (r * 2 > y1 - y0) r = (y1 - y0) / 2;
  draw_rect (x0 + r, y0, x1 - r, y1, rgb);
  draw_rect (x0, y0 + r, x1, y1 - r, rgb);
  filled_circle (x0 + r, y0 + r, r, rgb);
  filled_circle (x1 - r, y0 + r, r, rgb);
  filled_circle (x0 + r, y1 - r, r, rgb);
  filled_circle (x1 - r, y1 - r, r, rgb);
}

/* A see-through panel (a tip, a note on the photo): what is on the screen
   there mixed with dark grey, so the picture shows through, with rounded
   corners of radius r and a lighter edge. Drawn straight into the screen
   (the photo has been plotted there already), within the graphics window
   the Wimp set for this rectangle; the grey is the same in every channel,
   so the screen's colour order doesn't matter. 32 bits a pixel only:
   elsewhere a solid panel. Coordinates: OS units, the screen's. */
#define GLASS_GREY 0x1C
#define GLASS_ALPHA 176                /* of 255: how much grey */
#define GLASS_EDGE 0x6A
#define GLASS_EDGE_ALPHA 150
void draw_glass (int x0, int y0, int x1, int y1, int r)
{
  static const int vars[] = { 148, 6, 9, 128, 129, 130, 131, 12, -1 };
  int v[8], px0, px1, py0, py1, rr, x, y;
  if (_swix (OS_ReadVduVariables, _INR (0, 1), vars, v) || v[2] != 5 || !v[0] || v[1] <= 0)
    {
      draw_round_rect (x0, y0, x1, y1, r, (unsigned) GLASS_GREY * 0x01010100u);
      return;
    }
  px0 = x0 >> xeig; px1 = (x1 >> xeig) - 1;
  py0 = y0 >> yeig; py1 = (y1 >> yeig) - 1;
  rr = r >> xeig;
  if (rr < 1) rr = 1;
  for (y = py0 > v[4] ? py0 : v[4]; y <= py1 && y <= v[6]; y++)
    {
      unsigned char *row = (unsigned char *) v[0] + (size_t) (v[7] - y) * (size_t) v[1];
      int dy = y < py0 + rr ? py0 + rr - y : y > py1 - rr ? y - (py1 - rr) : 0;
      for (x = px0 > v[3] ? px0 : v[3]; x <= px1 && x <= v[5]; x++)
        {
          int dx = x < px0 + rr ? px0 + rr - x : x > px1 - rr ? x - (px1 - rr) : 0, d2 = dx * dx + dy * dy, edge, c, a, k;
          unsigned char *p = row + (size_t) x * 4;
          if (d2 > rr * rr)
            continue;                  /* outside a rounded corner */
          edge = d2 > (rr - 1) * (rr - 1) || x == px0 || x == px1 || y == py0 || y == py1;
          c = edge ? GLASS_EDGE : GLASS_GREY;
          a = edge ? GLASS_EDGE_ALPHA : GLASS_ALPHA;
          for (k = 0; k < 3; k++)
            p[k] = (unsigned char) ((p[k] * (255 - a) + c * a + 127) / 255);
        }
    }
}

/* Colour labels' colours (&BBGGRR00), 0 for none. */
const unsigned draw_label_rgb[8] = { 0, 0x3030D800u, 0x1C8CF000u, 0x20D0F000u, 0x40A83C00u, 0xD8782800u,
                                     0xB0409000u, 0x90909000u };

void draw_label_dot (int cx, int cy, int r, int label)
{
  if (label <= 0 || label > 7)
    {
      draw_circle (cx, cy, r, 0x80808000u);   /* none: an empty ring */
      return;
    }
  filled_circle (cx, cy, r, 0x30303000u);
  filled_circle (cx, cy, r - 2, draw_label_rgb[label]);
}

void draw_donut (int cx, int cy, int ro, int ri, int pct, int spin, unsigned fg, unsigned track, unsigned bg)
{
  double from, span;
  int steps, i;
  filled_circle (cx, cy, ro, track);
  if (pct < 0)
    {
      from = M_PI / 2 - spin * M_PI / 4;
      span = M_PI / 2;
    }
  else
    {
      from = M_PI / 2;
      span = 2 * M_PI * (pct > 100 ? 100 : pct) / 100.0;
    }
  if (span > 0)
    {
      /* A fan of thin triangles from the centre, clockwise. */
      steps = (int) (span / (2 * M_PI) * 48) + 1;
      gcol (fg);
      for (i = 0; i < steps; i++)
        {
          double a0 = from - span * i / steps, a1 = from - span * (i + 1) / steps;
          _swix (OS_Plot, _INR (0, 2), 4, cx, cy);
          _swix (OS_Plot, _INR (0, 2), 4, cx + (int) (ro * cos (a0)), cy + (int) (ro * sin (a0)));
          _swix (OS_Plot, _INR (0, 2), 85, cx + (int) (ro * cos (a1)), cy + (int) (ro * sin (a1)));
        }
    }
  if (ri > 0)
    filled_circle (cx, cy, ri, bg);
}

void draw_sprite_fit (const void *area, const void *sprite, int w, int h,
                      int bx0, int by0, int bx1, int by1, int out[4])
{
  int box = (bx1 - bx0) < (by1 - by0) ? (bx1 - bx0) : (by1 - by0);
  int big = w > h ? w : h;
  int dw, dh;
  out[0] = bx0; out[1] = by0; out[2] = bx1; out[3] = by1;
  if (big <= 0 || box <= 0)
    return;
  ensure_table (area, sprite);
  dw = w * box / big;
  dh = h * box / big;
  /* Centred across, sitting on the bottom of the box (on the photo's name). */
  out[0] = bx0 + ((bx1 - bx0) - dw) / 2;
  out[1] = by0;
  out[2] = out[0] + dw;
  out[3] = by0 + dh;
  plot_scaled (area, sprite, w, h, out[0], out[1], dw, dh);
}
