/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* mtbench: how long thumbnails and exports take on core 0 alone and on
   MWC's worker cores, outside the desktop's polling. For the Pi:
     *TaskWindow "Run mtbench <dir of JPEGs> <out dir> [what]" -quit
   what: t (thumbnails), e (exports), r (reading files only), c (computing
   only: no files, no SWIs); default te. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../src/core/mt.h"
#include "../src/core/thumbgen.h"
#include "../src/core/export.h"
#include "../src/core/recipe.h"
#include "../src/core/fsys.h"
#include <jpeglib.h>

#define MAXF 64

static char files[MAXF][1024];
static int nfiles;
static int no_write;                   /* d: thumbnails taken, not written */

static double now_s (void)
{
  struct timespec t;
  clock_gettime (CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

typedef struct
{
  thumbgen *tg;
  int r;
  double t0, t1;
  unsigned char *jpg;                  /* made in memory on the worker, written by the main thread (as Lumen) */
  unsigned long jlen;
  char dst[1100];
} tjob;

static void thumb_work (void *arg, mt_job *self)
{
  tjob *j = arg;
  (void) self;
  j->t0 = now_s ();
  while ((j->r = thumbgen_step (j->tg, 64)) == 0)
    ;
  if (j->r > 0 && !no_write)
    {
      rgb_image img;
      char e[200];
      if (thumbgen_take (j->tg, &img) == 0)
        {
          img_encode_jpeg (&img, 85, &j->jpg, &j->jlen, e, sizeof e);
          free (img.rgb);
        }
    }
  j->t1 = now_s ();
}

typedef struct
{
  const char *path;
  long bytes;
  double t0, t1;
} rjob;

static void read_work (void *arg, mt_job *self)
{
  rjob *j = arg;
  FILE *f = fopen (j->path, "rb");
  static char sink[MT_MAX + 1][65536];
  char *buf = sink[0];
  size_t got;
  (void) self;
  j->t0 = now_s ();
  j->bytes = 0;
  if (f)
    {
      fsys_entry fe;
      mt_file_buffer (f, fsys_stat (j->path, &fe) == 0 ? fe.size : 0, 0);   /* as Lumen does */
      while ((got = fread (buf, 1, 65536, f)) > 0)
        j->bytes += (long) got;
      fclose (f);
    }
  j->t1 = now_s ();
}

static void thumbs (int workers, const char *out)
{
  double t = now_s ();
  int k, next = 0, ndone = 0;
  tjob jobs[MAXF];
  mt_job *mj[MAXF];
  char dst[1100], err[200];
  memset (mj, 0, sizeof mj);
  if (!workers)
    {
      for (k = 0; k < nfiles; k++)
        {
          { char leaf[8]; snprintf (leaf, sizeof leaf, "T%02d", k); fsys_join (dst, sizeof dst, out, leaf); }
          jobs[k].tg = thumbgen_start (files[k], dst, 256, 1, err, sizeof err);
          while (jobs[k].tg && thumbgen_step (jobs[k].tg, 64) == 0)
            ;
          thumbgen_free (jobs[k].tg);
        }
      printf ("thumbnails, core 0 alone: %d in %.2f s\n", nfiles, now_s () - t);
      return;
    }
  while (ndone < nfiles)
    {
      int running = 0;
      for (k = 0; k < next; k++)
        if (mj[k])
          {
            if (mt_done (mj[k]))
              {
                char e[200];
                mt_free (mj[k]);
                mj[k] = NULL;
                if (jobs[k].jpg)
                  img_write_file (jobs[k].dst, jobs[k].jpg, jobs[k].jlen, e, sizeof e);
                free (jobs[k].jpg);
                thumbgen_free (jobs[k].tg);
                ndone++;
              }
            else
              running++;
          }
      while (running < workers && next < nfiles)
        {
          { char leaf[8]; snprintf (leaf, sizeof leaf, "U%02d", next); fsys_join (dst, sizeof dst, out, leaf); }
          snprintf (jobs[next].dst, sizeof jobs[next].dst, "%s", dst);
          jobs[next].jpg = NULL;
          jobs[next].tg = thumbgen_start_ex (files[next], NULL, 256, 1, THUMBGEN_PRELOAD, err, sizeof err);
          while (jobs[next].tg && thumbgen_loading (jobs[next].tg) && thumbgen_step (jobs[next].tg, 64) == 0)
            ;                            /* read into memory here, as Lumen does (a slice a step) */
          if (!jobs[next].tg || !(mj[next] = mt_run (thumb_work, &jobs[next], NULL)))
            {
              printf ("can't start %s: %s\n", files[next], err);
              thumbgen_free (jobs[next].tg);
              ndone++;
            }
          else
            running++;
          next++;
        }
      usleep (1000);
    }
  printf ("thumbnails, %d workers: %d in %.2f s; each on its worker:", workers, nfiles, now_s () - t);
  for (k = 0; k < nfiles && k < 8; k++)
    printf (" %.2f", jobs[k].t1 - jobs[k].t0);
  printf (" s\n");
}

static const char *info_out;          /* MWCInfo snapshots go to <info_out>.A and .B */

static void mwcinfo (const char *suffix)
{
#ifdef __riscos
  char cmd[1200];
  if (!info_out)
    return;
  snprintf (cmd, sizeof cmd, "MWCInfo { > %s%s }", info_out, suffix);
  system (cmd);
#else
  (void) suffix;
#endif
}

static void reads (int workers)
{
  double t;
  if (workers)
    mwcinfo ("A");
  t = now_s ();
  int k, next = 0, ndone = 0;
  rjob jobs[MAXF];
  mt_job *mj[MAXF];
  memset (mj, 0, sizeof mj);
  for (k = 0; k < nfiles; k++)
    jobs[k].path = files[k];
  if (!workers)
    {
      for (k = 0; k < nfiles; k++)
        read_work (&jobs[k], NULL);
      printf ("reading, core 0 alone: %d files in %.2f s\n", nfiles, now_s () - t);
      return;
    }
  while (ndone < nfiles)
    {
      int running = 0;
      for (k = 0; k < next; k++)
        if (mj[k])
          {
            if (mt_done (mj[k]))
              {
                mt_free (mj[k]);
                mj[k] = NULL;
                ndone++;
              }
            else
              running++;
          }
      while (running < workers && next < nfiles)
        {
          mj[next] = mt_run (read_work, &jobs[next], NULL);
          next++;
          running++;
        }
      usleep (1000);
    }
  printf ("reading, %d workers: %d files in %.2f s; each:", workers, nfiles, now_s () - t);
  mwcinfo ("B");
  for (k = 0; k < nfiles && k < 8; k++)
    printf (" %.2f", jobs[k].t1 - jobs[k].t0);
  printf (" s\n");
}

static void exports (int workers, const char *out)
{
  double t = now_s ();
  int k, next = 0, ndone = 0;
  export_bg *bg[MAXF];
  export_opts o;
  recipe r;
  char dst[1100], err[300];
  memset (&o, 0, sizeof o);
  o.format = EXPORT_JPEG;
  o.quality = 90;
  recipe_default (&r);
  memset (bg, 0, sizeof bg);
  if (!workers)
    {
      for (k = 0; k < nfiles; k++)
        {
          exporter *e;
          { char leaf[8]; snprintf (leaf, sizeof leaf, "E%02d", k); fsys_join (dst, sizeof dst, out, leaf); }
          e = export_start (files[k], 0, 0, 1, &r, dst, &o, err, sizeof err);
          while (e && export_step (e, 32) == 0)
            ;
          export_free (e);
        }
      printf ("exports, core 0 alone: %d in %.2f s\n", nfiles, now_s () - t);
      return;
    }
  while (ndone < nfiles)
    {
      int running = 0;
      for (k = 0; k < next; k++)
        if (bg[k])
          {
            if (export_bg_done (bg[k]))
              {
                export_bg_free (bg[k]);
                bg[k] = NULL;
                ndone++;
              }
            else
              running++;
          }
      while (running < workers && next < nfiles)
        {
          exporter *e;
          { char leaf[8]; snprintf (leaf, sizeof leaf, "F%02d", next); fsys_join (dst, sizeof dst, out, leaf); }
          e = export_start (files[next], 0, 0, 1, &r, dst, &o, err, sizeof err);
          if (!e || !(bg[next] = export_in_background (e)))
            {
              printf ("can't start %s: %s\n", files[next], err);
              export_free (e);
              ndone++;
            }
          else
            running++;
          next++;
        }
      usleep (1000);
    }
  printf ("exports, %d workers: %d in %.2f s\n", workers, nfiles, now_s () - t);
}

/* --- computing only: the same work on core 0 and on a worker */
typedef struct
{
  int kind;                            /* 0 ALU loop, 1 reading memory, 2 decoding a JPEG in memory */
  const unsigned char *mem;
  size_t len;
  unsigned long long sum;
  double t0, t1;
} cjob;

static void compute (void *arg, mt_job *self)
{
  cjob *j = arg;
  (void) self;
  j->t0 = now_s ();
  if (j->kind == 0)
    {
      unsigned x = 1, i;
      for (i = 0; i < 200000000u; i++)
        x = x * 1664525u + 1013904223u;
      j->sum = x;
    }
  else if (j->kind == 1)
    {
      size_t i, r;
      unsigned long long t = 0;
      for (r = 0; r < 4; r++)
        for (i = 0; i < j->len; i += 4)
          t += *(const unsigned *) (j->mem + i);
      j->sum = t;
    }
  else
    {
      struct jpeg_decompress_struct c;
      struct jpeg_error_mgr e;
      unsigned char *img;
      c.err = jpeg_std_error (&e);
      jpeg_create_decompress (&c);
      jpeg_mem_src (&c, j->mem, (unsigned long) j->len);
      jpeg_read_header (&c, TRUE);
      jpeg_start_decompress (&c);
      img = malloc ((size_t) c.output_width * c.output_components * c.output_height);
      while (img && c.output_scanline < c.output_height)
        {
          unsigned char *row = img + (size_t) c.output_scanline * c.output_width * c.output_components;
          jpeg_read_scanlines (&c, &row, 1);
        }
      jpeg_finish_decompress (&c);
      jpeg_destroy_decompress (&c);
      j->sum = img ? img[1000] : 0;
      free (img);
    }
  j->t1 = now_s ();
}

static void computes (void)
{
  static const char *const names[3] = { "ALU loop (200M)", "reading 64 MB x4", "JPEG 12 MP decode from memory" };
  unsigned char *big = malloc (64u << 20), *jpg = NULL;
  size_t jlen = 0;
  int kind, k;
  FILE *f = fopen (files[0], "rb");
  if (f)
    {
      fseek (f, 0, SEEK_END);
      jlen = (size_t) ftell (f);
      fseek (f, 0, SEEK_SET);
      jpg = malloc (jlen);
      if (jpg && fread (jpg, 1, jlen, f) != jlen)
        jlen = 0;
      fclose (f);
    }
  if (big)
    memset (big, 1, 64u << 20);
  for (kind = 0; kind < 3; kind++)
    {
      cjob c[MT_MAX];
      mt_job *mj[MT_MAX];
      double t;
      int n = mt_workers ();
      memset (c, 0, sizeof c);
      for (k = 0; k < MT_MAX; k++)
        {
          c[k].kind = kind;
          c[k].mem = kind == 1 ? big : jpg;
          c[k].len = kind == 1 ? (64u << 20) : jlen;
        }
      if ((kind == 1 && !big) || (kind == 2 && !jlen))
        continue;
      compute (&c[0], NULL);
      printf ("%s: core 0 %.2f s", names[kind], c[0].t1 - c[0].t0);
      if (n)
        {
          mj[0] = mt_run (compute, &c[0], NULL);
          while (mj[0] && !mt_done (mj[0]))
            usleep (2000);
          mt_free (mj[0]);
          printf (", one worker %.2f s", c[0].t1 - c[0].t0);
          t = now_s ();
          for (k = 0; k < n; k++)
            mj[k] = mt_run (compute, &c[k], NULL);
          for (k = 0; k < n; k++)
            {
              while (mj[k] && !mt_done (mj[k]))
                usleep (2000);
              mt_free (mj[k]);
            }
          printf (", %d workers at once %.2f s (each", n, now_s () - t);
          for (k = 0; k < n; k++)
            printf (" %.2f", c[k].t1 - c[k].t0);
          printf (")");
        }
      printf ("\n");
    }
  free (big);
  free (jpg);
}

int main (int argc, char **argv)
{
  fsys_dir *d;
  fsys_entry e;
  const char *what = argc > 3 ? argv[3] : "te";
  int w;
  if (argc < 3)
    {
      printf ("mtbench <dir of JPEGs> <out dir> [t|e|r]\n");
      return 1;
    }
  w = mt_start (-1);
  printf ("mtbench: %d worker threads%s%s\n", w, w ? "" : ": ", w ? "" : mt_why_not ());
  if (!(d = fsys_opendir (argv[1])))
    {
      printf ("can't read %s\n", argv[1]);
      return 1;
    }
  while (nfiles < MAXF && fsys_readdir (d, &e) == 1)
    if (!e.is_dir)
      fsys_join (files[nfiles++], sizeof files[0], argv[1], e.name);
  fsys_closedir (d);
  fsys_mkdirs (argv[2]);
  printf ("%d files\n", nfiles);
  if (argc > 4)
    info_out = argv[4];
  if (strchr (what, 'c'))
    computes ();
  if (strchr (what, 'r'))
    {
      reads (0);
      if (w)
        reads (w);
    }
  if (strchr (what, 'd'))
    {
      no_write = 1;
      printf ("(d: thumbnails not written)\n");
      if (w)
        {
          mwcinfo ("A");
          thumbs (1, argv[2]);
          mwcinfo ("B");
        }
      no_write = 0;
    }
  if (strchr (what, 't'))
    {
      thumbs (0, argv[2]);
      if (w)
        thumbs (w, argv[2]);
      if (w > 1)
        thumbs (1, argv[2]);
    }
  if (strchr (what, 'e'))
    {
      exports (0, argv[2]);
      if (w)
        exports (w, argv[2]);
    }
  return 0;
}
