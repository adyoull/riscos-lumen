/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* dupfind.c: Find duplicates, a job in the background.

   Each photo's fingerprint (dupes.h) is worked out from its thumbnail the
   first time (a slice at a time on null events, and kept in the library),
   then the photos are put in groups of the same picture. They go into an
   album of their own, Possible duplicates (made again each time), which
   the Browser then shows: the copies side by side to compare, to reject
   or remove the ones not wanted. Photos without a thumbnail yet are left
   out until they have one, and FITS pictures always (a night's frames of
   one object, and their stack, look alike by nature). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dupes.h"
#include "thumbgen.h"
#include "ui.h"

#define ALBUM "Possible duplicates"

static cat_dupe *list;
static int nlist, at = -1, made;      /* at: the next to fingerprint; -1 not running */

int dupfind_busy (void) { return at >= 0; }

int dupfind_progress (void) { return at < 0 || nlist == 0 ? 100 : at * 100 / nlist; }

void dupfind_start (void)
{
  cat *c;
  if (at >= 0 || !app_library ())
    return;
  c = lib_cat (app_library ());
  free (list);
  list = NULL;
  if (cat_dupe_list (c, &list, &nlist))
    {
      app_report (cat_error (c));
      return;
    }
  at = 0;
  made = 0;
  activity_log (ACT_OTHER, "Finding duplicates among %d photo%s", nlist, nlist == 1 ? "" : "s");
}

/* All fingerprinted: the groups, into the album, shown. */
static void finish (void)
{
  cat *c = lib_cat (app_library ());
  dupes_photo *p = malloc (sizeof *p * (size_t) (nlist > 0 ? nlist : 1));
  int *group = malloc (sizeof *group * (size_t) (nlist > 0 ? nlist : 1));
  cat_id *ids = malloc (sizeof *ids * (size_t) (nlist > 0 ? nlist : 1));
  int i, g, groups, n = 0;
  at = -1;
  if (!p || !group || !ids)
    {
      app_report ("There isn't enough memory to look for duplicates.");
      goto out;
    }
  for (i = 0; i < nlist; i++)
    {
      p[i].version = list[i].version;
      p[i].hash = list[i].hash;
      p[i].mask = list[i].mask;
      p[i].have_hash = list[i].have_hash;
      snprintf (p[i].taken, sizeof p[i].taken, "%s", list[i].taken);
      p[i].folder = dupes_folder (list[i].path);
    }
  groups = dupes_group (p, nlist, group);
  /* Each group's photos together. */
  for (g = 0; g < groups; g++)
    for (i = 0; i < nlist; i++)
      if (group[i] == g)
        ids[n++] = p[i].version;
  if (groups <= 0)
    {
      activity_log (ACT_OTHER, "No duplicates found among %d photo%s", nlist, nlist == 1 ? "" : "s");
      app_report ("Lumen found no photo in the library twice.");
    }
  else
    {
      cat_id album = cat_album_named (c, ALBUM);
      cat_source s = { SRC_ALBUM, 0, 0, "" };
      if (album <= 0 || cat_album_set (c, album, ids, n))
        {
          app_report (cat_error (c));
          goto out;
        }
      activity_log (ACT_OTHER, "Duplicates: %d photos that look the same as another, in %d group%s, in the album "
                    ALBUM, n, groups, groups == 1 ? "" : "s");
      s.id = album;
      mainwin_library_changed ();
      browser_set_source (&s);
    }
out:
  free (p);
  free (group);
  free (ids);
  free (list);
  list = NULL;
  nlist = 0;
}

void dupfind_idle (unsigned deadline)
{
  cat *c;
  int began = 0;
  if (at < 0)
    return;
  c = lib_cat (app_library ());
  while (at < nlist && (int) (app_now () - deadline) < 0)
    {
      cat_dupe *d = &list[at++];
      char path[1100], err[200];
      rgb_image img;
      if (d->have_hash || !d->thumb_ready)
        continue;
      lib_thumb_path (app_library (), d->version, path, sizeof path);
      if (img_load_jpeg (path, &img, err, sizeof err))
        continue;
      {
        uint64_t m;
        d->hash = dupes_hash (img.rgb, img.w, img.h, &m);
        d->mask = m;
      }
      d->have_hash = 1;
      free (img.rgb);
      if (!began)
        began = !cat_begin (c);
      cat_set_dhash (c, d->version, d->hash, d->mask);
      made++;
    }
  if (began)
    cat_commit (c);
  if (at >= nlist)
    finish ();
}

/* The library closed, or another opened. */
void dupfind_stop (void)
{
  at = -1;
  free (list);
  list = NULL;
  nlist = 0;
}
