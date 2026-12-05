/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* LumenHEIF: Lumen's HEIF plug-in. A small program built on libheif (with
   FFmpeg's HEVC decoder for HEIC, and dav1d's AV1 decoder for AVIF) that
   Lumen runs in the background (in a task window) for each HEIF or AVIF
   photo (.heic, .heif, .avif: what phones save), just as it runs LumenRaw
   for camera raw files:

     LumenHEIF thumb  SRC IMAGE INFO          the photo's own thumbnail
     LumenHEIF decode SRC IMAGE INFO MAXSIDE  the photo, MAXSIDE at most

   IMAGE is a binary PPM (P6, 8 bits, sRGB). INFO is text, one "key=value"
   a line: the photo's size, orientation (always 1: libheif turns and
   mirrors the picture as the file says), camera, exposure and date from
   its EXIF; or "error=..." if the file couldn't be read. Both are written
   under a temporary name and renamed when complete, INFO first, so Lumen
   sees either nothing or a whole file.

   Colour: a Display P3 photo (an iPhone's) is converted to sRGB here, in
   linear light, so Lumen gets sRGB as it does from LumenRaw.

   NEON: libavcodec's HEVC code and dav1d's AV1 code use NEON only when
   the processor has it (VFPSupport_Features on RISC OS); Lumen$NEON
   (LUMEN_NEON elsewhere) 0 forces the plain code, 1 NEON.

   libheif and FFmpeg are used under the GNU LGPL, dav1d under its BSD
   licence (see Licence); their sources, with the changes made for RISC
   OS, are published with each release. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <libheif/heif.h>
#include <libheif/heif_tiling.h>
#include <libheif/heif_properties.h>
#include <libheif/heif_items.h>
#include <libavutil/cpu.h>
#include <dav1d/dav1d.h>
#include "exif.h"
#include "../handover.h"
#ifdef __riscos
#include <kernel.h>
#include <unixlib/local.h>
int __riscosify_control = __RISCOSIFY_NO_PROCESS;   /* paths are RISC OS paths, unchanged */
/* UnixLib 5.0.3.13-rc9 and later (MWC). Weak: an older UnixLib still
   links, and then everything is done on one core. */
int pthread_mwc_default_np (int on) __attribute__ ((weak));
#else
#include <sys/auxv.h>
#endif

#define VERSION "1.4"
static int codec_threads = 1;          /* dav1d's threads for a picture (see threads) */
static int nthreads = 1;               /* threads for decoding (see threads) */
#define THUMB_MAX 512                  /* a thumbnail made from the photo itself: this at most */

/* --- writing results --- */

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

static int fail (const char *info, const char *what, const char *why)
{
  char t[400];
  snprintf (t, sizeof t, "error=%s%s%s\n", what, why && *why ? ": " : "", why ? why : "");
  write_info (info, t);
  return 1;
}

/* --- YCbCr 4:2:0 (8 bits) to RGB, done here rather than by libheif: its
   own conversion is plain C, and a sixth of the decoding. In 13-bit fixed
   point, with NEON when the processor has it (exactly the same pixels).
   The chroma of each 2x2 pixels is their own (as libheif's). --- */

typedef struct
{
  int yoff;                            /* 16 (limited range) or 0 */
  int cy, crv, cgu, cgv, cbu;          /* 8192ths */
} yuvk;

/* The coefficients for a matrix (nclx matrix_coefficients) and range. */
static void yuv_coefficients (int matrix, int full, yuvk *k)
{
  double kr = 0.299, kb = 0.114, kg, ys = 1, cs = 1;   /* BT.601 (5, 6, and unknown) */
  if (matrix == 1)
    kr = 0.2126, kb = 0.0722;          /* BT.709 */
  else if (matrix == 9 || matrix == 10)
    kr = 0.2627, kb = 0.0593;          /* BT.2020 */
  kg = 1 - kr - kb;
  if (!full)
    ys = 255.0 / 219, cs = 255.0 / 224;
  k->yoff = full ? 0 : 16;
  k->cy = (int) (ys * 8192 + 0.5);
  k->crv = (int) (2 * (1 - kr) * cs * 8192 + 0.5);
  k->cbu = (int) (2 * (1 - kb) * cs * 8192 + 0.5);
  k->cgu = (int) (2 * kb * (1 - kb) / kg * cs * 8192 + 0.5);
  k->cgv = (int) (2 * kr * (1 - kr) / kg * cs * 8192 + 0.5);
}

static inline unsigned char clip8 (int v)
{
  v = (v + 4096) >> 13;
  return (unsigned char) (v < 0 ? 0 : v > 255 ? 255 : v);
}

static void yuv_row_plain (const uint8_t *Y, const uint8_t *U, const uint8_t *V, uint8_t *o, int x0, int w,
                           const yuvk *k)
{
  int x;
  for (x = x0; x < w; x++, o += 3)
    {
      int y = (Y[x] - k->yoff) * k->cy, u = U[x >> 1] - 128, v = V[x >> 1] - 128;
      o[0] = clip8 (y + k->crv * v);
      o[1] = clip8 (y - k->cgu * u - k->cgv * v);
      o[2] = clip8 (y + k->cbu * u);
    }
}

#if defined(__arm__)
#pragma GCC push_options
#pragma GCC target ("fpu=neon")
#include <arm_neon.h>
/* Sixteen pixels at a time; where it got to. */
static int yuv_row_neon (const uint8_t *Y, const uint8_t *U, const uint8_t *V, uint8_t *o, int w, const yuvk *k)
{
  int x;
  const int16x8_t yoff = vdupq_n_s16 ((int16_t) k->yoff), c128 = vdupq_n_s16 (128);
  for (x = 0; x + 16 <= w; x += 16, o += 48)
    {
      uint8x16_t yy = vld1q_u8 (Y + x);
      uint8x8_t u8 = vld1_u8 (U + x / 2), v8 = vld1_u8 (V + x / 2);
      uint8x8x2_t uz = vzip_u8 (u8, u8), vz = vzip_u8 (v8, v8);
      uint8x16x3_t out;
      int half;
      uint8x8_t rr[2], gg[2], bb[2];
      for (half = 0; half < 2; half++)
        {
          int16x8_t y16 = vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (half ? vget_high_u8 (yy) : vget_low_u8 (yy))), yoff);
          int16x8_t u16 = vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (uz.val[half])), c128);
          int16x8_t v16 = vsubq_s16 (vreinterpretq_s16_u16 (vmovl_u8 (vz.val[half])), c128);
          int32x4_t ylo = vmull_n_s16 (vget_low_s16 (y16), (int16_t) k->cy), yhi = vmull_n_s16 (vget_high_s16 (y16), (int16_t) k->cy);
          int32x4_t rlo = vmlal_n_s16 (ylo, vget_low_s16 (v16), (int16_t) k->crv);
          int32x4_t rhi = vmlal_n_s16 (yhi, vget_high_s16 (v16), (int16_t) k->crv);
          int32x4_t glo = vmlsl_n_s16 (vmlsl_n_s16 (ylo, vget_low_s16 (u16), (int16_t) k->cgu), vget_low_s16 (v16), (int16_t) k->cgv);
          int32x4_t ghi = vmlsl_n_s16 (vmlsl_n_s16 (yhi, vget_high_s16 (u16), (int16_t) k->cgu), vget_high_s16 (v16), (int16_t) k->cgv);
          int32x4_t blo = vmlal_n_s16 (ylo, vget_low_s16 (u16), (int16_t) k->cbu);
          int32x4_t bhi = vmlal_n_s16 (yhi, vget_high_s16 (u16), (int16_t) k->cbu);
          rr[half] = vqmovn_u16 (vcombine_u16 (vqrshrun_n_s32 (rlo, 13), vqrshrun_n_s32 (rhi, 13)));
          gg[half] = vqmovn_u16 (vcombine_u16 (vqrshrun_n_s32 (glo, 13), vqrshrun_n_s32 (ghi, 13)));
          bb[half] = vqmovn_u16 (vcombine_u16 (vqrshrun_n_s32 (blo, 13), vqrshrun_n_s32 (bhi, 13)));
        }
      out.val[0] = vcombine_u8 (rr[0], rr[1]);
      out.val[1] = vcombine_u8 (gg[0], gg[1]);
      out.val[2] = vcombine_u8 (bb[0], bb[1]);
      vst3q_u8 (o, out);
    }
  return x;
}
#pragma GCC pop_options
#endif

static int use_neon;

/* A row of pixels (w of them) from its Y row and its chroma rows. */
static void yuv_row (const uint8_t *Y, const uint8_t *U, const uint8_t *V, uint8_t *o, int w, const yuvk *k)
{
  int x = 0;
#if defined(__arm__)
  if (use_neon)
    x = yuv_row_neon (Y, U, V, o, w, k);
#endif
  yuv_row_plain (Y, U, V, o + (size_t) x * 3, x, w, k);
}

/* "LumenHEIF selftest": the NEON conversion against the plain one, on
   every Y, Cb and Cr and odd widths. 0 if they agree. */
static int selftest (void)
{
  static uint8_t Y[1024], U[512], V[512], a[3072], b[3072];
  int m, full, i, w, bad = 0;
  unsigned seed = 1;
  for (m = 1; m <= 9; m += 4)
    for (full = 0; full < 2; full++)
      for (w = 1; w <= 1024; w += w < 40 ? 1 : 97)
        {
          yuvk k;
          yuv_coefficients (m, full, &k);
          for (i = 0; i < 1024; i++)
            {
              seed = seed * 1103515245u + 12345u;
              Y[i] = (uint8_t) (seed >> 24);
              U[i / 2] = (uint8_t) (seed >> 16);
              V[i / 2] = (uint8_t) (seed >> 8);
            }
          yuv_row_plain (Y, U, V, a, 0, w, &k);
          yuv_row (Y, U, V, b, w, &k);
          if (memcmp (a, b, (size_t) w * 3))
            bad++;
        }
  printf ("LumenHEIF selftest (%s): %s\n", use_neon ? "NEON" : "plain", bad ? "differ" : "ok");
  return bad != 0;
}

/* --- NEON --- */

static int has_neon (void)
{
  const char *v;
#ifdef __riscos
  _kernel_swi_regs r;
  v = getenv ("Lumen$NEON");
  if (v && (*v == '0' || *v == '1'))
    return *v == '1';
  r.r[0] = 0;
  /* VFPSupport_Features 0: R1 = MVFR0, R2 = MVFR1 (PRM p706) */
  return _kernel_swi (0x58EC8, &r, &r) == NULL && (r.r[1] & 0xF) == 2 && ((r.r[2] >> 8) & 0xF) != 0;
#else
  v = getenv ("LUMEN_NEON");
  if (v && (*v == '0' || *v == '1'))
    return *v == '1';
#if defined(__arm__)
  return (getauxval (AT_HWCAP) & (1 << 12)) != 0;   /* HWCAP_NEON */
#else
  return 0;
#endif
#endif
}

/* dav1d's own CPU switches (not in its public header): the mask clears
   flags; on RISC OS, where dav1d can't ask the system, the flags are ours
   to give (deps/dav1d/0101). */
void dav1d_set_cpu_flags_mask (unsigned mask);
#ifdef __riscos
extern unsigned dav1d_riscos_arm_cpu_flags;
#endif

static void choose_simd (void)
{
  int neon = has_neon ();
  use_neon = neon;
  if (!neon)
    av_force_cpu_flags (av_get_cpu_flags () & ~AV_CPU_FLAG_NEON);
#ifdef __riscos
  dav1d_riscos_arm_cpu_flags = neon ? 1u : 0u;    /* DAV1D_ARM_CPU_FLAG_NEON */
#else
  if (!neon)
    dav1d_set_cpu_flags_mask (0);
#endif
}

/* --- colour: Display P3 to sRGB --- */

static int is_p3 (const struct heif_image_handle *h)
{
  enum heif_color_profile_type t = heif_image_handle_get_color_profile_type (h);
  if (t == heif_color_profile_type_nclx)
    {
      struct heif_color_profile_nclx *n = NULL;
      int p3 = 0;
      if (heif_image_handle_get_nclx_color_profile (h, &n).code == heif_error_Ok && n)
        p3 = n->color_primaries == heif_color_primaries_SMPTE_EG_432_1
             || n->color_primaries == heif_color_primaries_SMPTE_RP_431_2;
      heif_nclx_color_profile_free (n);
      return p3;
    }
  if (t == heif_color_profile_type_prof || t == heif_color_profile_type_rICC)
    {
      size_t len = heif_image_handle_get_raw_color_profile_size (h), i;
      unsigned char *icc = len ? malloc (len) : NULL;
      int p3 = 0;
      if (icc && heif_image_handle_get_raw_color_profile (h, icc).code == heif_error_Ok)
        /* Its description: "Display P3", in ASCII ('desc', ICC v2) or UTF-16 ('mluc', v4). */
        for (i = 0; i + 20 <= len && !p3; i++)
          p3 = memcmp (icc + i, "Display P3", 10) == 0
               || memcmp (icc + i, "\0D\0i\0s\0p\0l\0a\0y\0 \0P\0" "3", 20) == 0;
      free (icc);
      return p3;
    }
  return 0;
}

/* Display P3 and sRGB share the white point and the transfer curve: the
   curve's tables, made once (before any threads). */
static float p3_lin[256];
static unsigned char p3_enc[4097];
static int p3_made;

static void p3_tables (void)
{
  int k;
  if (p3_made)
    return;
  for (k = 0; k < 256; k++)
    {
      double c = k / 255.0;
      p3_lin[k] = (float) (c <= 0.04045 ? c / 12.92 : pow ((c + 0.055) / 1.055, 2.4));
    }
  for (k = 0; k <= 4096; k++)
    {
      double c = k / 4096.0;
      c = c <= 0.0031308 ? c * 12.92 : 1.055 * pow (c, 1 / 2.4) - 0.055;
      p3_enc[k] = (unsigned char) (c * 255 + 0.5);
    }
  p3_made = 1;
}

static void p3_to_srgb (unsigned char *rgb, int w, int h, int stride)
{
  static const float m[9] = { 1.2249f, -0.2247f, 0.0f,
                              -0.0420f, 1.0419f, 0.0f,
                              -0.0197f, -0.0786f, 1.0979f };
  int x, y;
  p3_tables ();
  for (y = 0; y < h; y++)
    {
      unsigned char *p = rgb + (size_t) y * stride;
      for (x = 0; x < w; x++, p += 3)
        {
          float r = p3_lin[p[0]], g = p3_lin[p[1]], b = p3_lin[p[2]];
          float o[3];
          int c;
          o[0] = m[0] * r + m[1] * g + m[2] * b;
          o[1] = m[3] * r + m[4] * g + m[5] * b;
          o[2] = m[6] * r + m[7] * g + m[8] * b;
          for (c = 0; c < 3; c++)
            {
              int i = (int) (o[c] * 4096 + 0.5f);
              p[c] = p3_enc[i < 0 ? 0 : i > 4096 ? 4096 : i];
            }
        }
    }
}

/* --- where the EXIF is in the file (ISO/IEC 14496-12 boxes; 23008-12),
   so Lumen's Info tab can list it: the Exif item in iinf, found by iloc --- */

static unsigned long be (const unsigned char *p, int n)
{
  unsigned long v = 0;
  while (n-- > 0)
    v = v << 8 | *p++;
  return v;
}

/* The box at buf[pos]: its 4cc and where its body and end are. 0 if none. */
static int box_at (const unsigned char *buf, size_t len, size_t pos, char type[5], size_t *body, size_t *end)
{
  unsigned long size;
  if (pos + 8 > len)
    return 0;
  size = be (buf + pos, 4);
  memcpy (type, buf + pos + 4, 4);
  type[4] = 0;
  *body = pos + 8;
  if (size == 1)
    return 0;                          /* 64-bit sizes: not at the start of a photo */
  if (size == 0)
    size = len - pos;
  if (size < 8 || pos + size > len)
    {
      /* A box running past what was read (mdat): only its start is here. */
      *end = len;
      return 1;
    }
  *end = pos + size;
  return 1;
}

static int exif_item_at (const unsigned char *buf, size_t len, long *offset, long *length)
{
  size_t pos = 0, body, end, meta = 0, meta_end = 0;
  char type[5];
  unsigned long exif_id = 0;
  size_t p, e;
  /* The top-level meta box (a full box: version and flags first). */
  while (box_at (buf, len, pos, type, &body, &end))
    {
      if (!strcmp (type, "meta"))
        {
          meta = body + 4;
          meta_end = end;
          break;
        }
      if (end <= pos)
        break;
      pos = end;
    }
  if (!meta)
    return 0;
  /* iinf: the item whose type is 'Exif'. */
  for (p = meta; box_at (buf, meta_end, p, type, &body, &e) && e > p; p = e)
    if (!strcmp (type, "iinf") && body + 6 <= e)
      {
        int v = buf[body];
        size_t q = body + 4 + (v == 0 ? 2 : 4), qb, qe;
        char t2[5];
        for (; box_at (buf, e, q, t2, &qb, &qe) && qe > q; q = qe)
          if (!strcmp (t2, "infe") && qb + 12 <= qe)
            {
              int iv = buf[qb];
              unsigned long id;
              size_t tp;
              if (iv < 2)
                continue;
              id = iv == 2 ? be (buf + qb + 4, 2) : be (buf + qb + 4, 4);
              tp = qb + 4 + (iv == 2 ? 2 : 4) + 2;
              if (tp + 4 <= qe && memcmp (buf + tp, "Exif", 4) == 0)
                exif_id = id;
            }
      }
  if (!exif_id)
    return 0;
  /* iloc: where that item's data is (its first extent, from the file's start). */
  for (p = meta; box_at (buf, meta_end, p, type, &body, &e) && e > p; p = e)
    if (!strcmp (type, "iloc") && body + 8 <= e)
      {
        int v = buf[body], osz = buf[body + 4] >> 4, lsz = buf[body + 4] & 15, bsz = buf[body + 5] >> 4;
        int isz = v >= 1 ? (buf[body + 5] & 15) : 0;
        size_t q = body + 6;
        unsigned long count, k;
        if (v > 2)
          return 0;
        count = v < 2 ? be (buf + q, 2) : be (buf + q, 4);
        q += v < 2 ? 2 : 4;
        for (k = 0; k < count && q < e; k++)
          {
            unsigned long id, base, ext, method = 0, j;
            /* item_ID, construction_method (v1+), data_reference_index,
               base_offset, extent_count */
            if (q + (size_t) ((v < 2 ? 2 : 4) + (v >= 1 ? 2 : 0) + 2 + bsz + 2) > e)
              return 0;
            id = v < 2 ? be (buf + q, 2) : be (buf + q, 4);
            q += v < 2 ? 2 : 4;
            if (v >= 1)
              {
                method = be (buf + q, 2) & 15;
                q += 2;
              }
            q += 2;                    /* data_reference_index */
            base = be (buf + q, bsz);
            q += (size_t) bsz;
            ext = be (buf + q, 2);
            q += 2;
            for (j = 0; j < ext; j++)
              {
                unsigned long off, n;
                if (q + (size_t) (isz + osz + lsz) > e)
                  return 0;
                q += (size_t) isz;
                off = be (buf + q, osz);
                q += (size_t) osz;
                n = be (buf + q, lsz);
                q += (size_t) lsz;
                if (id == exif_id && j == 0 && method == 0)
                  {
                    *offset = (long) (base + off);
                    *length = (long) n;
                    return n > 8;
                  }
              }
          }
      }
  return 0;
}

static int exif_tiff (const unsigned char *item, size_t len, size_t *tiff)
{
  /* A 4-byte offset from the end of itself to the TIFF header (often 6:
     past "Exif\0\0"). */
  size_t off;
  if (len < 12)
    return 0;
  off = 4 + (size_t) be (item, 4);
  if (off + 8 > len)
    return 0;
  if (!((item[off] == 'I' && item[off + 1] == 'I') || (item[off] == 'M' && item[off + 1] == 'M')))
    return 0;
  *tiff = off;
  return 1;
}

/* "exif=OFFSET LENGTH": the TIFF data's place in the file, or "". The
   meta box can be anywhere at the top level (phones often write it after
   the picture data), so the top-level boxes are walked through the file. */
static void exif_place (const char *path, char *out, size_t n)
{
  FILE *f = fopen (path, "rb");
  unsigned char h[16], hdr[64], *buf = NULL;
  long pos = 0, at, len;
  size_t tiff;
  out[0] = '\0';
  if (!f)
    return;
  for (;;)
    {
      unsigned long long size;
      if (fseek (f, pos, SEEK_SET) != 0 || fread (h, 1, 8, f) != 8)
        break;
      size = be (h, 4);
      if (size == 1)
        {
          if (fread (h + 8, 1, 8, f) != 8)
            break;
          size = (unsigned long long) be (h + 8, 4) << 32 | be (h + 12, 4);
        }
      if (memcmp (h + 4, "meta", 4) == 0)
        {
          if (size < 12 || size > 8u * 1024 * 1024 || !(buf = malloc ((size_t) size))
              || fseek (f, pos, SEEK_SET) != 0 || fread (buf, 1, (size_t) size, f) != (size_t) size)
            break;
          /* iloc's offsets are from the start of the file, wherever meta is. */
          if (exif_item_at (buf, (size_t) size, &at, &len) && len > (long) sizeof hdr
              && fseek (f, at, SEEK_SET) == 0 && fread (hdr, 1, sizeof hdr, f) == sizeof hdr
              && exif_tiff (hdr, sizeof hdr, &tiff))
            snprintf (out, n, "exif=%ld %ld\n", at + (long) tiff, len - (long) tiff);
          break;
        }
      if (size == 0 || size < 8 || size > 0x7FFFFFFFull - (unsigned long long) pos)
        break;
      pos += (long) size;
    }
  free (buf);
  fclose (f);
}

/* --- the photo's details --- */

/* "encoding=HEVC, 10 bits, 4:2:0" (", in tiles" for a grid): the codec
   from the file's coded items (a grid's own item is "grid"), the bits a
   channel and the chroma subsampling from the photo's handle. */
static void encoding (struct heif_context *ctx, const struct heif_image_handle *h, char *out, size_t n)
{
  const char *codec = NULL, *sub = "";
  int k, count = heif_context_get_number_of_items (ctx), grid = 0, bits;
  heif_item_id *ids = count > 0 ? malloc (sizeof *ids * (size_t) count) : NULL;
  enum heif_colorspace cs;
  enum heif_chroma ch;
  uint32_t me = heif_item_get_item_type (ctx, heif_image_handle_get_item_id (h));
  grid = me == 0x67726964u;                              /* 'grid' */
  if (me == 0x68766331u || me == 0x68657631u)            /* 'hvc1', 'hev1' */
    codec = "HEVC";
  else if (me == 0x61763031u)                            /* 'av01' */
    codec = "AV1";
  if (!codec && ids)
    {
      count = heif_context_get_list_of_item_IDs (ctx, ids, count);
      for (k = 0; k < count && !codec; k++)
        {
          uint32_t ty = heif_item_get_item_type (ctx, ids[k]);
          codec = ty == 0x68766331u || ty == 0x68657631u ? "HEVC" : ty == 0x61763031u ? "AV1" : NULL;
        }
    }
  free (ids);
  bits = heif_image_handle_get_luma_bits_per_pixel (h);
  if (heif_image_handle_get_preferred_decoding_colorspace (h, &cs, &ch).code == heif_error_Ok)
    sub = cs == heif_colorspace_monochrome ? ", monochrome" : ch == heif_chroma_420 ? ", 4:2:0"
          : ch == heif_chroma_422 ? ", 4:2:2" : ch == heif_chroma_444 ? ", 4:4:4" : "";
  if (bits > 0)
    snprintf (out, n, "encoding=%s, %d bits%s%s\n", codec ? codec : "unknown", bits, sub, grid ? ", in tiles" : "");
  else
    snprintf (out, n, "encoding=%s%s%s\n", codec ? codec : "unknown", sub, grid ? ", in tiles" : "");
}

static void describe (const char *src, struct heif_context *ctx, const struct heif_image_handle *h, int w, int hh,
                      char *t, size_t n)
{
  img_info in;
  char place[64], enc[80];
  heif_item_id id;
  memset (&in, 0, sizeof in);
  if (heif_image_handle_get_list_of_metadata_block_IDs (h, "Exif", &id, 1) == 1)
    {
      size_t len = heif_image_handle_get_metadata_size (h, id);
      unsigned char *d = len > 4 ? malloc (len) : NULL;
      if (d && heif_image_handle_get_metadata (h, id, d).code == heif_error_Ok)
        {
          /* A 4-byte offset to the TIFF header, then (usually "Exif\0\0" and) the TIFF data. */
          size_t off = 4 + (((size_t) d[0] << 24) | ((size_t) d[1] << 16) | ((size_t) d[2] << 8) | d[3]);
          if (off < len)
            img_read_raw_info (d + off, len - off, &in);
        }
      free (d);
    }
  exif_place (src, place, sizeof place);
  encoding (ctx, h, enc, sizeof enc);
  snprintf (t, n,
            "width=%d\nheight=%d\norientation=1\nmake=%s\nmodel=%s\niso=%d\nexposure=%g\n"
            "fnumber=%g\nfocal=%g\ntaken=%s\nlens=\n%s%s",
            w, hh, in.make, in.model, in.iso, in.exposure, in.fnumber, in.focal, in.taken, place, enc);
}

/* --- decoding --- */

static struct heif_context *the_ctx;

/* 1 if h is a grid of tiles. */
static int is_grid_handle (struct heif_image_handle *h)
{
  return heif_item_get_item_type (the_ctx, heif_image_handle_get_item_id (h)) == heif_fourcc ('g', 'r', 'i', 'd');
}

/* 1 for 8-bit 4:2:0 (most phones' photos), which LumenHEIF makes RGB itself. */
static int ycc420 (struct heif_image_handle *h)
{
  enum heif_colorspace pcs;
  enum heif_chroma pch;
  return heif_image_handle_get_preferred_decoding_colorspace (h, &pcs, &pch).code == heif_error_Ok
         && pcs == heif_colorspace_YCbCr && pch == heif_chroma_420
         && heif_image_handle_get_luma_bits_per_pixel (h) == 8 && heif_image_handle_get_chroma_bits_per_pixel (h) == 8
         && !getenv ("LUMENHEIF_LIBHEIF_RGB");
}

/* A grid of 8-bit 4:2:0 tiles (a phone's photo), with threads: each
   thread takes the next tile, decodes it, makes it RGB (and sRGB, if it's
   Display P3) and puts it in its place, so all of that is shared out, not
   only the decoding. A fixed few threads, made once: on RISC OS each one
   made is a good deal of work for core 0. NULL if it can't be done this
   way (then the photo is decoded as before, libheif putting the tiles
   together). */
typedef struct
{
  struct heif_image_handle *h;
  heif_image_tiling t;                 /* as stored: not turned, mirrored or cropped */
  int ax, bx, cx, ay, by, cy;          /* where a stored pixel goes: x' = ax x + bx y + cx ... */
  int W, H;                            /* the picture's size, as it's shown */
  int p3;
  unsigned char *rgb;                  /* W x H x 3 */
  int next;                            /* the next tile (atomic) */
  int failed;                          /* atomic */
} grid_job;

/* The transformations (irot, imir, clap), in order, as one map from the
   stored grid to the picture. 0 if there are none Lumen doesn't know. */
static int grid_map (grid_job *g)
{
  heif_property_id ids[8];
  heif_item_id id = heif_image_handle_get_item_id (g->h);
  int n = heif_item_get_transformation_properties (the_ctx, id, NULL, 0), k;
  int w = (int) g->t.image_width, h = (int) g->t.image_height;
  g->ax = 1; g->bx = 0; g->cx = 0;
  g->ay = 0; g->by = 1; g->cy = 0;
  if (n < 0 || n > 8)
    return 0;
  if (n)
    heif_item_get_transformation_properties (the_ctx, id, ids, n);
  for (k = 0; k < n; k++)
    {
      int ax = g->ax, bx = g->bx, cx = g->cx, ay = g->ay, by = g->by, cy = g->cy;
      switch (heif_item_get_property_type (the_ctx, id, ids[k]))
        {
        case heif_item_property_type_transform_rotation:
          switch (heif_item_get_property_transform_rotation_ccw (the_ctx, id, ids[k]))
            {
            case 0:
              break;
            case 90:                   /* (x, y) to (y, w-1-x) */
              g->ax = ay; g->bx = by; g->cx = cy;
              g->ay = -ax; g->by = -bx; g->cy = w - 1 - cx;
              { int t = w; w = h; h = t; }
              break;
            case 180:                  /* to (w-1-x, h-1-y) */
              g->ax = -ax; g->bx = -bx; g->cx = w - 1 - cx;
              g->ay = -ay; g->by = -by; g->cy = h - 1 - cy;
              break;
            case 270:                  /* to (h-1-y, x) */
              g->ax = -ay; g->bx = -by; g->cx = h - 1 - cy;
              g->ay = ax; g->by = bx; g->cy = cx;
              { int t = w; w = h; h = t; }
              break;
            default:
              return 0;
            }
          break;
        case heif_item_property_type_transform_mirror:
          switch (heif_item_get_property_transform_mirror (the_ctx, id, ids[k]))
            {
            case heif_transform_mirror_direction_vertical:     /* to (x, h-1-y) */
              g->ay = -ay; g->by = -by; g->cy = h - 1 - cy;
              break;
            case heif_transform_mirror_direction_horizontal:   /* to (w-1-x, y) */
              g->ax = -ax; g->bx = -bx; g->cx = w - 1 - cx;
              break;
            default:
              return 0;
            }
          break;
        case heif_item_property_type_transform_crop:
          {
            int l = 0, t = 0, r = 0, bt = 0;
            heif_item_get_property_transform_crop_borders (the_ctx, id, ids[k], w, h, &l, &t, &r, &bt);
            if (l < 0 || t < 0 || r < 0 || bt < 0 || l + r >= w || t + bt >= h)
              return 0;
            g->cx -= l;
            g->cy -= t;
            w -= l + r;
            h -= t + bt;
          }
          break;
        default:
          return 0;
        }
    }
  g->W = w;
  g->H = h;
  return w == heif_image_handle_get_width (g->h) && h == heif_image_handle_get_height (g->h);
}

static int tile_rgb (grid_job *g, struct heif_decoding_options *o, unsigned char **row, int tx, int ty)
{
  struct heif_image *img = NULL;
  struct heif_color_profile_nclx *n = NULL;
  int ys, us, vs, w, hh, cw, chh, matrix = 6, full = 1, x0, y0, xb, yb, x, y;
  const uint8_t *Y, *U, *V;
  const int W = g->W, H = g->H;
  yuvk k;
  if (heif_image_handle_decode_image_tile (g->h, &img, heif_colorspace_YCbCr, heif_chroma_420, o, (uint32_t) tx, (uint32_t) ty).code
      != heif_error_Ok)
    return -1;
  Y = heif_image_get_plane_readonly (img, heif_channel_Y, &ys);
  U = heif_image_get_plane_readonly (img, heif_channel_Cb, &us);
  V = heif_image_get_plane_readonly (img, heif_channel_Cr, &vs);
  w = heif_image_get_width (img, heif_channel_Y);
  hh = heif_image_get_height (img, heif_channel_Y);
  cw = heif_image_get_width (img, heif_channel_Cb);
  chh = heif_image_get_height (img, heif_channel_Cb);
  if (heif_image_get_nclx_color_profile (img, &n).code == heif_error_Ok && n)
    {
      matrix = n->matrix_coefficients;
      full = n->full_range_flag;
    }
  heif_nclx_color_profile_free (n);
  if (!Y || !U || !V || w <= 0 || hh <= 0 || cw < (w + 1) / 2 || chh < (hh + 1) / 2
      || !(matrix == 1 || matrix == 2 || matrix == 5 || matrix == 6 || matrix == 9 || matrix == 10)
      || (!*row && !(*row = malloc ((size_t) w * 3))))
    {
      heif_image_release (img);
      return -1;
    }
  yuv_coefficients (matrix, full, &k);
  /* the part of the stored grid it covers (the grid may be cut short at
     the right and bottom) */
  x0 = tx * (int) g->t.tile_width;
  y0 = ty * (int) g->t.tile_height;
  xb = x0 + w > (int) g->t.image_width ? (int) g->t.image_width - x0 : w;
  yb = y0 + hh > (int) g->t.image_height ? (int) g->t.image_height - y0 : hh;
  for (y = 0; y < yb && xb > 0; y++)
    {
      const unsigned char *p = *row;
      int sy = y0 + y;
      yuv_row (Y + (size_t) y * ys, U + (size_t) (y >> 1) * us, V + (size_t) (y >> 1) * vs, *row, xb, &k);
      if (g->ax == 1 && g->bx == 0 && g->ay == 0 && g->by == 1)
        {
          /* not turned or mirrored: a row, perhaps cut at the edges */
          int dy = sy + g->cy, dx = x0 + g->cx, a = dx < 0 ? -dx : 0, e = dx + xb > W ? W - dx : xb;
          if (dy >= 0 && dy < H && e > a)
            memcpy (g->rgb + ((size_t) dy * W + dx + a) * 3, p + (size_t) a * 3, (size_t) (e - a) * 3);
          continue;
        }
      for (x = 0; x < xb; x++, p += 3)
        {
          int sx = x0 + x;
          int dx = g->ax * sx + g->bx * sy + g->cx, dy = g->ay * sx + g->by * sy + g->cy;
          if (dx >= 0 && dx < W && dy >= 0 && dy < H)
            {
              unsigned char *d = g->rgb + ((size_t) dy * W + dx) * 3;
              d[0] = p[0];
              d[1] = p[1];
              d[2] = p[2];
            }
        }
    }
  heif_image_release (img);
  if (g->p3 && xb > 0 && yb > 0)
    {
      /* the same part of the picture (a rectangle there too) */
      int ex[2] = { x0, x0 + xb - 1 }, ey[2] = { y0, y0 + yb - 1 }, i, j;
      int lx = W, ly = H, hx = -1, hy = -1;
      for (i = 0; i < 2; i++)
        for (j = 0; j < 2; j++)
          {
            int dx = g->ax * ex[i] + g->bx * ey[j] + g->cx, dy = g->ay * ex[i] + g->by * ey[j] + g->cy;
            if (dx < lx) lx = dx;
            if (dx > hx) hx = dx;
            if (dy < ly) ly = dy;
            if (dy > hy) hy = dy;
          }
      if (lx < 0) lx = 0;
      if (ly < 0) ly = 0;
      if (hx >= W) hx = W - 1;
      if (hy >= H) hy = H - 1;
      if (hx >= lx && hy >= ly)
        p3_to_srgb (g->rgb + ((size_t) ly * W + lx) * 3, hx - lx + 1, hy - ly + 1, W * 3);
    }
  return 0;
}

static void *grid_thread (void *arg)
{
  grid_job *g = arg;
  struct heif_decoding_options *o = heif_decoding_options_alloc ();
  unsigned char *row = NULL;
  const int n = (int) (g->t.num_columns * g->t.num_rows);
  if (!o)
    __atomic_store_n (&g->failed, 1, __ATOMIC_RELAXED);
  else
    {
      o->num_codec_threads = 1;
      o->ignore_transformations = 1;   /* the tiles as stored: grid_map puts them in place */
    }
  while (o && !__atomic_load_n (&g->failed, __ATOMIC_RELAXED))
    {
      int i = __atomic_fetch_add (&g->next, 1, __ATOMIC_RELAXED);
      if (i >= n)
        break;
      if (tile_rgb (g, o, &row, i % (int) g->t.num_columns, i / (int) g->t.num_columns))
        __atomic_store_n (&g->failed, 1, __ATOMIC_RELAXED);
    }
  free (row);
  heif_decoding_options_free (o);
  return NULL;
}

static unsigned char *grid_picture (struct heif_image_handle *h, int *w, int *hh, int *p3done)
{
  grid_job g;
  pthread_t th[8];
  int k, made = 0;
  memset (&g, 0, sizeof g);
  g.t.version = 1;
  g.h = h;
  if (nthreads < 2 || !is_grid_handle (h)
      || heif_image_handle_get_image_tiling (h, 0, &g.t).code != heif_error_Ok
      || g.t.num_columns * g.t.num_rows < 2 || g.t.number_of_extra_dimensions
      || g.t.image_width < 1 || g.t.image_height < 1 || g.t.tile_width < 1 || g.t.tile_height < 1
      || g.t.image_width > 65535 || g.t.image_height > 65535 || !grid_map (&g))
    return NULL;
  g.p3 = is_p3 (h);
  if (g.p3)
    p3_tables ();
  if (!(g.rgb = malloc ((size_t) g.W * g.H * 3)))
    return NULL;
  for (k = 0; k < nthreads; k++)
    if (pthread_create (&th[made], NULL, grid_thread, &g) == 0)
      made++;
  if (!made)
    grid_thread (&g);                  /* none could be made: here, then */
  for (k = 0; k < made; k++)
    pthread_join (th[k], NULL);
  if (g.failed)
    {
      free (g.rgb);
      return NULL;
    }
  *w = g.W;
  *hh = g.H;
  *p3done = g.p3;
  return g.rgb;
}

/* Making it smaller (a box filter: each output pixel the average of the
   source pixels in it), in bands of rows, a band at a time to whichever
   thread asks next. */
typedef struct
{
  const uint8_t *src;
  int stride, w, hh;
  unsigned char *out;
  int tw, th;
  const int *x0;
  int next;                            /* the next band (atomic) */
} box_job;

#define BOX_BAND 16

static void *box_thread (void *arg)
{
  box_job *b = arg;
  const uint8_t *src = b->src;
  const int stride = b->stride, w = b->w, hh = b->hh, tw = b->tw, th = b->th, *x0 = b->x0;
  unsigned char *out = b->out;
  int y, ya;
  (void) w;
  while ((ya = __atomic_fetch_add (&b->next, BOX_BAND, __ATOMIC_RELAXED)) < th)
    for (y = ya; y < th && y < ya + BOX_BAND; y++)
      {
        int x, y0 = (int) ((long long) y * hh / th), y1 = (int) ((long long) (y + 1) * hh / th);
        if (y1 <= y0)
          y1 = y0 + 1;
        for (x = 0; x < tw; x++)
          {
            unsigned s[3] = { 0, 0, 0 }, cnt;
            int xa = x0[x], xb = x0[x + 1] > xa ? x0[x + 1] : xa + 1, yy, xx, c;
            for (yy = y0; yy < y1; yy++)
              {
                const uint8_t *p = src + (size_t) yy * stride + (size_t) xa * 3;
                for (xx = xa; xx < xb; xx++, p += 3)
                  {
                    s[0] += p[0];
                    s[1] += p[1];
                    s[2] += p[2];
                  }
              }
            cnt = (unsigned) ((y1 - y0) * (xb - xa));
            if (cnt > 1 && cnt < 4096)
              {
                /* dividing by multiplying, exactly (no divide instruction:
                   a library call each); see Lumen's thumbgen.c */
                uint64_t mm = ((1ull << 32) + cnt - 1) / cnt;
                for (c = 0; c < 3; c++)
                  out[((size_t) y * tw + x) * 3 + c] = (unsigned char) (((s[c] + cnt / 2) * mm) >> 32);
              }
            else
              for (c = 0; c < 3; c++)
                out[((size_t) y * tw + x) * 3 + c] = (unsigned char) ((s[c] + cnt / 2) / cnt);
          }
      }
  return NULL;
}

static unsigned char *picture (struct heif_image_handle *h, int max_side, int *ow, int *oh, const char **why)
{
  struct heif_image *img = NULL;
  struct heif_error e;
  const uint8_t *src;
  int stride, w, hh, tw, th, x, y;
  unsigned char *out;
  unsigned char *own = NULL;            /* the RGB we made from YCbCr ourselves */
  int p3done = 0;
  if (ycc420 (h) && (own = grid_picture (h, &w, &hh, &p3done)) != NULL)
    goto made;
  {
    /* dav1d's threads as decided in main (it would otherwise ask how many
       cores there are itself). 8-bit 4:2:0 photos (most phones') come as
       YCbCr and are made RGB here (yuv_row); others by libheif. */
    struct heif_decoding_options *o = heif_decoding_options_alloc ();
    int ours = ycc420 (h);
    if (o)
      o->num_codec_threads = codec_threads;
    if (ours)
      {
        e = heif_decode_image (h, &img, heif_colorspace_YCbCr, heif_chroma_420, o);
        if (e.code == heif_error_Ok)
          {
            int ys, us, vs, cw, chh;
            const uint8_t *Y = heif_image_get_plane_readonly (img, heif_channel_Y, &ys);
            const uint8_t *U = heif_image_get_plane_readonly (img, heif_channel_Cb, &us);
            const uint8_t *V = heif_image_get_plane_readonly (img, heif_channel_Cr, &vs);
            struct heif_color_profile_nclx *n = NULL;
            yuvk k;
            int matrix = 6, full = 1;
            w = heif_image_get_width (img, heif_channel_Y);
            hh = heif_image_get_height (img, heif_channel_Y);
            cw = heif_image_get_width (img, heif_channel_Cb);
            chh = heif_image_get_height (img, heif_channel_Cb);
            if (heif_image_get_nclx_color_profile (img, &n).code == heif_error_Ok && n)
              {
                matrix = n->matrix_coefficients;
                full = n->full_range_flag;
              }
            heif_nclx_color_profile_free (n);
            yuv_coefficients (matrix, full, &k);
            if (Y && U && V && w > 0 && hh > 0 && cw >= (w + 1) / 2 && chh >= (hh + 1) / 2
                && (matrix == 1 || matrix == 2 || matrix == 5 || matrix == 6 || matrix == 9 || matrix == 10)
                && (own = malloc ((size_t) w * hh * 3)) != NULL)
              {
                for (y = 0; y < hh; y++)
                  yuv_row (Y + (size_t) y * ys, U + (size_t) (y >> 1) * us, V + (size_t) (y >> 1) * vs,
                           own + (size_t) y * w * 3, w, &k);
              }
            heif_image_release (img);
            img = NULL;
          }
      }
    if (!own)
      e = heif_decode_image (h, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGB, o);
    heif_decoding_options_free (o);
  }
 made:
  if (own)
    {
      src = own;
      stride = w * 3;
    }
  else
    {
      if (e.code != heif_error_Ok)
        {
          *why = e.message;
          return NULL;
        }
      src = heif_image_get_plane_readonly (img, heif_channel_interleaved, &stride);
      w = heif_image_get_width (img, heif_channel_interleaved);
      hh = heif_image_get_height (img, heif_channel_interleaved);
      if (!src || w <= 0 || hh <= 0)
        {
          heif_image_release (img);
          *why = "no picture in it";
          return NULL;
        }
    }
  if (!p3done && is_p3 (h))
    p3_to_srgb ((unsigned char *) src, w, hh, stride);
  if (own && (max_side <= 0 || (w <= max_side && hh <= max_side)))
    {
      /* as it is: ours already, no copy */
      *ow = w;
      *oh = hh;
      return own;
    }
  tw = w; th = hh;
  if (max_side > 0 && (w > max_side || hh > max_side))
    {
      if (w >= hh)
        {
          tw = max_side;
          th = (int) (((long long) hh * tw + w / 2) / w);
        }
      else
        {
          th = max_side;
          tw = (int) (((long long) w * th + hh / 2) / hh);
        }
      if (tw < 1) tw = 1;
      if (th < 1) th = 1;
    }
  out = malloc ((size_t) tw * th * 3);
  if (!out)
    {
      if (img)
        heif_image_release (img);
      free (own);
      *why = "not enough memory";
      return NULL;
    }
  if (tw == w && th == hh)
    for (y = 0; y < hh; y++)
      memcpy (out + (size_t) y * w * 3, src + (size_t) y * stride, (size_t) w * 3);
  else
    {
      /* Box filter (box_thread) */
      int *x0 = malloc (sizeof *x0 * (size_t) (tw + 1));
      if (!x0)
        {
          free (out);
          free (own);
          if (img)
            heif_image_release (img);
          *why = "not enough memory";
          return NULL;
        }
      for (x = 0; x <= tw; x++)
        x0[x] = (int) ((long long) x * w / tw);
      {
        box_job bj = { src, stride, w, hh, out, tw, th, x0, 0 };
        pthread_t bt[8];
        int made = 0, k;
        if (nthreads > 1 && th >= 64)
          for (k = 0; k < nthreads; k++)
            if (pthread_create (&bt[made], NULL, box_thread, &bj) == 0)
              made++;
        box_thread (&bj);              /* and this thread too, while they work */
        for (k = 0; k < made; k++)
          pthread_join (bt[k], NULL);
      }
      free (x0);
    }
  if (img)
    heif_image_release (img);
  free (own);
  *ow = tw;
  *oh = th;
  return out;
}

/* --- threads ---

   With MWC (a Raspberry Pi 4), the threads LumenHEIF makes run on the
   worker cores: a photo from a phone is a grid of tiles (48 for an
   iPhone's 12 MP), and as many tiles are decoded at once as there are
   worker cores (grid_picture; libheif's own threads for the grids it
   doesn't do), while the program's own thread only waits; an AVIF of one
   piece is shared out by dav1d's own threads instead. Without MWC, or with
   Lumen$NoMWC set as for Lumen, all on one core, one tile at a time, as
   before; Lumen$Workers sets how many worker cores it may use. On Linux
   (the tests) LUMENHEIF_THREADS, default 1. */
static void threads (void)
{
#ifdef __riscos
  const char *v = getenv ("Lumen$NoMWC");
  long n;
  if ((v && *v && *v != '0') || !pthread_mwc_default_np || pthread_mwc_default_np (1) != 0)
    return;
  n = sysconf (_SC_NPROCESSORS_ONLN) - 1;   /* worker cores, while the default is on */
  if ((v = getenv ("Lumen$Workers")) && *v && atoi (v) < n)
    n = atoi (v);
  if (n < 1)
    {
      pthread_mwc_default_np (0);
      return;
    }
  nthreads = n > 8 ? 8 : (int) n;
#else
  const char *v = getenv ("LUMENHEIF_THREADS");
  if (v && atoi (v) > 1)
    nthreads = atoi (v) > 8 ? 8 : atoi (v);
#endif
}


int main (int argc, char **argv)
{
  struct heif_context *ctx;
  struct heif_image_handle *h = NULL, *th = NULL;
  struct heif_error e;
  const char *src, *image, *info, *why = NULL;
  unsigned char *rgb;
  char t[1200];
  int w, hh, maxside, pw, ph, rc;
  if (argc == 2 && !strcmp (argv[1], "selftest"))
    {
      choose_simd ();
      return selftest ();
    }
  if (argc < 5 || (strcmp (argv[1], "thumb") != 0 && strcmp (argv[1], "decode") != 0)
      || (strcmp (argv[1], "decode") == 0 && argc < 6))
    {
      fprintf (stderr, "LumenHEIF %s (libheif %s, FFmpeg's HEVC decoder)\n"
               "  LumenHEIF thumb SRC IMAGE INFO\n  LumenHEIF decode SRC IMAGE INFO MAXSIDE [NOISE [QUALITY [MEMORY]]]\n"
               "  (NOISE and QUALITY are for raw plug-ins and ignored; MEMORY: 1 the picture may be handed over in memory)\n",
               VERSION, heif_get_version ());
      return 2;
    }
  src = argv[2];
  image = argv[3];
  info = argv[4];
  choose_simd ();
  threads ();
  heif_init (NULL);
  ctx = heif_context_alloc ();
  if (!ctx)
    return fail (info, "not enough memory", NULL);
  /* tiles at once: 0 is one after another, on this thread */
  heif_context_set_max_decoding_threads (ctx, nthreads > 1 ? nthreads : 0);
  e = heif_context_read_from_file (ctx, src, NULL);
  if (e.code != heif_error_Ok)
    return fail (info, "not a HEIF photo Lumen can read", e.message);
  e = heif_context_get_primary_image_handle (ctx, &h);
  if (e.code != heif_error_Ok)
    return fail (info, "no photo in the file", e.message);
  w = heif_image_handle_get_width (h);
  hh = heif_image_handle_get_height (h);
  describe (src, ctx, h, w, hh, t, sizeof t);
  /* dav1d's own threads only for a picture of one piece (a grid's tiles
     are already shared out, one to a thread) */
  the_ctx = ctx;
  codec_threads = nthreads > 1 && !is_grid_handle (h) ? nthreads : 1;

  maxside = 0;
  if (strcmp (argv[1], "thumb") == 0)
    {
      /* The photo's own thumbnail if it has one (small: fast); else the photo, made small. */
      heif_item_id tid;
      if (heif_image_handle_get_list_of_thumbnail_IDs (h, &tid, 1) == 1
          && heif_image_handle_get_thumbnail (h, tid, &th).code == heif_error_Ok)
        {
          rgb = picture (th, THUMB_MAX, &pw, &ph, &why);
          heif_image_handle_release (th);
          if (rgb)
            goto write;
        }
      maxside = THUMB_MAX;
    }
  else
    maxside = atoi (argv[5]);
  rgb = picture (h, maxside, &pw, &ph, &why);
  if (!rgb)
    return fail (info, "can't decode the photo", why);
write:
  rc = handover_write (image, rgb, pw, ph, strcmp (argv[1], "decode") == 0 && argc > 8 && atoi (argv[8]) == 1);
  free (rgb);
  heif_image_handle_release (h);
  heif_context_free (ctx);
  heif_deinit ();
  if (rc)
    return fail (info, "can't write the picture", NULL);
  /* The details last: with where the picture is, if it's in memory. */
  strncat (t, handover_info (), sizeof t - strlen (t) - 1);
  if (write_info (info, t))
    {
      handover_drop ();
      return 1;
    }
  return 0;
}
