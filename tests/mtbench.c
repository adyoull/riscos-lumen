/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* mtbench: how long thumbnails and exports take on core 0 alone and on
   MWC's worker cores, outside the desktop's polling. For the Pi:
     *TaskWindow "Run mtbench <dir of JPEGs> <out dir> [what]" -quit
   what: t (thumbnails), e (exports), r (reading files only), c (computing
   only: no files, no SWIs), v (the Viewer's work on the first photo: one
   thread, then in bands on every core); default te. */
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
#include "../src/core/develop.h"
#include "../src/core/geometry.h"
#include "../src/core/sharpen.h"
#include "../src/core/denoise.h"
#include "../src/core/stack.h"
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

/* --- v: the Viewer's rendering, all on this thread and then in bands --- */
static develop *vdev;
static const uint16_t *vsrc;
static uint16_t *vgeo;
static uint32_t *vpx;
static int vw, vh;
static geom_plan vplan;

static void v_dev_band (void *ctx, int y0, int y1, int slot)
{
  (void) ctx; (void) slot;
  develop_rows (vdev, vsrc, vw, y0, y1, vpx, NULL);
}

static void v_geo_band (void *ctx, int y0, int y1, int slot)
{
  (void) ctx; (void) slot;
  geom_rows (&vplan, vsrc, vgeo, y0, y1);
}

static unsigned char *load_jpeg (const char *path, int *w, int *h)
{
  struct jpeg_decompress_struct c;
  struct jpeg_error_mgr err;
  FILE *f = fopen (path, "rb");
  unsigned char *rgb;
  if (!f)
    return NULL;
  c.err = jpeg_std_error (&err);
  jpeg_create_decompress (&c);
  jpeg_stdio_src (&c, f);
  jpeg_read_header (&c, TRUE);
  c.out_color_space = JCS_RGB;
  jpeg_start_decompress (&c);
  *w = (int) c.output_width;
  *h = (int) c.output_height;
  rgb = malloc ((size_t) *w * *h * 3);
  while (rgb && c.output_scanline < c.output_height)
    {
      JSAMPROW row = rgb + (size_t) c.output_scanline * *w * 3;
      jpeg_read_scanlines (&c, &row, 1);
    }
  jpeg_finish_decompress (&c);
  jpeg_destroy_decompress (&c);
  fclose (f);
  return rgb;
}

static void viewer (void)
{
  int w, h, hw, hh, pass, x, y;
  unsigned char *rgb = nfiles ? load_jpeg (files[0], &w, &h) : NULL;
  uint16_t *lin, *half;
  uint32_t *keep[2][4] = { { NULL } };
  recipe r;
  dev_lummap *m = malloc (sizeof *m);
  if (!rgb || !m)
    {
      printf ("v: no photo\n");
      return;
    }
  hw = w / 2;
  hh = h / 2;
  lin = malloc ((size_t) w * h * 6);
  half = malloc ((size_t) hw * hh * 6);
  vgeo = malloc ((size_t) w * h * 6);
  vdev = malloc (sizeof *vdev);
  dev_to_linear (rgb, lin, (size_t) w * h);
  for (y = 0; y < hh; y++)
    for (x = 0; x < hw; x++)
      memcpy (half + ((size_t) y * hw + x) * 3, lin + ((size_t) y * 2 * w + x * 2) * 3, 6);
  recipe_default (&r);
  recipe_set (&r, P_EV, 0.3f);
  recipe_set (&r, P_CONTRAST, 15);
  recipe_set (&r, P_SATURATION, 10);
  recipe_set (&r, P_SHADOWS, 30);
  recipe_set (&r, P_VIG_AMOUNT, -20);
  recipe_set (&r, P_ANGLE, 2);
  develop_prepare (vdev, &r);
  if (develop_needs_mask (vdev))
    {
      dev_lummap_lin (m, lin, w, h);
      develop_mask (vdev, m, NULL, w, h);
    }
  printf ("v: %s, %d x %d (half %d x %d)\n", files[0], w, h, hw, hh);
  for (pass = 0; pass < 2; pass++)
    {
      double t0, t[6];
      int k;
      mt_bands_switch (pass);
      for (k = 0; k < 4; k++)
        keep[pass][k] = malloc ((k < 2 ? (size_t) hw * hh : (size_t) w * h) * 4);
      /* half: develop, sharpen, noise reduction (as when a slider moves) */
      vsrc = half; vw = hw; vh = hh; vpx = keep[pass][0];
      develop_region (vdev, hw, hh, 0, 0);
      t0 = now_s ();
      mt_bands (v_dev_band, NULL, 0, hh, 8);
      t[0] = now_s () - t0;
      t0 = now_s ();
      sharpen32 (vpx, hw, hh, 60, 1.0);
      t[1] = now_s () - t0;
      memcpy (keep[pass][1], vpx, (size_t) hw * hh * 4);
      t0 = now_s ();
      denoise32 (keep[pass][1], hw, hh, 30, 40, 0.5);
      t[2] = now_s () - t0;
      /* full: geometry (straightened 2 degrees), develop, sharpen */
      geom_plan_make (&vplan, &r, w, h, 1, 0, 0);
      vsrc = lin; vw = vplan.ow; vh = vplan.oh;
      t0 = now_s ();
      mt_bands (v_geo_band, NULL, 0, vplan.oh, 8);
      t[3] = now_s () - t0;
      vsrc = vgeo; vpx = keep[pass][2];
      develop_region (vdev, vw, vh, 0, 0);
      t0 = now_s ();
      mt_bands (v_dev_band, NULL, 0, vh, 8);
      t[4] = now_s () - t0;
      memcpy (keep[pass][3], vpx, (size_t) vw * vh * 4);
      t0 = now_s ();
      sharpen32 (keep[pass][3], vw, vh, 60, 2.0);
      t[5] = now_s () - t0;
      printf ("v: %s: half develop %.3f s, sharpen %.3f s, noise %.3f s; full straighten %.3f s, develop %.3f s, sharpen %.3f s; all %.2f s\n",
              pass ? "in bands" : "one thread", t[0], t[1], t[2], t[3], t[4], t[5], t[0] + t[1] + t[2] + t[3] + t[4] + t[5]);
    }
  {
    int same = 1, k;
    for (k = 0; k < 4; k++)
      same &= memcmp (keep[0][k], keep[1][k], (k < 2 ? (size_t) hw * hh : (size_t) vplan.ow * vplan.oh) * 4) == 0;
    printf ("v: the same pixels both ways: %s\n", same ? "yes" : "NO");
    for (k = 0; k < 4; k++)
      {
        free (keep[0][k]);
        free (keep[1][k]);
      }
  }
  mt_bands_switch (1);
  free (rgb); free (lin); free (half); free (vgeo); free (vdev); free (m);
}

/* --- f: FITS pictures as the Viewer opens them (at most 1600 pixels, kept
   linear), a change of stretch (made again, then developed and
   sharpened), and one full-size 16-bit TIFF export each, all on this
   thread and then in bands --- */
static void fits_one (const char *path, const char *outdir, int k)
{
  int pass;
  double t[2][5];
  uint32_t *keep[2] = { NULL, NULL };
  int kw = 0, kh = 0;
  for (pass = 0; pass < 2; pass++)
    {
      char err[300], out[1100], leaf[16];
      thumbgen *tg;
      fits_linear fl;
      rgb16_image img;
      uint16_t *lin, *hl;
      int w, h, hw, hh, x, y, r;
      double t0;
      recipe rc;
      export_opts o;
      exporter *e;
      mt_bands_switch (pass);
      /* open, as the Viewer does */
      t0 = now_s ();
      tg = thumbgen_start_ex (path, NULL, 1600, 1, THUMBGEN_DEEP, err, sizeof err);
      if (!tg)
        {
          printf ("f: %s: %s\n", path, err);
          return;
        }
      while ((r = thumbgen_step (tg, 64)) == 0)
        ;
      if (r < 0 || thumbgen_take_fits (tg, &fl))
        {
          printf ("f: %s: %s\n", path, r < 0 ? thumbgen_error (tg) : "not FITS");
          thumbgen_free (tg);
          return;
        }
      thumbgen_free (tg);
      t[pass][0] = now_s () - t0;
      /* the stretch changed: made again, to linear, the half-size copy, the H&S map */
      t0 = now_s ();
      { fits_look lk_ = { 1.4, 0.1, 0, 0, 0, 0 }; thumbgen_fits_render16 (&fl, &lk_, &img); }
      w = img.w; h = img.h; hw = w / 2; hh = h / 2;
      lin = malloc ((size_t) w * h * 6);
      hl = malloc ((size_t) hw * hh * 6);
      dev16_to_linear (img.rgb, lin, (size_t) w * h);
      free (img.rgb);
      for (y = 0; y < hh; y++)
        for (x = 0; x < hw; x++)
          memcpy (hl + ((size_t) y * hw + x) * 3, lin + ((size_t) y * 2 * w + x * 2) * 3, 6);
      t[pass][1] = now_s () - t0;
      /* developed (with shadows: the map) and sharpened, full proxy */
      t0 = now_s ();
      recipe_default (&rc);
      recipe_set (&rc, P_SHADOWS, 30);
      recipe_set (&rc, P_CONTRAST, 15);
      recipe_set (&rc, P_SATURATION, 20);
      if (!vdev)
        vdev = malloc (sizeof *vdev);
      develop_prepare (vdev, &rc);
      if (develop_needs_mask (vdev))
        {
          dev_lummap *m = malloc (sizeof *m);
          dev_lummap_lin (m, lin, w, h);
          develop_mask (vdev, m, NULL, w, h);
          free (m);
        }
      develop_region (vdev, w, h, 0, 0);
      vsrc = lin; vw = w; vh = h;
      vpx = keep[pass] = malloc ((size_t) w * h * 4);
      mt_bands (v_dev_band, NULL, 0, h, 8);
      sharpen32 (vpx, w, h, 60, 1.0);
      t[pass][2] = now_s () - t0;
      kw = w; kh = h;
      free (lin);
      free (hl);
      fits_linear_free (&fl);
      /* full size, as 100% and export read it */
      t0 = now_s ();
      tg = thumbgen_start_ex (path, NULL, 0, 1, THUMBGEN_DEEP, err, sizeof err);
      while (tg && (r = thumbgen_step (tg, 64)) == 0)
        ;
      thumbgen_free (tg);
      t[pass][3] = now_s () - t0;
      /* an export: 16-bit TIFF with the same look, sharpened */
      memset (&o, 0, sizeof o);
      o.format = EXPORT_TIFF;
      o.bits16 = 1;
      o.out_sharpen = EXPORT_SHARP_STANDARD;
      snprintf (leaf, sizeof leaf, "F%d%d", k, pass);
      fsys_join (out, sizeof out, outdir, leaf);
      t0 = now_s ();
      e = export_start (path, 0, 0, 1, &rc, out, &o, err, sizeof err);
      while (e && (r = export_step (e, 64)) == 0)
        ;
      if (!e || r < 0)
        printf ("f: export: %s\n", e ? export_error (e) : err);
      export_free (e);
      t[pass][4] = now_s () - t0;
    }
  mt_bands_switch (1);
  printf ("f: %s, %d x %d shown\n", path, kw, kh);
  for (pass = 0; pass < 2; pass++)
    printf ("f:   %s: open %.2f s, stretch changed %.3f s, develop+sharpen %.3f s; full size read %.2f s, 16-bit TIFF export %.2f s\n",
            pass ? "in bands  " : "one thread", t[pass][0], t[pass][1], t[pass][2], t[pass][3], t[pass][4]);
  printf ("f:   the same pixels both ways: %s\n", keep[0] && keep[1] && memcmp (keep[0], keep[1], (size_t) kw * kh * 4) == 0 ? "yes" : "NO");
  free (keep[0]);
  free (keep[1]);
}

static void fits_bench (const char *outdir)
{
  int k;
  for (k = 0; k < nfiles; k++)
    fits_one (files[k], outdir, k);
}

/* --- x: one export of the first photo, full size, with noise reduction,
   sharpening and straightening, all on this thread and then in bands --- */
static void one_export (const char *outdir)
{
  int pass, bits, vw0 = 0, vh0 = 0;
  unsigned char *probe = nfiles ? load_jpeg (files[0], &vw0, &vh0) : NULL;
  free (probe);
  for (bits = 0; bits < 2; bits++)
    {
      char out[2][1100];
      double t[2];
      for (pass = 0; pass < 2; pass++)
        {
          recipe r;
          export_opts o;
          char err[300];
          exporter *e;
          int k;
          double t0;
          recipe_default (&r);
          recipe_set (&r, P_SHARPEN, 80);
          recipe_set (&r, P_NOISE_LUM, 30);
          recipe_set (&r, P_NOISE_COL, 30);
          recipe_set (&r, P_ANGLE, 1.5f);
          recipe_set (&r, P_SHADOWS, 30);
          memset (&o, 0, sizeof o);
          o.format = bits ? EXPORT_TIFF : EXPORT_PNG;
          o.out_sharpen = EXPORT_SHARP_STANDARD;
          o.bits16 = bits;
          {
            char leaf[8];
            snprintf (leaf, sizeof leaf, "X%d%d", bits, pass);
            fsys_join (out[pass], sizeof out[0], outdir, leaf);
          }
          mt_bands_switch (pass);
          t0 = now_s ();
          e = export_start (files[0], vw0, vh0, 1, &r, out[pass], &o, err, sizeof err);
          if (!e)
            {
              printf ("x: %s\n", err);
              return;
            }
          while ((k = export_step (e, 64)) == 0)
            ;
          t[pass] = now_s () - t0;
          if (k < 0)
            printf ("x: %s\n", export_error (e));
          export_free (e);
        }
      mt_bands_switch (1);
      {
        FILE *a = fopen (out[0], "rb"), *b = fopen (out[1], "rb");
        int same = a && b, ca, cb;
        while (same && (ca = getc (a)) != EOF)
          same = (cb = getc (b)) == ca;
        if (same && b)
          same = getc (b) == EOF;
        if (a) fclose (a);
        if (b) fclose (b);
        printf ("x: one export (%s, noise, sharpen, straighten): one thread %.2f s, in bands %.2f s; the same file: %s\n",
                bits ? "16-bit TIFF" : "8-bit PNG", t[0], t[1], same ? "yes" : "NO");
      }
    }
}

/* p: the Viewer's work (as v) while every job worker is kept busy, as
   when thumbnails are being made; with MWC 1.17+ the band helpers run at
   +4 and the job workers at -4 (*Set Lumen$NoPriority 1 to compare). */
static volatile unsigned busy_sink;

static void busy_work (void *arg, mt_job *self)
{
  unsigned x = 1;
  (void) arg;
  while (!mt_stopping (self))
    {
      int k;
      for (k = 0; k < 100000; k++)
        x = x * 1664525u + 1013904223u;
      busy_sink = x;
    }
}

static void viewer_busy (int workers)
{
  mt_job *j[MT_MAX];
  int k, pj, pb;
  mt_priorities (&pj, &pb);
  for (k = 0; k < workers && k < MT_MAX; k++)
    j[k] = mt_run (busy_work, NULL, NULL);
  usleep (200000);
  printf ("p: %d job workers kept busy (priorities: jobs %d, bands %d)\n", workers, pj, pb);
  viewer ();
  for (k = 0; k < workers && k < MT_MAX; k++)
    if (j[k])
      mt_free (j[k]);
}

/* s: the directory's frames stacked (names starting Light, Dark, Flat,
   Bias), on core 0 alone and then shared out across the cores. */
static unsigned stk_clock (void)
{
  return (unsigned) (now_s () * 100);
}

static void stack_bench (const char *outdir, int first)
{
  const char *l[MAXF], *d[MAXF], *fl[MAXF], *b[MAXF];
  int nl = 0, nd = 0, nf = 0, nb = 0, k, pass;
  for (k = 0; k < nfiles; k++)
    {
      const char *leaf = fsys_leaf (files[k]);
      if (!strncmp (leaf, "Light", 5)) l[nl++] = files[k];
      else if (!strncmp (leaf, "Dark", 4)) d[nd++] = files[k];
      else if (!strncmp (leaf, "Flat", 4)) fl[nf++] = files[k];
      else if (!strncmp (leaf, "Bias", 4)) b[nb++] = files[k];
    }
  printf ("s: %d lights, %d darks, %d flats, %d bias\n", nl, nd, nf, nb);
  for (pass = first; pass < 2; pass++)
    {
      char out[1100], err[600], sum[800];
      stack_job *j;
      double t0;
      int r;
      fsys_join (out, sizeof out, outdir, pass ? "StackMT" : "Stack0");
      mt_bands_switch (pass);
      t0 = now_s ();
      j = stack_start_ex (l, nl, d, nd, fl, nf, b, nb, out, "mtbench", err, sizeof err);
      if (!j)
        {
          printf ("s: %s\n", err);
          return;
        }
      while ((r = stack_step (j, stk_clock, stk_clock () + 50)) == 0)
        ;
      stack_summary (j, sum, sizeof sum);
      printf ("s: %s: %.2f s: %s\n", pass ? "shared out" : "core 0 alone", now_s () - t0, r == 1 ? sum : stack_error (j));
      stack_free (j);
    }
  mt_bands_switch (1);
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
  if (strchr (what, 'v'))
    viewer ();
  if (strchr (what, 'x'))
    one_export (argv[2]);
  if (strchr (what, 'p') && w)
    viewer_busy (w);
  if (strchr (what, 'f'))
    fits_bench (argv[2]);
  if (strchr (what, 's'))
    stack_bench (argv[2], what[1] == '1');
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
