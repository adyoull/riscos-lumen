/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* layer.c: see layer.h. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "layer.h"
#include "export.h"
#include "develop.h"

static layer_resolver *resolver;
static void *resolver_ctx;

void layer_set_resolver (layer_resolver *fn, void *ctx)
{
  resolver = fn;
  resolver_ctx = ctx;
}

void *layer_resolver_ctx (void)
{
  return resolver ? resolver_ctx : NULL;
}

int layer_resolve (long long id, layer_source *src)
{
  memset (src, 0, sizeof *src);
  if (!resolver || id <= 0 || resolver (resolver_ctx, id, src))
    return -1;
  memset (&src->r.layer, 0, sizeof src->r.layer);   /* no layers of layers */
  return 0;
}

struct layer_job
{
  exporter *e;
  int cw, ch, mode;
  char err[200];
};

layer_job *layer_start (const recipe *base, int fw, int fh, int cw, int ch, char *err, size_t en)
{
  layer_job *j;
  layer_source *s;
  export_opts o;
  int uw, uh, ow, oh, side;
  if (!recipe_layer_shown (base) || cw <= 0 || ch <= 0)
    {
      snprintf (err, en, "No overlay");
      return NULL;
    }
  if (!(j = calloc (1, sizeof *j)) || !(s = malloc (sizeof *s)))
    {
      free (j);
      snprintf (err, en, "Not enough memory for the overlay");
      return NULL;
    }
  if (layer_resolve (base->layer.id, s))
    {
      snprintf (err, en, "The overlay's photo isn't in the library");
      free (s);
      free (j);
      return NULL;
    }
  j->cw = cw;
  j->ch = ch;
  j->mode = (int) base->v[P_LAYER_MODE];
  /* The same scale as the base: its canvas against its full size. */
  uw = s->orientation >= 5 ? s->h : s->w;
  uh = s->orientation >= 5 ? s->w : s->h;
  export_plan_size (uw, uh, &s->r, 0, &ow, &oh);
  side = 0;
  if (fw > 0 && fh > 0 && ow > 0 && oh > 0)
    {
      double sc = (fw > fh ? (double) cw / fw : (double) ch / fh);
      int full = ow > oh ? ow : oh;
      side = (int) floor (full * sc + 0.5);
      if (side >= full || side < 1)
        side = 0;                      /* full size */
    }
  memset (&o, 0, sizeof o);
  o.format = EXPORT_MEMORY;
  o.max_side = side;
  j->e = export_start (s->path, s->w, s->h, s->orientation, &s->r, "", &o, err, en);
  free (s);
  if (!j->e)
    {
      free (j);
      return NULL;
    }
  return j;
}

int layer_on_main (const layer_job *j)
{
  return j && j->e && export_on_main (j->e);
}

int layer_step (layer_job *j, int rows)
{
  int r = export_step (j->e, rows);
  if (r < 0)
    snprintf (j->err, sizeof j->err, "The overlay: %s", export_error (j->e));
  return r;
}

const char *layer_error (const layer_job *j)
{
  return j->err;
}

uint16_t layer_fill_value (int mode)
{
  return mode == BLEND_MULTIPLY || mode == BLEND_DIVIDE ? 65535 : 0;
}

void layer_canvas_fill (layer_canvas *c, int mode)
{
  uint16_t v = layer_fill_value (mode);
  int x, y;
  c->fill = mode;
  for (y = 0; y < c->h; y++)
    {
      uint16_t *row = c->px + (size_t) y * c->w * 3;
      int in = y >= c->y0 && y < c->y1;
      for (x = 0; x < c->w; x++)
        if (!in || x < c->x0 || x >= c->x1)
          row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = v;
    }
}

int layer_take (layer_job *j, layer_canvas *c)
{
  int w, h, y, ox, oy, sx0, sy0, n;
  uint16_t *m = export_take_memory (j->e, &w, &h);
  memset (c, 0, sizeof *c);
  if (!m)
    return -1;
  if (!(c->px = malloc ((size_t) j->cw * j->ch * 3 * sizeof *c->px)))
    {
      free (m);
      return -1;
    }
  c->w = j->cw;
  c->h = j->ch;
  /* Centred (a pixel either way, as Combine does); cut where it's bigger. */
  ox = (c->w - w) / 2;
  oy = (c->h - h) / 2;
  sx0 = ox < 0 ? -ox : 0;
  sy0 = oy < 0 ? -oy : 0;
  c->x0 = ox < 0 ? 0 : ox;
  c->y0 = oy < 0 ? 0 : oy;
  c->x1 = ox + w > c->w ? c->w : ox + w;
  c->y1 = oy + h > c->h ? c->h : oy + h;
  n = c->x1 - c->x0;
  dev16_to_linear (m, m, (size_t) w * h);
  for (y = c->y0; y < c->y1; y++)
    memcpy (c->px + ((size_t) y * c->w + c->x0) * 3, m + ((size_t) (y - c->y0 + sy0) * w + sx0) * 3,
            (size_t) n * 3 * sizeof *m);
  free (m);
  layer_canvas_fill (c, j->mode);
  return 0;
}

void layer_free (layer_job *j)
{
  if (!j)
    return;
  export_free (j->e);
  free (j);
}

int layer_make (const recipe *base, int fw, int fh, int cw, int ch, layer_canvas *c, char *err, size_t en)
{
  layer_job *j = layer_start (base, fw, fh, cw, ch, err, en);
  int r;
  memset (c, 0, sizeof *c);
  if (!j)
    return -1;
  while ((r = layer_step (j, 64)) == 0)
    ;
  if (r < 0 || layer_take (j, c))
    {
      snprintf (err, en, "%s", r < 0 ? layer_error (j) : "Not enough memory for the overlay");
      layer_free (j);
      return -1;
    }
  layer_free (j);
  return 0;
}

int layer_canvas_from_rgb8 (const unsigned char *rgb, int w, int h, int tw, int th, int cw, int ch, int mode,
                            layer_canvas *c)
{
  const uint16_t *s2l = dev_srgb_to_linear ();
  int x, y, ox, oy;
  memset (c, 0, sizeof *c);
  if (!rgb || w <= 0 || h <= 0 || tw <= 0 || th <= 0 || cw <= 0 || ch <= 0)
    return -1;
  if (!(c->px = malloc ((size_t) cw * ch * 3 * sizeof *c->px)))
    return -1;
  c->w = cw;
  c->h = ch;
  ox = (cw - tw) / 2;
  oy = (ch - th) / 2;
  c->x0 = ox < 0 ? 0 : ox;
  c->y0 = oy < 0 ? 0 : oy;
  c->x1 = ox + tw > cw ? cw : ox + tw;
  c->y1 = oy + th > ch ? ch : oy + th;
  /* Each canvas pixel from the picture, bilinear, in linear light. */
  for (y = c->y0; y < c->y1; y++)
    {
      double fy = ((y - oy) + 0.5) * h / th - 0.5;
      int y0 = fy < 0 ? 0 : (int) fy, y1 = y0 + 1 < h ? y0 + 1 : y0;
      double ay = fy - y0 < 0 ? 0 : fy - y0;
      for (x = c->x0; x < c->x1; x++)
        {
          double fx = ((x - ox) + 0.5) * w / tw - 0.5;
          int x0 = fx < 0 ? 0 : (int) fx, x1 = x0 + 1 < w ? x0 + 1 : x0, k;
          double ax = fx - x0 < 0 ? 0 : fx - x0;
          for (k = 0; k < 3; k++)
            {
              double v = (s2l[rgb[((size_t) y0 * w + x0) * 3 + k]] * (1 - ax) + s2l[rgb[((size_t) y0 * w + x1) * 3 + k]] * ax) * (1 - ay)
                       + (s2l[rgb[((size_t) y1 * w + x0) * 3 + k]] * (1 - ax) + s2l[rgb[((size_t) y1 * w + x1) * 3 + k]] * ax) * ay;
              c->px[((size_t) y * cw + x) * 3 + k] = (uint16_t) (v + 0.5);
            }
        }
    }
  layer_canvas_fill (c, mode);
  return 0;
}

void layer_canvas_free (layer_canvas *c)
{
  free (c->px);
  memset (c, 0, sizeof *c);
}

int layer_canvas_scale (const layer_canvas *from, int w, int h, layer_canvas *to)
{
  int x, y, *xs;
  memset (to, 0, sizeof *to);
  if (!from->px || w <= 0 || h <= 0)
    return -1;
  to->px = malloc ((size_t) w * h * 3 * sizeof *to->px);
  xs = malloc ((size_t) w * sizeof *xs);
  if (!to->px || !xs)
    {
      free (to->px);
      free (xs);
      to->px = NULL;
      return -1;
    }
  to->w = w;
  to->h = h;
  for (x = 0; x < w; x++)
    xs[x] = (int) (((long long) x * 2 + 1) * from->w / (2LL * w));
  for (y = 0; y < h; y++)
    {
      const uint16_t *s = from->px + (size_t) ((((long long) y * 2 + 1) * from->h) / (2LL * h)) * from->w * 3;
      uint16_t *d = to->px + (size_t) y * w * 3;
      for (x = 0; x < w; x++)
        memcpy (d + 3 * x, s + 3 * xs[x], 3 * sizeof *d);
    }
  free (xs);
  to->x0 = (int) ((long long) from->x0 * w / from->w);
  to->x1 = (int) (((long long) from->x1 * w + from->w - 1) / from->w);
  to->y0 = (int) ((long long) from->y0 * h / from->h);
  to->y1 = (int) (((long long) from->y1 * h + from->h - 1) / from->h);
  to->fill = from->fill;
  return 0;
}

unsigned layer_blend_value (unsigned a, unsigned b, int mode, unsigned max)
{
  unsigned v;
  switch (mode)
    {
    case BLEND_ADD:
      v = a + b > max ? max : a + b;
      break;
    case BLEND_LIGHTEN:
      v = a > b ? a : b;
      break;
    case BLEND_SUBTRACT:
      v = a > b ? a - b : 0;
      break;
    case BLEND_MULTIPLY:
      v = (unsigned) (((unsigned long long) a * b + max / 2) / max);
      break;
    case BLEND_DIVIDE:
      if (b == 0)
        v = a ? max : 0;
      else
        {
          unsigned long long q = ((unsigned long long) a * max + b / 2) / b;
          v = q > max ? max : (unsigned) q;
        }
      break;
    default:                           /* Screen */
      v = max - (unsigned) (((unsigned long long) (max - a) * (max - b) + max / 2) / max);
      break;
    }
  return v;
}

/* a towards v by opacity k (0-256). */
static inline unsigned mix (unsigned a, unsigned v, unsigned k)
{
  return k >= 256 ? v : (unsigned) (((int) a * 256 + ((int) v - (int) a) * (int) k + 128) >> 8);
}

void layer_blend32 (uint32_t *px, const uint16_t *lin, size_t n, int mode, float opacity)
{
  const uint8_t *l2s = dev_linear_to_srgb ();
  unsigned k = (unsigned) (opacity * 2.56f + 0.5f);
  size_t i;
  if (k > 256)
    k = 256;
  for (i = 0; i < n; i++, lin += 3)
    {
      uint32_t p = px[i];
      unsigned r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255;
      r = mix (r, layer_blend_value (r, l2s[lin[0]], mode, 255), k);
      g = mix (g, layer_blend_value (g, l2s[lin[1]], mode, 255), k);
      b = mix (b, layer_blend_value (b, l2s[lin[2]], mode, 255), k);
      px[i] = (p & 0xFF000000u) | r | (g << 8) | (b << 16);
    }
}

void layer_blend48 (uint16_t *px, const uint16_t *lin, size_t n, int mode, float opacity)
{
  const uint16_t *l2s = dev_linear_to_srgb16 ();
  unsigned k = (unsigned) (opacity * 2.56f + 0.5f);
  size_t i;
  if (k > 256)
    k = 256;
  for (i = 0; i < n * 3; i++)
    px[i] = (uint16_t) mix (px[i], layer_blend_value (px[i], l2s[lin[i]], mode, 65535), k);
}
