/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* stackbox.c: the Stack frames window (Selection > Stack frames...).

   The selected photos that are FITS frames or camera raw files are the
   lights (raw files are first read by LumenRaw 1.5 into FITS frames of
   their sensor data, in a StackWork directory beside them, removed
   afterwards). Calibration frames (or a directory of them) are dragged
   into the window, all optional: darks, flats and bias frames, each
   sorted by its FITS header's IMAGETYP or its name ("dark", "flat",
   "bias" or "offset"), else as the radio buttons say. The stack is saved beside the first light under the name
   given, and comes into the library when it's done, shown as the Last
   import. It runs in the background (stackbox_idle), with its progress
   in the window, the status area and the Activity window; the window
   then says what happened and which frames were left out and why. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include "fsys.h"
#include "exif.h"
#include "fits.h"
#include "rawjob.h"
#include "stack.h"
#include "ui.h"

#define T_TEXT    0x17000111u          /* text, vcentred, indirected; black on grey */
#define T_WRITE   0x0700F135u          /* text, border, vcentred, filled, indirected, writable */
#define T_BUTTON  0x1700313Du          /* text, border, centred, vcentred, filled, indirected, click */
#define T_RADIO   0x1700B113u          /* text+sprite, vcentred, indirected, radio */
#define SHADED    (1u << 22)
#define LINE 120
#define NLINES 7
#define MAXF 256
#define WRAP 88                        /* characters that fit across the window */
/* The stack's name ends /fits on RISC OS (.fits on other computers'
   discs, as it travels), so other astronomy programs know it. */
#if defined(__riscos) && !defined(__FAKE_RISCOS)
#define FITS_EXT "/fits"
#else
#define FITS_EXT ".fits"
#endif

enum { S_L1, S_L2, S_L3, S_L4, S_L5, S_L6, S_L7, S_NAMEL, S_NAME, S_CLEAR, S_CANCEL, S_STACK,
       S_ASL, S_AS_DARK, S_AS_FLAT, S_AS_BIAS, S_COUNT };
enum { K_LIGHT, K_DARK, K_FLAT, K_BIAS };      /* what a frame is */
#define WW 1240
#define WH 620

static int win = -1;
static char lines[NLINES][LINE], name[64] = "Stacked", cancel_text[8] = "Cancel", stack_text[8] = "Stack";
static char (*lights)[1024], (*darks)[1024], (*flats)[1024], (*biases)[1024];
static int nlights, ndarks, nflats, nbias, ignored, finished;
static int drop_as = K_DARK;           /* dropped frames that don't say what they are */
static stack_job *job;
static char out_path[1100], what[200];
/* Raw frames read into FITS first: their FITS (lights then darks), the
   one being read, and the directory they're read into. */
static char (*lfits)[1024], (*dfits)[1024], (*ffits)[1024], (*bfits)[1024], work_dir[1100];
static int converting, conv_next, conv_total, conv_done, made_work;
static rawjob *conv;

static int frame_kind (const char *path);

int stackbox_window (void) { return win; }

static void icon_at (int *ic, int x0, int y0, int x1, int y1, unsigned flags, const char *text, const char *valid,
                     int size)
{
  ic[0] = x0; ic[1] = y0; ic[2] = x1; ic[3] = y1;
  ic[4] = (int) flags;
  ic[5] = (int) text; ic[6] = valid ? (int) valid : -1; ic[7] = size;
}

int stackbox_create (void)
{
  /* The name: no spaces or RISC OS special characters; a backslash in a
     validation string escapes the next character, so it is doubled. */
  static const char v_name[] = "Pptr_write;A~ .:*#$&@^%\\\\", v_ok[] = "R6,3", v_cancel[] = "R5,3";
  static const char title[] = "Stack frames";
  int b[22 + 8 * S_COUNT], *ic = &b[22], k, y;
  memset (b, 0, sizeof b);
  b[2] = WW; b[3] = WH;
  b[6] = -1;
  b[7] = (int) 0x86000012u;
  ((unsigned char *) b)[32] = 7;  ((unsigned char *) b)[33] = 2;
  ((unsigned char *) b)[34] = 7;  ((unsigned char *) b)[35] = 1;
  ((unsigned char *) b)[36] = 3;  ((unsigned char *) b)[37] = 1;
  ((unsigned char *) b)[38] = 12;
  b[10] = 0; b[11] = -WH; b[12] = WW; b[13] = 0;
  b[14] = 0x13D;
  b[16] = 1;
  b[18] = (int) title; b[19] = -1; b[20] = (int) sizeof title;
  b[21] = S_COUNT;
  for (k = 0, y = -20; k < NLINES; k++, y -= 48)
    icon_at (ic + 8 * (S_L1 + k), 24, y - 44, WW - 24, y, T_TEXT, lines[k], NULL, LINE);
  icon_at (ic + 8 * S_NAMEL, 24, -420, 260, -372, T_TEXT, "Save it as", NULL, 11);
  icon_at (ic + 8 * S_NAME, 270, -420, WW - 24, -372, T_WRITE, name, v_name, (int) sizeof name);
  icon_at (ic + 8 * S_CLEAR, 24, -596, 330, -536, T_BUTTON, "Clear dropped", v_cancel, 14);
  icon_at (ic + 8 * S_CANCEL, WW - 400, -596, WW - 216, -536, T_BUTTON, cancel_text, v_cancel, (int) sizeof cancel_text);
  icon_at (ic + 8 * S_STACK, WW - 200, -596, WW - 24, -536, T_BUTTON, stack_text, v_ok, (int) sizeof stack_text);
  {
    static const char v_radio[] = "Sradiooff,radioon";
    static char t_dark[] = "Darks", t_flat[] = "Flats", t_bias[] = "Bias";
    icon_at (ic + 8 * S_ASL, 24, -484, 260, -436, T_TEXT, "Others are", NULL, 11);
    icon_at (ic + 8 * S_AS_DARK, 270, -484, 450, -436, T_RADIO | (4u << 16) | (drop_as == K_DARK ? 1u << 21 : 0), t_dark, v_radio, (int) sizeof t_dark);
    icon_at (ic + 8 * S_AS_FLAT, 460, -484, 640, -436, T_RADIO | (4u << 16) | (drop_as == K_FLAT ? 1u << 21 : 0), t_flat, v_radio, (int) sizeof t_flat);
    icon_at (ic + 8 * S_AS_BIAS, 650, -484, 830, -436, T_RADIO | (4u << 16) | (drop_as == K_BIAS ? 1u << 21 : 0), t_bias, v_radio, (int) sizeof t_bias);
  }
  return _swix (Wimp_CreateWindow, _IN (1) | _OUT (0), b, &win) ? -1 : 0;
}

static void redraw (int icon)
{
  int st[4];
  st[0] = win; st[1] = icon; st[2] = 0; st[3] = 0;
  _swix (Wimp_SetIconState, _IN (1), st);
}

static void set_shaded (int icon, int on)
{
  int st[4];
  st[0] = win; st[1] = icon;
  st[2] = on ? (int) SHADED : 0;
  st[3] = (int) SHADED;
  _swix (Wimp_SetIconState, _IN (1), st);
}

static void refresh (void)
{
  int k;
  for (k = 0; k < NLINES; k++)
    redraw (S_L1 + k);
  redraw (S_NAME);
  redraw (S_CANCEL);
  redraw (S_STACK);
  set_shaded (S_STACK, stackbox_busy () || finished || nlights < 2);
  set_shaded (S_CLEAR, stackbox_busy () || finished || ndarks + nflats + nbias == 0);
  set_shaded (S_NAME, stackbox_busy () || finished);
}

static const char *leaf_of (const char *path)
{
  return fsys_leaf (path);
}

/* The lines before stacking: what will be stacked. */
static void describe (void)
{
  int k;
  for (k = 0; k < NLINES; k++)
    lines[k][0] = 0;
  if (nlights >= 2)
    {
      int k, raws = 0;
      for (k = 0; k < nlights; k++)
        raws += frame_kind (lights[k]) == 2;
      snprintf (lines[0], LINE, "Lights: %d %s, %s to %s", nlights, raws == nlights ? "raw frames" : raws ? "frames (FITS and raw)" : "FITS frames",
                leaf_of (lights[0]), leaf_of (lights[nlights - 1]));
    }
  else
    snprintf (lines[0], LINE, "Lights: select two or more raw or FITS frames in the Browser first (%d selected).", nlights);
  if (ignored)
    snprintf (lines[1], LINE, "(%d other selected photo%s left out: only raw files and FITS frames can be stacked.)", ignored,
              ignored == 1 ? "" : "s");
  if (ndarks)
    snprintf (lines[2], LINE, "Darks: %d frame%s, %s%s (each light gets the nearest in exposure and temperature)", ndarks,
              ndarks == 1 ? "" : "s", leaf_of (darks[0]), ndarks > 1 ? " and the rest" : "");
  else
    snprintf (lines[2], LINE, "Darks: none (the lens cap on, as long as the lights: hot pixels and the sensor's glow).");
  if (nflats)
    snprintf (lines[3], LINE, "Flats: %d frame%s, %s%s", nflats, nflats == 1 ? "" : "s", leaf_of (flats[0]), nflats > 1 ? " and the rest" : "");
  else
    snprintf (lines[3], LINE, "Flats: none (an even light through the telescope: vignetting and dust shadows).");
  if (nbias)
    snprintf (lines[4], LINE, "Bias: %d frame%s, %s%s", nbias, nbias == 1 ? "" : "s", leaf_of (biases[0]), nbias > 1 ? " and the rest" : "");
  else
    snprintf (lines[4], LINE, "Bias: none (the shortest exposure, the cap on: the sensor's offset).");
  snprintf (lines[5], LINE, "Drag them in (or their directories): sorted by their header or name, the others as below.");
  if (nlights >= 1)
    {
      char dir[1024];
      snprintf (dir, sizeof dir, "%s", lights[0]);
      if (fsys_leaf (dir) > dir)
        ((char *) fsys_leaf (dir))[-1] = 0;   /* the directory, without its separator */
      snprintf (lines[6], LINE, "Saved in %s, then added to the library.", dir);
    }
}

/* 1 a FITS frame, 2 a camera raw file, 0 neither. */
static int frame_kind (const char *path)
{
  FILE *f = fopen (path, "rb");
  unsigned char head[64];
  size_t got;
  if (!f)
    return 0;
  got = fread (head, 1, sizeof head, f);
  fclose (f);
  if (fits_is (head, got))
    return 1;
  return img_probe_named (head, got, path) == IMG_RAW ? 2 : 0;
}

static int is_fits (const char *path)
{
  return frame_kind (path) != 0;
}

void stackbox_open (void)
{
  cat_id *ids;
  int n, k;
  if (stackbox_busy ())
    {
      app_report ("Lumen is already stacking frames. Wait for it to finish (the Activity window shows how far it has got).");
      return;
    }
  free (lights);
  lights = NULL;
  nlights = ignored = 0;
  finished = 0;
  snprintf (cancel_text, sizeof cancel_text, "Cancel");
  n = browser_selection (&ids);
  if (n > 0)
    lights = malloc ((size_t) (n < MAXF ? n : MAXF) * sizeof *lights);
  for (k = 0; k < n && lights; k++)
    {
      cat_details d;
      if (cat_get_details (lib_cat (app_library ()), ids[k], &d) == 0 && !d.missing && is_fits (d.path) && nlights < MAXF)
        snprintf (lights[nlights++], sizeof lights[0], "%s", d.path);
      else
        ignored++;
    }
  free (ids);
  /* A name not used yet, beside the first light. */
  if (nlights)
    {
      char dir[1024], leaf[80], path[1200];
      fsys_entry e;
      int i;
      snprintf (dir, sizeof dir, "%s", lights[0]);
      if (fsys_leaf (dir) > dir)
        ((char *) fsys_leaf (dir))[-1] = 0;
      for (i = 1; i < 100; i++)
        {
          snprintf (name, sizeof name, i == 1 ? "Stacked" : "Stacked_%d", i);
          snprintf (leaf, sizeof leaf, "%s" FITS_EXT, name);
          fsys_join (path, sizeof path, dir, leaf);
          if (fsys_stat (path, &e) != 0)
            break;
        }
    }
  describe ();
  {
    int s[9], xe = 1, ye = 1, sw = 0, sh = 0;
    _swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 4, &xe);
    _swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 5, &ye);
    _swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 11, &sw);
    _swix (OS_ReadModeVariable, _INR (0, 1) | _OUT (2), -1, 12, &sh);
    s[0] = win;
    _swix (Wimp_GetWindowState, _IN (1), s);
    if (!(s[8] & (1 << 16)))
      {
        int cx = ((sw + 1) << xe) / 2, cy = ((sh + 1) << ye) / 2;
        s[1] = cx - WW / 2; s[2] = cy - WH / 2; s[3] = cx + WW / 2; s[4] = cy + WH / 2;
        s[5] = 0; s[6] = 0;
      }
    s[7] = -1;
    _swix (Wimp_OpenWindow, _IN (1), s);
  }
  refresh ();
}

static int has_word (const char *s, const char *w)
{
  size_t n = strlen (w);
  for (; *s; s++)
    {
      size_t k;
      for (k = 0; k < n && s[k] && (s[k] | 0x20) == w[k]; k++)
        ;
      if (k == n)
        return 1;
    }
  return 0;
}

/* What a dropped frame is: its FITS header's IMAGETYP ("Dark Frame",
   "Flat Field", "Bias Frame"...), else its name and its directory's
   (dark_exp_15..., Flats.Flat_001...), else what the radio buttons say.
   A light frame (IMAGETYP, or "light" in its own name) is left out: the
   lights are the photos chosen in the Browser. */
static int kind_of (const char *path)
{
  static const char *const words[3] = { "dark", "flat", "bias" };
  char name[1100];
  FILE *f = fopen (path, "rb");
  int k;
  if (f)
    {
      fits_hdr h;
      char e[100];
      if (fits_read_header (f, &h, e, sizeof e) == 0 && h.imagetyp[0])
        {
          for (k = 0; k < 3; k++)
            if (has_word (h.imagetyp, words[k]))
              {
                fclose (f);
                return K_DARK + k;
              }
          if (has_word (h.imagetyp, "offset"))
            {
              fclose (f);
              return K_BIAS;
            }
          if (has_word (h.imagetyp, "light"))
            {
              fclose (f);
              return K_LIGHT;
            }
        }
      fclose (f);
    }
  snprintf (name, sizeof name, "%s", path);
  for (k = 0; k < 3; k++)
    if (has_word (name, words[k]))
      return K_DARK + k;
  if (has_word (name, "offset"))
    return K_BIAS;
  if (has_word (fsys_leaf (path), "light"))
    return K_LIGHT;
  return drop_as;
}

static void add_frame (int kind, const char *path)
{
  char (**list)[1024] = kind == K_FLAT ? &flats : kind == K_BIAS ? &biases : &darks;
  int *n = kind == K_FLAT ? &nflats : kind == K_BIAS ? &nbias : &ndarks;
  if (!*list)
    *list = malloc (MAXF * sizeof **list);
  if (!*list || *n >= MAXF)
    return;
  snprintf ((*list)[(*n)++], sizeof (*list)[0], "%s", path);
}

static int lights_left_out;   /* light frames among those dropped */

static void add_dark (const char *path)
{
  int kind = kind_of (path);
  if (kind == K_LIGHT)
    lights_left_out++;
  else
    add_frame (kind, path);
}

/* A file or a directory dropped in the window: darks, flats or bias. */
void stackbox_drop (const char *path)
{
  fsys_entry e;
  int before = ndarks + nflats + nbias, other = 0;
  if (stackbox_busy () || finished)
    return;
  if (fsys_stat (path, &e) != 0)
    return;
  lights_left_out = 0;
  if (e.is_dir)
    {
      fsys_dir *d = fsys_opendir (path);
      fsys_entry f;
      char full[1300];
      while (d && fsys_readdir (d, &f) == 1)
        if (!f.is_dir)
          {
            fsys_join (full, sizeof full, path, f.name);
            if (is_fits (full))
              add_dark (full);
            else
              other++;
          }
      if (d)
        fsys_closedir (d);
    }
  else if (is_fits (path))
    add_dark (path);
  else
    other++;
  if (ndarks + nflats + nbias == before && lights_left_out)
    app_report ("Those were light frames, so they were left out. The lights are the photos you chose in the Browser; drag in only darks, flats and bias frames.");
  else if (ndarks + nflats + nbias == before)
    app_report (other ? "Darks, flats and bias frames must be raw files or FITS frames, like the lights: there were none there."
                      : "There were no raw files or FITS frames there.");
  describe ();
  refresh ();
}

static void begin_stack (void);
static void remove_work (void);
static void fail_convert (const char *why);

/* All the frames in one count: lights, darks, flats, then bias; each's
   source and the FITS it's stacked from (itself, or read from raw). */
static int all_frames (void) { return nlights + ndarks + nflats + nbias; }
static const char *src_of (int k)
{
  if (k < nlights) return lights[k];
  k -= nlights;
  if (k < ndarks) return darks[k];
  k -= ndarks;
  if (k < nflats) return flats[k];
  return biases[k - nflats];
}
static char *fits_of (int k)
{
  if (k < nlights) return lfits[k];
  k -= nlights;
  if (k < ndarks) return dfits[k];
  k -= ndarks;
  if (k < nflats) return ffits[k];
  return bfits[k - nflats];
}
static const char *prefix_of (int k)
{
  return k < nlights ? "" : k < nlights + ndarks ? "Dark_" : k < nlights + ndarks + nflats ? "Flat_" : "Bias_";
}

static void start (void)
{
  char dir[1024], leaf[80];
  int k;
  if (stackbox_busy () || nlights < 2)
    return;
  {
    int st[10];
    st[0] = win; st[1] = S_NAME;
    _swix (Wimp_GetIconState, _IN (1), st);
  }
  if (!name[0])
    snprintf (name, sizeof name, "Stacked");
  snprintf (dir, sizeof dir, "%s", lights[0]);
  if (fsys_leaf (dir) > dir)
    ((char *) fsys_leaf (dir))[-1] = 0;
  snprintf (leaf, sizeof leaf, "%s" FITS_EXT, name);
  fsys_join (out_path, sizeof out_path, dir, leaf);
  {
    fsys_entry e;
    if (fsys_stat (out_path, &e) == 0
        && !app_confirm ("There's already a file of that name beside the lights. Replace it with the stack?", "Replace"))
      return;
  }
  /* Raw frames are read into FITS first (each named as its raw file),
     in StackWork beside the lights; the rest are stacked as they are. */
  free (lfits);
  free (dfits);
  free (ffits);
  free (bfits);
  lfits = malloc ((size_t) nlights * sizeof *lfits);
  dfits = malloc ((size_t) (ndarks ? ndarks : 1) * sizeof *dfits);
  ffits = malloc ((size_t) (nflats ? nflats : 1) * sizeof *ffits);
  bfits = malloc ((size_t) (nbias ? nbias : 1) * sizeof *bfits);
  if (!lfits || !dfits || !ffits || !bfits)
    {
      app_report ("Not enough memory to stack these frames.");
      return;
    }
  fsys_join (work_dir, sizeof work_dir, dir, "StackWork");
  conv_total = 0;
  for (k = 0; k < all_frames (); k++)
    {
      const char *src = src_of (k);
      char *dst = fits_of (k);
      if (frame_kind (src) == 2)
        {
          char l2[300];
          snprintf (l2, sizeof l2, "%s%s", prefix_of (k), leaf_of (src));
          fsys_join (dst, sizeof lfits[0], work_dir, l2);
          conv_total++;
        }
      else
        snprintf (dst, sizeof lfits[0], "%s", src);
    }
  if (conv_total)
    {
      if (!rawjob_available ())
        {
          app_report (rawjob_missing_message ());
          return;
        }
      if (fsys_mkdirs (work_dir) != 0)
        {
          app_report ("Lumen can't make the StackWork directory beside the lights to read the raw files into (is the disc locked or full?).");
          return;
        }
      made_work = 1;
      converting = 1;
      conv_next = 0;
      conv_done = 0;
      snprintf (cancel_text, sizeof cancel_text, "Stop");
      for (k = 0; k < NLINES; k++)
        lines[k][0] = 0;
      snprintf (lines[0], LINE, "Stacking %d lights%s%s: reading the raw files first...", nlights, ndarks ? " with " : "",
                ndarks ? (ndarks == 1 ? "1 dark" : "darks") : "");
      activity_log (ACT_OTHER, "Stacking %d frames into %s (reading %d raw files first)", nlights, leaf_of (out_path), conv_total);
      refresh ();
      return;
    }
  begin_stack ();
}

/* The frames all FITS: the stacking itself. */
static void begin_stack (void)
{
  const char *lp[MAXF], *dp[MAXF], *fp[MAXF], *bp[MAXF];
  char err[600], creator[64];
  int k;
  for (k = 0; k < nlights; k++)
    lp[k] = lfits[k];
  for (k = 0; k < ndarks; k++)
    dp[k] = dfits[k];
  for (k = 0; k < nflats; k++)
    fp[k] = ffits[k];
  for (k = 0; k < nbias; k++)
    bp[k] = bfits[k];
  snprintf (creator, sizeof creator, "Lumen %s", LUMEN_VERSION);
  job = stack_start_ex (lp, nlights, dp, ndarks, fp, nflats, bp, nbias, out_path, creator, err, sizeof err);
  if (!job)
    {
      remove_work ();
      app_report (err);
      snprintf (cancel_text, sizeof cancel_text, "Cancel");
      describe ();
      refresh ();
      return;
    }
  snprintf (cancel_text, sizeof cancel_text, "Stop");
  for (k = 0; k < NLINES; k++)
    lines[k][0] = 0;
  snprintf (lines[0], LINE, "Stacking %d lights%s%s%s%s...", nlights, ndarks ? " with " : "", ndarks ? (ndarks == 1 ? "1 dark" : "darks") : "",
            nflats ? (ndarks ? ", flats" : " with flats") : "", nbias ? ((ndarks || nflats) ? " and bias" : " with bias") : "");
  if (!made_work)
    activity_log (ACT_OTHER, "Stacking %d frames into %s", nlights, leaf_of (out_path));
  refresh ();
}

/* The raw files' FITS: gone once stacked (or stopped). */
static void remove_work (void)
{
  if (made_work)
    fsys_remove_tree (work_dir);
  made_work = 0;
}

/* Reading the raw files: one at a time, through LumenRaw. */
static void convert_step (void)
{
  int r;
  if (!conv)
    {
      char err[300];
      int k = conv_next;
      /* the next raw one */
      while (k < all_frames () && frame_kind (src_of (k)) != 2)
        k++;
      if (k >= all_frames ())
        {
          converting = 0;
          begin_stack ();
          return;
        }
      conv_next = k + 1;
      conv = rawjob_start_cfa (src_of (k), fits_of (k), err, sizeof err);
      if (!conv)
        {
          fail_convert (err);
          return;
        }
      snprintf (lines[1], LINE, "Reading raw file %d of %d (%s) with LumenRaw", conv_done + 1, conv_total, leaf_of (src_of (k)));
      redraw (S_L2);
    }
  r = rawjob_poll (conv);
  if (r == 0)
    return;
  if (r < 0)
    {
      char m[500];
      const char *e = rawjob_error (conv);
      snprintf (m, sizeof m, "%s: %s%s", leaf_of (src_of (conv_next - 1)), e,
                strstr (e, "stopped without finishing") ? " Stacking raw files needs LumenRaw 1.5 or later." : "");
      rawjob_free (conv);
      conv = NULL;
      fail_convert (m);
      return;
    }
  rawjob_free (conv);
  conv = NULL;
  conv_done++;
}

static void fail_convert (const char *why)
{
  char err[700];
  int k;
  converting = 0;
  if (conv)
    rawjob_free (conv);
  conv = NULL;
  remove_work ();
  snprintf (err, sizeof err, "Stacking failed: the raw file %s", why);
  activity_log (ACT_PROBLEM, "%s", err);
  for (k = 0; k < NLINES; k++)
    lines[k][0] = 0;
  snprintf (lines[0], LINE, "%.*s", LINE - 1, err);
  if (strlen (err) >= LINE - 1)
    snprintf (lines[1], LINE, "%s", err + LINE - 1);
  snprintf (cancel_text, sizeof cancel_text, "Close");
  finished = 1;
  refresh ();
  app_report (err);
}

static void close_window (void)
{
  int b[1];
  b[0] = win;
  _swix (Wimp_CloseWindow, _IN (1), b);
}

static void stop (void)
{
  if (!job && !converting)
    return;
  if (conv)
    rawjob_free (conv);
  conv = NULL;
  converting = 0;
  stack_free (job);
  job = NULL;
  remove_work ();
  activity_log (ACT_OTHER, "Stacking stopped");
}

/* What happened: the summary, and the frames left out. */
static void report (void)
{
  const stack_frame *fr;
  int n = stack_frames (job, &fr), k, line = 0, out = 0;
  char sum[600];
  stack_summary (job, sum, sizeof sum);
  for (k = 0; k < NLINES; k++)
    lines[k][0] = 0;
  {
    /* The summary, wrapped at spaces (with a darks library it runs to
       four lines). */
    const char *p = sum;
    while (*p && line < NLINES - 2)
      {
        size_t len = strlen (p), cut = len;
        if (len > WRAP)
          {
            cut = WRAP;
            while (cut > 0 && p[cut] != ' ')
              cut--;
            if (!cut)
              cut = WRAP;
          }
        snprintf (lines[line++], LINE, "%.*s", (int) cut, p);
        p += cut;
        while (*p == ' ')
          p++;
      }
  }
  for (k = 0; k < n; k++)
    if (fr[k].dark[0])
      activity_log (ACT_OTHER, "Stacking: %s with the master dark at %s", leaf_of (fr[k].path), fr[k].dark);
  for (k = 0; k < n; k++)
    if (!fr[k].used)
      {
        out++;
        if (line < NLINES - 1)
          snprintf (lines[line++], LINE, "Left out: %s: %s", leaf_of (fr[k].path), fr[k].why);
        activity_log (ACT_PROBLEM, "Stacking: %s left out: %s", leaf_of (fr[k].path), fr[k].why);
      }
  if (out > NLINES - 3)
    snprintf (lines[NLINES - 2], LINE, "...and %d more left out (the Activity window lists them all).", out - (NLINES - 4));
  snprintf (lines[NLINES - 1], LINE, "%s is in the library: Last Import.", leaf_of (out_path));
}

void stackbox_idle (unsigned deadline)
{
  int r;
  if (converting)
    {
      convert_step ();
      return;
    }
  if (!job)
    return;
  r = stack_step (job, app_now, deadline);
  if (r == 0)
    {
      char w[200];
      stack_progress (job, w, sizeof w);
      if (strcmp (w, lines[1]))
        {
          snprintf (lines[1], LINE, "%s", w);
          redraw (S_L2);
        }
      return;
    }
  if (r < 0)
    {
      char err[600];
      snprintf (err, sizeof err, "Stacking failed: %s", stack_error (job));
      activity_log (ACT_PROBLEM, "%s", err);
      stack_free (job);
      job = NULL;
      remove_work ();
      for (r = 0; r < NLINES; r++)
        lines[r][0] = 0;
      snprintf (lines[0], LINE, "%.*s", LINE - 1, err);
      if (strlen (err) >= LINE - 1)
        snprintf (lines[1], LINE, "%s", err + LINE - 1);
      snprintf (cancel_text, sizeof cancel_text, "Close");
      finished = 1;
      refresh ();
      app_report (err);
      return;
    }
  /* Done: the report, and the stack into the library. */
  fsys_settype (out_path, FT_FITS);
  report ();
  {
    char sum[600];
    stack_summary (job, sum, sizeof sum);
    activity_log (ACT_EXPORT, "Stacked into %s: %s", leaf_of (out_path), sum);
  }
  stack_free (job);
  job = NULL;
  remove_work ();
  finished = 1;
  snprintf (cancel_text, sizeof cancel_text, "Close");
  refresh ();
  if (lib_import (app_library (), out_path) == 0)
    {
      cat_source s = { SRC_LAST_IMPORT, 0, 0, "" };
      browser_set_source (&s);
      mainwin_library_changed ();
    }
}

void stackbox_click (int *b)
{
  if (b[2] == Button_Menu || b[3] != win)
    return;
  switch (b[4])
    {
    case S_STACK:
      start ();
      break;
    case S_CLEAR:
      if (!job && !finished)
        {
          ndarks = nflats = nbias = 0;
          describe ();
          refresh ();
        }
      break;
    case S_AS_DARK:
    case S_AS_FLAT:
    case S_AS_BIAS:
      drop_as = K_DARK + (b[4] - S_AS_DARK);
      break;
    case S_CANCEL:
      if (stackbox_busy ())
        {
          stop ();
          describe ();
          snprintf (cancel_text, sizeof cancel_text, "Cancel");
          refresh ();
        }
      else
        close_window ();
      break;
    }
}

int stackbox_key (int key)
{
  if (key == KEY_RETURN && !stackbox_busy () && !finished)
    start ();
  else if (key == KEY_ESCAPE && !stackbox_busy ())
    close_window ();
  else
    return 0;
  return 1;
}

void stackbox_close_request (void)
{
  /* Closing it doesn't stop the stacking: Stop does. */
  close_window ();
}

int stackbox_busy (void)
{
  return job != NULL || converting;
}

/* Reading raw files is the first third, when there are any. */
int stackbox_percent (void)
{
  int p = job ? stack_progress (job, what, sizeof what) : 0;
  if (converting)
    return conv_total ? 33 * conv_done / conv_total : 0;
  return conv_total ? 33 + p * 67 / 100 : p;
}

void stackbox_status (char *out, size_t n)
{
  out[0] = 0;
  if (converting)
    snprintf (out, n, "Stacking: reading raw file %d of %d", conv_done + 1, conv_total);
  else if (job)
    stack_progress (job, out, n);
}

void stackbox_quit (void)
{
  stop ();
  free (lights);
  free (darks);
  free (lfits);
  free (dfits);
  free (flats);
  free (biases);
  free (ffits);
  free (bfits);
  lights = darks = lfits = dfits = flats = biases = ffits = bfits = NULL;
  nlights = ndarks = nflats = nbias = 0;
}

/* For the tests. */
const char *stackbox_line (int k) { return k >= 0 && k < NLINES ? lines[k] : ""; }
void stackbox_set_name (const char *s) { snprintf (name, sizeof name, "%s", s); }
const char *stackbox_output (void) { return out_path; }
void stackbox_set_drop_as (int k) { drop_as = K_DARK + (k < 0 ? 0 : k > 2 ? 2 : k); }
