/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* library.c: see library.h. */
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "exif.h"
#include "fsys.h"
#include "library.h"
#include "layer.h"
#include "libxfer.h"
#include "xmp.h"
#include "thumbgen.h"
#include "develop.h"
#include "rawjob.h"
#include "tiffmeta.h"
#include "sprite.h"
#include "fits.h"
#include "mt.h"
#include "export.h"

#define HEAD_BYTES (128 * 1024)       /* enough for EXIF in nearly every camera's files */
#define PROBE_BYTES 4200              /* enough to tell what a file is (plug-ins' signatures are in the first 4 KB) */
#define HASH_BYTES (64 * 1024)
#define ROWS_PER_STEP 16
#define LIB_WANT_MAX 256

typedef struct root_req
{
  struct root_req *next;
  char path[1024];
  cat_id project;                      /* a watched project's folder; 0: a project named after it */
} root_req;

struct library
{
  char root[1024];
  cat *db;
  /* import */
  root_req *roots, *roots_tail;
  char **stack;                       /* directories still to read */
  int nstack, capstack;
  fsys_dir *dir;
  char dirpath[1024];
  cat_id project;
  long long batch;
  int found, added, skipped, importing, relinked;
  char skip[160];                      /* folders not looked in, by name (lib_set_skip_dirs) */
  int watch_new, albums_new;           /* folders imported from now on are watched / get folder albums */
  /* checking that originals are still there */
  int verifying;
  cat_id verify_after;
  unsigned char *head;
  /* thumbnails */
  struct thumb_slot *slot[MT_MAX];     /* with worker threads (mt.h): several at once */
  thumbgen *tg;
  cat_id tg_version;
  char tg_recipe[RECIPE_TEXT_MAX];               /* applied when the thumbnail is finished */
  char tg_dst[1100];
  int thumbs_pending;                 /* cached count; -1 to recount */
  /* Thumbnails on screen first: the ones asked for (the photos on screen),
     newest request first, then the rest. The front end decides when (and
     how much) to call lib_work. */
  int lazy;
  int tg_wanted;
  int watched_only;
  char what[200];
  int checked, gone_now, back_now;                      /* the one being made was asked for */
  cat_id want[LIB_WANT_MAX];
  int nwant;
  unsigned char shard_made[256];
  /* previews */
  int pv_mode, pv_hold, pv_done;
  cat_id pv_below;                     /* looked through down to (not including) this original */
  thumbgen *pv_tg;
  cat_id pv_original;
  char pv_leaf[64];                    /* its file's leaf name, for the status bar */
  unsigned char pv_shard_made[256];
  /* reading photos already in the library for where they were taken */
  int geo_more, geo_found;
  char err[256];
};

/* A thumbnail on its way with worker threads (mt.h): its thumbgen is
   stepped to the end on a worker (or here, for a plug-in's), then the
   slot is finished on the main thread (the catalogue is the main
   thread's). Heap-allocated: if the library closes first, the worker
   frees it (slot_drop). */
typedef struct thumb_slot
{
  thumbgen *tg;
  mt_job *job;                         /* NULL: stepped on the main thread */
  cat_id v;
  int wanted, r;                       /* r: 0 working, 1 made, -1 failed */
  char recipe[RECIPE_TEXT_MAX];
  char dst[1100];
  char err[256];
  unsigned char *jpg;                  /* made in memory by the worker, written here */
  unsigned long jlen;
} thumb_slot;

static void slot_drop (thumb_slot *s);
static int slot_has (const library *l, cat_id v);
static int slots_used (const library *l);
static int slots_wanted (const library *l);

/* A layer's photo (layer.h): its file, size and recipe from the catalogue. */
static int resolve_layer (void *ctx, long long id, layer_source *src)
{
  library *l = ctx;
  cat_details d;
  static char text[RECIPE_TEXT_MAX];
  if (cat_get_details (l->db, id, &d) || !d.path[0])
    return -1;
  snprintf (src->path, sizeof src->path, "%s", d.path);
  src->w = d.width;
  src->h = d.height;
  src->orientation = d.orientation > 0 ? d.orientation : 1;
  text[0] = 0;
  cat_get_recipe (l->db, id, text, sizeof text);
  recipe_parse (&src->r, text);
  return 0;
}

int lib_open (library **out, const char *root, char *err, size_t errlen)
{
  library *l = calloc (1, sizeof *l);
  char path[1100];
  *out = NULL;
  if (!l || !(l->head = malloc (HEAD_BYTES)))
    {
      free (l);
      snprintf (err, errlen, "Not enough memory");
      return -1;
    }
  if (fsys_canonical (root, l->root, sizeof l->root) || !l->root[0])
    snprintf (l->root, sizeof l->root, "%s", root);
  if (!l->root[0] || l->root[0] == '.')
    {
      snprintf (err, errlen, "Lumen doesn't know where to keep its library (\"%s\"). Set Lumen$Library to a directory, e.g. *Set Lumen$Library SDFS::RISCOSpi.$.Photos.Library", root);
      lib_close (l);
      return -1;
    }
  fsys_join (path, sizeof path, l->root, "Thumbs");
  if (fsys_mkdirs (path))
    {
      snprintf (err, errlen, "Can't create the library at %s", l->root);
      lib_close (l);
      return -1;
    }
  fsys_join (path, sizeof path, l->root, "Catalogue");
  if (cat_open (&l->db, path, err, errlen))
    {
      char e2[300];
      int damaged = cat_open_damaged ();
      snprintf (e2, sizeof e2, "%s (the library is %s)", err, l->root);
      snprintf (err, errlen, "%s", e2);
      lib_close (l);
      return damaged ? -2 : -1;
    }
  /* The catalogue, just checked sound, copied to Backup (written beside
     it and renamed, so the last one stays if this fails part way). */
  {
    char b[1100], e[300];
    fsys_join (b, sizeof b, l->root, "Backup");
    if (cat_backup (l->db, b, e, sizeof e))
      fprintf (stderr, "Lumen: %s\n", e);
  }
  libx_rehome (l->db, l->root);      /* moved, with originals inside it */
  l->thumbs_pending = -1;
  lib_verify_start (l);
  {
    /* Photos not yet read for their place (a library from before 0.0.39). */
    cat_origin o;
    l->geo_more = cat_geo_unread (l->db, &o) == 1;
  }
  *out = l;
  layer_set_resolver (resolve_layer, l);   /* layers are this library's photos */
  return 0;
}

/* The copy: Backup, or Backup_old if the machine stopped just as a new
   Backup was put in place. 1 and its path, or 0. */
static int backup_path (const char *root, char *path, size_t n)
{
  fsys_entry e;
  fsys_join (path, n, root, "Backup");
  if (fsys_stat (path, &e) == 0 && !e.is_dir && e.size > 0)
    return 1;
  fsys_join (path, n, root, "Backup_old");
  return fsys_stat (path, &e) == 0 && !e.is_dir && e.size > 0;
}

int lib_backup_sound (const char *root)
{
  char path[1100];
  return backup_path (root, path, sizeof path) && cat_file_sound (path);
}

int lib_backup_time (const char *root, long long *when)
{
  char path[1100];
  fsys_entry e;
  *when = 0;
  if (!backup_path (root, path, sizeof path))
    return 0;
  if (fsys_stat (path, &e) != 0 || e.is_dir || e.size <= 0)
    return 0;
  *when = e.mtime / 100 - 2208988800LL;  /* centiseconds since 1900 */
  return 1;
}

static int copy_file (const char *from, const char *to)
{
  FILE *a = fopen (from, "rb"), *b;
  char buf[16384];
  size_t n;
  int bad = 0;
  if (!a)
    return -1;
  b = fopen (to, "wb");
  if (!b)
    {
      fclose (a);
      return -1;
    }
  while ((n = fread (buf, 1, sizeof buf, a)) > 0)
    if (fwrite (buf, 1, n, b) != n)
      {
        bad = 1;
        break;
      }
  if (ferror (a))
    bad = 1;
  fclose (a);
  if (fclose (b) != 0)
    bad = 1;
  if (bad)
    remove (to);
  return bad ? -1 : 0;
}

int lib_restore (const char *root, char *err, size_t errlen)
{
  char cat_path[1100], dam[1100], from[1100], j1[1120], j2[1120];
  long long when;
  if (!lib_backup_time (root, &when))
    {
      snprintf (err, errlen, "There's no copy of the catalogue to put back");
      return -1;
    }
  backup_path (root, from, sizeof from);
  fsys_join (cat_path, sizeof cat_path, root, "Catalogue");
  /* The damaged one kept, in case it's wanted (never over one kept
     before: Damaged, then Damaged1...), its journal (which must never be
     played into the copy) with it. */
  {
    fsys_entry e;
    int k;
    fsys_join (dam, sizeof dam, root, "Damaged");
    for (k = 1; k < 100 && fsys_stat (dam, &e) == 0; k++)
      {
        char leaf[16];
        snprintf (leaf, sizeof leaf, "Damaged%d", k);
        fsys_join (dam, sizeof dam, root, leaf);
      }
  }
  rename (cat_path, dam);
  snprintf (j1, sizeof j1, "%s-journal", cat_path);
  snprintf (j2, sizeof j2, "%s-journal", dam);
  remove (j2);
  rename (j1, j2);
  remove (j1);
  if (copy_file (from, cat_path))
    {
      rename (dam, cat_path);
      rename (j2, j1);
      snprintf (err, errlen, "Can't copy Backup back (is the disc full?)");
      return -1;
    }
  return 0;
}

/* --- checking the originals are there ---------------------------------- */

void lib_verify_start (library *l)
{
  cat_id id;
  char path[1024];
  int missing;
  l->verify_after = 0;
  l->checked = l->gone_now = l->back_now = 0;
  /* Nothing to check in an empty library: no idle time wanted. */
  l->verifying = cat_original_next (l->db, 0, &id, path, sizeof path, &missing) == 1;
}

int lib_verifying (library *l) { return l->verifying; }

void lib_verify_counts (library *l, int *checked, int *gone, int *back)
{
  *checked = l->checked;
  *gone = l->gone_now;
  *back = l->back_now;
}

int lib_verify_step (library *l, unsigned (*now) (void), unsigned deadline)
{
  int changed = 0;
  do
    {
      cat_id id;
      char path[1024];
      int missing, r = cat_original_next (l->db, l->verify_after, &id, path, sizeof path, &missing);
      fsys_entry e;
      int gone;
      if (r != 1)
        {
          l->verifying = 0;
          break;
        }
      l->verify_after = id;
      l->checked++;
      gone = fsys_stat (path, &e) != 0;
      if (gone != missing)
        {
          if (gone)
            l->gone_now++;
          else
            l->back_now++;
          cat_set_missing (l->db, id, gone);
          changed = 1;
        }
    }
  while ((int) (now () - deadline) < 0);
  return changed;
}

void lib_close (library *l)
{
  if (!l)
    return;
  if (layer_resolver_ctx () == l)
    layer_set_resolver (NULL, NULL);
  while (l->roots)
    {
      root_req *r = l->roots;
      l->roots = r->next;
      free (r);
    }
  while (l->nstack > 0)
    free (l->stack[--l->nstack]);
  free (l->stack);
  fsys_closedir (l->dir);
  {
    int k;
    for (k = 0; k < MT_MAX; k++)
      slot_drop (l->slot[k]);
  }
  thumbgen_free (l->tg);
  thumbgen_free (l->pv_tg);
  cat_close (l->db);
  free (l->head);
  free (l);
}

cat *lib_cat (library *l) { return l->db; }
const char *lib_root (library *l) { return l->root; }
const char *lib_last_error (library *l) { return l->err; }

static int queue_root (library *l, const char *path, cat_id project)
{
  root_req *r = calloc (1, sizeof *r);
  if (!r)
    return -1;
  snprintf (r->path, sizeof r->path, "%s", path);
  r->project = project;
  if (l->roots_tail)
    l->roots_tail->next = r;
  else
    l->roots = r;
  l->roots_tail = r;
  return 0;
}

int lib_import (library *l, const char *path)
{
  return queue_root (l, path, 0);
}

int lib_importing (library *l)
{
  return l->importing || l->roots != NULL;
}

void lib_set_new_folders (library *l, int watch, int folder_albums)
{
  l->watch_new = watch;
  l->albums_new = folder_albums;
}

int lib_watch_start (library *l)
{
  cat_watch *w;
  int n = 0, k;
  root_req *r;
  if (cat_watched (l->db, &w, &n))
    return 0;
  for (k = 0; k < n; k++)
    {
      /* Not if it is waiting already (a slow disc, a long import). */
      for (r = l->roots; r; r = r->next)
        if (r->project == w[k].project)
          break;
      if (!r)
        queue_root (l, w[k].root, w[k].project);
    }
  free (w);
  return n;
}

void lib_set_lazy_thumbs (library *l, int lazy)
{
  l->lazy = lazy;
  l->thumbs_pending = -1;
}

void lib_want_thumb (library *l, cat_id v)
{
  int k;
  if (!l->lazy || v <= 0 || (l->tg && l->tg_version == v) || slot_has (l, v))
    return;
  for (k = 0; k < l->nwant; k++)
    if (l->want[k] == v)
      {
        /* Asked again: to the front (it is on screen now). */
        memmove (&l->want[k], &l->want[k + 1], sizeof *l->want * (size_t) (l->nwant - k - 1));
        l->want[l->nwant - 1] = v;
        return;
      }
  if (l->nwant == LIB_WANT_MAX)
    {
      /* The oldest request goes: it has scrolled out of sight long ago. */
      memmove (&l->want[0], &l->want[1], sizeof *l->want * (LIB_WANT_MAX - 1));
      l->nwant--;
    }
  l->want[l->nwant++] = v;
}

int lib_background_only (library *l)
{
  if (!l->lazy || l->roots || l->nstack || l->dir || l->nwant > 0)
    return 0;
  if (l->tg)
    return !l->tg_wanted;
  if (slots_used (l))
    return !slots_wanted (l);
  if (l->thumbs_pending < 0)
    l->thumbs_pending = cat_count_thumbs_pending (l->db);
  return l->thumbs_pending > 0;
}

int lib_busy (library *l)
{
  if (l->roots || l->nstack || l->dir || l->tg || slots_used (l))
    return 1;
  if (l->lazy && l->nwant > 0)
    return 1;
  if (l->thumbs_pending < 0)
    l->thumbs_pending = cat_count_thumbs_pending (l->db);
  return l->thumbs_pending > 0;
}

void lib_get_progress (library *l, lib_progress *p)
{
  p->importing = l->importing;
  p->found = l->found;
  p->added = l->added;
  p->skipped = l->skipped;
  p->relinked = l->relinked;
  p->watched_only = l->watched_only;
  snprintf (p->what, sizeof p->what, "%s", l->what);
  if (l->thumbs_pending < 0)
    l->thumbs_pending = cat_count_thumbs_pending (l->db);
  p->thumbs_pending = l->thumbs_pending;
}

void lib_thumbs_changed (library *l)
{
  l->thumbs_pending = -1;
}

void lib_thumb_path (library *l, cat_id v, char *out, size_t n)
{
  char shard[8], dir[1100], leaf[24];
  snprintf (shard, sizeof shard, "%02x", (unsigned) (v & 0xFF));
  fsys_join (dir, sizeof dir, l->root, "Thumbs");
  fsys_join (out, n, dir, shard);
  snprintf (dir, sizeof dir, "%s", out);
  snprintf (leaf, sizeof leaf, "%lld", v);
  fsys_join (out, n, dir, leaf);
}

void lib_retry_failed_thumbs (library *l)
{
  cat_retry_failed_thumbs (l->db);
  l->thumbs_pending = -1;
}

static void remove_previews_of_gone (library *l, const cat_id *originals, int n);

int lib_remove (library *l, const cat_id *v, int n)
{
  int i;
  cat_id *orig = malloc (sizeof *orig * (size_t) (n > 0 ? n : 1));
  for (i = 0; orig && i < n; i++)
    {
      cat_details d;
      orig[i] = cat_get_details (l->db, v[i], &d) == 0 ? d.original : 0;
    }
  if (cat_remove_versions (l->db, v, n))
    {
      free (orig);
      return -1;
    }
  if (orig)
    remove_previews_of_gone (l, orig, n);
  free (orig);
  for (i = 0; i < n; i++)
    {
      char path[1100];
      lib_thumb_path (l, v[i], path, sizeof path);
      remove (path);
    }
  lib_thumbs_changed (l);
  return 0;
}

/* --- import ------------------------------------------------------------ */

static int push_dir (library *l, const char *path)
{
  if (l->nstack == l->capstack)
    {
      int cap = l->capstack ? l->capstack * 2 : 16;
      char **s = realloc (l->stack, sizeof *s * cap);
      if (!s)
        return -1;
      l->stack = s;
      l->capstack = cap;
    }
  l->stack[l->nstack] = strdup (path);
  if (!l->stack[l->nstack])
    return -1;
  l->nstack++;
  return 0;
}

/* FNV-1a, 64 bit. */
static unsigned long long fnv (unsigned long long h, const unsigned char *p, size_t n)
{
  while (n--)
    {
      h ^= *p++;
      h *= 1099511628211ULL;
    }
  return h;
}

/* Whether the name ends /jpg, /jpeg, /jpe or /png (.png elsewhere), in
   any case; a ",xxx" filetype suffix (files from other systems) is
   ignored. */
/* The MIME types Lumen reads itself. */
static int builtin_mime (const char *m)
{
  return !strcmp (m, "image/jpeg") || !strcmp (m, "image/pjpeg") || !strcmp (m, "image/png")
         || !strcmp (m, "image/x-png") || !strcmp (m, "image/tiff") || !strcmp (m, "image/fits")
         || !strcmp (m, "application/fits");
}

static int has_photo_extension (const char *path)
{
  static const char *const ext[] = { "jpg", "jpeg", "jpe", "png", "tif", "tiff", "fits", "fit", "fts" };
  const char *dot = NULL, *end, *q;
  size_t n, k;
  if (!path)
    return 0;
  end = path + strlen (path);
  if (end - path > 4 && end[-4] == ',' && isxdigit ((unsigned char) end[-3]) && isxdigit ((unsigned char) end[-2])
      && isxdigit ((unsigned char) end[-1]))
    end -= 4;
  for (q = path; q < end; q++)
    if (*q == '/' || *q == '.')
      dot = q;
  if (!dot)
    return 0;
  n = (size_t) (end - dot - 1);
  for (k = 0; k < sizeof ext / sizeof ext[0]; k++)
    if (n == strlen (ext[k]) && strncasecmp (dot + 1, ext[k], n) == 0)
      return 1;
  /* Or one MimeMap says is a JPEG, PNG or TIFF ("jfif", "pjpeg"). */
  if (n > 0 && n < 17)
    {
      char x[20], mime[128];
      memcpy (x, dot + 1, n);
      x[n] = '\0';
      if (fsys_mime_of_ext (x, mime, sizeof mime) == 0 && builtin_mime (mime))
        return 1;
    }
  return 0;
}

/* A filetype MimeMap gives a MIME type Lumen or a plug-in reads (a type
   for HEIF photos that a MimeMap line names image/heic, say). */
static int claimed_type (int ft)
{
  static const char *const builtin[] = { "image/jpeg", "image/pjpeg", "image/png", "image/x-png", "image/tiff",
                                         "image/fits", "application/fits" };
  char mime[128];
  size_t k;
  if (ft < 0 || ft >= FT_DATA)
    return 0;
  if (rawjob_claims_type (ft) > 0)
    return 1;
  for (k = 0; k < sizeof builtin / sizeof builtin[0]; k++)
    if (fsys_type_of_mime (builtin[k]) == ft)
      return 1;
  return fsys_mime_of_type (ft, mime, sizeof mime) == 0 && (builtin_mime (mime) || rawjob_claims_mime (mime) > 0);
}

/* Which files are worth opening to look at. Photos are known by their
   contents, their first bytes (a fingerprint), whatever their type or
   name. Lumen looks at files typed JPEG or PNG, at those typed in the
   ways copying leaves files (DOS or Text from a card or a network share
   without MimeMap, Data, TIFF, or none), and at any with a photo's
   extension (/jpg, /png, /fits, a raw's, or one a plug-in claims), and
   at those typed FITS. Files of other
   types (Obey files, BASIC...) are left unopened; Sprites are looked at. */
static int likely_image_type (int ft, const char *path)
{
  return ft == FT_JPEG || ft == FT_PNG || ft == FT_NONE || ft == FT_DATA || ft == FT_TIFF || ft == FT_FITS || ft == FT_SPRITE
         || ft == FT_TEXT || ft == FT_DOS || claimed_type (ft)
         || has_photo_extension (path) || img_has_raw_extension (path) || rawjob_claims_name (path);
}

/* Imports one file. Unreadable or non-image files are skipped quietly
   (counted only if they looked like images). */
static void import_file (library *l, const char *path, const fsys_entry *e)
{
  FILE *f;
  size_t got;
  img_info info;
  cat_original o;
  cat_id existing, v;
  unsigned long long h = 14695981039346656037ULL;
  int fmt, have_tiff = 0, have_fits = 0;
  tiff_meta tiff_info;
  img_info fits_info, sprite_img;
  int have_sprite = 0;
  if (!likely_image_type (e->filetype, path))
    return;
  {
    /* Known and unchanged: nothing to read (looking through a watched
       folder again is quick). Back in its place if it was missing. */
    cat_id orig;
    int missing;
    if (cat_known_file (l->db, path, e->size, e->mtime, &orig, &missing))
      {
        if (missing)
          {
            cat_set_missing (l->db, orig, 0);
            l->relinked++;
          l->geo_more = 1;
          }
        else
          l->skipped++;                /* already there */
        return;
      }
  }
  f = fopen (path, "rb");
  if (!f)
    {
      snprintf (l->err, sizeof l->err, "Can't open %s", path);
      l->skipped++;
      return;
    }
  /* The fingerprint first: only a photo is read further. */
  got = fread (l->head, 1, PROBE_BYTES, f);
  fmt = img_probe_named (l->head, got, path);
  if (fmt == IMG_UNKNOWN && rawjob_kind_for (IMG_UNKNOWN, path, l->head, got) > 0)
    fmt = IMG_PLUGIN;                  /* a format plug-in claims it */
  if (fmt == IMG_TIFF && tiff_is_raw (f))
    fmt = IMG_RAW;                     /* a camera raw file without a raw's name */
  if (fmt == IMG_UNKNOWN)
    {
      if (e->filetype == FT_JPEG || e->filetype == FT_PNG || has_photo_extension (path))
        {
          snprintf (l->err, sizeof l->err, "%s isn't a readable image", fsys_leaf (path));
          l->skipped++;
        }
      fclose (f);
      return;
    }
  if (fmt == IMG_TIFF)
    {
      /* A TIFF's tags can be anywhere in it (often after the picture). */
      tiff_meta m;
      if (tiff_meta_read (f, &m))
        {
          snprintf (l->err, sizeof l->err, "%s isn't a TIFF Lumen can read", fsys_leaf (path));
          l->skipped++;
          fclose (f);
          return;
        }
      tiff_info = m;
      have_tiff = 1;
      rewind (f);
      got = fread (l->head, 1, HEAD_BYTES, f);
    }
  else if (fmt == IMG_FITS)
    {
      /* A FITS picture: everything from its header. */
      fits_hdr fh;
      char ferr[160];
      if (fits_read_header (f, &fh, ferr, sizeof ferr))
        {
          snprintf (l->err, sizeof l->err, "%s: %s", fsys_leaf (path), ferr);
          l->skipped++;
          fclose (f);
          return;
        }
      fits_to_info (&fh, &fits_info);
      have_fits = 1;
      rewind (f);
      got = fread (l->head, 1, HEAD_BYTES, f);
    }
  else if (fmt == IMG_SPRITE)
    {
      /* A sprite file: its biggest sprite's size. Small ones (icons) aren't
         photos, and are passed over without a word. */
      sprite_info si;
      char serr[160];
      if (sprite_read_info (f, &si, serr, sizeof serr))
        {
          snprintf (l->err, sizeof l->err, "%s: %s", fsys_leaf (path), serr);
          l->skipped++;
          fclose (f);
          return;
        }
      if ((si.w > si.h ? si.w : si.h) < SPRITE_MIN_SIDE)
        {
          fclose (f);
          return;
        }
      memset (&sprite_img, 0, sizeof sprite_img);
      sprite_img.format = IMG_SPRITE;
      sprite_img.width = si.w;
      sprite_img.height = si.h;
      sprite_img.orientation = 1;
      have_sprite = 1;
      rewind (f);
      got = fread (l->head, 1, HEAD_BYTES, f);
    }
  else if (got == PROBE_BYTES && fseek (f, (long) got, SEEK_SET) == 0)
    got += fread (l->head + got, 1, HEAD_BYTES - PROBE_BYTES, f);
  l->found++;
  if (fmt == IMG_RAW)
    img_read_raw_info (l->head, got, &info);   /* the rest comes from the plug-in with the thumbnail */
  else if (fmt == IMG_PLUGIN)
    {
      /* A format plug-in claims it: all its details come from the plug-in
         with the thumbnail. */
      memset (&info, 0, sizeof info);
      info.format = IMG_PLUGIN;
      info.orientation = 1;
    }
  else if (have_fits)
    info = fits_info;
  else if (have_sprite)
    info = sprite_img;
  else if (have_tiff)
    {
      memset (&info, 0, sizeof info);
      info.format = IMG_TIFF;
      info.width = tiff_info.width;
      info.height = tiff_info.height;
      img_read_tiff_tags (tiff_info.exif, tiff_info.exif_len, &info);
      info.orientation = tiff_info.orientation;
    }
  else if (img_read_info (l->head, got, &info))
    {
      snprintf (l->err, sizeof l->err, "%s: can't read its size", fsys_leaf (path));
      l->skipped++;
      fclose (f);
      return;
    }
  /* A caption and keywords given elsewhere (an XMP packet near the start). */
  char xcap[CAT_CAPTION_MAX], xkw[CAT_KEYWORDS_MAX];
  if (have_tiff)
    {
      xcap[0] = xkw[0] = '\0';
      if (tiff_info.xmp)
        xmp_read (tiff_info.xmp, tiff_info.xmp_len, xcap, sizeof xcap, xkw, sizeof xkw);
      tiff_meta_free (&tiff_info);
    }
  else if (have_fits)
    xcap[0] = xkw[0] = '\0';
  else
    xmp_read (l->head, got, xcap, sizeof xcap, xkw, sizeof xkw);
  /* Else IPTC's (Photoshop's, and many other programs'). */
  if (!xcap[0] && !xkw[0] && info.format == IMG_JPEG)
    img_iptc_read (l->head, got, xcap, sizeof xcap, xkw, sizeof xkw);
  /* Content hash: the size, the first 64 KB and the last 64 KB. */
  h = fnv (h, (const unsigned char *) &e->size, sizeof e->size);
  h = fnv (h, l->head, got < HASH_BYTES ? got : HASH_BYTES);
  if (e->size > 2 * HASH_BYTES && fseek (f, -HASH_BYTES, SEEK_END) == 0)
    {
      size_t tail = fread (l->head, 1, HASH_BYTES, f);
      h = fnv (h, l->head, tail);
    }
  fclose (f);
  h &= 0x7FFFFFFFFFFFFFFFULL;          /* SQLite integers are signed */

  memset (&o, 0, sizeof o);
  o.path = path;
  o.size = e->size;
  o.mtime = e->mtime;
  o.hash = h;
  /* JPEG, PNG and TIFF files as what they are, however they were typed. */
  o.filetype = info.format == IMG_JPEG ? FT_JPEG : info.format == IMG_PNG ? FT_PNG : info.format == IMG_TIFF ? FT_TIFF
             : e->filetype != FT_NONE ? e->filetype : FT_DATA;
  o.batch = l->batch;
  o.info = &info;
  if (!l->project)
    {
      /* A single file: its directory names the project. */
      char parent[1024], *leaf;
      snprintf (parent, sizeof parent, "%s", path);
      leaf = (char *) fsys_leaf (parent);
      if (leaf > parent)
        leaf[-1] = '\0';
      l->project = cat_project_ensure (l->db, leaf > parent ? fsys_leaf (parent) : "Imported");
    }
  v = cat_add_original (l->db, l->project, &o, &existing);
  if (v > 0)
    {
      if (xcap[0])
        cat_set_caption (l->db, &v, 1, xcap);
      if (xkw[0])
        cat_add_keywords (l->db, &v, 1, xkw);
      if (info.encoding[0])
        cat_set_original_info (l->db, v, &info);   /* how it's encoded (a FITS picture) */
      l->added++;
      if (l->thumbs_pending >= 0)
        l->thumbs_pending++;
    }
  else if (v == 0)
    {
      /* Already known. If the one we know has gone from its old place,
         this is it, moved: its new place (no duplicate). */
      cat_details d;
      fsys_entry old;
      if (cat_get_details (l->db, existing, &d) == 0 && strcmp (d.path, path) != 0
          && fsys_stat (d.path, &old) != 0 && cat_relink (l->db, existing, path, e->mtime) == 0)
        {
          l->relinked++;
          l->thumbs_pending = -1;
        }
      else
        l->skipped++;
    }
  else
    snprintf (l->err, sizeof l->err, "%s", cat_error (l->db));
}

/* A folder inside one being imported that is left alone: its name is in
   the list (spaces or commas between, any case), as a camera's own
   Thumbnail folder. */
static int skipped_dir (const library *l, const char *name)
{
  const char *s = l->skip;
  size_t n = strlen (name);
  while (*s)
    {
      size_t k;
      while (*s == ' ' || *s == ',')
        s++;
      k = strcspn (s, " ,");
      if (k == n && k > 0)
        {
          size_t i;
          for (i = 0; i < k && tolower ((unsigned char) s[i]) == tolower ((unsigned char) name[i]); i++)
            ;
          if (i == k)
            return 1;
        }
      s += k;
    }
  return 0;
}

void lib_set_skip_dirs (library *l, const char *names)
{
  snprintf (l->skip, sizeof l->skip, "%s", names ? names : "");
}

/* One import step: one directory entry, or opening the next directory or
   root. Returns 1 if the list changed, 0 if not, -1 when idle. */
static int import_step (library *l)
{
  fsys_entry e;
  if (l->dir)
    {
      int r = fsys_readdir (l->dir, &e);
      if (r == 1)
        {
          char full[1300];
          fsys_join (full, sizeof full, l->dirpath, e.name);
          if (e.is_dir)
            {
              if (e.name[0] != '!' && !skipped_dir (l, e.name))   /* application directories aren't photos */
                push_dir (l, full);
              return 0;
            }
          {
            int before = l->added;
            import_file (l, full, &e);
            return l->added != before;
          }
        }
      fsys_closedir (l->dir);
      l->dir = NULL;
      return 0;
    }
  if (l->nstack)
    {
      char *p = l->stack[--l->nstack];
      snprintf (l->dirpath, sizeof l->dirpath, "%s", p);
      free (p);
      l->dir = fsys_opendir (l->dirpath);
      if (!l->dir)
        snprintf (l->err, sizeof l->err, "Can't read the directory %s", l->dirpath);
      return 0;
    }
  if (l->roots)
    {
      root_req *r = l->roots;
      static int counter;
      l->roots = r->next;
      if (!l->roots)
        l->roots_tail = NULL;
      if (!l->importing)
        {
          l->found = l->added = l->skipped = l->relinked = 0;
          l->importing = 1;
          l->watched_only = 1;
          snprintf (l->what, sizeof l->what, "%s", fsys_leaf (r->path));
          l->batch = (long long) time (NULL) * 100 + (++counter % 100);
        }
      if (!r->project)
        l->watched_only = 0;
      if (fsys_stat (r->path, &e) != 0)
        {
          if (!r->project)              /* a watched folder's disc may simply be away */
            snprintf (l->err, sizeof l->err, "Can't find %s", r->path);
          l->project = 0;
        }
      else if (e.is_dir)
        {
          if (r->project)
            l->project = r->project;   /* a watched folder: into its own project, whatever it is called now */
          else
            {
              int watch = 0, albums = 0;
              l->project = cat_project_ensure (l->db, fsys_leaf (r->path));
              cat_project_set_root (l->db, l->project, r->path);
              cat_project_watching (l->db, l->project, &watch, &albums);
              if ((l->watch_new && !watch) || (l->albums_new && !albums))
                cat_project_set_watching (l->db, l->project, watch || l->watch_new, albums || l->albums_new);
            }
          push_dir (l, r->path);
        }
      else
        {
          int before = l->added;
          l->project = 0;
          import_file (l, r->path, &e);
          free (r);
          return l->added != before;
        }
      free (r);
      return 0;
    }
  if (l->importing)
    {
      l->importing = 0;
      cat_tidy (l->db);                  /* a project made for photos that were all relinked */
      cat_sync_all_folder_albums (l->db);   /* folder albums follow what came in (and what moved) */
      lib_previews_changed (l);          /* new photos to make previews of */
      return 1;                          /* finished: the counts are final */
    }
  return -1;
}

/* --- thumbnails ---------------------------------------------------------- */

static int thumb_layer_canvas (const char *recipe_text, const recipe *r, const rgb_image *img, layer_canvas *c);

/* A thumbnail read: with a recipe, its pixels developed, then saved.
   r is thumbgen_step's answer; 1 if made, -1 if not (err says why). On
   whichever thread read it. */
static int thumb_finish_ (thumbgen *tg, int r, const char *recipe_text, const char *dst, char *err, size_t n,
                          unsigned char **jpg, unsigned long *jlen)
{
  if (r < 0)
    {
      snprintf (err, n, "Thumbnail: %s", thumbgen_error (tg));
      return -1;
    }
  if (recipe_text[0] || jpg)
    {
      rgb_image img;
      recipe rc;
      char e[200] = "Not enough memory";
      r = -1;
      if (thumbgen_take (tg, &img) == 0)
        {
          r = 0;
          if (recipe_text[0])
            {
              layer_canvas lc;
              recipe_parse (&rc, recipe_text);
              if (recipe_layer_shown (&rc) && thumb_layer_canvas (recipe_text, &rc, &img, &lc) == 0)
                {
                  r = develop_image_layer (&rc, &img, &lc);
                  layer_canvas_free (&lc);
                }
              else
                r = develop_image (&rc, &img);
            }
          if (r == 0)
            r = (jpg ? img_encode_jpeg (&img, 85, jpg, jlen, e, sizeof e) : img_save_jpeg (&img, dst, 85, e, sizeof e)) == 0 ? 1
                                                                                                                       : -1;
          free (img.rgb);
        }
      if (r < 0)
        snprintf (err, n, "Thumbnail: %s", e);
    }
  return r;
}

static int thumb_finish (thumbgen *tg, int r, const char *recipe_text, const char *dst, char *err, size_t n)
{
  return thumb_finish_ (tg, r, recipe_text, dst, err, n, NULL, NULL);
}

/* A thumbgen started for version v: NULL with l->err set if it can't
   be (marked failed). */
/* A thumbnail with a layer (layer.h): the layer's photo's own thumbnail
   laid over it, at the same scale. Said in a line added to the recipe
   text the thumbnail is finished with (thumb_finish_, maybe on a worker,
   where the catalogue can't be asked):
     overlaythumb bw=4032 bh=3024 lw=4032 lh=3024 path=<its thumbnail>
   bw x bh this photo upright at full size, lw x lh the layer's photo as
   shown (its crop and all) at full size. */
static void thumb_layer_line (library *l, cat_id v, char *recipe_text, size_t rn)
{
  static recipe r;
  static layer_source ls;
  cat_details d;
  char path[1100];
  fsys_entry fe;
  size_t used;
  int lw, lh, uw, uh;
  if (!strstr (recipe_text, "overlay "))
    return;
  recipe_parse (&r, recipe_text);
  if (!recipe_layer_shown (&r) || cat_get_details (l->db, v, &d) || resolve_layer (l, r.layer.id, &ls))
    return;
  lib_thumb_path (l, r.layer.id, path, sizeof path);
  if (fsys_stat (path, &fe) != 0)
    return;                            /* none yet: without it until this one is made again */
  uw = ls.orientation >= 5 ? ls.h : ls.w;
  uh = ls.orientation >= 5 ? ls.w : ls.h;
  export_plan_size (uw, uh, &ls.r, 0, &lw, &lh);
  used = strlen (recipe_text);
  if (used && recipe_text[used - 1] != '\n' && used + 1 < rn)
    recipe_text[used++] = '\n', recipe_text[used] = 0;
  snprintf (recipe_text + used, rn - used, "overlaythumb bw=%d bh=%d lw=%d lh=%d path=%s\n",
            d.orientation >= 5 ? d.height : d.width, d.orientation >= 5 ? d.width : d.height, lw, lh, path);
}

/* The layer's canvas for a thumbnail img (upright, before geometry), from
   the overlaythumb line; 0, or -1 if there's none. */
static int thumb_layer_canvas (const char *recipe_text, const recipe *r, const rgb_image *img, layer_canvas *c)
{
  const char *ln = strstr (recipe_text, "overlaythumb ");
  int bw = 0, bh = 0, lw = 0, lh = 0, tw, th, ok;
  char path[1100], e[200];
  const char *pp;
  rgb_image t;
  double sc;
  if (!ln || sscanf (ln, "overlaythumb bw=%d bh=%d lw=%d lh=%d", &bw, &bh, &lw, &lh) != 4 || bw <= 0 || bh <= 0
      || !(pp = strstr (ln, " path=")))
    return -1;
  snprintf (path, sizeof path, "%s", pp + 6);
  path[strcspn (path, "\n")] = 0;
  if (img_load_jpeg (path, &t, e, sizeof e))
    return -1;
  sc = bw >= bh ? (double) img->w / bw : (double) img->h / bh;
  tw = (int) (lw * sc + 0.5);
  th = (int) (lh * sc + 0.5);
  ok = layer_canvas_from_rgb8 (t.rgb, t.w, t.h, tw > 0 ? tw : 1, th > 0 ? th : 1, img->w, img->h, (int) r->v[P_LAYER_MODE], c);
  free (t.rgb);
  return ok;
}

static thumbgen *thumb_begin (library *l, cat_id v, const char *src, int orient, const char *recipe_text,
                              char *dst, size_t dn, int in_memory)
{
  thumbgen *tg;
  char e[200];
  if (!l->shard_made[v & 0xFF])
    {
      char dir[1100];
      lib_thumb_path (l, v, dir, sizeof dir);
      *(char *) fsys_leaf (dir) = '\0';
      dir[strlen (dir) - 1] = '\0';      /* drop the separator */
      fsys_mkdirs (dir);
      l->shard_made[v & 0xFF] = 1;
    }
  lib_thumb_path (l, v, dst, dn);
  /* With a recipe, take the pixels, develop them, then save. */
  if (recipe_text[0])
    {
      /* A FITS picture's stretch is in its recipe, and is made as
         it's read. */
      static recipe rs;
      recipe_parse (&rs, recipe_text);
      {
        fits_look lk = thumbgen_fits_look (&rs);
        thumbgen_set_fits_look (&lk);
      }
    }
  /* With worker threads, read into memory here first (THUMBGEN_PRELOAD). */
  tg = thumbgen_start_ex (src, recipe_text[0] || in_memory ? NULL : dst, THUMB_SIDE, orient, in_memory ? THUMBGEN_PRELOAD : 0, e,
                          sizeof e);
  thumbgen_set_fits_look (NULL);
  if (!tg)
    {
      snprintf (l->err, sizeof l->err, "%s: %s", fsys_leaf (src), e);
      cat_set_thumb (l->db, v, THUMB_FAILED);
      if (l->thumbs_pending > 0)
        l->thumbs_pending--;
    }
  return tg;
}

/* A thumbnail finished (r 1) or failed (-1): in the catalogue. */
static void thumb_done (library *l, thumbgen *tg, cat_id v, int r, lib_thumb_fn *done, void *ctx)
{
  /* A raw file: its size, orientation and camera, from the plug-in. */
  img_info ri;
  if (r > 0 && thumbgen_raw_details (tg, &ri))
    {
      cat_set_original_info (l->db, v, &ri);
      l->geo_more = 1;                  /* its EXIF can be read for its place now */
    }
  cat_set_thumb (l->db, v, r > 0 ? THUMB_READY : THUMB_FAILED);
  if (l->thumbs_pending > 0)
    l->thumbs_pending--;
  if (done && r > 0)
    done (ctx, v);
}

/* The next thumbnail to make: the newest request that still needs one,
   then the rest. 1 if there is one. */
static int thumb_next (library *l, cat_id *v, char *src, size_t n, int *orient, char *recipe_text, size_t rn,
                       int *wanted)
{
  cat_id skip[MT_MAX + 1];
  int nskip = 0, k;
  *wanted = 0;
  if (l->lazy)
    while (l->nwant > 0)
      {
        *v = l->want[--l->nwant];
        if (!slot_has (l, *v) && cat_thumb_source (l->db, *v, src, n, orient, recipe_text, rn) == 1)
          return *wanted = 1;
      }
  for (k = 0; k < MT_MAX; k++)
    if (l->slot[k])
      skip[nskip++] = l->slot[k]->v;
  return cat_next_thumb_skip (l->db, skip, nskip, v, src, n, orient, recipe_text, rn) == 1;
}

/* One thumbnail step, on the main thread alone (no worker threads). 1
   if a thumbnail finished (done called), 0 if working, -1 when idle. */
static int thumb_step_main (library *l, lib_thumb_fn *done, void *ctx)
{
  int r;
  if (l->tg && l->lazy && !l->tg_wanted && l->nwant > 0)
    {
      /* A photo has come on screen: put the background one down (it is
         still wanted, so it is picked up again later). */
      thumbgen_free (l->tg);
      l->tg = NULL;
    }
  if (!l->tg)
    {
      char src[1024];
      int orient = 1;
      cat_id v = 0;
      if (!thumb_next (l, &v, src, sizeof src, &orient, l->tg_recipe, sizeof l->tg_recipe, &l->tg_wanted))
        {
          l->thumbs_pending = 0;
          return -1;
        }
      thumb_layer_line (l, v, l->tg_recipe, sizeof l->tg_recipe);
      l->tg = thumb_begin (l, v, src, orient, l->tg_recipe, l->tg_dst, sizeof l->tg_dst, 0);
      l->tg_version = v;
      return 0;
    }
  r = thumbgen_step (l->tg, ROWS_PER_STEP);
  if (r == 0)
    return 0;
  r = thumb_finish (l->tg, r, l->tg_recipe, l->tg_dst, l->err, sizeof l->err);
  thumb_done (l, l->tg, l->tg_version, r, done, ctx);
  thumbgen_free (l->tg);
  l->tg = NULL;
  return 1;
}

/* --- with worker threads */

static void slot_free (void *arg)
{
  thumb_slot *s = arg;
  thumbgen_free (s->tg);
  free (s->jpg);
  free (s);
}

static void slot_drop (thumb_slot *s)
{
  if (!s)
    return;
  if (s->job && !mt_done (s->job))
    mt_free (s->job);                  /* the worker frees the slot when it stops */
  else
    {
      mt_free (s->job);
      slot_free (s);
    }
}

static int slot_has (const library *l, cat_id v)
{
  int k;
  for (k = 0; k < MT_MAX; k++)
    if (l->slot[k] && l->slot[k]->v == v)
      return 1;
  return 0;
}

static int slots_used (const library *l)
{
  int k, n = 0;
  for (k = 0; k < MT_MAX; k++)
    n += l->slot[k] != NULL;
  return n;
}

static int slots_wanted (const library *l)
{
  int k;
  for (k = 0; k < MT_MAX; k++)
    if (l->slot[k] && l->slot[k]->wanted)
      return 1;
  return 0;
}

/* On a worker: the whole thumbnail. */
static void slot_work (void *arg, mt_job *self)
{
  thumb_slot *s = arg;
  int r;
  while ((r = thumbgen_step (s->tg, 64)) == 0)
    if (mt_stopping (self))
      {
        s->r = -1;
        return;
      }
  s->r = thumb_finish_ (s->tg, r, s->recipe, s->dst, s->err, sizeof s->err, &s->jpg, &s->jlen);
}

/* One step with worker threads: finished slots into the catalogue, then
   empty ones filled. 1 if a thumbnail finished, 0 if one was started, 2
   if there's only waiting for the workers to do, -1 when idle. */
static int thumb_step_mt (library *l, lib_thumb_fn *done, void *ctx)
{
  int k, finished = 0, started = 0, stepped = 0, n = mt_workers ();
  if (l->lazy && l->nwant > 0)
    for (k = 0; k < n; k++)
      if (l->slot[k] && !l->slot[k]->wanted)
        {
          /* Photos have come on screen: put the background ones down (still
             wanted, so they're picked up again later), as thumb_step_main. */
          slot_drop (l->slot[k]);
          l->slot[k] = NULL;
        }
  for (k = 0; k < n; k++)
    {
      thumb_slot *s = l->slot[k];
      if (!s)
        continue;
      if (!s->job)
        {
          /* Being read into memory, or a plug-in's: stepped here. */
          int loading = thumbgen_loading (s->tg), r = thumbgen_step (s->tg, ROWS_PER_STEP);
          stepped = 1;
          if (r == 0 && loading && !thumbgen_loading (s->tg) && !thumbgen_on_main (s->tg))
            s->job = mt_run (slot_work, s, slot_free);   /* read: to a worker (NULL: on here) */
          if (r == 0)
            continue;
          s->r = thumb_finish_ (s->tg, r, s->recipe, s->dst, s->err, sizeof s->err, &s->jpg, &s->jlen);
        }
      else if (!mt_done (s->job))
        continue;
      if (s->r > 0 && s->jpg && img_write_file (s->dst, s->jpg, s->jlen, s->err, sizeof s->err))
        s->r = -1;                       /* written here: a worker's own writing is slow */
      if (s->r < 0)
        snprintf (l->err, sizeof l->err, "%s", s->err);
      thumb_done (l, s->tg, s->v, s->r, done, ctx);
      l->slot[k] = NULL;
      slot_drop (s);
      finished = 1;
    }
  for (k = 0; k < n; k++)
    {
      thumb_slot *s;
      char src[1024];
      int orient = 1, wanted;
      cat_id v = 0;
      if (l->slot[k])
        continue;
      if (!(s = calloc (1, sizeof *s)))
        break;
      if (!thumb_next (l, &v, src, sizeof src, &orient, s->recipe, sizeof s->recipe, &wanted)
          || (!wanted && slots_wanted (l)))
        {
          /* (Ones on screen first: none in the background until they're done.) */
          free (s);
          break;
        }
      s->v = v;
      s->wanted = wanted;
      thumb_layer_line (l, v, s->recipe, sizeof s->recipe);
      if (!(s->tg = thumb_begin (l, v, src, orient, s->recipe, s->dst, sizeof s->dst, 1)))
        {
          free (s);
          return 0;                      /* failed: counted; next time on */
        }
      if (!thumbgen_on_main (s->tg) && !thumbgen_loading (s->tg) && !(s->job = mt_run (slot_work, s, slot_free)))
        {
          slot_free (s);                 /* no memory: try again next time */
          return 0;
        }
      l->slot[k] = s;
      started = 1;
    }
  if (finished)
    return 1;
  if (!slots_used (l))
    {
      l->thumbs_pending = 0;
      return -1;
    }
  return started || stepped ? 0 : 2;
}

static int thumb_step (library *l, lib_thumb_fn *done, void *ctx)
{
  return mt_workers () > 0 && !l->tg ? thumb_step_mt (l, done, ctx) : thumb_step_main (l, done, ctx);
}

int lib_work (library *l, unsigned (*now) (void), unsigned deadline,
              lib_thumb_fn *done, void *ctx)
{
  int changed = 0, first = 1, in_txn = 0;
  while (first || (int) (now () - deadline) < 0)
    {
      int r;
      first = 0;
      if (!in_txn)
        in_txn = cat_begin (l->db) == 0;
      r = import_step (l);
      if (r > 0)
        changed |= LIB_LIST_CHANGED;
      if (r >= 0)
        continue;
      r = thumb_step (l, done, ctx);
      if (r == 2)
        break;                           /* the workers are at it: back to the desktop */
      if (r > 0)
        changed |= LIB_THUMBS_CHANGED;
      if (r < 0)
        break;                           /* nothing left */
    }
  if (in_txn)
    cat_commit (l->db);
  return changed;
}

/* --- previews ------------------------------------------------------------ */

#define PREVIEW_QUALITY 92
#define PREVIEW_LOOKS 64                 /* originals looked at in one step at most */

void lib_set_previews (library *l, int mode)
{
  if (mode != PREVIEWS_OFF && mode != PREVIEWS_ALL)
    mode = PREVIEWS_RAW;
  if (l->pv_mode != mode)
    {
      l->pv_mode = mode;
      lib_previews_changed (l);
    }
}

int lib_previews (library *l) { return l->pv_mode; }

void lib_hold_previews (library *l, int hold) { l->pv_hold = hold; }

void lib_previews_changed (library *l)
{
  cat_origin o;
  l->pv_below = 0;
  /* An empty library: nothing to look through (no null events wanted). */
  l->pv_done = cat_origin_below (l->db, 0, &o) != 1;
}

int lib_preview_wanted (library *l, int format, const char *path)
{
  if (img_is_plugin_format (format))
    return l->pv_mode != PREVIEWS_OFF && rawjob_available_kind (rawjob_kind_for (format, path, NULL, 0));
  return l->pv_mode == PREVIEWS_ALL && (format == IMG_JPEG || format == IMG_PNG || format == IMG_TIFF);
}

int lib_previews_busy (library *l)
{
  return l && (l->pv_tg || (!l->pv_done && l->pv_mode != PREVIEWS_OFF)) && !l->pv_hold;
}

/* What a preview depends on, as a number. */
static unsigned preview_key (const cat_origin *o)
{
  char text[160];
  const char *c;
  unsigned x = 2166136261u;
  snprintf (text, sizeof text, "1 %d %lld %lld %d %u", PREVIEW_SIDE, o->size, o->mtime, o->orientation,
            img_is_plugin_format (o->format) ? rawjob_stamp_kind (rawjob_kind_for (o->format, o->path, NULL, 0)) : 0u);
  for (c = text; *c; c++)
    x = (x ^ (unsigned char) *c) * 16777619u;
  return x;
}

static void preview_dir (library *l, cat_id original, char *out, size_t n)
{
  char shard[8], dir[1100];
  snprintf (shard, sizeof shard, "%02x", (unsigned) (original & 0xFF));
  fsys_join (dir, sizeof dir, l->root, "Previews");
  fsys_join (out, n, dir, shard);
}

/* A raw developed with its own noise reduction (level 1 or 2, the
   recipe's "noise raw=") is kept too, beside the plain one, its leaf
   ending n1 or n2. */
static void origin_leaf_noise (const cat_origin *o, int noise, char *leaf, size_t n)
{
  if (noise > 0)
    snprintf (leaf, n, "%lld_%08xn%d", o->id, preview_key (o), noise);
  else
    snprintf (leaf, n, "%lld_%08x", o->id, preview_key (o));
}

static void origin_leaf (const cat_origin *o, char *leaf, size_t n)
{
  origin_leaf_noise (o, 0, leaf, n);
}

int lib_preview_leaf (library *l, cat_id original, char *leaf, size_t n)
{
  cat_origin o;
  if (cat_origin_of (l->db, original, &o) != 1)
    return 0;
  origin_leaf (&o, leaf, n);
  return 1;
}

static int find_origin_noise (library *l, const cat_origin *o, int noise, char *out, size_t n)
{
  char dir[1100], leaf[40];
  fsys_entry e;
  preview_dir (l, o->id, dir, sizeof dir);
  origin_leaf_noise (o, noise, leaf, sizeof leaf);
  fsys_join (out, n, dir, leaf);
  return fsys_stat (out, &e) == 0 && !e.is_dir && e.size > 0;
}

static int find_origin (library *l, const cat_origin *o, char *out, size_t n)
{
  return find_origin_noise (l, o, 0, out, n);
}

int lib_preview_find (library *l, cat_id original, char *out, size_t n)
{
  return lib_preview_find_noise (l, original, 0, out, n);
}

int lib_preview_find_noise (library *l, cat_id original, int noise, char *out, size_t n)
{
  cat_origin o;
  if (cat_origin_of (l->db, original, &o) != 1)
    return 0;
  return find_origin_noise (l, &o, noise, out, n);
}

/* Removes the original's previews other than keep (out of date). */
static void remove_others (cat_id original, const char *dir, const char *keep)
{
  char prefix[32], path[1300], gone[8][40];
  fsys_dir *d = fsys_opendir (dir);
  fsys_entry e;
  int n = 0, k;
  if (!d)
    return;
  snprintf (prefix, sizeof prefix, "%lld_", original);
  while (n < 8 && fsys_readdir (d, &e) == 1)
    if (!e.is_dir && strncmp (e.name, prefix, strlen (prefix)) == 0 && !(keep[0] && strncmp (e.name, keep, strlen (keep)) == 0))
      snprintf (gone[n++], sizeof gone[0], "%s", e.name);
  fsys_closedir (d);
  for (k = 0; k < n; k++)
    {
      fsys_join (path, sizeof path, dir, gone[k]);
      remove (path);
    }
}

/* Originals no longer in the library: their previews go too. */
static void remove_previews_of_gone (library *l, const cat_id *originals, int n)
{
  int i;
  for (i = 0; i < n; i++)
    {
      cat_origin o;
      char dir[1100];
      if (originals[i] <= 0 || cat_origin_of (l->db, originals[i], &o) == 1)
        continue;
      preview_dir (l, originals[i], dir, sizeof dir);
      remove_others (originals[i], dir, "");
    }
}

static int save_origin_any (library *l, const cat_origin *o, int noise, const rgb_image *img, const rgb16_image *i16);

static int save_origin_noise (library *l, const cat_origin *o, int noise, const rgb_image *img)
{
  return save_origin_any (l, o, noise, img, NULL);
}

/* img (8 bits, a JPEG) or i16 (16 bits, a PNG: a photo that has them). */
static int save_origin_any (library *l, const cat_origin *o, int noise, const rgb_image *img, const rgb16_image *i16)
{
  char dir[1100], leaf[40], keep[40], path[1300], tmp[1300], e[200];
  preview_dir (l, o->id, dir, sizeof dir);
  if (!l->pv_shard_made[o->id & 0xFF])
    {
      fsys_mkdirs (dir);
      l->pv_shard_made[o->id & 0xFF] = 1;
    }
  origin_leaf_noise (o, noise, leaf, sizeof leaf);
  origin_leaf (o, keep, sizeof keep);
  fsys_join (path, sizeof path, dir, leaf);
  fsys_join (tmp, sizeof tmp, dir, "new");
  /* Written under another name, then renamed: a preview half written (a
     power cut) is never taken for a whole one. */
  remove (tmp);
  if (i16 ? img_save_png16 (i16, tmp, e, sizeof e) : img_save_jpeg (img, tmp, PREVIEW_QUALITY, e, sizeof e))
    {
      snprintf (l->err, sizeof l->err, "Preview: %s", e);
      remove (tmp);
      return -1;
    }
  remove (path);
  if (rename (tmp, path))
    {
      snprintf (l->err, sizeof l->err, "Preview: can't rename it in %s", dir);
      remove (tmp);
      return -1;
    }
  fsys_settype (path, i16 ? FT_PNG : FT_JPEG);
  remove_others (o->id, dir, keep);    /* out of date ones (other noise levels of this one are kept) */
  return 1;
}

static int save_origin (library *l, const cat_origin *o, const rgb_image *img)
{
  return save_origin_noise (l, o, 0, img);
}

int lib_preview_save (library *l, cat_id original, const rgb_image *img)
{
  return lib_preview_save_noise (l, original, 0, img);
}

int lib_preview_save16_noise (library *l, cat_id original, int noise, const rgb16_image *img)
{
  cat_origin o;
  if (cat_origin_of (l->db, original, &o) != 1 || !lib_preview_wanted (l, o.format, o.path))
    return 0;
  return save_origin_any (l, &o, noise, NULL, img);
}

int lib_preview_save_noise (library *l, cat_id original, int noise, const rgb_image *img)
{
  cat_origin o;
  if (cat_origin_of (l->db, original, &o) != 1 || !lib_preview_wanted (l, o.format, o.path))
    return 0;
  return save_origin_noise (l, &o, noise, img);
}

/* One step: 1 a preview made, 0 working, -1 nothing left (or held). */
static int preview_step (library *l)
{
  if (l->pv_tg)
    {
      int r = thumbgen_step (l->pv_tg, ROWS_PER_STEP * 2);
      rgb_image img;
      rgb16_image i16;
      cat_origin o;
      if (r == 0)
        return 0;
      if (r > 0 && thumbgen_deep (l->pv_tg) && thumbgen_take16 (l->pv_tg, &i16) == 0)
        {
          if (cat_origin_of (l->db, l->pv_original, &o) == 1)
            r = save_origin_any (l, &o, 0, NULL, &i16);
          free (i16.rgb);
        }
      else if (r > 0 && thumbgen_take (l->pv_tg, &img) == 0)
        {
          /* Kept only if the original is still as it was when started. */
          if (cat_origin_of (l->db, l->pv_original, &o) == 1)
            r = save_origin (l, &o, &img);
          free (img.rgb);
        }
      else if (r < 0)
        snprintf (l->err, sizeof l->err, "Preview: %s", thumbgen_error (l->pv_tg));
      thumbgen_free (l->pv_tg);
      l->pv_tg = NULL;
      return r > 0;
    }
  if (l->pv_hold || l->pv_done || l->pv_mode == PREVIEWS_OFF)
    return -1;
  {
    int looked;
    for (looked = 0; looked < PREVIEW_LOOKS; looked++)
      {
        cat_origin o;
        char path[1300], e[200];
        if (cat_origin_below (l->db, l->pv_below, &o) != 1)
          {
            l->pv_done = 1;
            return -1;
          }
        l->pv_below = o.id;
        if (o.missing || !lib_preview_wanted (l, o.format, o.path) || find_origin (l, &o, path, sizeof path))
          continue;
        /* Upright as the Viewer shows it: a raw's orientation comes from the
           plug-in, as the catalogue has it after its thumbnail. */
        l->pv_tg = thumbgen_start_ex (o.path, NULL, PREVIEW_SIDE, o.orientation, THUMBGEN_DEEP, e, sizeof e);
        if (!l->pv_tg)
          {
            snprintf (l->err, sizeof l->err, "Preview of %s: %s", fsys_leaf (o.path), e);
            continue;
          }
        l->pv_original = o.id;
        snprintf (l->pv_leaf, sizeof l->pv_leaf, "%s", fsys_leaf (o.path));
        return 0;
      }
  }
  return 0;
}

thumbgen *lib_preview_adopt (library *l, cat_id original)
{
  thumbgen *t;
  if (!l || !l->pv_tg || l->pv_original != original)
    return NULL;
  t = l->pv_tg;
  l->pv_tg = NULL;
  return t;
}

int lib_previews_making (library *l)
{
  return l && (l->pv_tg != NULL || (!l->pv_done && l->pv_mode != PREVIEWS_OFF));
}

int lib_preview_now (library *l, char *leaf, size_t n)
{
  if (!l || !l->pv_tg)
    return 0;
  snprintf (leaf, n, "%s", l->pv_leaf);
  return 1;
}

int lib_preview_work (library *l, unsigned (*now) (void), unsigned deadline)
{
  int made = 0, first = 1;
  while (first || (int) (now () - deadline) < 0)
    {
      int r = preview_step (l);
      first = 0;
      if (r > 0)
        made++;
      if (r < 0)
        break;
      /* A raw is being developed by the plug-in in its task window: give
         it the computer rather than asking again and again. */
      if (r == 0 && l->pv_tg && rawjob_busy () && thumbgen_progress (l->pv_tg) == 0)
        break;
    }
  return made;
}

int lib_discard_previews (library *l, long long *bytes)
{
  char top[1100], dir[1100], path[1300], shard[8];
  int k, n = 0;
  /* One being made carries on (a raw's plug-in job can't be stopped). */
  *bytes = 0;
  fsys_join (top, sizeof top, l->root, "Previews");
  for (k = 0; k < 256; k++)
    {
      fsys_dir *d;
      fsys_entry e;
      char (*names)[40] = NULL;
      int m = 0, cap = 0, i;
      snprintf (shard, sizeof shard, "%02x", k);
      fsys_join (dir, sizeof dir, top, shard);
      if (!(d = fsys_opendir (dir)))
        continue;
      while (fsys_readdir (d, &e) == 1)
        {
          if (e.is_dir)
            continue;
          if (m == cap)
            {
              char (*nn)[40] = realloc (names, sizeof *names * (size_t) (cap = cap ? cap * 2 : 64));
              if (!nn)
                break;
              names = nn;
            }
          snprintf (names[m++], sizeof names[0], "%s", e.name);
          *bytes += e.size;
        }
      fsys_closedir (d);
      for (i = 0; i < m; i++)
        {
          fsys_join (path, sizeof path, dir, names[i]);
          if (remove (path) == 0)
            n++;
        }
      free (names);
    }
  memset (l->pv_shard_made, 0, sizeof l->pv_shard_made);
  lib_previews_changed (l);
  return n;
}

/* --- Where photos were taken: read from the files of photos imported
   before Lumen kept it (and of raw and plug-in photos, once the plug-in
   has said where their EXIF is). */

#define GEO_HEAD (256 * 1024)

static int geo_read_file (library *l, const cat_origin *o, img_info *info)
{
  FILE *f = fopen (o->path, "rb");
  size_t got;
  int fmt;
  memset (info, 0, sizeof *info);
  if (!f)
    return -1;
  got = fread (l->head, 1, HEAD_BYTES < GEO_HEAD ? HEAD_BYTES : GEO_HEAD, f);
  fmt = img_probe_named (l->head, got, o->path);
  if (fmt == IMG_JPEG)
    img_read_info (l->head, got, info);
  else if (fmt == IMG_RAW)
    img_read_raw_info (l->head, got, info);
  else if (fmt == IMG_FITS)
    {
      fits_hdr fh;
      char ferr[160];
      if (fits_read_header (f, &fh, ferr, sizeof ferr) == 0)
        {
          info->geo = fh.geo;
          info->lat = fh.lat;
          info->lon = fh.lon;
        }
    }
  else if (fmt == IMG_TIFF)
    {
      tiff_meta m;
      rewind (f);
      if (tiff_meta_read (f, &m) == 0)
        {
          if (m.exif)
            img_read_tiff_tags (m.exif, m.exif_len, info);
          tiff_meta_free (&m);
        }
    }
  /* A plug-in's photo (HEIF, CR3...): its EXIF where the plug-in said. */
  if (!(info->geo & GEO_POS) && o->exif_length > 8 && o->exif_length < 4L * 1024 * 1024)
    {
      unsigned char *tiff = malloc ((size_t) o->exif_length);
      if (tiff && fseek (f, (long) o->exif_offset, SEEK_SET) == 0
          && fread (tiff, 1, (size_t) o->exif_length, f) == (size_t) o->exif_length)
        {
          img_info t;
          memset (&t, 0, sizeof t);
          img_read_tiff_tags (tiff, (size_t) o->exif_length, &t);
          info->geo = t.geo;
          info->lat = t.lat;
          info->lon = t.lon;
          info->alt_mm = t.alt_mm;
          info->bearing = t.bearing;
        }
      free (tiff);
    }
  fclose (f);
  return 0;
}

int lib_geo_pending (library *l)
{
  return l && l->geo_more && !l->importing;
}

int lib_geo_step (library *l, unsigned (*now) (void), unsigned deadline)
{
  int found = 0, n = 0;
  if (!lib_geo_pending (l))
    return 0;
  cat_begin (l->db);
  do
    {
      cat_origin o;
      img_info info;
      int r = cat_geo_unread (l->db, &o);
      if (r <= 0)
        {
          l->geo_more = 0;
          break;
        }
      /* A file that can't be read (gone, or a disc not there): none now;
         it's read again if it is found (cat_relink). */
      if (o.missing || geo_read_file (l, &o, &info))
        cat_set_geo (l->db, o.id, NULL);
      else
        {
          cat_set_geo (l->db, o.id, &info);
          if (info.geo & GEO_POS)
            found++;
        }
      n++;
    }
  while ((int) (deadline - now ()) > 0 && n < 200);
  cat_commit (l->db);
  l->geo_found += found;
  return found;
}
