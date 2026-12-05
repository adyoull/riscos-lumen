/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* LumenRaw: Lumen's raw plug-in. A small program built on LibRaw that
   Lumen runs in the background (in a task window) for each raw file job:

     LumenRaw thumb  SRC IMAGE INFO          the camera's embedded preview
     LumenRaw decode SRC IMAGE INFO MAXSIDE [NOISE [QUALITY [MEMORY [DEPTH]]]]
                                             the raw developed to sRGB
     LumenRaw cfa    SRC FITS INFO           the sensor's own data, for stacking

   IMAGE is a JPEG (an embedded preview as the camera made it) or a binary
   PPM (P6, sRGB: 8 bits, or 16 big-endian if DEPTH is 16). INFO is text, one "key=value" a line: the
   picture's size before turning, its EXIF orientation, camera, exposure,
   lens and date; or "error=..." if the file couldn't be read. Both are
   written under a temporary name and renamed when complete, INFO first,
   so Lumen sees either nothing or a whole file.

   decode develops at half size (LibRaw's 2x2 binning, fast) when that is
   still at least MAXSIDE on the longer side, and in full otherwise. The
   camera's white balance and colour matrix are used; the picture is not
   turned (Lumen turns it, by the orientation in INFO). NOISE: noise
   reduction before demosaicing (0-2). QUALITY: 0 the best demosaicing
   (AHD), 1 faster (PPG: about three times quicker in all, a little less
   clean on the finest detail); Lumen asks for 1 for the Viewer's 100%
   and loupe, 0 for exports. MEMORY 1: the picture may be handed over in
   memory (handover.h). The raw file is read into memory in one go, not a
   few KB at a time, which is much quicker from an SD card or a network.

   Copyright (C) 2026 Andrew Youll. LibRaw is used under the GNU LGPL 2.1
   (see Licence); this program's source is in Lumen's source, plugins.libraw. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include "libraw/libraw.h"
#include "../handover.h"
#ifdef _OPENMP
#include <omp.h>
#endif
#ifdef __riscos
#include <unixlib/local.h>
int __riscosify_control = __RISCOSIFY_NO_PROCESS;   /* paths are RISC OS paths, unchanged */
#endif

static void tmpname (char *out, size_t n, const char *path)
{
  snprintf (out, n, "%s_t", path);
}

static int finish (const char *tmp, const char *path)
{
  remove (path);
  return rename (tmp, path);
}

static int write_info (const char *path, const char *text)
{
  char tmp[1100];
  FILE *f;
  tmpname (tmp, sizeof tmp, path);
  f = fopen (tmp, "w");
  if (!f)
    return -1;
  fputs (text, f);
  if (fclose (f))
    return -1;
  return finish (tmp, path);
}

static int fail (const char *info, const char *what, int code)
{
  char t[400];
  snprintf (t, sizeof t, "error=%s%s%s\n", what, code ? ": " : "", code ? libraw_strerror (code) : "");
  write_info (info, t);
  return 1;
}

/* LibRaw's flip (0, 3 180, 5 90 anticlockwise, 6 90 clockwise) as EXIF's. */
static int exif_orientation (int flip)
{
  switch (flip)
    {
    case 3: return 3;
    case 5: return 8;
    case 6: return 6;
    }
  return 1;
}

/* The lens: its name (EXIF's, else the maker's notes'), its shortest and
   longest focal length and widest aperture (0 when not known). */
static const char *lens_name (LibRaw &r)
{
  const libraw_lensinfo_t &l = r.imgdata.lens;
  if (l.Lens[0])
    return l.Lens;
  if (l.makernotes.Lens[0])
    return l.makernotes.Lens;
  return "";
}

static double lens_min (LibRaw &r)
{
  const libraw_lensinfo_t &l = r.imgdata.lens;
  return l.MinFocal > 0 ? l.MinFocal : l.makernotes.MinFocal > 0 ? l.makernotes.MinFocal : 0;
}

static double lens_max (LibRaw &r)
{
  const libraw_lensinfo_t &l = r.imgdata.lens;
  return l.MaxFocal > 0 ? l.MaxFocal : l.makernotes.MaxFocal > 0 ? l.makernotes.MaxFocal : 0;
}

static double lens_ap (LibRaw &r)
{
  const libraw_lensinfo_t &l = r.imgdata.lens;
  return l.MaxAp4MinFocal > 0 ? l.MaxAp4MinFocal : l.makernotes.MaxAp4MinFocal > 0 ? l.makernotes.MaxAp4MinFocal : 0;
}

static void describe (LibRaw &r, char *t, size_t n)
{
  const libraw_iparams_t &ip = r.imgdata.idata;
  const libraw_imgother_t &o = r.imgdata.other;
  char when[32] = "";
  if (o.timestamp > 0)
    {
      time_t ts = o.timestamp;
      struct tm *tm = gmtime (&ts);      /* LibRaw reads the camera's local time as if UTC */
      if (tm)
        strftime (when, sizeof when, "%Y:%m:%d %H:%M:%S", tm);
    }
  snprintf (t, n,
            "width=%d\nheight=%d\norientation=%d\nmake=%s\nmodel=%s\niso=%.0f\nexposure=%g\n"
            "fnumber=%g\nfocal=%g\ntaken=%s\nlens=%s\nlensspec=%g %g %g\nfocal35=%d\n",
            r.imgdata.sizes.width, r.imgdata.sizes.height, exif_orientation (r.imgdata.sizes.flip),
            ip.make, ip.model, o.iso_speed, o.shutter, o.aperture, o.focal_len, when,
            lens_name (r), lens_min (r), lens_max (r), lens_ap (r), (int) r.imgdata.lens.FocalLengthIn35mmFormat);
}

/* The whole raw file in memory (decode reads all of it anyway): one read,
   not LibRaw's few KB at a time. NULL if it can't be. */
static unsigned char *whole_file (const char *src, size_t *n)
{
  FILE *f = fopen (src, "rb");
  long l;
  unsigned char *b = NULL;
  if (!f)
    return NULL;
  if (fseek (f, 0, SEEK_END) == 0 && (l = ftell (f)) > 0 && fseek (f, 0, SEEK_SET) == 0
      && (b = (unsigned char *) malloc ((size_t) l)) != NULL)
    {
      if (fread (b, 1, (size_t) l, f) != (size_t) l)
        {
          free (b);
          b = NULL;
        }
      else
        *n = (size_t) l;
    }
  fclose (f);
  return b;
}

/* Develops the opened raw and hands the picture over (a PPM, or in
   memory if asked for and it can be). */
static int develop (LibRaw &r, const char *image, const char *info, int memory, int bits16)
{
  int rc;
  libraw_processed_image_t *mem;
  if (bits16)
    r.imgdata.params.output_bps = 16;  /* the same picture, 65536 levels (Lumen 0.0.46 asks) */
  if ((rc = r.unpack ()) != LIBRAW_SUCCESS)
    return fail (info, "can't unpack the raw data", rc);
  if ((rc = r.dcraw_process ()) != LIBRAW_SUCCESS)
    return fail (info, "can't develop it", rc);
  mem = r.dcraw_make_mem_image (&rc);
  if (!mem || mem->type != LIBRAW_IMAGE_BITMAP || mem->colors != 3 || mem->bits != (bits16 ? 16 : 8))
    return fail (info, "can't make the picture", rc);
  if (bits16)
    {
      /* LibRaw's samples are the machine's way round; PPM's big-endian. */
      unsigned char *b = mem->data;
      size_t i, n = (size_t) mem->width * mem->height * 3;
      for (i = 0; i < n; i++)
        {
          unsigned short v = ((unsigned short *) (void *) b)[i];
          b[2 * i] = (unsigned char) (v >> 8);
          b[2 * i + 1] = (unsigned char) v;
        }
    }
  rc = handover_write_bytes (image, mem->data, mem->width, mem->height, memory, bits16 ? 2 : 1);
  LibRaw::dcraw_clear_mem (mem);
  return rc ? fail (info, "can't write the picture", 0) : 0;
}

/* --- cfa: the raw data as it came off the sensor, for stacking --- */

/* One 80-character FITS header card. */
static void card (FILE *f, const char *text, int *n)
{
  char b[81];
  snprintf (b, sizeof b, "%-80.80s", text);
  fwrite (b, 1, 80, f);
  (*n)++;
}

/* The visible part of the colour mosaic (a Bayer sensor's only: not
   Fuji's X-Trans, not a Foveon), as a FITS picture of 16-bit integers,
   top row first (ROWORDER 'TOP-DOWN'), with its Bayer pattern
   (BAYERPAT) and the exposure, ISO, camera, focal length and date in
   its header: what Lumen's stacking (and Siril, and other astronomy
   programs) read. Nothing is done to the values: no black level taken
   off, no white balance (the darks take the black level away). */
static int write_cfa (LibRaw &r, const char *out, const char *info)
{
  const libraw_image_sizes_t &sz = r.imgdata.sizes;
  const libraw_iparams_t &ip = r.imgdata.idata;
  const libraw_imgother_t &o = r.imgdata.other;
  const unsigned short *raw = r.imgdata.rawdata.raw_image;
  char tmp[1100], c[100], pat[5];
  int rc, n = 0, x, y, k;
  FILE *f;
  unsigned char *row;
  if ((rc = r.unpack ()) != LIBRAW_SUCCESS)
    return fail (info, "can't unpack the raw data", rc);
  raw = r.imgdata.rawdata.raw_image;
  if (!raw || ip.filters == 0 || ip.filters == 9 || ip.colors < 3)
    return fail (info, "its sensor isn't a Bayer mosaic (stacking needs one)", 0);
  for (k = 0; k < 4; k++)
    {
      int col = r.COLOR (k >> 1, k & 1);
      char ch = col >= 0 && col < 4 ? ip.cdesc[col] : '?';
      pat[k] = ch == 'R' || ch == 'B' ? ch : 'G';
    }
  pat[4] = 0;
  tmpname (tmp, sizeof tmp, out);
  f = fopen (tmp, "wb");
  row = (unsigned char *) malloc ((size_t) sz.width * 2);
  if (!f || !row)
    {
      if (f)
        fclose (f);
      free (row);
      return fail (info, "can't write the frame", 0);
    }
  card (f, "SIMPLE  =                    T / conforms to the FITS standard", &n);
  card (f, "BITPIX  =                   16", &n);
  card (f, "NAXIS   =                    2", &n);
  snprintf (c, sizeof c, "NAXIS1  = %20d", sz.width); card (f, c, &n);
  snprintf (c, sizeof c, "NAXIS2  = %20d", sz.height); card (f, c, &n);
  card (f, "BZERO   =              32768.0", &n);
  card (f, "BSCALE  =                  1.0", &n);
  card (f, "ROWORDER= 'TOP-DOWN'", &n);
  snprintf (c, sizeof c, "BAYERPAT= '%s'", pat); card (f, c, &n);
  card (f, "XBAYROFF=                    0", &n);
  card (f, "YBAYROFF=                    0", &n);
  snprintf (c, sizeof c, "INSTRUME= '%.30s %.30s'", ip.make, ip.model); card (f, c, &n);
  if (o.shutter > 0) { snprintf (c, sizeof c, "EXPTIME = %20g / seconds", o.shutter); card (f, c, &n); }
  if (o.iso_speed > 0) { snprintf (c, sizeof c, "ISOSPEED= %20.0f", o.iso_speed); card (f, c, &n); }
  if (o.focal_len > 0) { snprintf (c, sizeof c, "FOCALLEN= %20g / mm", o.focal_len); card (f, c, &n); }
  if (o.timestamp > 0)
    {
      time_t ts = o.timestamp;
      struct tm *tm = gmtime (&ts);      /* the camera's own clock, as LibRaw reads it */
      char when[32];
      if (tm && strftime (when, sizeof when, "%Y-%m-%dT%H:%M:%S", tm))
        {
          snprintf (c, sizeof c, "DATE-OBS= '%s' / the camera's clock", when);
          card (f, c, &n);
        }
    }
  snprintf (c, sizeof c, "BLACKLVL= %20u / the sensor's black level", r.imgdata.color.black); card (f, c, &n);
  snprintf (c, sizeof c, "CREATOR = 'LumenRaw 1.6 (LibRaw %.20s)'", libraw_version ()); card (f, c, &n);
  card (f, "END", &n);
  while (n % 36)
    card (f, "", &n);
  for (y = 0; y < sz.height; y++)
    {
      const unsigned short *s = raw + (size_t) (y + sz.top_margin) * (sz.raw_pitch / 2) + sz.left_margin;
      for (x = 0; x < sz.width; x++)
        {
          int v = (int) s[x] - 32768;
          row[2 * x] = (unsigned char) ((unsigned) v >> 8);
          row[2 * x + 1] = (unsigned char) v;
        }
      if (fwrite (row, 2, sz.width, f) != sz.width)
        break;
    }
  free (row);
  {
    long len = 2880L * (n / 36) + 2L * sz.width * sz.height;
    while (len % 2880)
      fputc (0, f), len++;
  }
  if (y < sz.height || ferror (f) || fclose (f) || finish (tmp, out))
    {
      remove (tmp);
      return fail (info, "can't write the frame (is the disc full?)", 0);
    }
  return 0;
}

/* LibRaw reports damaged data on stderr by default; any output would open
   a task window on the desktop, so it is kept quiet (a damaged file still
   develops as far as it can). */
static void quiet (void *data, const char *file, const INT64 offset)
{
  (void) data; (void) file; (void) offset;
}

/* Threads: LibRaw's demosaicing (AHD, PPG) and some of its decoders
   share the work out with OpenMP when it's built with it (RISC OS: GCC's
   libgomp for MWC, which puts the team on the Raspberry Pi 4's worker
   cores, as many threads as MWC has cores; one without MWC). As Lumen
   does, Lumen$NoMWC keeps it all on one core, and Lumen$Workers sets how
   many worker cores it may use. */
static void threads (void)
{
#if defined(_OPENMP) && defined(__riscos)
  const char *v = getenv ("Lumen$NoMWC");
  if (v && *v && *v != '0')
    omp_set_num_threads (1);
  else if ((v = getenv ("Lumen$Workers")) && *v && atoi (v) >= 0)
    {
      int n = atoi (v) + 1;
      if (n < omp_get_max_threads ())
        omp_set_num_threads (n);
    }
#endif
}

static void settings (LibRaw &r)
{
  r.set_dataerror_handler (quiet, NULL);
  libraw_output_params_t &p = r.imgdata.params;
  p.output_bps = 8;
  p.output_color = 1;                  /* sRGB */
  p.use_camera_wb = 1;
  p.use_camera_matrix = 1;
  p.user_flip = 0;                     /* Lumen turns it */
  p.user_qual = 3;                     /* AHD demosaicing */
}

int main (int argc, char **argv)
{
  static LibRaw r;
  char t[1200];
  int rc;
  if (argc < 5 || (strcmp (argv[1], "thumb") != 0 && strcmp (argv[1], "decode") != 0 && strcmp (argv[1], "cfa") != 0)
      || (strcmp (argv[1], "decode") == 0 && argc < 6))
    {
      fprintf (stderr, "LumenRaw %s (LibRaw %s)\n"
               "  LumenRaw thumb SRC IMAGE INFO\n  LumenRaw decode SRC IMAGE INFO MAXSIDE [NOISE [QUALITY [MEMORY [DEPTH]]]]\n"
               "  LumenRaw cfa SRC FITS INFO (the sensor's data as FITS, for stacking)\n"
               "  (NOISE: 0 none, 1 light, 2 strong noise reduction before demosaicing;\n"
               "   QUALITY: 0 best (AHD), 1 faster (PPG); MEMORY: 1 the picture may be handed over in memory;\n"
               "   DEPTH: 16 for a PPM of 16 bits a sample)\n",
               "1.7", libraw_version ());
      return 2;
    }
  const char *src = argv[2], *image = argv[3], *info = argv[4];
  threads ();
  settings (r);
  if ((rc = r.open_file (src)) != LIBRAW_SUCCESS)
    return fail (info, "not a raw file Lumen can read", rc);
  describe (r, t, sizeof t);

  if (strcmp (argv[1], "cfa") == 0)
    {
      size_t len = 0;
      unsigned char *raw = whole_file (src, &len);
      if (raw)
        {
          r.recycle ();
          settings (r);
          if ((rc = r.open_buffer (raw, len)) != LIBRAW_SUCCESS)
            {
              free (raw);
              return fail (info, "not a raw file Lumen can read", rc);
            }
        }
      rc = write_cfa (r, image, info);
      r.recycle ();
      free (raw);
      if (rc)
        return rc;
      strncat (t, "encoding=Raw sensor data (FITS, for stacking)\n", sizeof t - strlen (t) - 1);
      return write_info (info, t) ? 1 : 0;
    }

  if (strcmp (argv[1], "thumb") == 0)
    {
      /* The camera's own preview if it has one (fast); developed if not. */
      if (r.unpack_thumb () == LIBRAW_SUCCESS && r.imgdata.thumbnail.tformat == LIBRAW_THUMBNAIL_JPEG
          && r.imgdata.thumbnail.tlength > 0)
        {
          char tmp[1100];
          FILE *f;
          if (write_info (info, t))
            return 1;
          tmpname (tmp, sizeof tmp, image);
          f = fopen (tmp, "wb");
          if (!f || fwrite (r.imgdata.thumbnail.thumb, 1, r.imgdata.thumbnail.tlength, f) != r.imgdata.thumbnail.tlength
              || fclose (f) || finish (tmp, image))
            return fail (info, "can't write the preview", 0);
          return 0;
        }
      r.recycle ();
      settings (r);
      r.imgdata.params.half_size = 1;
      if ((rc = r.open_file (src)) != LIBRAW_SUCCESS)
        return fail (info, "not a raw file Lumen can read", rc);
      if (write_info (info, t))
        return 1;
      return develop (r, image, info, 0, 0);
    }

  /* decode */
  {
    int maxside = atoi (argv[5]);
    int longer = r.imgdata.sizes.width > r.imgdata.sizes.height ? r.imgdata.sizes.width : r.imgdata.sizes.height;
    if (maxside > 0 && longer / 2 >= maxside)
      r.imgdata.params.half_size = 1;
    /* Noise reduction on the raw data, before demosaicing (API: an
       optional sixth argument, 0-2): FBDD (light or full) for the colour
       noise demosaicing would smear into blotches, and dcraw's wavelet
       noise reduction (the threshold) for the grain. */
    if (argc > 6)
      {
        int nr = atoi (argv[6]);
        if (nr >= 1)
          {
            r.imgdata.params.fbdd_noiserd = nr >= 2 ? 2 : 1;
            r.imgdata.params.threshold = nr >= 2 ? 300.0f : 120.0f;
          }
      }
    if (argc > 7 && atoi (argv[7]) == 1)
      r.imgdata.params.user_qual = 2;  /* PPG */
    {
      int memory = argc > 8 && atoi (argv[8]) == 1;
      size_t n = 0;
      unsigned char *raw = whole_file (src, &n);
      if (raw)
        {
          /* again, from memory (the settings kept) */
          libraw_output_params_t keep = r.imgdata.params;
          r.recycle ();
          settings (r);
          r.imgdata.params = keep;
          if ((rc = r.open_buffer (raw, n)) != LIBRAW_SUCCESS)
            {
              free (raw);
              return fail (info, "not a raw file Lumen can read", rc);
            }
        }
      rc = develop (r, image, info, memory, argc > 9 && atoi (argv[9]) == 16);
      r.recycle ();
      free (raw);
      if (rc)
        return rc;
      /* The details last: with where the picture is, if it's in memory. */
      strncat (t, handover_info (), sizeof t - strlen (t) - 1);
      if (write_info (info, t))
        {
          handover_drop ();
          return 1;
        }
      return 0;
    }
  }
}
