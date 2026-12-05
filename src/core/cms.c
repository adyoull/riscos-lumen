/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* cms.c: see cms.h. Profiles are read into memory by Lumen (its own
   pathnames, on RISC OS too) and opened from there. Transforms are made
   when first needed after a change, 8 bits a channel, which Little CMS
   turns into a precalculated table: quick enough to run over every
   picture shown. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lcms2.h"
#include "cms.h"
#include "mt.h"

#define MAX_PROFILE (16L * 1024 * 1024)

static cmsHPROFILE srgb, display, proof, prophoto;
static cmsHTRANSFORM to_pp, from_pp;
static int proofing, gamut, intent;
static char lcms_msg[160];

static void log_error (cmsContext id, cmsUInt32Number code, const char *text)
{
  (void) id; (void) code;
  snprintf (lcms_msg, sizeof lcms_msg, "%s", text);
}

static void init (void)
{
  static int done;
  if (MT_READY (done))
    return;
  mt_lock ();
  if (!done)
    {
      cmsSetLogErrorHandler (log_error);
      srgb = cmsCreate_sRGBProfile ();
      MT_SET (done);
    }
  mt_unlock ();
}

static void drop_display_transforms (void);

/* A profile file read whole and opened. */
static cmsHPROFILE open_file (const char *path, char *err, size_t n)
{
  FILE *f = fopen (path, "rb");
  long size;
  unsigned char *buf;
  cmsHPROFILE h;
  if (!f)
    {
      snprintf (err, n, "Can't open %s", path);
      return NULL;
    }
  if (fseek (f, 0, SEEK_END) != 0 || (size = ftell (f)) < 128 || size > MAX_PROFILE || fseek (f, 0, SEEK_SET) != 0)
    {
      fclose (f);
      snprintf (err, n, "That isn't an ICC profile");
      return NULL;
    }
  buf = malloc ((size_t) size);
  if (!buf || fread (buf, 1, (size_t) size, f) != (size_t) size)
    {
      free (buf);
      fclose (f);
      snprintf (err, n, "Can't read %s", path);
      return NULL;
    }
  fclose (f);
  lcms_msg[0] = '\0';
  h = cmsOpenProfileFromMem (buf, (cmsUInt32Number) size);
  free (buf);
  if (!h)
    snprintf (err, n, "That isn't an ICC profile Lumen can read%s%s", lcms_msg[0] ? ": " : "", lcms_msg);
  return h;
}

int cms_set_display (const char *path, char *err, size_t n)
{
  cmsHPROFILE h = NULL;
  init ();
  if (path && *path)
    {
      if (!(h = open_file (path, err, n)))
        return -1;
      if (cmsGetColorSpace (h) != cmsSigRgbData || !cmsIsIntentSupported (h, INTENT_PERCEPTUAL, LCMS_USED_AS_OUTPUT))
        {
          cmsCloseProfile (h);
          snprintf (err, n, "That isn't a monitor's profile (it should be an RGB one)");
          return -1;
        }
    }
  if (display)
    cmsCloseProfile (display);
  display = h;
  drop_display_transforms ();
  return 0;
}

int cms_set_proof (const char *path, int in, char *err, size_t n)
{
  cmsHPROFILE h = NULL;
  init ();
  if (path && *path)
    {
      cmsColorSpaceSignature cs;
      if (!(h = open_file (path, err, n)))
        return -1;
      cs = cmsGetColorSpace (h);
      if ((cs != cmsSigRgbData && cs != cmsSigCmykData && cs != cmsSigGrayData)
          || !cmsIsIntentSupported (h, INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_OUTPUT))
        {
          cmsCloseProfile (h);
          snprintf (err, n, "That isn't a printer's profile (it should print RGB, CMYK or grey)");
          return -1;
        }
    }
  if (proof)
    cmsCloseProfile (proof);
  proof = h;
  intent = in == CMS_RELATIVE ? CMS_RELATIVE : CMS_PERCEPTUAL;
  drop_display_transforms ();
  return 0;
}

int cms_has_proof (void) { return proof != NULL; }

void cms_set_proofing (int on, int warn)
{
  if (on != proofing || warn != gamut)
    drop_display_transforms ();
  proofing = on != 0;
  gamut = warn != 0;
}

int cms_proofing (void) { return proofing && proof; }
int cms_gamut_warning (void) { return proofing && proof && gamut; }

int cms_display_active (void)
{
  return display || (proofing && proof);
}

/* The transforms are run once over a 33 x 33 x 33 grid of sRGB colours,
   and every pixel is then worked out from the grid (tetrahedral
   interpolation, within a level of Little CMS's own answer): soft-proofing
   with the gamut check runs Little CMS's slow path, five times the
   monitor's alone, and a grid makes both as quick as each other. */
#define GRID 33
typedef struct
{
  int ok;
  uint8_t v[GRID * GRID * GRID * 3];
} grid;
static grid g_display, g_monitor;
static unsigned char gi[256];                 /* each 8-bit value's grid cell... */
static unsigned short gf[256];                /* ...and how far into it, 0-256 */

static void grid_steps (void)
{
  static int done;
  int x;
  if (done)
    return;
  done = 1;
  for (x = 0; x < 256; x++)
    {
      int p = x * (GRID - 1) * 256 / 255, i = p >> 8, f = p & 255;
      if (i >= GRID - 1)
        i = GRID - 2, f = 256;
      gi[x] = (unsigned char) i;
      gf[x] = (unsigned short) f;
    }
}

static int grid_make (grid *gr, cmsHTRANSFORM t)
{
  int r, g, b, k = 0;
  grid_steps ();
  for (r = 0; r < GRID; r++)
    for (g = 0; g < GRID; g++)
      for (b = 0; b < GRID; b++, k += 3)
        {
          gr->v[k] = (uint8_t) ((r * 255 + (GRID - 1) / 2) / (GRID - 1));
          gr->v[k + 1] = (uint8_t) ((g * 255 + (GRID - 1) / 2) / (GRID - 1));
          gr->v[k + 2] = (uint8_t) ((b * 255 + (GRID - 1) / 2) / (GRID - 1));
        }
  if (!t)
    return -1;
  cmsDoTransform (t, gr->v, gr->v, GRID * GRID * GRID);
  cmsDeleteTransform (t);
  gr->ok = 1;
  return 0;
}

static inline void grid_px (const grid *gr, unsigned char *o, unsigned r, unsigned g, unsigned b)
{
  enum { SR = GRID * GRID * 3, SG = GRID * 3, SB = 3 };
  int fr = gf[r], fg = gf[g], fb = gf[b], c;
  const uint8_t *p = gr->v + gi[r] * SR + gi[g] * SG + gi[b] * SB;
  int d1, d2, d3;                        /* the corners each step goes to, from the base */
  int w1, w2, w3;
  if (fr >= fg)
    {
      if (fg >= fb)      { d1 = SR; d2 = SR + SG; d3 = SR + SG + SB; w1 = fr; w2 = fg; w3 = fb; }
      else if (fr >= fb) { d1 = SR; d2 = SR + SB; d3 = SR + SG + SB; w1 = fr; w2 = fb; w3 = fg; }
      else               { d1 = SB; d2 = SR + SB; d3 = SR + SG + SB; w1 = fb; w2 = fr; w3 = fg; }
    }
  else
    {
      if (fr >= fb)      { d1 = SG; d2 = SR + SG; d3 = SR + SG + SB; w1 = fg; w2 = fr; w3 = fb; }
      else if (fg >= fb) { d1 = SG; d2 = SG + SB; d3 = SR + SG + SB; w1 = fg; w2 = fb; w3 = fr; }
      else               { d1 = SB; d2 = SG + SB; d3 = SR + SG + SB; w1 = fb; w2 = fg; w3 = fr; }
    }
  for (c = 0; c < 3; c++)
    {
      int v0 = p[c], v1 = p[d1 + c], v2 = p[d2 + c], v3 = p[d3 + c];
      int v = v0 * 256 + w1 * (v1 - v0) + w2 * (v2 - v1) + w3 * (v3 - v2);
      o[c] = (unsigned char) ((v + 128) >> 8);
    }
}

static void drop_display_transforms (void)
{
  g_display.ok = 0;
  g_monitor.ok = 0;
}

/* The grid for the screen as things are: NULL if none is needed. */
static const grid *display_grid (void)
{
  init ();
  if (!cms_display_active ())
    return NULL;
  if (g_display.ok)
    return &g_display;
  if (proofing && proof)
    {
      cmsUInt16Number alarm[cmsMAXCHANNELS];
      cmsUInt32Number flags = cmsFLAGS_SOFTPROOFING | (gamut ? cmsFLAGS_GAMUTCHECK : 0)
                              | (intent == CMS_RELATIVE ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0);
      memset (alarm, 0, sizeof alarm);
      alarm[0] = 0xFFFF; alarm[2] = 0xFFFF;     /* magenta */
      cmsSetAlarmCodes (alarm);
      grid_make (&g_display, cmsCreateProofingTransform (srgb, TYPE_RGB_8, display ? display : srgb, TYPE_RGB_8, proof,
                                                         intent == CMS_RELATIVE ? INTENT_RELATIVE_COLORIMETRIC
                                                         : INTENT_PERCEPTUAL, INTENT_RELATIVE_COLORIMETRIC, flags));
    }
  else
    grid_make (&g_display, cmsCreateTransform (srgb, TYPE_RGB_8, display, TYPE_RGB_8, INTENT_PERCEPTUAL, 0));
  return g_display.ok ? &g_display : NULL;
}

void cms_display32 (uint32_t *px, size_t n)
{
  const grid *gr = display_grid ();
  size_t k;
  if (!gr)
    return;
  for (k = 0; k < n; k++)
    {
      uint32_t v = px[k];
      unsigned char o[3];
      grid_px (gr, o, v & 255, (v >> 8) & 255, (v >> 16) & 255);
      px[k] = (v & 0xFF000000u) | (uint32_t) o[0] | (uint32_t) o[1] << 8 | (uint32_t) o[2] << 16;
    }
}

void cms_display24 (unsigned char *rgb, size_t n)
{
  const grid *gr = display_grid ();
  size_t k;
  if (!gr)
    return;
  for (k = 0; k < n; k++, rgb += 3)
    grid_px (gr, rgb, rgb[0], rgb[1], rgb[2]);
}

void cms_monitor24 (unsigned char *rgb, size_t n)
{
  size_t k;
  init ();
  if (!display || !n)
    return;
  if (!g_monitor.ok)
    grid_make (&g_monitor, cmsCreateTransform (srgb, TYPE_RGB_8, display, TYPE_RGB_8, INTENT_PERCEPTUAL, 0));
  if (!g_monitor.ok)
    return;
  for (k = 0; k < n; k++, rgb += 3)
    grid_px (&g_monitor, rgb, rgb[0], rgb[1], rgb[2]);
}

int cms_profile_describe (const char *path, char *desc, size_t dn, char *space, size_t sn)
{
  char err[200];
  cmsHPROFILE h;
  cmsColorSpaceSignature cs;
  init ();
  h = open_file (path, err, sizeof err);
  desc[0] = '\0';
  if (space && sn)
    space[0] = '\0';
  if (!h)
    {
      snprintf (desc, dn, "%s", err);
      return -1;
    }
  cmsGetProfileInfoASCII (h, cmsInfoDescription, "en", "GB", desc, (cmsUInt32Number) dn);
  cs = cmsGetColorSpace (h);
  if (space && sn)
    snprintf (space, sn, "%s", cs == cmsSigRgbData ? "RGB" : cs == cmsSigCmykData ? "CMYK" : cs == cmsSigGrayData ? "Grey" : "other");
  cmsCloseProfile (h);
  return 0;
}

/* --- ProPhoto RGB (ROMM RGB): D50 white, its primaries, gamma 1.8. */
static cmsHPROFILE prophoto_profile (void)
{
  if (!prophoto)
    {
      cmsCIExyY white = { 0.3457, 0.3585, 1.0 };
      cmsCIExyYTRIPLE prim = { { 0.7347, 0.2653, 1.0 }, { 0.1596, 0.8404, 1.0 }, { 0.0366, 0.0001, 1.0 } };
      cmsToneCurve *g = cmsBuildGamma (NULL, 1.8), *c[3];
      c[0] = c[1] = c[2] = g;
      prophoto = cmsCreateRGBProfile (&white, &prim, c);
      cmsFreeToneCurve (g);
    }
  return prophoto;
}

/* The ProPhoto transforms, made when first wanted (under mt_lock: a
   worker thread may want one too), without Little CMS's one-pixel cache,
   so that several threads can use one at once. */
static cmsHTRANSFORM to_pp16, from_pp16;
static int made_to_pp, made_from_pp, made_to_pp16, made_from_pp16;

static cmsHTRANSFORM pp_transform (cmsHTRANSFORM *t, int *made, int to_prophoto, cmsUInt32Number type)
{
  if (!MT_READY (*made))
    {
      mt_lock ();
      if (!*made)
        {
          init ();
          *t = to_prophoto ? cmsCreateTransform (srgb, type, prophoto_profile (), type, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE)
                           : cmsCreateTransform (prophoto_profile (), type, srgb, type, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
          MT_SET (*made);
        }
      mt_unlock ();
    }
  return *t;
}

void cms_srgb_to_prophoto (unsigned char *rgb, size_t n)
{
  cmsHTRANSFORM t = pp_transform (&to_pp, &made_to_pp, 1, TYPE_RGB_8);
  if (t && n)
    cmsDoTransform (t, rgb, rgb, (cmsUInt32Number) n);
}

void cms_srgb16_to_prophoto (uint16_t *rgb, size_t n)
{
  cmsHTRANSFORM t = pp_transform (&to_pp16, &made_to_pp16, 1, TYPE_RGB_16);
  if (t && n)
    cmsDoTransform (t, rgb, rgb, (cmsUInt32Number) n);
}

void cms_prophoto16_to_srgb (uint16_t *rgb, size_t n)
{
  cmsHTRANSFORM t = pp_transform (&from_pp16, &made_from_pp16, 0, TYPE_RGB_16);
  if (t && n)
    cmsDoTransform (t, rgb, rgb, (cmsUInt32Number) n);
}

void cms_prophoto_to_srgb (unsigned char *rgb, size_t n)
{
  cmsHTRANSFORM t = pp_transform (&from_pp, &made_from_pp, 0, TYPE_RGB_8);
  if (t && n)
    cmsDoTransform (t, rgb, rgb, (cmsUInt32Number) n);
}
