/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* combinebox.c: the Combine photos window (Selection > Combine
   photos...), for two selected photos: the second laid over the first
   with a blend mode (combine.h), as a starless picture and its stars
   are put back together. Swap changes which is over which. The result,
   a PNG, is saved beside the first under the name given, and comes into
   the library when it's done, shown as the Last import. It runs in the
   background (combinebox_idle), with its progress in the window, the
   status area and the Activity window. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel.h>
#include <swis.h>
#include "fsys.h"
#include "combine.h"
#include "ui.h"

#define T_TEXT    0x17000111u          /* text, vcentred, indirected; black on grey */
#define T_WRITE   0x0700F135u          /* text, border, vcentred, filled, indirected, writable */
#define T_BUTTON  0x1700313Du          /* text, border, centred, vcentred, filled, indirected, click */
#define T_RADIO   0x1700B113u          /* text+sprite, vcentred, indirected, radio */
#define SHADED    (1u << 22)
#define SELECTED  (1u << 21)
#define LINE 120
#define NLINES 4
/* The result's name ends /png on RISC OS (.png elsewhere), as exports' do. */
#if defined(__riscos) && !defined(__FAKE_RISCOS)
#define PNG_EXT "/png"
#else
#define PNG_EXT ".png"
#endif

enum { B_L1, B_L2, B_L3, B_L4, B_SWAP, B_MODEL, B_SCREEN, B_ADD, B_LIGHTEN, B_SUBTRACT, B_MULTIPLY, B_DIVIDE, B_HINT, B_NAMEL, B_NAME, B_CANCEL, B_GO, B_COUNT };
#define WW 1400
#define WH 520

static int win = -1, mode = BLEND_SCREEN, finished;
static char lines[NLINES][LINE], hint[LINE], name[64] = "Combined", cancel_text[8] = "Cancel", go_text[8] = "Combine";
static char t_screen[] = "Screen", t_add[] = "Add", t_lighten[] = "Lighten", t_sub[] = "Subtract", t_mul[] = "Multiply",
            t_div[] = "Divide";
static cat_id ids[2];
static int have;                       /* photos chosen: 2, or 0 */
static combine_job *job;
static char out_path[1100], leaves[2][256];

int combinebox_window (void) { return win; }

static void icon_at (int *ic, int x0, int y0, int x1, int y1, unsigned flags, const char *text, const char *valid,
                     int size)
{
  ic[0] = x0; ic[1] = y0; ic[2] = x1; ic[3] = y1;
  ic[4] = (int) flags;
  ic[5] = (int) text; ic[6] = valid ? (int) valid : -1; ic[7] = size;
}

int combinebox_create (void)
{
  /* The name: no spaces or RISC OS special characters; a backslash in a
     validation string escapes the next character, so it is doubled. */
  static const char v_name[] = "Pptr_write;A~ .:*#$&@^%\\\\", v_ok[] = "R6,3", v_cancel[] = "R5,3", v_radio[] = "Sradiooff,radioon";
  static const char title[] = "Combine photos";
  int b[22 + 8 * B_COUNT], *ic = &b[22], k, y;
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
  b[21] = B_COUNT;
  for (k = 0, y = -20; k < NLINES; k++, y -= 48)
    icon_at (ic + 8 * (B_L1 + k), 24, y - 44, k < 2 ? WW - 220 : WW - 24, y, T_TEXT, lines[k], NULL, LINE);
  icon_at (ic + 8 * B_SWAP, WW - 200, -112, WW - 24, -24, T_BUTTON, "Swap", v_cancel, 5);
  icon_at (ic + 8 * B_MODEL, 24, -276, 200, -228, T_TEXT, "Blend", NULL, 6);
  icon_at (ic + 8 * B_SCREEN, 210, -276, 400, -228, T_RADIO | (1u << 16), t_screen, v_radio, (int) sizeof t_screen);
  icon_at (ic + 8 * B_ADD, 410, -276, 560, -228, T_RADIO | (1u << 16), t_add, v_radio, (int) sizeof t_add);
  icon_at (ic + 8 * B_LIGHTEN, 570, -276, 760, -228, T_RADIO | (1u << 16), t_lighten, v_radio, (int) sizeof t_lighten);
  icon_at (ic + 8 * B_SUBTRACT, 770, -276, 970, -228, T_RADIO | (1u << 16), t_sub, v_radio, (int) sizeof t_sub);
  icon_at (ic + 8 * B_MULTIPLY, 980, -276, 1180, -228, T_RADIO | (1u << 16), t_mul, v_radio, (int) sizeof t_mul);
  icon_at (ic + 8 * B_DIVIDE, 1190, -276, 1370, -228, T_RADIO | (1u << 16), t_div, v_radio, (int) sizeof t_div);
  icon_at (ic + 8 * B_HINT, 24, -336, WW - 24, -288, T_TEXT, hint, NULL, LINE);
  icon_at (ic + 8 * B_NAMEL, 24, -400, 260, -352, T_TEXT, "Save it as", NULL, 11);
  icon_at (ic + 8 * B_NAME, 270, -400, 760, -352, T_WRITE, name, v_name, (int) sizeof name);
  icon_at (ic + 8 * B_CANCEL, WW - 400, -496, WW - 216, -436, T_BUTTON, cancel_text, v_cancel, (int) sizeof cancel_text);
  icon_at (ic + 8 * B_GO, WW - 200, -496, WW - 24, -436, T_BUTTON, go_text, v_ok, (int) sizeof go_text);
  return _swix (Wimp_CreateWindow, _IN (1) | _OUT (0), b, &win) ? -1 : 0;
}

static void set_state (int icon, unsigned eor, unsigned clear)
{
  int st[4];
  st[0] = win; st[1] = icon; st[2] = (int) eor; st[3] = (int) clear;
  _swix (Wimp_SetIconState, _IN (1), st);
}

static void refresh (void)
{
  int k, busy = combinebox_busy ();
  static const char *const hints[BLEND_MODES] = {
    "Screen lightens, never past white: the stars go back in, the rest stays. The usual choice.",
    "Add puts the two together, to white: brighter, with harder star cores.",
    "Lighten keeps the lighter of the two, colour by colour.",
    "Subtract takes the second from the first, to black: a gradient or glow taken out.",
    "Multiply darkens: white in the second leaves the first as it was, black makes black.",
    "Divide brightens where the second is darker: white in it leaves the first as it was.",
  };
  snprintf (hint, sizeof hint, "%s", hints[mode]);
  for (k = 0; k < NLINES; k++)
    set_state (B_L1 + k, 0, 0);
  set_state (B_HINT, 0, 0);
  set_state (B_CANCEL, 0, 0);
  for (k = 0; k < BLEND_MODES; k++)
    set_state (B_SCREEN + k, (k == mode ? SELECTED : 0) | (busy || finished ? SHADED : 0), SELECTED | SHADED);
  set_state (B_GO, busy || finished || have != 2 ? SHADED : 0, SHADED);
  set_state (B_SWAP, busy || finished || have != 2 ? SHADED : 0, SHADED);
  set_state (B_NAME, busy || finished ? SHADED : 0, SHADED);
}

static int details (int k, cat_details *d)
{
  return cat_get_details (lib_cat (app_library ()), ids[k], d);
}

/* The directory of the first photo, where the result goes. */
static void first_dir (char *dir, size_t n)
{
  cat_details d;
  dir[0] = 0;
  if (have == 2 && details (0, &d) == 0)
    {
      snprintf (dir, n, "%s", d.path);
      if (fsys_leaf (dir) > dir)
        ((char *) fsys_leaf (dir))[-1] = 0;
    }
}

static void describe (void)
{
  int k;
  for (k = 0; k < NLINES; k++)
    lines[k][0] = 0;
  if (have != 2)
    {
      snprintf (lines[0], LINE, "Select two photos in the Browser first: the first is underneath, the second laid over it.");
      return;
    }
  for (k = 0; k < 2; k++)
    {
      cat_details d;
      if (details (k, &d) == 0)
        snprintf (leaves[k], sizeof leaves[k], "%s", fsys_leaf (d.path));
      else
        snprintf (leaves[k], sizeof leaves[k], "(gone)");
    }
  snprintf (lines[0], LINE, "Underneath: %.90s", leaves[0]);
  snprintf (lines[1], LINE, "Over it: %.90s", leaves[1]);
  snprintf (lines[2], LINE, "Each as Lumen shows it, with its adjustments (adjust them first: the nebula, the stars).");
  {
    char dir[1024];
    first_dir (dir, sizeof dir);
    snprintf (lines[3], LINE, "Saved as a PNG in %.80s, then added to the library.", dir);
  }
}

void combinebox_open (void)
{
  cat_id *sel;
  int n;
  if (combinebox_busy ())
    {
      app_report ("Lumen is already combining photos. Wait for it to finish (the Activity window shows how far it has got).");
      return;
    }
  finished = 0;
  snprintf (cancel_text, sizeof cancel_text, "Cancel");
  n = browser_selection (&sel);
  have = 0;
  if (n == 2)
    {
      ids[0] = sel[0];
      ids[1] = sel[1];
      have = 2;
    }
  free (sel);
  /* A name not used yet, beside the first. */
  if (have == 2)
    {
      char dir[1024], leaf[80], path[1200];
      fsys_entry e;
      int i;
      first_dir (dir, sizeof dir);
      for (i = 1; i < 100; i++)
        {
          snprintf (name, sizeof name, i == 1 ? "Combined" : "Combined_%d", i);
          snprintf (leaf, sizeof leaf, "%s" PNG_EXT, name);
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

static void start (void)
{
  char dir[1024], leaf[80], err[400], text[2][RECIPE_TEXT_MAX];
  cat_details d[2];
  recipe rc[2];
  combine_photo ph[2];
  int k;
  if (combinebox_busy () || have != 2)
    return;
  if (!name[0])
    snprintf (name, sizeof name, "Combined");
  for (k = 0; k < 2; k++)
    {
      if (details (k, &d[k]) || cat_get_recipe (lib_cat (app_library ()), ids[k], text[k], sizeof text[k]))
        {
          app_report ("One of the photos is no longer in the library.");
          return;
        }
      if (d[k].missing)
        {
          char m[400];
          snprintf (m, sizeof m, "%s can't be found: Lumen needs its file to combine it.", fsys_leaf (d[k].path));
          app_report (m);
          return;
        }
      recipe_default (&rc[k]);
      recipe_parse (&rc[k], text[k]);
      ph[k].path = d[k].path;
      ph[k].w = d[k].width;
      ph[k].h = d[k].height;
      ph[k].orientation = d[k].orientation;
      ph[k].r = &rc[k];
    }
  first_dir (dir, sizeof dir);
  snprintf (leaf, sizeof leaf, "%s" PNG_EXT, name);
  fsys_join (out_path, sizeof out_path, dir, leaf);
  {
    fsys_entry e;
    if (fsys_stat (out_path, &e) == 0
        && !app_confirm ("There's already a file of that name beside the first photo. Replace it?", "Replace"))
      return;
  }
  job = combine_start (&ph[0], &ph[1], mode, out_path, err, sizeof err);
  if (!job)
    {
      app_report (err);
      return;
    }
  snprintf (cancel_text, sizeof cancel_text, "Stop");
  snprintf (lines[2], LINE, "Combining with %s...", combine_mode_name (mode));
  lines[3][0] = 0;
  activity_log (ACT_OTHER, "Combining %s over %s (%s) into %s", leaves[1], leaves[0], combine_mode_name (mode), fsys_leaf (out_path));
  refresh ();
}

static void close_window (void)
{
  int b[1];
  b[0] = win;
  _swix (Wimp_CloseWindow, _IN (1), b);
}

static void stop (void)
{
  if (!job)
    return;
  combine_free (job);
  job = NULL;
  activity_log (ACT_OTHER, "Combining stopped");
}

void combinebox_idle (unsigned deadline)
{
  int r, w, h, ox, oy, ow, oh;
  if (!job)
    return;
  r = combine_step (job, app_now, deadline);
  if (r == 0)
    {
      char p[LINE];
      snprintf (p, sizeof p, "Combining with %s: %d%%", combine_mode_name (mode), combine_progress (job));
      if (strcmp (p, lines[2]))
        {
          snprintf (lines[2], LINE, "%s", p);
          set_state (B_L3, 0, 0);
        }
      return;
    }
  finished = 1;
  snprintf (cancel_text, sizeof cancel_text, "Close");
  if (r < 0)
    {
      char err[500];
      snprintf (err, sizeof err, "Combining failed: %s", combine_error (job));
      activity_log (ACT_PROBLEM, "%s", err);
      combine_free (job);
      job = NULL;
      snprintf (lines[2], LINE, "%.*s", LINE - 1, err);
      lines[3][0] = 0;
      refresh ();
      app_report (err);
      return;
    }
  combine_size (job, &w, &h, &ox, &oy, &ow, &oh);
  combine_free (job);
  job = NULL;
  if (ow != w || oh != h)
    snprintf (lines[2], LINE, "Done: %d x %d. The second photo (%d x %d) is centred on the first.", w, h, ow, oh);
  else
    snprintf (lines[2], LINE, "Done: %d x %d.", w, h);
  snprintf (lines[3], LINE, "%.80s is in the library: Last Import.", fsys_leaf (out_path));
  activity_log (ACT_EXPORT, "Combined %s over %s into %s", leaves[1], leaves[0], fsys_leaf (out_path));
  refresh ();
  if (lib_import (app_library (), out_path) == 0)
    {
      cat_source s = { SRC_LAST_IMPORT, 0, 0, "" };
      browser_set_source (&s);
      mainwin_library_changed ();
    }
}

void combinebox_click (int *b)
{
  if (b[2] == Button_Menu || b[3] != win)
    return;
  switch (b[4])
    {
    case B_GO:
      start ();
      break;
    case B_SWAP:
      if (!job && !finished && have == 2)
        {
          cat_id t = ids[0];
          ids[0] = ids[1];
          ids[1] = t;
          describe ();
          refresh ();
        }
      break;
    case B_SCREEN:
    case B_ADD:
    case B_LIGHTEN:
    case B_SUBTRACT:
    case B_MULTIPLY:
    case B_DIVIDE:
      if (!job && !finished)
        mode = b[4] - B_SCREEN;
      refresh ();
      break;
    case B_CANCEL:
      if (job)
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

int combinebox_key (int key)
{
  if (key == KEY_RETURN && !job && !finished)
    start ();
  else if (key == KEY_ESCAPE && !job)
    close_window ();
  else
    return 0;
  return 1;
}

void combinebox_close_request (void)
{
  /* Closing it doesn't stop the combining: Stop does. */
  close_window ();
}

int combinebox_busy (void)
{
  return job != NULL;
}

int combinebox_percent (void)
{
  return job ? combine_progress (job) : 0;
}

void combinebox_status (char *out, size_t n)
{
  out[0] = 0;
  if (job)
    snprintf (out, n, "Combining photos: %d%%", combine_progress (job));
}

void combinebox_quit (void)
{
  stop ();
}

/* For the tests. */
const char *combinebox_line (int k) { return k >= 0 && k < NLINES ? lines[k] : ""; }
const char *combinebox_hint (void) { return hint; }
void combinebox_set_name (const char *s) { snprintf (name, sizeof name, "%s", s); }
const char *combinebox_output (void) { return out_path; }
