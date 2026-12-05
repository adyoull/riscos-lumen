/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* rawjob.c: see rawjob.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fsys.h"
#include "rawjob.h"
#include "mt.h"
#ifdef __riscos
#include "swis.h"
#endif

enum { J_QUEUED, J_RUNNING, J_ENDED, J_DONE, J_FAILED };

static int raw_noise;                  /* for raw jobs started from now on (rawjob_set_raw_noise) */
static int raw_quality;                /* and their demosaicing (rawjob_set_raw_quality) */

struct rawjob
{
  int state, tag, kind, noise;
  int want;                            /* the size asked for (develop jobs) */
  int quality;                         /* raw demosaicing: 0 best (AHD), 1 faster (PPG) */
  int mem_area;                        /* the picture handed over in this dynamic area (-1: a file) */
  size_t mem_len;
  int cached;                          /* its files are in the cache: not deleted with it */
  int keep;                            /* a cfa job's FITS file: the caller's, not removed when done */
  char src[1024], image[1100], details[300], err[300];
  img_info info;
  rawjob *next;                        /* in the queue */
};

/* The plug-ins, one for each kind of file (RAWJOB_RAW, then format
   plug-ins); their jobs share one queue, one at a time (each can need a
   lot of memory). */
static char helper[RAWJOB_KINDS][1024], scratch[1024];
static int have_helper[RAWJOB_KINDS];
static rawjob_runner runner;
static rawjob *queue, *running;
static int next_tag = 1;

static unsigned stamp[RAWJOB_KINDS];

/* The cache (rawjob_cache_setup): plug-ins' full-size pictures and their
   details, C<key>p and C<key>i in cache_dir, so a photo isn't developed
   again; cache_limit bytes at most (0: no cache), the least recently used
   going first. */
static char cache_dir[1024];
static long long cache_limit;
#define CACHE_MIN_SIDE 1600            /* bigger than the Viewer's proxy (which previews keep) */
static plugin_info formats[RAWJOB_KINDS];
static int switched_off[RAWJOB_KINDS];   /* [0] unused; dir[0] == 0: free */

/* Which plug-in made a preview: its program's path, size and date (a new
   version of the plug-in makes them again). */
unsigned rawjob_stamp_kind (int kind) { return kind >= 0 && kind < RAWJOB_KINDS ? stamp[kind] : 0; }
unsigned rawjob_stamp (void) { return stamp[RAWJOB_RAW]; }

int rawjob_set_format (const plugin_info *p)
{
  int k, free_k = -1;
  for (k = 1; k < RAWJOB_KINDS; k++)
    {
      if (formats[k].dir[0] && !strcmp (formats[k].dir, p->dir))
        break;
      if (!formats[k].dir[0] && free_k < 0)
        free_k = k;
    }
  if (k == RAWJOB_KINDS)
    k = free_k;
  if (k > 0)
    formats[k] = *p;
  return k;
}

void rawjob_clear_format (int kind)
{
  if (kind > 0 && kind < RAWJOB_KINDS)
    {
      memset (&formats[kind], 0, sizeof formats[kind]);
      have_helper[kind] = 0;
      helper[kind][0] = '\0';
      stamp[kind] = 0;
    }
}

const plugin_info *rawjob_format (int kind)
{
  return kind > 0 && kind < RAWJOB_KINDS && formats[kind].dir[0] ? &formats[kind] : NULL;
}

int rawjob_claims_name (const char *path)
{
  int k;
  for (k = 1; k < RAWJOB_KINDS; k++)
    if (formats[k].dir[0] && plugins_claims_name (&formats[k], path))
      return 1;
  return 0;
}

int rawjob_claims_type (int filetype)
{
  int k, f;
  if (filetype < 0 || filetype >= 0xFFD)
    return 0;
  for (k = 1; k < RAWJOB_KINDS; k++)
    for (f = 0; formats[k].dir[0] && f < formats[k].nformats; f++)
      {
        const char *w = formats[k].formats[f].mime;
        while (*w)
          {
            char mime[64];
            size_t l = 0;
            while (*w == ' ')
              w++;
            while (w[l] && w[l] != ' ')
              l++;
            if (l && l < sizeof mime)
              {
                memcpy (mime, w, l);
                mime[l] = '\0';
                if (fsys_type_of_mime (mime) == filetype)
                  return k;
              }
            w += l;
          }
      }
  return 0;
}

int rawjob_claims_mime (const char *mime)
{
  int k;
  for (k = 1; k < RAWJOB_KINDS; k++)
    if (formats[k].dir[0] && plugins_claims_mime (&formats[k], mime))
      return k;
  return 0;
}

int rawjob_kind_for (int format, const char *path, const unsigned char *head, size_t len)
{
  unsigned char buf[4200];
  int k;
  if (format == IMG_RAW)
    return RAWJOB_RAW;
  for (k = 1; k < RAWJOB_KINDS; k++)
    if (formats[k].dir[0] && plugins_claims_name (&formats[k], path))
      return k;
  if (!head && path)
    {
      FILE *f = fopen (path, "rb");
      if (f)
        {
          len = fread (buf, 1, sizeof buf, f);
          fclose (f);
          head = buf;
        }
    }
  for (k = 1; k < RAWJOB_KINDS; k++)
    if (formats[k].dir[0] && plugins_claims (&formats[k], NULL, head, len))
      return k;
  return -1;
}

#ifdef __riscos
static void areas_tidy (void);
#endif

void rawjob_setup (const char *h, const char *s, rawjob_runner run)
{
  rawjob_setup_kind (RAWJOB_RAW, h, s, run);
}

void rawjob_setup_kind (int kind, const char *h, const char *s, rawjob_runner run)
{
  int clean = !rawjob_busy ();
#ifdef __riscos
  static int tidied;
  if (!tidied)
    {
      tidied = 1;
      areas_tidy ();                   /* pictures left in memory last time */
    }
#endif
  have_helper[kind] = h && *h;
  stamp[kind] = 0;
  if (have_helper[kind])
    {
      fsys_entry e;
      const char *c;
      unsigned x = 2166136261u;
      for (c = h; *c; c++)
        x = (x ^ (unsigned char) *c) * 16777619u;
      if (fsys_stat (h, &e) == 0)
        {
          x = (x ^ (unsigned) e.size) * 16777619u;
          x = (x ^ (unsigned) e.mtime) * 16777619u;
          x = (x ^ (unsigned) (e.mtime >> 32)) * 16777619u;
        }
      stamp[kind] = x ? x : 1;
    }
  snprintf (helper[kind], sizeof helper[kind], "%s", h ? h : "");
  if (s && *s)
    snprintf (scratch, sizeof scratch, "%s", s);
  if (run)
    runner = run;
  if (have_helper[kind] && clean)
    {
      /* A fresh start: files left by jobs Lumen stopped waiting for (not
         while a job of the other plug-in is using the directory). */
      fsys_dir *d;
      fsys_entry e;
      fsys_mkdirs (scratch);
      if ((d = fsys_opendir (scratch)))
        {
          while (fsys_readdir (d, &e) == 1)
            if (!e.is_dir && e.name[0] == 'R')
              {
                char path[1100];
                fsys_join (path, sizeof path, scratch, e.name);
                remove (path);
              }
          fsys_closedir (d);
        }
    }
}

void rawjob_set_scratch (const char *s)
{
  if (s && *s && strcmp (s, scratch))
    {
      snprintf (scratch, sizeof scratch, "%s", s);
      fsys_mkdirs (scratch);
    }
}

int rawjob_available (void) { return have_helper[RAWJOB_RAW]; }
int rawjob_available_kind (int kind) { return kind >= 0 && kind < RAWJOB_KINDS && have_helper[kind]; }
int rawjob_switched_off_kind (int kind) { return kind >= 0 && kind < RAWJOB_KINDS && switched_off[kind]; }

void rawjob_set_switched_off (int off) { switched_off[RAWJOB_RAW] = off; }
int rawjob_switched_off (void) { return switched_off[RAWJOB_RAW]; }
void rawjob_set_switched_off_kind (int kind, int off)
{
  if (kind >= 0 && kind < RAWJOB_KINDS)
    switched_off[kind] = off;
}

/* The name of the format a file is in ("AVIF photo"): which of the
   plug-in's formats claims it (the first if the file can't be looked at). */
const char *rawjob_format_name (int kind, const char *path, const unsigned char *head, size_t len)
{
  const plugin_info *p = rawjob_format (kind);
  unsigned char buf[4200];
  int f;
  if (!p)
    return "";
  if (!head && path)
    {
      FILE *fp = fopen (path, "rb");
      if (fp)
        {
          len = fread (buf, 1, sizeof buf, fp);
          fclose (fp);
          head = buf;
        }
    }
  f = plugins_claims (p, path, head, head ? len : 0);
  return p->formats[f > 0 ? f - 1 : 0].name;
}

const char *rawjob_missing_message_kind (int kind)
{
  return rawjob_missing_message_for (kind, NULL);
}

const char *rawjob_missing_message_for (int kind, const char *path)
{
  static char m[400];
  const plugin_info *p = rawjob_format (kind);
  const char *fmt = p ? rawjob_format_name (kind, path, NULL, 0) : "";
  const char *an = strchr ("AEIOUaeiou", fmt[0]) && fmt[0] ? "an" : "a";
  if (kind == RAWJOB_RAW)
    {
      if (switched_off[kind])
        return "This is a camera raw file, and the LibRaw plug-in that reads them is switched off. "
               "Tick it in Plug-ins on Lumen's icon bar menu.";
      return "This is a camera raw file. Lumen reads raw files with its LibRaw plug-in: "
             "install LumenRaw (from PackMan, or the LumenRaw zip from Lumen's release page), then open Lumen again.";
    }
  if (!p)
    return "Lumen has no plug-in for this photo's format now (was it removed?). "
           "Install it again, then open Lumen again.";
  if (switched_off[kind])
    snprintf (m, sizeof m, "This is %s %s, and the %s plug-in that reads them is switched off. "
              "Tick it in Plug-ins on Lumen's icon bar menu.", an, fmt, p->title);
  else if (p->api > PLUGIN_API)
    snprintf (m, sizeof m, "This is %s %s. The %s plug-in that reads them needs a newer Lumen.", an, fmt, p->title);
  else
    snprintf (m, sizeof m, "This is %s %s. The %s plug-in that reads them is missing its program: "
              "install %s again.", an, fmt, p->title, p->package[0] ? p->package : p->name);
  return m;
}

const char *rawjob_missing_message (void) { return rawjob_missing_message_kind (RAWJOB_RAW); }

static const char *plugin_name (int kind)
{
  const plugin_info *p = rawjob_format (kind);
  return p ? p->title : "LibRaw";
}

int rawjob_busy (void) { return queue || running; }

void rawjob_set_raw_noise (int level) { raw_noise = level < 0 ? 0 : level > 2 ? 2 : level; }
void rawjob_set_raw_quality (int fast) { raw_quality = fast ? 1 : 0; }

/* --- pictures handed over in memory (plugins/handover.h): a dynamic area */

#ifdef __riscos
#define HANDOVER_AREA_NAME "Lumen picture"
static void area_remove (int area)
{
  _swix (OS_DynamicArea, _INR (0, 1), 1, area);
}

/* Areas a plug-in left behind (Lumen stopped before it read them). */
static void areas_tidy (void)
{
  int area = -1, next;
  for (;;)
    {
      const char *name = NULL;
      if (_swix (OS_DynamicArea, _INR (0, 1) | _OUT (1), 3, area, &next) || next < 0)
        return;
      if (!_swix (OS_DynamicArea, _INR (0, 1) | _OUT (8), 2, next, &name) && name
          && !strcmp (name, HANDOVER_AREA_NAME))
        area_remove (next);            /* (enumerating goes on from where it was) */
      area = next;
    }
}
#endif

const unsigned char *rawjob_memory (rawjob *j, size_t *len)
{
#ifdef __riscos
  int base = 0, size = 0;
  if (j->state != J_DONE || j->mem_area < 0)
    return NULL;
  if (_swix (OS_ReadDynamicArea, _IN (0) | _OUTR (0, 1), j->mem_area, &base, &size) || (size_t) size < j->mem_len)
    return NULL;
  *len = j->mem_len;
  return (const unsigned char *) base;
#else
  (void) j;
  *len = 0;
  return NULL;
#endif
}

const char *rawjob_busy_title (void)
{
  const rawjob *j = running ? running : queue;
  const plugin_info *p;
  if (!j || j->kind == RAWJOB_RAW)
    return "LumenRaw";
  p = rawjob_format (j->kind);
  return p && p->title[0] ? p->title : "a plug-in";
}

static void unlink_job (rawjob *j)
{
  rawjob **p;
  for (p = &queue; *p; p = &(*p)->next)
    if (*p == j)
      {
        *p = j->next;
        break;
      }
  if (running == j)
    running = NULL;
}

static void fail (rawjob *j, const char *msg)
{
  snprintf (j->err, sizeof j->err, "%s", msg);
  j->state = J_FAILED;
  unlink_job (j);
}

/* Starts the first job waiting, if none is running. */
static void run_next (void)
{
  rawjob *j = queue;
  char cmd[2400];
  if (running || !j)
    return;
  queue = j->next;
  j->next = NULL;
  running = j;
  j->state = J_RUNNING;
  remove (j->image);
  remove (j->details);
  if (j->info.format == 2)
    /* the sensor's data as a FITS file, for stacking (LumenRaw 1.5) */
    snprintf (cmd, sizeof cmd, "%s cfa %s %s %s", helper[j->kind], j->src, j->image, j->details);
  else if (j->info.format == 1)
    /* develop: NOISE (the raw plug-in's noise reduction), QUALITY (its
       demosaicing) and MEMORY (the picture may come in memory: when
       there's no scratch cache to keep it in), and DEPTH (16: a PPM of
       16 bits a sample is welcome; LumenRaw 1.6), as the API's 6th to 9th
       arguments; plug-ins that know fewer ignore the rest */
    snprintf (cmd, sizeof cmd, "%s decode %s %s %s %d %d %d %d 16", helper[j->kind], j->src, j->image, j->details,
              j->info.width, j->noise, j->quality, !cache_limit);
  else if (j->info.format == 1)        /* develop */
    snprintf (cmd, sizeof cmd, "%s decode %s %s %s %d", helper[j->kind], j->src, j->image, j->details, j->info.width);
  else
    snprintf (cmd, sizeof cmd, "%s thumb %s %s %s", helper[j->kind], j->src, j->image, j->details);
  if (!runner || runner (cmd, j->tag))
    {
      char m[100];
      snprintf (m, sizeof m, "Lumen couldn't start its %s plug-in.", plugin_name (j->kind));
      fail (j, m);
    }
}

/* --- the cache */

void rawjob_cache_setup (const char *dir, int mb)
{
  snprintf (cache_dir, sizeof cache_dir, "%s", dir && mb > 0 ? dir : "");
  cache_limit = cache_dir[0] ? (long long) mb * 1024 * 1024 : 0;
  if (cache_dir[0])
    fsys_mkdirs (cache_dir);
}

int rawjob_cache_on (void) { return cache_limit > 0; }

/* A develop job's key: the file (its path, size and date), the plug-in
   (its stamp), and the raw noise reduction asked for. */
static unsigned cache_key (const rawjob *j)
{
  fsys_entry e;
  const char *c;
  unsigned x = 2166136261u;
  for (c = j->src; *c; c++)
    x = (x ^ (unsigned char) *c) * 16777619u;
  if (fsys_stat (j->src, &e) == 0)
    {
      x = (x ^ (unsigned) e.size) * 16777619u;
      x = (x ^ (unsigned) e.mtime) * 16777619u;
      x = (x ^ (unsigned) (e.mtime >> 32)) * 16777619u;
    }
  x = (x ^ stamp[j->kind]) * 16777619u;
  x = (x ^ (unsigned) j->kind) * 16777619u;
  x = (x ^ (unsigned) j->noise) * 16777619u;
  x = (x ^ (unsigned) j->quality * 7919u) * 16777619u;
  return x;
}

static void cache_paths (unsigned key, char *image, size_t ni, char *details, size_t nd)
{
  char leaf[16];
  snprintf (leaf, sizeof leaf, "C%08xp", key);
  fsys_join (image, ni, cache_dir, leaf);
  snprintf (leaf, sizeof leaf, "C%08xi", key);
  fsys_join (details, nd, cache_dir, leaf);
}

/* A cache file: C, eight hex digits, then p or i (a plug-in's picture
   and its details) or f (a copy of a FITS file). */
static int cache_file (const char *leaf)
{
  size_t l = strlen (leaf);
  return l == 10 && leaf[0] == 'C' && (leaf[9] == 'p' || leaf[9] == 'i' || leaf[9] == 'f');
}

/* A FITS copy being made: N and eight hex digits (left by a crash or a
   power cut if it's there when nothing is being read). */
static int cache_temp (const char *leaf)
{
  return strlen (leaf) == 9 && leaf[0] == 'N';
}

long long rawjob_cache_used (int *photos)
{
  fsys_dir *d;
  fsys_entry e;
  long long used = 0;
  int n = 0;
  if (photos)
    *photos = 0;
  if (!cache_dir[0] || !(d = fsys_opendir (cache_dir)))
    return 0;
  while (fsys_readdir (d, &e) == 1)
    if (!e.is_dir && cache_file (e.name))
      {
        used += e.size;
        n += e.name[9] == 'p' || e.name[9] == 'f';
      }
  fsys_closedir (d);
  if (photos)
    *photos = n;
  return used;
}

/* Down to the limit, the least recently used first, never keep's. */
static void cache_trim_ (unsigned keep);

static void cache_trim (unsigned keep)
{
  mt_lock ();                          /* (MT: see rawjob_cache_fits_end) */
  cache_trim_ (keep);
  mt_unlock ();
}

static void cache_trim_ (unsigned keep)
{
  for (;;)
    {
      fsys_dir *d;
      fsys_entry e;
      long long used = 0, oldest = 0;
      char victim[16] = "";
      if (!cache_dir[0] || !(d = fsys_opendir (cache_dir)))
        return;
      while (fsys_readdir (d, &e) == 1)
        if (!e.is_dir && cache_file (e.name))
          {
            used += e.size;
            if ((e.name[9] == 'p' || e.name[9] == 'f') && strtoul (e.name + 1, NULL, 16) != keep
                && (!victim[0] || e.mtime < oldest))
              {
                oldest = e.mtime;
                snprintf (victim, sizeof victim, "%s", e.name);
              }
          }
      fsys_closedir (d);
      if (used <= cache_limit || !victim[0])
        return;
      {
        char a[1100], b[1100];
        cache_paths ((unsigned) strtoul (victim + 1, NULL, 16), a, sizeof a, b, sizeof b);
        if (victim[9] == 'f')
          fsys_join (a, sizeof a, cache_dir, victim);
        if (remove (a) != 0)
          return;                      /* can't: don't go round for ever */
        if (victim[9] != 'f')
          remove (b);
      }
    }
}

void rawjob_cache_discard (void)
{
  fsys_dir *d;
  fsys_entry e;
  if (!cache_dir[0] || !(d = fsys_opendir (cache_dir)))
    return;
  while (fsys_readdir (d, &e) == 1)
    if (!e.is_dir && (cache_file (e.name) || cache_temp (e.name)))
      {
        char path[1100];
        fsys_join (path, sizeof path, cache_dir, e.name);
        remove (path);
      }
  fsys_closedir (d);
}

/* --- FITS pictures: a copy of the file itself, kept on the scratch disc
   (Lumen reads FITS itself, but from a network drive reading one was
   most of a minute). Keyed by the file's path, size and date. */
static unsigned fits_key (const char *src, long long *size)
{
  fsys_entry e;
  const char *c;
  unsigned x = 2166136261u ^ 0x46495453u;   /* "FITS" */
  *size = -1;
  for (c = src; *c; c++)
    x = (x ^ (unsigned char) *c) * 16777619u;
  if (fsys_stat (src, &e) == 0)
    {
      *size = e.size;
      x = (x ^ (unsigned) e.size) * 16777619u;
      x = (x ^ (unsigned) e.mtime) * 16777619u;
      x = (x ^ (unsigned) (e.mtime >> 32)) * 16777619u;
    }
  return x;
}

static void fits_path (unsigned key, char *out, size_t n)
{
  char leaf[16];
  snprintf (leaf, sizeof leaf, "C%08xf", key);
  fsys_join (out, n, cache_dir, leaf);
}

int rawjob_cache_fits_find (const char *src, char *out, size_t n)
{
  fsys_entry e;
  long long size;
  unsigned key;
  if (!cache_limit)
    return 0;
  key = fits_key (src, &size);
  fits_path (key, out, n);
  if (size <= 0 || fsys_stat (out, &e) != 0 || e.size != size)
    return 0;
  fsys_touch (out);                    /* used: last to go */
  return 1;
}

FILE *rawjob_cache_fits_begin (const char *src, char *tmp, size_t n)
{
  static unsigned made;
  long long size;
  unsigned key;
  char leaf[16];
  FILE *f;
  if (!cache_limit)
    return NULL;
  key = fits_key (src, &size);
  if (size <= 0 || size > cache_limit / 2)
    return NULL;                       /* too big for it */
  snprintf (leaf, sizeof leaf, "N%08x", key ^ (++made * 2654435761u));
  fsys_join (tmp, n, cache_dir, leaf);
  remove (tmp);
  f = fopen (tmp, "wb");
  if (f)
    setvbuf (f, NULL, _IONBF, 0);      /* written a block of rows at a time */
  return f;
}

void rawjob_cache_fits_end (const char *src, const char *tmp, int whole)
{
  char path[1100];
  long long size;
  unsigned key = fits_key (src, &size);
  fsys_entry e;
  fits_path (key, path, sizeof path);
  mt_lock ();                          /* (an export's reading may end on a worker thread, MT) */
  if (whole && fsys_stat (tmp, &e) == 0 && e.size == size)
    {
      remove (path);
      if (rename (tmp, path) == 0)
        {
          cache_trim (key);
          mt_unlock ();
          return;
        }
    }
  remove (tmp);
  mt_unlock ();
}

static int read_details (rawjob *j);

/* A develop job whose picture is in the cache: done at once. */
static int cache_find (rawjob *j)
{
  fsys_entry e;
  char image[300], details[300];
  if (!cache_limit || j->info.format != 1 || j->want <= CACHE_MIN_SIDE)
    return 0;
  cache_paths (cache_key (j), image, sizeof image, details, sizeof details);
  if ((fsys_stat (image, &e) != 0 || e.size <= 0 || fsys_stat (details, &e) != 0) && j->quality)
    {
      /* the faster demosaicing asked for: the best one kept will do (better) */
      j->quality = 0;
      cache_paths (cache_key (j), image, sizeof image, details, sizeof details);
      j->quality = 1;
    }
  if (fsys_stat (image, &e) != 0 || e.size <= 0 || fsys_stat (details, &e) != 0)
    return 0;
  {
    char was_image[300], was_details[300];
    snprintf (was_image, sizeof was_image, "%s", j->image);
    snprintf (was_details, sizeof was_details, "%s", j->details);
    snprintf (j->image, sizeof j->image, "%s", image);
    snprintf (j->details, sizeof j->details, "%s", details);
    if (read_details (j) != 1)
      {
        snprintf (j->image, sizeof j->image, "%s", was_image);
        snprintf (j->details, sizeof j->details, "%s", was_details);
        j->err[0] = '\0';
        return 0;
      }
  }
  fsys_touch (image);                  /* used: last to go */
  fsys_touch (details);
  j->cached = 1;
  j->state = J_DONE;
  return 1;
}

/* A develop job just done: its picture kept, if it's the photo's full
   size (smaller than asked for: the plug-in didn't halve it), by renaming
   its files into the cache (the jobs' files are in the same directory). */
static void cache_keep (rawjob *j)
{
  char image[300], details[300];
  unsigned key;
  int longer = j->info.width > j->info.height ? j->info.width : j->info.height;
  if (!cache_limit || j->cached || j->mem_area >= 0 || j->want <= CACHE_MIN_SIDE || longer <= 0 || longer >= j->want)
    return;
  key = cache_key (j);
  cache_paths (key, image, sizeof image, details, sizeof details);
  remove (image);
  remove (details);
  if (rename (j->details, details) != 0)
    return;
  if (rename (j->image, image) != 0)
    {
      rename (details, j->details);
      return;
    }
  snprintf (j->image, sizeof j->image, "%s", image);
  snprintf (j->details, sizeof j->details, "%s", details);
  j->cached = 1;
  cache_trim (key);
}

rawjob *rawjob_start (const char *src, int develop, int max_side, char *err, size_t n)
{
  return rawjob_start_kind (RAWJOB_RAW, src, develop, max_side, err, n);
}

rawjob *rawjob_start_kind (int kind, const char *src, int develop, int max_side, char *err, size_t n)
{
  rawjob *j, **p;
  if (!rawjob_available_kind (kind))
    {
      snprintf (err, n, "%s", rawjob_missing_message_for (kind, src));
      return NULL;
    }
  j = calloc (1, sizeof *j);
  if (!j)
    {
      snprintf (err, n, "Not enough memory");
      return NULL;
    }
  j->tag = next_tag++;
  j->kind = kind;
  j->noise = kind == RAWJOB_RAW && develop ? raw_noise : 0;
  j->quality = kind == RAWJOB_RAW && develop ? raw_quality : 0;
  j->mem_area = -1;
  snprintf (j->src, sizeof j->src, "%s", src);
  {
    char leaf[24];
    snprintf (leaf, sizeof leaf, "R%dp", j->tag);
    fsys_join (j->image, sizeof j->image, scratch, leaf);
    snprintf (leaf, sizeof leaf, "R%di", j->tag);
    fsys_join (j->details, sizeof j->details, scratch, leaf);
  }
  /* Kept until it runs: what to do. */
  j->info.format = develop;
  j->info.width = max_side;
  j->want = develop ? max_side : 0;
  if (cache_find (j))
    return j;                          /* developed before, and kept */
  j->info.format = develop;            /* (read_details may have started on it) */
  j->info.width = max_side;
  j->state = J_QUEUED;
  for (p = &queue; *p; p = &(*p)->next)
    ;
  *p = j;
  run_next ();
  return j;
}

rawjob *rawjob_start_cfa (const char *src, const char *fits, char *err, size_t n)
{
  rawjob *j, **p;
  if (!rawjob_available_kind (RAWJOB_RAW))
    {
      snprintf (err, n, "%s", rawjob_missing_message_for (RAWJOB_RAW, src));
      return NULL;
    }
  j = calloc (1, sizeof *j);
  if (!j)
    {
      snprintf (err, n, "Not enough memory");
      return NULL;
    }
  j->tag = next_tag++;
  j->kind = RAWJOB_RAW;
  j->mem_area = -1;
  j->keep = 1;
  snprintf (j->src, sizeof j->src, "%s", src);
  snprintf (j->image, sizeof j->image, "%s", fits);
  {
    char leaf[24];
    snprintf (leaf, sizeof leaf, "R%di", j->tag);
    fsys_join (j->details, sizeof j->details, scratch, leaf);
  }
  j->info.format = 2;
  j->state = J_QUEUED;
  for (p = &queue; *p; p = &(*p)->next)
    ;
  *p = j;
  run_next ();
  return j;
}

/* Reads the details file: 1 if complete with no error, -1 if it reports
   one (in j->err), 0 if not there. */
static int read_details (rawjob *j)
{
  FILE *f = fopen (j->details, "r");
  char line[300];
  img_info *in = &j->info;
  if (!f)
    return 0;
  memset (in, 0, sizeof *in);
  in->format = j->kind == RAWJOB_RAW ? IMG_RAW : IMG_PLUGIN;
  in->orientation = 1;
  while (fgets (line, sizeof line, f))
    {
      char *v = strchr (line, '='), *e;
      if (!v)
        continue;
      *v++ = '\0';
      if ((e = strchr (v, '\n')))
        *e = '\0';
      if (!strcmp (line, "error"))
        {
          if (j->kind == RAWJOB_RAW)
            snprintf (j->err, sizeof j->err, "The LibRaw plug-in couldn't read this raw file (%s).", v);
          else
            snprintf (j->err, sizeof j->err, "The %s plug-in couldn't read this photo (%s).", plugin_name (j->kind), v);
          fclose (f);
          return -1;
        }
      else if (!strcmp (line, "width")) in->width = atoi (v);
      else if (!strcmp (line, "height")) in->height = atoi (v);
      else if (!strcmp (line, "orientation")) in->orientation = atoi (v);
      else if (!strcmp (line, "make")) snprintf (in->make, sizeof in->make, "%s", v);
      else if (!strcmp (line, "model")) snprintf (in->model, sizeof in->model, "%s", v);
      else if (!strcmp (line, "iso")) in->iso = atoi (v);
      else if (!strcmp (line, "exposure")) in->exposure = atof (v);
      else if (!strcmp (line, "fnumber")) in->fnumber = atof (v);
      else if (!strcmp (line, "focal")) in->focal = atof (v);
      else if (!strcmp (line, "lens")) snprintf (in->lens, sizeof in->lens, "%s", v);
      else if (!strcmp (line, "lensspec")) sscanf (v, "%lf %lf %lf", &in->lens_fmin, &in->lens_fmax, &in->lens_amin);
      else if (!strcmp (line, "focal35")) in->focal35 = atof (v);
      else if (!strcmp (line, "taken")) snprintf (in->taken, sizeof in->taken, "%s", v);
      else if (!strcmp (line, "encoding")) snprintf (in->encoding, sizeof in->encoding, "%s", v);
      else if (!strcmp (line, "memory"))
        {
          int a = -1;
          unsigned long l = 0;
          if (sscanf (v, "%d %lu", &a, &l) == 2 && a >= 0 && l > 0)
            {
              j->mem_area = a;
              j->mem_len = (size_t) l;
            }
        }
      else if (!strcmp (line, "exif"))
        {
          long a = 0, b = 0;
          if (sscanf (v, "%ld %ld", &a, &b) == 2 && a >= 0 && b > 8)
            {
              in->exif_offset = a;
              in->exif_length = b;
            }
        }
    }
  fclose (f);
  if (in->orientation < 1 || in->orientation > 8)
    in->orientation = 1;
  return 1;
}

int rawjob_poll (rawjob *j)
{
  fsys_entry e;
  if (j->state == J_DONE)
    return 1;
  if (j->state == J_FAILED)
    return -1;
  run_next ();
  if (j->state == J_QUEUED)
    return 0;
  /* Running, or ended: the picture is there once it's complete (renamed
     into place after the details). */
  if (fsys_stat (j->image, &e) == 0 || (read_details (j) == 1 && j->mem_area >= 0))
    {
      if (read_details (j) == 1)
        {
          j->state = J_DONE;
          cache_keep (j);
          unlink_job (j);
          run_next ();
          return 1;
        }
    }
  if (read_details (j) == -1)
    {
      j->state = J_FAILED;             /* read_details put the message in j->err */
      unlink_job (j);
      run_next ();
      return -1;
    }
  if (j->state == J_ENDED)
    {
      char m[160];
      snprintf (m, sizeof m, "The %s plug-in stopped without finishing (perhaps out of memory).", plugin_name (j->kind));
      fail (j, m);
      run_next ();
      return -1;
    }
  return 0;
}

/* Its task has ended: the next job can start at once, without waiting
   for this one's owner to look at its result (the Viewer opening a photo
   holds thumbnails back, and so the polling of a thumbnail's job: its
   plug-in would otherwise never get the next job, the Viewer's own,
   found when a double-clicked photo opened as its thumbnail was made). */
void rawjob_ended (int tag)
{
  if (running && running->tag == tag)
    {
      running->state = J_ENDED;
      running = NULL;
      run_next ();
    }
}

const char *rawjob_error (const rawjob *j) { return j->err; }
const char *rawjob_image (const rawjob *j) { return j->image; }
void rawjob_details (const rawjob *j, img_info *info) { *info = j->info; }

void rawjob_hurry (rawjob *j)
{
  rawjob **p;
  if (!j || j->state != J_QUEUED || queue == j)
    return;
  for (p = &queue; *p; p = &(*p)->next)
    if (*p == j)
      {
        *p = j->next;
        j->next = queue;
        queue = j;
        break;
      }
}

void rawjob_free (rawjob *j)
{
  if (!j)
    return;
  if (j->state == J_RUNNING)
    running = NULL;                    /* forgotten: it finishes on its own, and rawjob_setup clears its files up next time */
  unlink_job (j);
  if (!j->cached)
    {
      if (!(j->keep && j->state == J_DONE))
        remove (j->image);
      remove (j->details);
    }
#ifdef __riscos
  if (j->mem_area >= 0)
    area_remove (j->mem_area);
#endif
  free (j);
  run_next ();
}
