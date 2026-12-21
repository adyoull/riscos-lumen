/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* datebox.c: the Change date and place window.

   For the selection (or one photo): the date taken and where. The photos'
   files are never changed: the library keeps the new date and place
   (catalog.h, schema 9), the Browser sorts by them, the map shows them,
   and exports carry them instead of the camera's.

   Date: the first photo's date (oldest), to change. Saving moves every
   photo by the same amount, so a camera whose clock was an hour out, or
   still on another time zone, is put right and the photos keep their
   order and spacing. "All at this date" gives every one that date instead.

   Place: latitude and longitude in degrees (54.5975, -3.1306; or with N,
   S, E and W), shown when the photos all have the same one. Saving gives
   it to all of them if it was changed; "No place" takes it away.

   Camera's puts back what the camera said, for date and place both. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <kernel.h>
#include <swis.h>
#include "ui.h"

enum { DB_DATE_LABEL, DB_DATE, DB_ALL, DB_PLACE_LABEL, DB_PLACE, DB_NOPLACE, DB_NOTE, DB_CAMERA, DB_CANCEL, DB_SAVE,
       DB_COUNT };

#define W 1000
#define H 360
#define T_LABEL   0x17000311u
#define T_WRAP    0x17000101u          /* text, indirected; "L": wrapped over several lines */
#define T_WRITE   0x0700F135u
#define T_BUTTON  0x1700313Du
#define T_OPTION  0x1700B113u          /* text+sprite, vcentred, indirected; Select toggles it */

static int win = -1, is_open;
static char date_text[24], place_text[64], note[160];
static char orig_date[24], orig_place[64];
static cat_id *ids;
static int nids;

int datebox_window (void) { return win; }
int datebox_is_open (void) { return is_open; }
const char *datebox_date_text (void) { return date_text; }
const char *datebox_place_text (void) { return place_text; }
const char *datebox_note (void) { return note; }

static void icon_at (int *ic, int x0, int y0, int x1, int y1, unsigned flags, const char *text, const char *valid,
                     int size)
{
  ic[0] = x0; ic[1] = y0; ic[2] = x1; ic[3] = y1;
  ic[4] = (int) flags;
  ic[5] = (int) text; ic[6] = valid ? (int) valid : -1; ic[7] = size;
}

int datebox_create (void)
{
  static const char v_write[] = "Kta;Pptr_write", v_option[] = "Soptoff,opton", v_wrap[] = "L40";
  static const char v_save[] = "R6,3", v_cancel[] = "R5,3";
  static char t_date[] = "Date taken", t_place[] = "Place", t_all[] = "All at this date", t_noplace[] = "No place";
  static char title[] = "Date and place";
  static char t_camera[] = "Camera's", t_cancel[] = "Cancel", t_save[] = "Save";
  int b[22 + 8 * DB_COUNT];
  int *ic = &b[22];
  memset (b, 0, sizeof b);
  b[0] = 0; b[1] = 0; b[2] = W; b[3] = H;
  b[6] = -1;
  b[7] = (int) 0x86000012;             /* moveable, close icon, title, new format */
  ((unsigned char *) b)[32] = 7;  ((unsigned char *) b)[33] = 2;
  ((unsigned char *) b)[34] = 7;  ((unsigned char *) b)[35] = 1;
  ((unsigned char *) b)[36] = 3;  ((unsigned char *) b)[37] = 1;
  ((unsigned char *) b)[38] = 12;
  b[10] = 0; b[11] = -H; b[12] = W; b[13] = 0;
  b[14] = 0x13D;                       /* title: text, border, centred, filled, indirected (longer than 12) */
  b[16] = 1;                           /* the Wimp's sprites (the option icons'). 0.0.46-0.0.48 put the title's
                                          flags here: the Wimp looked for "opton" at &119 and Lumen died
                                          ("UnixLib detected recursion") on Info > Taken or Location */
  b[18] = (int) title;
  b[19] = -1;
  b[20] = (int) sizeof title;
  b[21] = DB_COUNT;
  icon_at (ic + 8 * DB_DATE_LABEL, 16, -76, 236, -32, T_LABEL, t_date, NULL, (int) sizeof t_date);
  icon_at (ic + 8 * DB_DATE, 252, -80, 652, -28, T_WRITE, date_text, v_write, (int) sizeof date_text);
  icon_at (ic + 8 * DB_ALL, 672, -80, W - 24, -28, T_OPTION, t_all, v_option, (int) sizeof t_all);
  icon_at (ic + 8 * DB_PLACE_LABEL, 16, -144, 236, -100, T_LABEL, t_place, NULL, (int) sizeof t_place);
  icon_at (ic + 8 * DB_PLACE, 252, -148, 652, -96, T_WRITE, place_text, v_write, (int) sizeof place_text);
  icon_at (ic + 8 * DB_NOPLACE, 672, -148, W - 24, -96, T_OPTION, t_noplace, v_option, (int) sizeof t_noplace);
  icon_at (ic + 8 * DB_NOTE, 252, -268, W - 24, -160, T_WRAP, note, v_wrap, (int) sizeof note);
  icon_at (ic + 8 * DB_CAMERA, 16, -340, 216, -284, T_BUTTON, t_camera, v_cancel, (int) sizeof t_camera);
  icon_at (ic + 8 * DB_CANCEL, W - 384, -340, W - 220, -284, T_BUTTON, t_cancel, v_cancel, (int) sizeof t_cancel);
  icon_at (ic + 8 * DB_SAVE, W - 200, -344, W - 24, -280, T_BUTTON, t_save, v_save, (int) sizeof t_save);
  return _swix (Wimp_CreateWindow, _IN (1) | _OUT (0), b, &win) ? -1 : 0;
}

static void redraw_icon (int i)
{
  int s[4];
  s[0] = win; s[1] = i; s[2] = 0; s[3] = 0;
  _swix (Wimp_SetIconState, _IN (1), s);
}

static int option_on (int i)
{
  int b[10];
  b[0] = win; b[1] = i;
  if (_swix (Wimp_GetIconState, _IN (1), b))
    return 0;
  return (b[6] & (1 << 21)) != 0;
}

void datebox_set_option (int i, int on)
{
  int s[4];
  s[0] = win; s[1] = i == 0 ? DB_ALL : DB_NOPLACE; s[2] = on ? 1 << 21 : 0; s[3] = 1 << 21;
  _swix (Wimp_SetIconState, _IN (1), s);
}

static void close_win (void)
{
  int b[1];
  b[0] = win;
  if (is_open)
    _swix (Wimp_CloseWindow, _IN (1), b);
  is_open = 0;
}

/* --- the texts: dates shown as 2024-07-12 14:03:00, places as degrees */

/* EXIF's date ("2024:07:12 14:03:00") as shown, and back. */
static void date_show (const char *exif, char *out, size_t n)
{
  if (strlen (exif) == 19)
    snprintf (out, n, "%.4s-%.2s-%.2s %.8s", exif, exif + 5, exif + 8, exif + 11);
  else
    snprintf (out, n, "%s", exif);
}

/* 0 and EXIF's form from what was typed: 2024-07-12 14:03(:00), with -, :
   / or . between the date's parts. */
int datebox_parse_date (const char *s, char out[20])
{
  int Y, M, D, h = 0, m = 0, sec = 0, n;
  char sep1, sep2;
  while (*s == ' ')
    s++;
  n = sscanf (s, "%4d%c%2d%c%2d %2d:%2d:%2d", &Y, &sep1, &M, &sep2, &D, &h, &m, &sec);
  if (n < 5 || n == 6)
    return -1;
  if (!strchr ("-:/.", sep1) || sep1 != sep2)
    return -1;
  snprintf (out, 20, "%04d:%02d:%02d %02d:%02d:%02d", Y, M, D, h, m, sec);
  return cat_taken_valid (out) ? 0 : -1;
}

/* A place as shown: 54.59750, -3.13060 */
static void place_show (int lat, int lon, char *out, size_t n)
{
  snprintf (out, n, "%.5f, %.5f", lat / 1e7, lon / 1e7);
}

/* One coordinate: a number, perhaps followed (or led) by N, S, E or W,
   which may turn it negative; *p moves past it. */
static int read_coord (const char **p, double *v, int *hemi)
{
  const char *s = *p;
  char *end;
  int sign = 1;
  *hemi = 0;
  while (*s == ' ')
    s++;
  if (strchr ("NSEWnsew", *s) && *s)
    {
      *hemi = toupper ((unsigned char) *s);
      s++;
    }
  *v = strtod (s, &end);
  if (end == s)
    return -1;
  s = end;
  while (*s == ' ' || (unsigned char) *s == 0xB0)   /* a degree sign */
    s++;
  if (!*hemi && *s && strchr ("NSEWnsew", *s))
    {
      *hemi = toupper ((unsigned char) *s);
      s++;
    }
  if (*hemi == 'S' || *hemi == 'W')
    sign = -1;
  if (*hemi)
    *v = fabs (*v) * sign;
  *p = s;
  return 0;
}

/* 0 and the place (ten-millionths of a degree) from what was typed:
   "54.5975, -3.1306", "54.5975 N 3.1306 W", "N54.5975 W3.1306". */
int datebox_parse_place (const char *s, int *lat, int *lon)
{
  double a, b;
  int ha, hb;
  if (read_coord (&s, &a, &ha))
    return -1;
  while (*s == ' ' || *s == ',' || *s == ';')
    s++;
  if (read_coord (&s, &b, &hb))
    return -1;
  while (*s == ' ')
    s++;
  if (*s)
    return -1;
  /* "3.13 W, 54.59 N": longitude first */
  if (ha == 'E' || ha == 'W' || hb == 'N' || hb == 'S')
    {
      double t = a;
      a = b;
      b = t;
    }
  if (a < -90 || a > 90 || b < -180 || b > 180)
    return -1;
  *lat = (int) lround (a * 1e7);
  *lon = (int) lround (b * 1e7);
  return 0;
}

/* --- opening */

void datebox_open_ids (const cat_id *v, int n, int x, int y)
{
  int s[9], i, same_place = 1, have_place = 0, changed = 0;
  long long first = -1;
  cat *c = lib_cat (app_library ());
  cat_id *copy;
  cat_geo g0;
  if (n <= 0 || !(copy = malloc (sizeof *copy * (size_t) n)))
    return;
  memcpy (copy, v, sizeof *copy * (size_t) n);
  free (ids);
  ids = copy;
  nids = n;
  orig_date[0] = '\0';
  orig_place[0] = '\0';
  memset (&g0, 0, sizeof g0);
  /* The first photo's date (the oldest); the place they share. */
  for (i = 0; i < n; i++)
    {
      cat_details d;
      cat_geo g;
      int has = cat_get_geo (c, ids[i], &g) == 1;
      if (cat_get_edited (c, ids[i], NULL))
        changed++;
      if (cat_get_details (c, ids[i], &d) == 0 && d.taken[0])
        {
          if (first < 0 || strcmp (d.taken, orig_date) < 0)
            {
              snprintf (orig_date, sizeof orig_date, "%s", d.taken);
              first = 1;
            }
        }
      if (i == 0)
        {
          g0 = g;
          have_place = has;
        }
      else if (has != have_place || (has && (g.lat != g0.lat || g.lon != g0.lon)))
        same_place = 0;
    }
  date_show (orig_date, date_text, sizeof date_text);
  if (same_place && have_place)
    place_show (g0.lat, g0.lon, place_text, sizeof place_text);
  else
    place_text[0] = '\0';
  snprintf (orig_date, sizeof orig_date, "%s", date_text);
  snprintf (orig_place, sizeof orig_place, "%s", place_text);
  if (n == 1)
    snprintf (note, sizeof note, "%s Place: latitude and longitude in degrees, as 54.5975, -3.1306 (or 54.5975 N, 3.1306 W).",
              changed ? "Changed here (Camera's puts back what the camera said)." : "Year-month-day hours:minutes:seconds.");
  else
    snprintf (note, sizeof note, "%d photos. The first one's date: changing it moves them all by the same amount.%s%s", n,
              same_place ? "" : " Their places differ.", changed ? " Some were changed here." : "");
  datebox_set_option (0, 0);
  datebox_set_option (1, 0);
  for (i = 0; i < DB_COUNT; i++)
    redraw_icon (i);
  s[0] = win;
  if (_swix (Wimp_GetWindowState, _IN (1), s))
    return;
  if (!is_open)
    {
      s[1] = x - 64; s[3] = s[1] + W;
      s[4] = y; s[2] = y - H;
      if (s[2] < 96)
        {
          s[2] = 96;
          s[4] = 96 + H;
        }
      s[5] = 0; s[6] = 0;
    }
  s[7] = -1;
  _swix (Wimp_OpenWindow, _IN (1), s);
  is_open = 1;
  _swix (Wimp_SetCaretPosition, _INR (0, 5), win, DB_DATE, 0, 0, -1, (int) strlen (date_text));
}

void datebox_open (int from_viewer, int x, int y)
{
  cat_id *v = NULL, one;
  int n;
  if (from_viewer)
    {
      if (!(one = viewer_item ()))
        return;
      datebox_open_ids (&one, 1, x, y);
      return;
    }
  n = browser_selection (&v);
  if (n > 0)
    datebox_open_ids (v, n, x, y);
  free (v);
}

void datebox_set_texts (const char *date, const char *place)
{
  snprintf (date_text, sizeof date_text, "%s", date);
  snprintf (place_text, sizeof place_text, "%s", place);
}

static void trim (char *s)
{
  size_t l;
  char *p = s;
  while (*p == ' ')
    p++;
  memmove (s, p, strlen (p) + 1);
  l = strlen (s);
  while (l && (unsigned char) s[l - 1] <= ' ')
    s[--l] = '\0';
}

static void changed_all (void)
{
  close_win ();
  mainwin_info_changed ();
  browser_after_change ();             /* the order by date taken, a search or smart album */
  geomap_library_changed ();
}

/* 0 when saved (or nothing to save); -1 and a report if what was typed
   can't be read. */
int datebox_save (void)
{
  cat *c = lib_cat (app_library ());
  char to[20], from[20];
  int moved = 0, placed = 0, all = option_on (DB_ALL), none = option_on (DB_NOPLACE);
  trim (date_text);
  trim (place_text);
  /* the date */
  if (strcmp (date_text, orig_date) || all)
    {
      if (datebox_parse_date (date_text, to))
        {
          app_report ("The date isn't one Lumen can read: write it year-month-day hours:minutes:seconds, as 2024-07-12 14:03:00.");
          return -1;
        }
      if (all || !orig_date[0])
        moved = cat_set_taken (c, ids, nids, to);
      else if (datebox_parse_date (orig_date, from) == 0)
        {
          /* by how much the first moved: the same for all */
          long long secs = cat_taken_difference (from, to);
          moved = cat_shift_taken (c, ids, nids, secs);
        }
      if (moved < 0)
        {
          app_report (cat_error (c));
          return -1;
        }
    }
  /* the place */
  if (none)
    placed = cat_set_place (c, ids, nids, NULL);
  else if (strcmp (place_text, orig_place) && place_text[0])
    {
      cat_geo g;
      memset (&g, 0, sizeof g);
      if (datebox_parse_place (place_text, &g.lat, &g.lon))
        {
          app_report ("The place isn't one Lumen can read: write the latitude and longitude in degrees, as 54.5975, -3.1306.");
          return -1;
        }
      g.geo = GEO_POS;
      placed = cat_set_place (c, ids, nids, &g);
    }
  if (placed < 0)
    {
      app_report (cat_error (c));
      return -1;
    }
  if (moved > 0 || placed > 0)
    activity_log (ACT_OTHER, "Date and place: %d %s changed, %d place%s", moved, moved == 1 ? "photo's date" : "photos' dates",
                  placed, placed == 1 ? "" : "s");
  changed_all ();
  return 0;
}

static void camera (void)
{
  cat *c = lib_cat (app_library ());
  int n = cat_revert_taken_place (c, ids, nids);
  if (n < 0)
    app_report (cat_error (c));
  else if (n > 0)
    activity_log (ACT_OTHER, "Date and place: %d photo%s back to the camera's", n, n == 1 ? "" : "s");
  changed_all ();
}

void datebox_camera (void)
{
  camera ();
}

void datebox_click (int *b)
{
  if (b[2] == Button_Menu)
    return;
  switch (b[4])
    {
    case DB_CAMERA: camera (); break;
    case DB_CANCEL: close_win (); break;
    case DB_SAVE: datebox_save (); break;
    }
}

int datebox_key (int key)
{
  if (key == KEY_RETURN)
    {
      datebox_save ();
      return 1;
    }
  if (key == KEY_ESCAPE)
    {
      close_win ();
      return 1;
    }
  return 0;
}

void datebox_closed (void)
{
  is_open = 0;
}

void datebox_forget (const cat_id *v, int n)
{
  int i, j;
  for (i = 0; i < n; i++)
    for (j = 0; j < nids; j++)
      if (v[i] == ids[j])
        {
          close_win ();
          free (ids);
          ids = NULL;
          nids = 0;
          return;
        }
}
