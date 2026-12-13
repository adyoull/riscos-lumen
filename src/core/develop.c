/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* develop.c: see develop.h. Float maths only when building tables;
   the per-pixel work is integer. */
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "develop.h"
#include "layer.h"
#include "retouch.h"
#include "geometry.h"
#include "simd.h"
#include "mt.h"

static uint16_t s2l[256];
static uint8_t l2s[65536];
static uint16_t *s2l16, *l2s16;        /* 16-bit, made when first wanted */
static int recip[256];                 /* 65536 / (i + 1): vibrancy's relative spread without dividing */
static uint32_t inv_span[256];         /* 2^32 / i rounded up: n / i as (n * inv_span[i]) >> 32, exactly, for n below 2^24 */
static int tables_made;

static double srgb_decode (double v)  /* sRGB-encoded 0-1 to linear */
{
  return v <= 0.04045 ? v / 12.92 : pow ((v + 0.055) / 1.055, 2.4);
}

static double srgb_encode (double v)  /* linear 0-1 to sRGB-encoded */
{
  return v <= 0.0031308 ? v * 12.92 : 1.055 * pow (v, 1 / 2.4) - 0.055;
}

static void make_tables (void)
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
    s2l[i] = (uint16_t) lround (srgb_decode (i / 255.0) * 65535);
  for (i = 0; i < 65536; i++)
    l2s[i] = (uint8_t) lround (srgb_encode (i / 65535.0) * 255);
  for (i = 0; i < 256; i++)
    recip[i] = 65536 / (i + 1);
  for (i = 1; i < 256; i++)
    inv_span[i] = (uint32_t) (((1ull << 32) + i - 1) / i);
  MT_SET (tables_made);
  mt_unlock ();
}

const uint16_t *dev_srgb_to_linear (void) { make_tables (); return s2l; }

static int tables16_made;

static void make_tables16 (void)
{
  int i;
  uint16_t *a, *b;
  if (MT_READY (tables16_made))
    return;
  mt_lock ();
  if (!tables16_made)
    {
      a = malloc (65536 * sizeof *a);
      b = malloc (65536 * sizeof *b);
      if (!a || !b)
        abort ();                      /* 256 KB, at start: nothing can go on without */
      for (i = 0; i < 65536; i++)
        {
          a[i] = (uint16_t) lround (srgb_decode (i / 65535.0) * 65535);
          b[i] = (uint16_t) lround (srgb_encode (i / 65535.0) * 65535);
        }
      s2l16 = a;
      l2s16 = b;
      MT_SET (tables16_made);
    }
  mt_unlock ();
}

const uint16_t *dev_srgb16_to_linear (void) { make_tables16 (); return s2l16; }
const uint16_t *dev_linear_to_srgb16 (void) { make_tables16 (); return l2s16; }

/* The conversions to linear, in pieces of 64K pixels on every core
   (mt_bands). */
#define CONV_PIECE 65536
typedef struct { const uint16_t *enc16; const unsigned char *enc8; uint16_t *lin; size_t pixels; } conv_job;

static void conv16_band (void *arg, int a, int b, int slot)
{
  conv_job *j = arg;
  size_t i = (size_t) a * CONV_PIECE * 3, e = (size_t) b * CONV_PIECE;
  (void) slot;
  if (e > j->pixels)
    e = j->pixels;
  for (e *= 3; i < e; i++)
    j->lin[i] = s2l16[j->enc16[i]];
}

void dev16_to_linear (const uint16_t *enc, uint16_t *lin, size_t pixels)
{
  conv_job j = { enc, NULL, lin, pixels };
  make_tables16 ();
  mt_bands (conv16_band, &j, 0, (int) ((pixels + CONV_PIECE - 1) / CONV_PIECE), 1);
}
const uint8_t *dev_linear_to_srgb (void) { make_tables (); return l2s; }

static void conv8_band (void *arg, int a, int b, int slot)
{
  conv_job *j = arg;
  size_t i = (size_t) a * CONV_PIECE * 3, e = (size_t) b * CONV_PIECE;
  (void) slot;
  if (e > j->pixels)
    e = j->pixels;
  for (e *= 3; i < e; i++)
    j->lin[i] = s2l[j->enc8[i]];
}

void dev_to_linear (const unsigned char *rgb, uint16_t *lin, size_t pixels)
{
  conv_job j = { NULL, rgb, lin, pixels };
  make_tables ();
  mt_bands (conv8_band, &j, 0, (int) ((pixels + CONV_PIECE - 1) / CONV_PIECE), 1);
}

static double clamp01 (double v)
{
  return v < 0 ? 0 : v > 1 ? 1 : v;
}

/* The curves' tables while develop_prepare works (its own: a worker
   thread may be preparing another at the same time). */
typedef struct
{
  float t[CURVE_COUNT][1024];
  int has[CURVE_COUNT];
} curves;

static double curve_at_ (const curves *cv, int c, double p)
{
  const float (*curve_tab)[1024] = cv->t;
  double f = p * 1023;
  int i = (int) f;
  if (i >= 1023)
    return curve_tab[c][1023];
  return curve_tab[c][i] + (curve_tab[c][i + 1] - curve_tab[c][i]) * (f - i);
}

void develop_prepare (develop *d, const recipe *r)
{
  double t = r->v[P_TEMP] / 100.0, n = r->v[P_TINT] / 100.0;
  double gain = pow (2.0, r->v[P_EV]);
  double mul[3], black = r->v[P_BLACK] / 100.0, white = r->v[P_WHITE] / 100.0;
  double gamma = pow (2.0, -r->v[P_MID] / 100.0);   /* +100: midtones a stop-ish brighter */
  double k = r->v[P_CONTRAST] / 100.0;
  int c, i;
  curves *cv = malloc (sizeof *cv);
#define curve_has cv->has
#define curve_at(c, p) curve_at_ (cv, c, p)
  if (!cv)
    abort ();                          /* 16 KB */
  make_tables ();
  /* Warmer: more red, less blue. Tint: magenta (+) takes green down.
     Scaled so mid grey keeps its luminance. */
  mul[0] = 1 + 0.30 * t + 0.05 * n;
  mul[1] = 1 - 0.20 * n;
  mul[2] = 1 - 0.30 * t + 0.05 * n;
  {
    double y = 0.2126 * mul[0] + 0.7152 * mul[1] + 0.0722 * mul[2];
    for (c = 0; c < 3; c++)
      mul[c] /= y;
  }
  if (white - black < 0.05)
    white = black + 0.05;
  /* Curves, on the value as seen (after levels and contrast): RGB, then
     the channel's own. Tables of 1024 steps, read with interpolation. */
  for (c = 0; c < CURVE_COUNT; c++)
    if ((cv->has[c] = !recipe_curve_is_identity (&r->curve[c])))
      recipe_curve_table (&r->curve[c], cv->t[c], 1024);
  for (c = 0; c < 3; c++)
    for (i = 0; i <= DEV_LUT_SIZE; i++)
      {
        /* Entry i is the value for 16 * i (read between entries, so the
           tones are smooth at 16 bits, the faint end of a stretched
           astronomy picture too); black (0) is exact, and the last is for
           white. */
        double x = i * 16.0 / 65535.0, p;
        if (x > 1)
          x = 1;
        x *= mul[c] * gain;
        p = srgb_encode (clamp01 (x));
        p = clamp01 ((p - black) / (white - black));
        if (gamma != 1.0)
          p = pow (p, gamma);
        if (k != 0)
          {
            /* An S-curve about the middle: smoothstep, blended by k
               (negative k flattens towards a straight line and past it). */
            double s = p * p * (3 - 2 * p);
            p = clamp01 (p + k * (s - p));
          }
        if (curve_has[CURVE_RGB])
          p = curve_at (CURVE_RGB, p);
        if (curve_has[CURVE_RED + c])
          p = curve_at (CURVE_RED + c, p);
        d->tone[c][i] = (uint16_t) lround (srgb_decode (p) * 65535);
      }
  /* The last entry (for 65536) set so that 65535, fifteen sixteenths of
     the way to it from 65520, gives white's value exactly. */
  for (c = 0; c < 3; c++)
    {
      double x = mul[c] * gain, p, last;
      long v;
      p = srgb_encode (clamp01 (x));
      p = clamp01 ((p - black) / (white - black));
      if (gamma != 1.0)
        p = pow (p, gamma);
      if (k != 0)
        {
          double s = p * p * (3 - 2 * p);
          p = clamp01 (p + k * (s - p));
        }
      if (curve_has[CURVE_RGB])
        p = curve_at (CURVE_RGB, p);
      if (curve_has[CURVE_RED + c])
        p = curve_at (CURVE_RED + c, p);
      last = srgb_decode (p) * 65535;
      v = lround (d->tone[c][DEV_LUT_SIZE - 1] + (last - d->tone[c][DEV_LUT_SIZE - 1]) * 16.0 / 15.0);
      d->tone[c][DEV_LUT_SIZE] = (uint16_t) (v < 0 ? 0 : v > 65535 ? 65535 : v);
    }
#undef curve_has
#undef curve_at
  free (cv);
  d->hs_hl = r->v[P_HIGHLIGHTS] / 100.0f;
  d->hs_sh = r->v[P_SHADOWS] / 100.0f;
  d->hs = d->hs_hl > 0 || d->hs_sh > 0;
  d->gw = d->gh = 1;
  d->gain[0] = 4096;                   /* no map yet: unchanged */
  d->fw = d->fh = 1;
  d->rx = d->ry = 0;
  d->sat = (int) lround (65536 * (1 + r->v[P_SATURATION] / 100.0));
  d->vib = (int) lround (65536 * (r->v[P_VIBRANCE] / 100.0));
  /* Split toning: a colour for the shadows and one for the highlights,
     each a hue at half saturation scaled to keep luminance, blended in by
     lightness (as seen) and by its strength. */
  d->toning = r->v[P_TONE_SH] > 0 || r->v[P_TONE_HI] > 0;
  if (d->toning)
    {
      double tc[2][3];
      int w;
      for (w = 0; w < 2; w++)
        {
          double h = (w ? r->v[P_TONE_HI_HUE] : r->v[P_TONE_SH_HUE]) / 60.0, f, rgb[3], y;
          int sec = (int) floor (h) % 6;
          f = h - floor (h);
          switch (sec)
            {
            case 0: rgb[0] = 1; rgb[1] = f; rgb[2] = 0; break;
            case 1: rgb[0] = 1 - f; rgb[1] = 1; rgb[2] = 0; break;
            case 2: rgb[0] = 0; rgb[1] = 1; rgb[2] = f; break;
            case 3: rgb[0] = 0; rgb[1] = 1 - f; rgb[2] = 1; break;
            case 4: rgb[0] = f; rgb[1] = 0; rgb[2] = 1; break;
            default: rgb[0] = 1; rgb[1] = 0; rgb[2] = 1 - f; break;
            }
          for (c = 0; c < 3; c++)
            rgb[c] = srgb_decode (0.5 + 0.5 * rgb[c]);   /* half saturation, in linear light */
          y = 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
          for (c = 0; c < 3; c++)
            tc[w][c] = rgb[c] / y;
        }
      for (i = 0; i < 256; i++)
        {
          double l = srgb_encode ((i + 0.5) / 256.0);
          double ws = (1 - l) * (1 - l) * r->v[P_TONE_SH] / 100.0, wh = l * l * r->v[P_TONE_HI] / 100.0;
          for (c = 0; c < 3; c++)
            {
              double g = 1 + ws * (tc[0][c] - 1) + wh * (tc[1][c] - 1);
              d->tint[c][i] = (uint16_t) lround (g < 0 ? 0 : g > 15 ? 15 * 4096 : g * 4096);
            }
        }
    }
  /* Colour: each band's three values, from the bands either side of a
     hue (in a straight line between their centres), as tables by degree. */
  d->bw = (int) lround (r->v[P_BW_AMOUNT] / 100.0 * 256);
  d->bw_w[0] = (int) lround (r->v[P_BW_RED] / 100.0 * 1024);
  d->bw_w[1] = (int) lround (r->v[P_BW_GREEN] / 100.0 * 1024);
  d->bw_w[2] = (int) lround (r->v[P_BW_BLUE] / 100.0 * 1024);
  d->hsl = 0;
  for (i = P_HSL; i <= P_HSL_END; i++)
    if (r->v[i] != 0)
      d->hsl = 1;
  if (d->hsl)
    for (i = 0; i < 360; i++)
      {
        int b = HSL_BANDS - 1, nb;
        double c0, c1, t, v[3];
        for (c = 0; c < HSL_BANDS; c++)
          if (recipe_hsl_centre[c] <= i)
            b = c;
        nb = (b + 1) % HSL_BANDS;
        c0 = recipe_hsl_centre[b];
        c1 = recipe_hsl_centre[nb] + (nb == 0 ? 360 : 0);
        t = (i < c0 ? i + 360 - c0 : i - c0) / (c1 - c0);
        t = t * t * (3 - 2 * t);       /* smooth from one band to the next */
        for (c = 0; c < 3; c++)
          v[c] = ((1 - t) * r->v[HSL_PARAM (b, c)] + t * r->v[HSL_PARAM (nb, c)]) / 100.0;
        {
          double a = v[HSL_HUE] * 30 * 3.14159265358979 / 180;   /* 100: 30 degrees round */
          d->hsl_cos[i] = (int16_t) lround (cos (a) * 16384);
          d->hsl_sin[i] = (int16_t) lround (sin (a) / sqrt (3.0) * 16384);
        }
        d->hsl_sat[i] = (uint16_t) lround (256 * (1 + v[HSL_SAT]));          /* -100: grey, +100: twice */
        d->hsl_lum[i] = (uint16_t) lround (4096 * pow (2.0, v[HSL_LUM]));    /* a stop either way */
      }
  /* Glow (laid on by develop_mask's grid). */
  d->glow = r->v[P_GLOW_AMOUNT] > 0 ? (int) lround (r->v[P_GLOW_AMOUNT] / 100.0 * 256) : 0;
  d->glow_sigma = (float) (0.01 + r->v[P_GLOW_SPREAD] / 100.0 * 0.11);
  d->glow_high = (float) (r->v[P_GLOW_HIGH] / 100.0 * 0.85);
  d->glow_warm = (float) (r->v[P_GLOW_WARM] / 100.0);
  d->ggw = d->ggh = 0;                 /* none until develop_mask */
  /* Vignette: from the midpoint (as a share of the way to the corners) out,
     smoothly to 2 stops darker (or lighter) at the corners at 100. */
  d->vig = r->v[P_VIG_AMOUNT] != 0;
  if (d->vig)
    {
      double r0 = r->v[P_VIG_MID] / 100.0 * 0.95, stops = r->v[P_VIG_AMOUNT] / 100.0 * 2;
      for (i = 0; i <= 256; i++)
        {
          double dist = sqrt (i / 256.0), s = dist <= r0 ? 0 : (dist - r0) / (1 - r0);
          s = s > 1 ? 1 : s * s * (3 - 2 * s);
          d->vig_gain[i] = (uint16_t) lround (4096 * pow (2.0, stops * s));
        }
    }
  /* Identity: every table entry maps its bin to its own middle. */
  {
    recipe look = *r;
    int p;
    for (p = P_NOISE_LUM; p <= P_SHARP_RADIUS; p++)   /* noise reduction and sharpening come after develop */
      look.v[p] = recipe_params[p].def;
    for (p = P_FIRST_GEOMETRY; p < P_COUNT; p++)      /* and geometry before it */
      look.v[p] = recipe_params[p].def;
    look.nspots = look.nstrokes = look.nmasks = 0;    /* and retouching and masks */
    look.lens.on = 0;                                 /* and lens correction */
    d->identity = recipe_is_default (&look);
  }
}

/* One pixel: tone tables, then saturation and vibrancy around luminance.
   All 32-bit: the factor is in 1/256ths (at most 768) and a difference
   from luminance at most 65535, so the products stay under 2^26. No
   division: vibrancy weighs a colour by its channels' spread relative to
   the brightest, through a reciprocal table. */
/* Colour (HSL): the hue and how colourful from the colour as seen (8-bit
   sRGB), then, in linear light, the colour turned round the grey axis
   (Rodrigues' formula: the part off grey turns, its length kept), its
   saturation scaled, and its brightness scaled by how colourful it is (so
   greys stay as they are). */
static inline void hsl_step (const develop *d, int *pr, int *pg, int *pb)
{
  int R = *pr, G = *pg, B = *pb;
  int r8 = l2s[R], g8 = l2s[G], b8 = l2s[B];
  int mx = r8 > g8 ? (r8 > b8 ? r8 : b8) : (g8 > b8 ? g8 : b8);
  int mn = r8 < g8 ? (r8 < b8 ? r8 : b8) : (g8 < b8 ? g8 : b8);
  int span = mx - mn, h, chroma, m, dr, dg, db, cs, sn, f, gn;
  if (span < 2)
    return;
  /* Hue in degrees: six sectors of 60 (the division by the span done by
     multiplying: ARMv7 has no divide instruction). */
  {
    int n = mx == r8 ? g8 - b8 : mx == g8 ? b8 - r8 : r8 - g8, q;
    unsigned an = (unsigned) (n < 0 ? -n : n) * 60u;
    q = (int) (((uint64_t) an * inv_span[span]) >> 32);
    q = n < 0 ? -q : q;
    h = mx == r8 ? q : mx == g8 ? 120 + q : 240 + q;
  }
  if (h < 0)
    h += 360;
  if (h >= 360)
    h -= 360;
  chroma = (span * recip[mx]) >> 8;    /* 0-256 */
  m = (R + G + B) / 3;
  dr = R - m; dg = G - m; db = B - m;
  cs = d->hsl_cos[h];
  sn = d->hsl_sin[h];
  if (sn)
    {
      int ndr = (dr * cs + (db - dg) * sn) >> 14;
      int ndg = (dg * cs + (dr - db) * sn) >> 14;
      int ndb = (db * cs + (dg - dr) * sn) >> 14;
      dr = ndr; dg = ndg; db = ndb;
    }
  f = d->hsl_sat[h];
  if (f != 256)
    {
      dr = (dr * f) >> 8;
      dg = (dg * f) >> 8;
      db = (db * f) >> 8;
    }
  gn = 4096 + (((d->hsl_lum[h] - 4096) * chroma) >> 8);
  R = (int) (((long long) (m + dr) * gn) >> 12);
  G = (int) (((long long) (m + dg) * gn) >> 12);
  B = (int) (((long long) (m + db) * gn) >> 12);
  *pr = R < 0 ? 0 : R > 65535 ? 65535 : R;
  *pg = G < 0 ? 0 : G > 65535 ? 65535 : G;
  *pb = B < 0 ? 0 : B > 65535 ? 65535 : B;
}

/* The tone table at v (0-65535): between the entries either side. */
static inline __attribute__ ((always_inline)) int tone_at (const uint16_t *t, unsigned v)
{
  unsigned i = v >> 4, f = v & 15;
  int a = t[i];
  return a + (((int) t[i + 1] - a) * (int) f >> 4);
}

static inline __attribute__ ((always_inline)) void pixel (const develop *d, const uint16_t *s, int *r, int *g, int *b)
{
  int R = tone_at (d->tone[0], s[0]);
  int G = tone_at (d->tone[1], s[1]);
  int B = tone_at (d->tone[2], s[2]);
  if (d->sat != 65536 || d->vib != 0)
    {
      /* Rec. 709 luminance; unsigned: 65535 * 65536 only just fits 32 bits. */
      int Y = (int) (((unsigned) R * 13933u + (unsigned) G * 46871u + (unsigned) B * 4732u) >> 16);
      int f = d->sat >> 8;
      if (d->vib)
        {
          int mx = R > G ? (R > B ? R : B) : (G > B ? G : B);
          int mn = R < G ? (R < B ? R : B) : (G < B ? G : B);
          int spread = (((mx - mn) >> 8) * recip[mx >> 8]) >> 8;   /* 0-256: 256 is pure colour */
          if (spread > 256)
            spread = 256;
          f += ((d->vib >> 8) * (256 - spread)) >> 8;
        }
      R = Y + (((R - Y) * f) >> 8);
      G = Y + (((G - Y) * f) >> 8);
      B = Y + (((B - Y) * f) >> 8);
      R = R < 0 ? 0 : R > 65535 ? 65535 : R;
      G = G < 0 ? 0 : G > 65535 ? 65535 : G;
      B = B < 0 ? 0 : B > 65535 ? 65535 : B;
    }
  if (d->hsl)
    hsl_step (d, &R, &G, &B);
  if (d->bw)
    {
      /* The grey a black and white film behind these filters would give:
         each channel weighed (at most 3 x 65535 x 2048: fits 32 bits). */
      int m = (R * d->bw_w[0] + G * d->bw_w[1] + B * d->bw_w[2]) / 1024;
      m = m < 0 ? 0 : m > 65535 ? 65535 : m;
      R += ((m - R) * d->bw) >> 8;
      G += ((m - G) * d->bw) >> 8;
      B += ((m - B) * d->bw) >> 8;
    }
  if (d->toning)
    {
      int Y = (int) (((unsigned) R * 13933u + (unsigned) G * 46871u + (unsigned) B * 4732u) >> 24);
      R = (int) (((unsigned) R * d->tint[0][Y]) >> 12);
      G = (int) (((unsigned) G * d->tint[1][Y]) >> 12);
      B = (int) (((unsigned) B * d->tint[2][Y]) >> 12);
      R = R > 65535 ? 65535 : R;
      G = G > 65535 ? 65535 : G;
      B = B > 65535 ? 65535 : B;
    }
  *r = R; *g = G; *b = B;
}

/* --- Highlights & Shadows */

int develop_needs_mask (const develop *d) { return d->hs || d->glow; }

/* The gain for a lightness l (0-1, as seen): at 100, shadows lift black
   surroundings by 2.4 stops, fading out by l = 0.65; highlights pull white
   ones down by 1.6 stops, fading out by l = 0.35. */
static double hs_gain (const develop *d, double l)
{
  double ws = l < 0.65 ? (0.65 - l) / 0.65 : 0, wh = l > 0.35 ? (l - 0.35) / 0.65 : 0;
  return pow (2.0, d->hs_sh * 2.4 * ws - d->hs_hl * 1.6 * wh);
}

/* Blurs the map in place: three passes of a 5-cell box each way, which is
   close to a Gaussian, edges held. */
static void blur_map (dev_lummap *m)
{
  float tmp[HS_MAP];
  int pass, x, y, k;
  for (pass = 0; pass < 3; pass++)
    {
      for (y = 0; y < m->h; y++)
        {
          float *row = m->l + y * m->w;
          for (x = 0; x < m->w; x++)
            {
              float sum = 0;
              for (k = -2; k <= 2; k++)
                {
                  int xx = x + k < 0 ? 0 : x + k >= m->w ? m->w - 1 : x + k;
                  sum += row[xx];
                }
              tmp[x] = sum / 5;
            }
          memcpy (row, tmp, sizeof (float) * (size_t) m->w);
        }
      for (x = 0; x < m->w; x++)
        {
          for (y = 0; y < m->h; y++)
            {
              float sum = 0;
              for (k = -2; k <= 2; k++)
                {
                  int yy = y + k < 0 ? 0 : y + k >= m->h ? m->h - 1 : y + k;
                  sum += m->l[yy * m->w + x];
                }
              tmp[y] = sum / 5;
            }
          for (y = 0; y < m->h; y++)
            m->l[y * m->w + x] = tmp[y];
        }
    }
}

/* Cells of the map over a w x h picture: the longer side HS_MAP. */
static void map_size (dev_lummap *m, int w, int h)
{
  if (w >= h)
    {
      m->w = HS_MAP;
      m->h = (int) ((long long) HS_MAP * h / (w > 0 ? w : 1));
    }
  else
    {
      m->h = HS_MAP;
      m->w = (int) ((long long) HS_MAP * w / (h > 0 ? h : 1));
    }
  if (m->w < 1) m->w = 1;
  if (m->h < 1) m->h = 1;
}

/* Lightness (Rec. 709 luminance, sRGB-encoded) averaged over each cell. */
/* The maps, a band of cell rows at a time (mt_bands): each cell on its own. */
typedef struct { dev_lummap *m; const unsigned char *rgb; const uint16_t *lin; int w, h; } map_job;

static void map_lum_band (void *arg, int c0, int c1, int slot)
{
  map_job *j = arg;
  dev_lummap *m = j->m;
  const unsigned char *rgb = j->rgb;
  const uint16_t *lin = j->lin;
  int w = j->w, h = j->h, cx, cy;
  (void) slot;
  for (cy = c0; cy < c1; cy++)
    {
      int y0 = (int) ((long long) cy * h / m->h), y1 = (int) ((long long) (cy + 1) * h / m->h);
      for (cx = 0; cx < m->w; cx++)
        {
          int x0 = (int) ((long long) cx * w / m->w), x1 = (int) ((long long) (cx + 1) * w / m->w);
          int x, y, step = (x1 - x0) * (y1 - y0) > 4096 ? 2 : 1;   /* big cells: every other pixel */
          unsigned long long sum = 0;   /* luminance, 65535ths: in integers, not a double division for each pixel */
          long n = 0;
          if (y1 <= y0) y1 = y0 + 1;
          if (x1 <= x0) x1 = x0 + 1;
          for (y = y0; y < y1 && y < h; y += step)
            for (x = x0; x < x1 && x < w; x += step)
              {
                size_t i = ((size_t) y * w + x) * 3;
                unsigned R, G, B;
                if (rgb)
                  {
                    R = s2l[rgb[i]]; G = s2l[rgb[i + 1]]; B = s2l[rgb[i + 2]];
                  }
                else
                  {
                    R = lin[i]; G = lin[i + 1]; B = lin[i + 2];
                  }
                sum += (R * 13933u + G * 46871u + B * 4732u) >> 16;
                n++;
              }
          m->l[cy * m->w + cx] = (float) srgb_encode (n ? (double) sum / n / 65535.0 : 0);
        }
    }
}

static void map_col_band (void *arg, int c0, int c1, int slot)
{
  map_job *j = arg;
  dev_lummap *m = j->m;
  const unsigned char *rgb = j->rgb;
  const uint16_t *lin = j->lin;
  int w = j->w, h = j->h, cx, cy;
  (void) slot;
  for (cy = c0; cy < c1; cy++)
    {
      int y0 = (int) ((long long) cy * h / m->ch), y1 = (int) ((long long) (cy + 1) * h / m->ch);
      for (cx = 0; cx < m->cw; cx++)
        {
          int x0 = (int) ((long long) cx * w / m->cw), x1 = (int) ((long long) (cx + 1) * w / m->cw);
          int x, y, step = (x1 - x0) * (y1 - y0) > 4096 ? 2 : 1;
          unsigned long long sr = 0, sg = 0, sb = 0;
          unsigned long n = 0;
          uint16_t *o = m->c + (cy * m->cw + cx) * 3;
          if (y1 <= y0) y1 = y0 + 1;
          if (x1 <= x0) x1 = x0 + 1;
          for (y = y0; y < y1 && y < h; y += step)
            for (x = x0; x < x1 && x < w; x += step)
              {
                size_t i = ((size_t) y * w + x) * 3;
                if (rgb)
                  {
                    sr += s2l[rgb[i]]; sg += s2l[rgb[i + 1]]; sb += s2l[rgb[i + 2]];
                  }
                else
                  {
                    sr += lin[i]; sg += lin[i + 1]; sb += lin[i + 2];
                  }
                n++;
              }
          o[0] = (uint16_t) (n ? sr / n : 0);
          o[1] = (uint16_t) (n ? sg / n : 0);
          o[2] = (uint16_t) (n ? sb / n : 0);
        }
    }
}

static void make_map (dev_lummap *m, const unsigned char *rgb, const uint16_t *lin, int w, int h)
{
  map_job j = { m, rgb, lin, w, h };
  make_tables ();
  map_size (m, w, h);
  mt_bands (map_lum_band, &j, 0, m->h, 1);
  blur_map (m);
  /* The colour map, for the glow: each cell's average, in linear light. */
  if (w >= h)
    {
      m->cw = GLOW_MAP;
      m->ch = (int) ((long long) GLOW_MAP * h / (w > 0 ? w : 1));
    }
  else
    {
      m->ch = GLOW_MAP;
      m->cw = (int) ((long long) GLOW_MAP * w / (h > 0 ? h : 1));
    }
  if (m->cw < 1) m->cw = 1;
  if (m->ch < 1) m->ch = 1;
  mt_bands (map_col_band, &j, 0, m->ch, 1);
}

void dev_lummap_rgb8 (dev_lummap *m, const unsigned char *rgb, int w, int h) { make_map (m, rgb, NULL, w, h); }
void dev_lummap_lin (dev_lummap *m, const uint16_t *lin, int w, int h) { make_map (m, NULL, lin, w, h); }

/* The map's lightness at (u, v), fractions of the source: bilinear. */
static double map_at (const dev_lummap *m, double u, double v)
{
  double fx = u * m->w - 0.5, fy = v * m->h - 0.5, ax, ay;
  int x0, y0, x1, y1;
  if (fx < 0) fx = 0;
  if (fy < 0) fy = 0;
  if (fx > m->w - 1) fx = m->w - 1;
  if (fy > m->h - 1) fy = m->h - 1;
  x0 = (int) fx; y0 = (int) fy;
  x1 = x0 + 1 < m->w ? x0 + 1 : x0;
  y1 = y0 + 1 < m->h ? y0 + 1 : y0;
  ax = fx - x0; ay = fy - y0;
  return (m->l[y0 * m->w + x0] * (1 - ax) + m->l[y0 * m->w + x1] * ax) * (1 - ay)
       + (m->l[y1 * m->w + x0] * (1 - ax) + m->l[y1 * m->w + x1] * ax) * ay;
}

/* One pass of a Gaussian (sigma in cells) along rows (dx 1) or columns of
   a w x h, 3-channel float map, edges held. */
static void gauss_pass (float *m, int w, int h, double sigma, int along_rows)
{
  int rad = (int) ceil (sigma * 3), n = along_rows ? w : h, lines = along_rows ? h : w, l, i, k;
  float *k_ = malloc (sizeof (float) * (size_t) (2 * rad + 1)), *tmp = malloc (sizeof (float) * (size_t) n * 3);
  double sum = 0;
  if (!k_ || !tmp)
    {
      free (k_);
      free (tmp);
      return;
    }
  for (k = -rad; k <= rad; k++)
    sum += k_[k + rad] = (float) exp (-0.5 * k * k / (sigma * sigma));
  for (k = 0; k <= 2 * rad; k++)
    k_[k] = (float) (k_[k] / sum);
  for (l = 0; l < lines; l++)
    {
      for (i = 0; i < n; i++)
        {
          float a = 0, b = 0, c = 0;
          for (k = -rad; k <= rad; k++)
            {
              int j = i + k < 0 ? 0 : i + k >= n ? n - 1 : i + k;
              const float *p = along_rows ? m + ((size_t) l * w + j) * 3 : m + ((size_t) j * w + l) * 3;
              float f = k_[k + rad];
              a += p[0] * f; b += p[1] * f; c += p[2] * f;
            }
          tmp[i * 3] = a; tmp[i * 3 + 1] = b; tmp[i * 3 + 2] = c;
        }
      for (i = 0; i < n; i++)
        {
          float *p = along_rows ? m + ((size_t) l * w + i) * 3 : m + ((size_t) i * w + l) * 3;
          p[0] = tmp[i * 3]; p[1] = tmp[i * 3 + 1]; p[2] = tmp[i * 3 + 2];
        }
    }
  free (k_);
  free (tmp);
}

/* The glow's light over the output: each source cell developed, weighed
   by its brightness above the threshold (smoothly), tinted, blurred, then
   sampled through the geometry onto the grid. */
static void make_glow (develop *d, const dev_lummap *m, const geom_plan *g, int src_w, int src_h, int ow, int oh)
{
  int n = m->cw * m->ch, i, x, y;
  float *f = malloc (sizeof (float) * (size_t) n * 3);
  double wr = 1 + 0.30 * d->glow_warm, wg = 1 + 0.06 * d->glow_warm, wb = 1 - 0.30 * d->glow_warm;
  double sigma = d->glow_sigma * (m->cw > m->ch ? m->cw : m->ch);
  if (!f)
    return;
  for (i = 0; i < n; i++)
    {
      int R, G, B;
      double L, t;
      pixel (d, m->c + i * 3, &R, &G, &B);
      L = srgb_encode ((R * 0.2126 + G * 0.7152 + B * 0.0722) / 65535.0);
      t = L <= d->glow_high ? 0 : (L - d->glow_high) / (1 - d->glow_high);
      t = t > 1 ? 1 : t * t * (3 - 2 * t);
      f[i * 3] = (float) (R * t * wr);
      f[i * 3 + 1] = (float) (G * t * wg);
      f[i * 3 + 2] = (float) (B * t * wb);
    }
  gauss_pass (f, m->cw, m->ch, sigma, 1);
  gauss_pass (f, m->cw, m->ch, sigma, 0);
  if (ow >= oh)
    {
      d->ggw = GLOW_GRID;
      d->ggh = (int) ((long long) GLOW_GRID * oh / ow);
    }
  else
    {
      d->ggh = GLOW_GRID;
      d->ggw = (int) ((long long) GLOW_GRID * ow / oh);
    }
  if (d->ggw < 2) d->ggw = 2;
  if (d->ggh < 2) d->ggh = 2;
  for (y = 0; y < d->ggh; y++)
    for (x = 0; x < d->ggw; x++)
      {
        double ox = (x + 0.5) * ow / d->ggw, oy = (y + 0.5) * oh / d->ggh, sx = ox, sy = oy, fx, fy, ax, ay;
        int x0, y0, x1, y1, c;
        if (g)
          geom_to_source (g, ox, oy, &sx, &sy);
        fx = sx / src_w * m->cw - 0.5;
        fy = sy / src_h * m->ch - 0.5;
        fx = fx < 0 ? 0 : fx > m->cw - 1 ? m->cw - 1 : fx;
        fy = fy < 0 ? 0 : fy > m->ch - 1 ? m->ch - 1 : fy;
        x0 = (int) fx; y0 = (int) fy;
        x1 = x0 + 1 < m->cw ? x0 + 1 : x0;
        y1 = y0 + 1 < m->ch ? y0 + 1 : y0;
        ax = fx - x0; ay = fy - y0;
        for (c = 0; c < 3; c++)
          {
            double v = (f[(y0 * m->cw + x0) * 3 + c] * (1 - ax) + f[(y0 * m->cw + x1) * 3 + c] * ax) * (1 - ay)
                     + (f[(y1 * m->cw + x0) * 3 + c] * (1 - ax) + f[(y1 * m->cw + x1) * 3 + c] * ax) * ay;
            d->glow_px[(y * d->ggw + x) * 3 + c] = (uint16_t) (v < 0 ? 0 : v > 65535 ? 65535 : v + 0.5);
          }
      }
  free (f);
}

void develop_mask (develop *d, const dev_lummap *m, const geom_plan *g, int src_w, int src_h)
{
  int ow = g ? g->ow : src_w, oh = g ? g->oh : src_h, x, y;
  if (ow < 1 || oh < 1 || src_w < 1 || src_h < 1)
    return;
  if (d->glow)
    make_glow (d, m, g, src_w, src_h, ow, oh);
  d->fw = ow;
  d->fh = oh;
  d->rx = d->ry = 0;
  if (!d->hs)
    return;
  if (ow >= oh)
    {
      d->gw = HS_GRID;
      d->gh = (int) ((long long) HS_GRID * oh / ow);
    }
  else
    {
      d->gh = HS_GRID;
      d->gw = (int) ((long long) HS_GRID * ow / oh);
    }
  if (d->gw < 2) d->gw = 2;
  if (d->gh < 2) d->gh = 2;
  for (y = 0; y < d->gh; y++)
    for (x = 0; x < d->gw; x++)
      {
        /* The cell's centre in the output, back to the source. */
        double ox = (x + 0.5) * ow / d->gw, oy = (y + 0.5) * oh / d->gh, sx = ox, sy = oy;
        double gn;
        if (g)
          geom_to_source (g, ox, oy, &sx, &sy);
        gn = hs_gain (d, map_at (m, sx / src_w, sy / src_h));
        d->gain[y * d->gw + x] = (uint16_t) lround (gn * 4096 > 65535 ? 65535 : gn * 4096);
      }
  d->fw = ow;
  d->fh = oh;
  d->rx = d->ry = 0;
}

void develop_region (develop *d, int fw, int fh, int x0, int y0)
{
  d->fw = fw > 0 ? fw : 1;
  d->fh = fh > 0 ? fh : 1;
  d->rx = x0;
  d->ry = y0;
}

/* The gains along one row of the output: grid rows interpolated. */
static void gain_row (const develop *d, int y, float *row)
{
  double fy = (y + 0.5) * d->gh / d->fh - 0.5, ay;
  int y0, y1, x;
  if (fy < 0) fy = 0;
  if (fy > d->gh - 1) fy = d->gh - 1;
  y0 = (int) fy;
  y1 = y0 + 1 < d->gh ? y0 + 1 : y0;
  ay = fy - y0;
  for (x = 0; x < d->gw; x++)
    row[x] = (float) (d->gain[y0 * d->gw + x] * (1 - ay) + d->gain[y1 * d->gw + x] * ay);
}

/* The glow's light along one row of the output: grid rows interpolated. */
static void glow_row (const develop *d, int y, float *row)
{
  double fy = (y + 0.5) * d->ggh / d->fh - 0.5, ay;
  int y0, y1, x;
  if (fy < 0) fy = 0;
  if (fy > d->ggh - 1) fy = d->ggh - 1;
  y0 = (int) fy;
  y1 = y0 + 1 < d->ggh ? y0 + 1 : y0;
  ay = fy - y0;
  for (x = 0; x < d->ggw * 3; x++)
    row[x] = (float) (d->glow_px[y0 * d->ggw * 3 + x] * (1 - ay) + d->glow_px[y1 * d->ggw * 3 + x] * ay);
}

/* The vignette's gain for a pixel: ny2 is the row's squared distance from
   the centre as a share of the half height; x its column in a picture fw wide. */
static inline void vignette (const develop *d, int fw, float ny2, int x, int *R, int *G, int *B)
{
  float cx = (float) x + 0.5f - fw * 0.5f, nx = cx * (2.0f / fw);
  float f = (nx * nx + ny2) * 128;
  int i = f > 256 ? 256 : f < 0 ? 0 : (int) f, g;
  g = d->vig_gain[i];
  *R = (*R * g) >> 12;
  *G = (*G * g) >> 12;
  *B = (*B * g) >> 12;
  *R = *R > 65535 ? 65535 : *R;
  *G = *G > 65535 ? 65535 : *G;
  *B = *B > 65535 ? 65535 : *B;
}

/* The same with the row's part worked out once: vx[x] is the column's
   (nx^2 * 128) and vy the row's, in 65536ths, so a pixel is an add, a
   shift and a look in the table. */
static inline void vignette_q (const develop *d, int vx, int vy, int *R, int *G, int *B)
{
  int i = (vx + vy) >> 16, g;
  g = d->vig_gain[i > 256 ? 256 : i];
  *R = (*R * g) >> 12;
  *G = (*G * g) >> 12;
  *B = (*B * g) >> 12;
  *R = *R > 65535 ? 65535 : *R;
  *G = *G > 65535 ? 65535 : *G;
  *B = *B > 65535 ? 65535 : *B;
}

static float row_ny2 (int fh, int y)
{
  float cy = (float) y + 0.5f - fh * 0.5f, ny = cy / (fh * 0.5f);
  return ny * ny;
}

/* One pixel of a row, the plain way: hsg its H&S gain (NULL: none), glw
   the glow's red, green and blue for the row (w apart; NULL: none), vx/vy
   the vignette's parts (vx NULL: none). */
static inline __attribute__ ((always_inline))
void row_pixel (const develop *d, const uint16_t *s, int x, int w, const unsigned *hsg, const unsigned *glw,
                const int *vx, int vy, uint32_t *o, uint16_t *o16, dev_hist *hist)
{
  int R, G, B;
  unsigned r, g, b;
  if (hsg)
    {
      unsigned gn = hsg[x];
      uint16_t t[3];
      int c;
      for (c = 0; c < 3; c++)
        {
          unsigned v = (s[c] * gn) >> 12;
          t[c] = (uint16_t) (v > 65535 ? 65535 : v);
        }
      pixel (d, t, &R, &G, &B);
    }
  else
    pixel (d, s, &R, &G, &B);
  if (glw)
    {
      /* Screen: out = 1 - (1 - out)(1 - glow * amount). */
      R += (int) (((unsigned) (65535 - R) * glw[x]) >> 16);
      G += (int) (((unsigned) (65535 - G) * glw[(size_t) w + x]) >> 16);
      B += (int) (((unsigned) (65535 - B) * glw[(size_t) w * 2 + x]) >> 16);
    }
  if (vx)
    vignette_q (d, vx[x], vy, &R, &G, &B);
  if (o16)
    {
      o16[3 * x] = l2s16[R];
      o16[3 * x + 1] = l2s16[G];
      o16[3 * x + 2] = l2s16[B];
      return;
    }
  r = l2s[R]; g = l2s[G]; b = l2s[B];
  o[x] = r | g << 8 | b << 16;
  if (hist)
    {
      hist->c[HIST_R][r]++;
      hist->c[HIST_G][g]++;
      hist->c[HIST_B][b]++;
      hist->c[HIST_LUM][(r * 54 + g * 183 + b * 19) >> 8]++;
    }
}

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
/* The same four pixels at a time: the arithmetic in NEON's lanes, the
   tables (tone curves, vibrancy's reciprocals, the vignette's gains,
   linear to sRGB) looked up a lane at a time, as NEON has no gather. For
   rows without Hue, Saturation and Lightness, black and white or split
   toning (row_pixel does those). Exactly the plain way's pixels. How many
   pixels it did. */
static int row_neon (const develop *d, const uint16_t *s, int w, const unsigned *hsg, const unsigned *glw,
                     const int *vx, int vy, uint32_t *o, uint16_t *o16, dev_hist *hist)
{
  int x, k, c, satvib = d->sat != 65536 || d->vib != 0;
  const uint32x4_t top = vdupq_n_u32 (65535);
  const int32x4_t zero = vdupq_n_s32 (0), top_s = vdupq_n_s32 (65535);
  const int32x4_t f0 = vdupq_n_s32 (d->sat >> 8);
  for (x = 0; x + 4 <= w; x += 4, s += 12)
    {
      uint16x4x3_t px = vld3_u16 (s);
      uint32_t idx[3][4] __attribute__ ((aligned (16))), lv[3][4] __attribute__ ((aligned (16)));
      int32_t ta[3][4] __attribute__ ((aligned (16))), tb[3][4] __attribute__ ((aligned (16)));
      int32x4_t R, G, B;
      for (c = 0; c < 3; c++)
        {
          uint32x4_t v = vmovl_u16 (px.val[c]);
          if (hsg)
            v = vminq_u32 (vshrq_n_u32 (vmulq_u32 (v, vld1q_u32 (hsg + x)), 12), top);
          vst1q_u32 (idx[c], v);
        }
      /* The tone tables: the two entries either side looked up a lane at
         a time (NEON has no gather), the step between them in the lanes. */
      for (c = 0; c < 3; c++)
        for (k = 0; k < 4; k++)
          {
            const uint16_t *t = d->tone[c] + (idx[c][k] >> 4);
            ta[c][k] = t[0];
            tb[c][k] = t[1];
          }
      {
        int32x4_t tone[3];
        for (c = 0; c < 3; c++)
          {
            int32x4_t a = vld1q_s32 (ta[c]), f = vreinterpretq_s32_u32 (vandq_u32 (vld1q_u32 (idx[c]), vdupq_n_u32 (15)));
            tone[c] = vaddq_s32 (a, vshrq_n_s32 (vmulq_s32 (vsubq_s32 (vld1q_s32 (tb[c]), a), f), 4));
          }
        R = tone[0]; G = tone[1]; B = tone[2];
      }
      if (satvib)
        {
          uint32x4_t Yu = vmulq_n_u32 (vreinterpretq_u32_s32 (R), 13933u);
          int32x4_t Y, f = f0;
          Yu = vmlaq_n_u32 (Yu, vreinterpretq_u32_s32 (G), 46871u);
          Yu = vmlaq_n_u32 (Yu, vreinterpretq_u32_s32 (B), 4732u);
          Y = vreinterpretq_s32_u32 (vshrq_n_u32 (Yu, 16));
          if (d->vib)
            {
              int32x4_t mx = vmaxq_s32 (vmaxq_s32 (R, G), B), mn = vminq_s32 (vminq_s32 (R, G), B), spread;
              int32_t hi[4] __attribute__ ((aligned (16))), rc[4] __attribute__ ((aligned (16)));
              vst1q_s32 (hi, vshrq_n_s32 (mx, 8));
              for (k = 0; k < 4; k++)
                rc[k] = recip[hi[k]];
              spread = vshrq_n_s32 (vmulq_s32 (vshrq_n_s32 (vsubq_s32 (mx, mn), 8), vld1q_s32 (rc)), 8);
              spread = vminq_s32 (spread, vdupq_n_s32 (256));
              f = vaddq_s32 (f, vshrq_n_s32 (vmulq_s32 (vdupq_n_s32 (d->vib >> 8), vsubq_s32 (vdupq_n_s32 (256), spread)), 8));
            }
          R = vaddq_s32 (Y, vshrq_n_s32 (vmulq_s32 (vsubq_s32 (R, Y), f), 8));
          G = vaddq_s32 (Y, vshrq_n_s32 (vmulq_s32 (vsubq_s32 (G, Y), f), 8));
          B = vaddq_s32 (Y, vshrq_n_s32 (vmulq_s32 (vsubq_s32 (B, Y), f), 8));
          R = vminq_s32 (vmaxq_s32 (R, zero), top_s);
          G = vminq_s32 (vmaxq_s32 (G, zero), top_s);
          B = vminq_s32 (vmaxq_s32 (B, zero), top_s);
        }
      if (glw)
        {
          uint32x4_t ur = vreinterpretq_u32_s32 (R), ug = vreinterpretq_u32_s32 (G), ub = vreinterpretq_u32_s32 (B);
          ur = vaddq_u32 (ur, vshrq_n_u32 (vmulq_u32 (vsubq_u32 (top, ur), vld1q_u32 (glw + x)), 16));
          ug = vaddq_u32 (ug, vshrq_n_u32 (vmulq_u32 (vsubq_u32 (top, ug), vld1q_u32 (glw + w + x)), 16));
          ub = vaddq_u32 (ub, vshrq_n_u32 (vmulq_u32 (vsubq_u32 (top, ub), vld1q_u32 (glw + 2 * w + x)), 16));
          R = vreinterpretq_s32_u32 (ur); G = vreinterpretq_s32_u32 (ug); B = vreinterpretq_s32_u32 (ub);
        }
      if (vx)
        {
          int32_t gi[4] __attribute__ ((aligned (16))), gv[4] __attribute__ ((aligned (16)));
          int32x4_t gn;
          vst1q_s32 (gi, vminq_s32 (vshrq_n_s32 (vaddq_s32 (vld1q_s32 (vx + x), vdupq_n_s32 (vy)), 16), vdupq_n_s32 (256)));
          for (k = 0; k < 4; k++)
            gv[k] = d->vig_gain[gi[k]];
          gn = vld1q_s32 (gv);
          R = vminq_s32 (vshrq_n_s32 (vmulq_s32 (R, gn), 12), top_s);
          G = vminq_s32 (vshrq_n_s32 (vmulq_s32 (G, gn), 12), top_s);
          B = vminq_s32 (vshrq_n_s32 (vmulq_s32 (B, gn), 12), top_s);
        }
      vst1q_s32 ((int32_t *) lv[0], R);
      vst1q_s32 ((int32_t *) lv[1], G);
      vst1q_s32 ((int32_t *) lv[2], B);
      if (o16)
        {
          for (k = 0; k < 4; k++)
            {
              o16[3 * (x + k)] = l2s16[lv[0][k]];
              o16[3 * (x + k) + 1] = l2s16[lv[1][k]];
              o16[3 * (x + k) + 2] = l2s16[lv[2][k]];
            }
          continue;
        }
      for (k = 0; k < 4; k++)
        {
          unsigned r = l2s[lv[0][k]], g = l2s[lv[1][k]], b = l2s[lv[2][k]];
          o[x + k] = r | g << 8 | b << 16;
          if (hist)
            {
              hist->c[HIST_R][r]++;
              hist->c[HIST_G][g]++;
              hist->c[HIST_B][b]++;
              hist->c[HIST_LUM][(r * 54 + g * 183 + b * 19) >> 8]++;
            }
        }
    }
  return x;
}
#pragma GCC pop_options
#endif

static void rows_impl (const develop *d, const uint16_t *src, int w, int y0, int y1, int dy,
                       uint32_t *dst, uint16_t *dst16, dev_hist *hist)
{
  int y, x, glow = d->glow && d->ggw;
  unsigned *rowbuf = NULL;             /* a row's H&S gains, then the glow's red, green and blue */
  int *vcol = NULL;                    /* the vignette's part for each column (vignette_q) */
  /* (Made for each call, not kept: worker threads develop at the same
     time, MT. A call is a band of rows.) */
  make_tables ();
  if (d->vig)
    {
      if (!(vcol = malloc (sizeof *vcol * (size_t) w)))
        return;
      for (x = 0; x < w; x++)
        {
          float cx = (float) (x + d->rx) + 0.5f - d->fw * 0.5f, nx = cx * (2.0f / d->fw), f = nx * nx * 128 * 65536;
          vcol[x] = f > 300 * 65536.0f ? 300 * 65536 : (int) f;
        }
    }
  if ((d->hs || glow) && !(rowbuf = malloc (sizeof *rowbuf * (size_t) w * 4)))
    {
      free (vcol);
      return;
    }
  for (y = y0; y < y1; y++)
    {
      const uint16_t *s = src + (size_t) y * w * 3;
      uint32_t *o = dst ? dst + (size_t) y * w : NULL;
      uint16_t *o16 = dst16 ? dst16 + (size_t) y * w * 3 : NULL;
      float ny2 = d->vig ? row_ny2 (d->fh, y + dy + d->ry) : 0;
      int vrow = ny2 * 128 * 65536 > 300 * 65536.0f ? 300 * 65536 : (int) (ny2 * 128 * 65536);
      const unsigned *hsg = NULL, *glw = NULL;
      const int *vx = d->vig ? vcol : NULL;
      if (d->identity && o16)
        {
          for (x = 0; x < w * 3; x++)
            o16[x] = l2s16[s[x]];
          continue;
        }
      if (d->identity)
        {
          for (x = 0; x < w; x++, s += 3)
            {
              unsigned r = l2s[s[0]], g = l2s[s[1]], b = l2s[s[2]];
              o[x] = r | g << 8 | b << 16;
              if (hist)
                {
                  hist->c[HIST_R][r]++;
                  hist->c[HIST_G][g]++;
                  hist->c[HIST_B][b]++;
                  hist->c[HIST_LUM][(r * 54 + g * 183 + b * 19) >> 8]++;
                }
            }
          continue;
        }
      if (d->hs || glow)
        {
          /* Highlights & Shadows' gains and the glow along the row, worked
             out first in 16.16 fixed point (where each pixel falls between
             two cells, and the blend, in integers), so the pixels only
             look them up. */
          float row[HS_GRID], grow[GLOW_GRID * 3];
          double step = d->hs ? (double) d->gw / d->fw : 0, fx = d->hs ? (d->rx + 0.5) * step - 0.5 : 0;
          double gstep = d->ggw ? (double) d->ggw / d->fw : 0, gx = d->ggw ? (d->rx + 0.5) * gstep - 0.5 : 0;
          if (d->hs)
            {
              int ir[HS_GRID], gwm = d->gw - 1;
              long long F = (long long) (fx * 65536), dF = (long long) (step * 65536);
              gain_row (d, y + dy + d->ry, row);
              for (x = 0; x <= gwm; x++)
                ir[x] = (int) row[x];
              for (x = 0; x < w; x++, F += dF)
                {
                  int i = F <= 0 ? 0 : (int) (F >> 16), a = F <= 0 ? 0 : (int) (F & 0xffff);
                  if (i >= gwm)
                    i = gwm, a = 0;
                  rowbuf[x] = (unsigned) (ir[i] + (int) (((long long) (ir[i < gwm ? i + 1 : i] - ir[i]) * a) >> 16));
                }
              hsg = rowbuf;
            }
          if (glow)
            {
              int ig[GLOW_GRID * 3], gwm = d->ggw - 1, c;
              long long F = (long long) (gx * 65536), dF = (long long) (gstep * 65536);
              glow_row (d, y + dy + d->ry, grow);
              for (x = 0; x < d->ggw * 3; x++)
                {
                  int v = ((int) grow[x] * d->glow) >> 8;
                  ig[x] = v > 65535 ? 65535 : v < 0 ? 0 : v;
                }
              for (x = 0; x < w; x++, F += dF)
                {
                  int i = F <= 0 ? 0 : (int) (F >> 16), a = F <= 0 ? 0 : (int) (F & 0xffff), j;
                  if (i >= gwm)
                    i = gwm, a = 0;
                  j = i < gwm ? i + 1 : i;
                  for (c = 0; c < 3; c++)
                    rowbuf[(size_t) w * (c + 1) + x] = (unsigned) (ig[i * 3 + c] + (((ig[j * 3 + c] - ig[i * 3 + c]) * (a >> 1)) >> 15));
                }
              glw = rowbuf + w;
            }
        }
      x = 0;
#if defined(__arm__)
      if (simd_neon () && !d->hsl && !d->bw && !d->toning)
        x = row_neon (d, s, w, hsg, glw, vx, vrow, o, o16, hist);
#endif
      for (; x < w; x++)
        row_pixel (d, s + (size_t) x * 3, x, w, hsg, glw, vx, vrow, o, o16, hist);
    }
  free (rowbuf);
  free (vcol);
}

void develop_rows (const develop *d, const uint16_t *src, int w, int y0, int y1,
                   uint32_t *dst, dev_hist *hist)
{
  rows_impl (d, src, w, y0, y1, 0, dst, NULL, hist);
}

void develop_rows_at (const develop *d, const uint16_t *src, int w, int y0, int y1, int dy,
                      uint32_t *dst, dev_hist *hist)
{
  rows_impl (d, src, w, y0, y1, dy, dst, NULL, hist);
}

void develop_rows16 (const develop *d, const uint16_t *src, int w, int y0, int y1, uint16_t *dst)
{
  make_tables16 ();
  rows_impl (d, src, w, y0, y1, 0, NULL, dst, NULL);
}

int develop_image (const recipe *r, rgb_image *img)
{
  return develop_image_layer (r, img, NULL);
}

int develop_image_layer (const recipe *r, rgb_image *img, const void *lcv)
{
  const layer_canvas *lc = lcv && ((const layer_canvas *) lcv)->px && ((const layer_canvas *) lcv)->w == img->w
                           && ((const layer_canvas *) lcv)->h == img->h && recipe_layer_shown (r) ? lcv : NULL;
  develop *d = malloc (sizeof *d);
  geom_plan g;
  uint16_t *lin = NULL, *out = NULL;
  uint32_t *px = NULL;
  unsigned char *rgb = NULL;
  int geometry = !recipe_geometry_is_default (r), ow = img->w, oh = img->h;
  size_t i, n;
  if (!d)
    return -1;
  retouch_rgb8 (img->rgb, img->w, img->h, r);   /* spots first, on the photo upright */
  develop_prepare (d, r);
  if (!geometry && !develop_needs_mask (d) && !lc)
    {
      develop_rgb8 (d, img);
      free (d);
      return 0;
    }
  if (geometry)
    {
      geom_plan_make (&g, r, img->w, img->h, 1, 0, 0);
      ow = g.ow;
      oh = g.oh;
    }
  n = (size_t) ow * oh;
  lin = malloc ((size_t) img->w * img->h * 6);
  out = geometry ? malloc (n * 6) : lin;
  px = malloc (n * 4);
  rgb = malloc (n * 3);
  if (!lin || !out || !px || !rgb)
    {
      free (d); free (lin); if (geometry) free (out); free (px); free (rgb);
      return -1;
    }
  dev_to_linear (img->rgb, lin, (size_t) img->w * img->h);
  if (develop_needs_mask (d))
    {
      dev_lummap *m = malloc (sizeof *m);
      if (m)
        {
          dev_lummap_lin (m, lin, img->w, img->h);
          develop_mask (d, m, geometry ? &g : NULL, img->w, img->h);
          free (m);
        }
    }
  if (geometry)
    geom_rows (&g, lin, out, 0, oh);
  develop_region (d, ow, oh, 0, 0);    /* the vignette's frame: the whole picture */
  develop_rows (d, out, ow, 0, oh, px, NULL);
  if (lc)
    {
      /* The layer through the same geometry (lin, done with, holds it). */
      if (geometry)
        geom_rows (&g, lc->px, lin, 0, oh);
      layer_blend32 (px, geometry ? lin : lc->px, n, (int) r->v[P_LAYER_MODE], r->v[P_LAYER_OPACITY]);
    }
  for (i = 0; i < n; i++)
    {
      rgb[3 * i] = (unsigned char) (px[i] & 255);
      rgb[3 * i + 1] = (unsigned char) (px[i] >> 8 & 255);
      rgb[3 * i + 2] = (unsigned char) (px[i] >> 16 & 255);
    }
  free (img->rgb);
  img->rgb = rgb;
  img->w = ow;
  img->h = oh;
  free (lin); if (geometry) free (out); free (px); free (d);
  return 0;
}

void develop_rgb8 (const develop *d, rgb_image *img)
{
  int x, y;
  make_tables ();
  if (d->identity)
    return;
  for (y = 0; y < img->h; y++)
    {
      float ny2 = d->vig ? row_ny2 (img->h, y) : 0;   /* the vignette over the whole picture */
      unsigned char *p = img->rgb + (size_t) y * img->w * 3;
      for (x = 0; x < img->w; x++, p += 3)
        {
          uint16_t s[3];
          int R, G, B;
          s[0] = s2l[p[0]]; s[1] = s2l[p[1]]; s[2] = s2l[p[2]];
          pixel (d, s, &R, &G, &B);
          if (d->vig)
            vignette (d, img->w, ny2, x, &R, &G, &B);
          p[0] = l2s[R]; p[1] = l2s[G]; p[2] = l2s[B];
        }
    }
}
