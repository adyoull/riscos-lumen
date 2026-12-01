/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* sprite.c: see sprite.h. Reference: the RISC OS PRM's sprite format
   (book 1, OS_SpriteOp) and RISC OS 5's mode words (sprite types 1-6, 10
   and 16; bit 31 an 8-bit alpha mask; type 15 the extended word, its
   mode flags in bits 8-15). Little-endian words, read a byte at a time
   (no unaligned loads). */
#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "sprite.h"

#define MAX_FILE (256L * 1024 * 1024)
#define MAX_SIDE 32768
#define BG 0x3C                        /* masked pixels: Lumen's grey, as a PNG's transparency */

static uint32_t le32 (const unsigned char *p)
{
  return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static void put32 (unsigned char *p, uint32_t v)
{
  p[0] = (unsigned char) v;
  p[1] = (unsigned char) (v >> 8);
  p[2] = (unsigned char) (v >> 16);
  p[3] = (unsigned char) (v >> 24);
}

int sprite_is (const unsigned char *b, size_t len)
{
  uint32_t n, first, freeo, size, ww, hh, fb, lb, io, mo, mode;
  const unsigned char *s = b + 12;
  if (len < SPRITE_PROBE)
    return 0;
  n = le32 (b);
  first = le32 (b + 4);
  freeo = le32 (b + 8);
  if (n < 1 || n > 100000 || first != 16 || freeo < 16 + 44)
    return 0;
  size = le32 (s);
  ww = le32 (s + 16); hh = le32 (s + 20);
  fb = le32 (s + 24); lb = le32 (s + 28);
  io = le32 (s + 32); mo = le32 (s + 36);
  mode = le32 (s + 40);
  if (size < 44 || ww >= MAX_SIDE || hh >= MAX_SIDE || fb > 31 || lb > 31 || io < 44 || mo < 44 || io > size
      || mo > size)
    return 0;
  if (mode >= 256 && !(mode & 1))
    return 0;
  if (s[4] < 32 || s[4] > 126)
    return 0;                          /* a name starts with a character */
  return 1;
}

/* What a mode word says. */
typedef struct
{
  int bpp;
  int fmt;                    /* 0 palette, 1 1:5:5:5, 2 5:6:5, 3 4:4:4:4, 4 8:8:8:8 */
  int bgr;                    /* red and blue swapped (mode flag RGB) */
  int alpha;                  /* the top bits of a pixel are alpha */
  int xdpi, ydpi;
  int maskkind;               /* 0 a pixel's worth (old modes), 1 one bit, 2 eight bits of alpha */
} mode_desc;

/* Old screen modes 0-49: bits a pixel and the eigen factors (dpi 180 >> eig). */
static const unsigned char old_modes[50][3] = {
  { 1, 1, 2 }, { 2, 2, 2 }, { 4, 3, 2 }, { 0, 0, 0 }, { 1, 2, 2 }, { 2, 3, 2 }, { 0, 0, 0 }, { 0, 0, 0 },
  { 2, 1, 2 }, { 4, 2, 2 }, { 8, 3, 2 }, { 2, 1, 2 }, { 4, 1, 2 }, { 8, 2, 2 }, { 4, 1, 2 }, { 8, 1, 2 },
  { 4, 1, 2 }, { 4, 1, 2 }, { 1, 1, 1 }, { 2, 1, 1 }, { 4, 1, 1 }, { 8, 1, 1 }, { 4, 0, 1 }, { 1, 1, 1 },
  { 8, 1, 2 }, { 1, 1, 1 }, { 2, 1, 1 }, { 4, 1, 1 }, { 8, 1, 1 }, { 1, 1, 1 }, { 2, 1, 1 }, { 4, 1, 1 },
  { 8, 1, 1 }, { 1, 1, 2 }, { 2, 1, 2 }, { 4, 1, 2 }, { 8, 1, 2 }, { 1, 1, 2 }, { 2, 1, 2 }, { 4, 1, 2 },
  { 8, 1, 2 }, { 1, 1, 2 }, { 2, 1, 2 }, { 4, 1, 2 }, { 1, 1, 2 }, { 2, 1, 2 }, { 4, 1, 2 }, { 8, 2, 1 },
  { 4, 2, 1 }, { 8, 2, 1 }
};

static int mode_of (uint32_t mode, mode_desc *m, char *err, size_t en)
{
  memset (m, 0, sizeof *m);
  if (mode < 256)
    {
      if (mode >= 50 || !old_modes[mode][0])
        {
          snprintf (err, en, "This sprite is in screen mode %u, which Lumen doesn't know", (unsigned) mode);
          return -1;
        }
      m->bpp = old_modes[mode][0];
      m->xdpi = 180 >> old_modes[mode][1];
      m->ydpi = 180 >> old_modes[mode][2];
      m->maskkind = 0;
      return 0;
    }
  {
    int type = (int) ((mode >> 27) & 15);
    m->xdpi = (int) ((mode >> 1) & 0x1FFF);
    m->ydpi = (int) ((mode >> 14) & 0x1FFF);
    m->maskkind = mode >> 31 ? 2 : 1;
    if (type == 15)
      {
        unsigned flags = (mode >> 8) & 0xFF;   /* mode flags 8-15 */
        type = (int) ((mode >> 20) & 127);
        m->xdpi = 180 >> ((mode >> 4) & 3);
        m->ydpi = 180 >> ((mode >> 6) & 3);
        m->bgr = (flags >> 6) & 1;     /* ModeFlag_DataFormatSub_RGB, bit 14 */
        m->alpha = (flags >> 7) & 1;   /* ModeFlag_DataFormatSub_Alpha, bit 15 */
        m->maskkind = 1;
      }
    if (m->xdpi <= 0) m->xdpi = 90;
    if (m->ydpi <= 0) m->ydpi = 90;
    switch (type)
      {
      case 1: m->bpp = 1; break;
      case 2: m->bpp = 2; break;
      case 3: m->bpp = 4; break;
      case 4: m->bpp = 8; break;
      case 5: m->bpp = 16; m->fmt = 1; break;
      case 6: m->bpp = 32; m->fmt = 4; break;
      case 10: m->bpp = 16; m->fmt = 2; break;
      case 16: m->bpp = 16; m->fmt = 3; m->alpha = 1; break;
      default:
        snprintf (err, en, type == 7 ? "Lumen can't read CMYK sprites"
                  : type == 9 ? "Lumen can't read JPEG sprites" : "Lumen can't read this kind of sprite (type %d)", type);
        return -1;
      }
  }
  return 0;
}

/* The desktop's colours, for a sprite without a palette. */
static void default_palette (int bpp, unsigned char pal[256][3])
{
  static const uint32_t wimp16[16] = {
    0xFFFFFF, 0xDDDDDD, 0xBBBBBB, 0x999999, 0x777777, 0x555555, 0x333333, 0x000000,
    0x004499, 0xEEEE00, 0x00CC00, 0xDD0000, 0xEEEEBB, 0x558800, 0xFFBB00, 0x00BBFF
  };
  static const uint32_t wimp4[4] = { 0xFFFFFF, 0xBBBBBB, 0x555555, 0x000000 };
  int i;
  for (i = 0; i < 256; i++)
    {
      uint32_t c;
      if (bpp == 1)
        c = (i & 1) ? 0x000000 : 0xFFFFFF;
      else if (bpp == 2)
        c = wimp4[i & 3];
      else if (bpp == 4)
        c = wimp16[i & 15];
      else
        {
          /* The 256-colour palette: bits B3 G3 G2 R3 B2 R2 T1 T0. */
          int t = i & 3, r = ((i >> 2) & 1) << 2 | ((i >> 4) & 1) << 3 | t, g = ((i >> 5) & 1) << 2 | ((i >> 6) & 1) << 3 | t,
              b = ((i >> 3) & 1) << 2 | ((i >> 7) & 1) << 3 | t;
          c = (uint32_t) (r * 17) << 16 | (uint32_t) (g * 17) << 8 | (uint32_t) (b * 17);
        }
      pal[i][0] = (unsigned char) (c >> 16);
      pal[i][1] = (unsigned char) (c >> 8);
      pal[i][2] = (unsigned char) c;
    }
}

/* A sprite found in the file, checked against it. */
typedef struct
{
  size_t off;                 /* in the file */
  mode_desc m;
  int pw, h;                  /* pixels across (stored), rows */
  int first;                  /* the bit the first pixel starts at */
  size_t stride;
  size_t img, mask;           /* in the file; mask 0: none */
  size_t mstride;
  int npal;                   /* palette entries in the file */
  char name[13];
} found;

static int check_sprite (const unsigned char *d, size_t fsize, size_t off, found *f, char *err, size_t en)
{
  const unsigned char *s = d + off;
  uint32_t size, ww, hh, fb, lb, io, mo;
  long long bits;
  int k;
  if (off + 44 > fsize)
    return -1;
  size = le32 (s);
  ww = le32 (s + 16); hh = le32 (s + 20);
  fb = le32 (s + 24); lb = le32 (s + 28);
  io = le32 (s + 32); mo = le32 (s + 36);
  memset (f, 0, sizeof *f);
  f->off = off;
  for (k = 0; k < 12 && s[4 + k] >= 32; k++)
    f->name[k] = (char) s[4 + k];
  if (size < 44 || off + size > fsize || ww >= MAX_SIDE || hh >= MAX_SIDE || fb > 31 || lb > 31 || io < 44 || mo < 44)
    {
      snprintf (err, en, "This sprite file is damaged");
      return -1;
    }
  if (mode_of (le32 (s + 40), &f->m, err, en))
    return -1;
  if (le32 (s + 40) >= 256)
    fb = 0;                            /* new sprites have no wastage on the left */
  f->first = (int) fb;
  f->stride = ((size_t) ww + 1) * 4;
  bits = ((long long) ww + 1) * 32 - fb - (31 - lb);
  f->pw = (int) (bits / f->m.bpp);
  f->h = (int) hh + 1;
  if (f->pw < 1)
    {
      snprintf (err, en, "This sprite is empty");
      return -1;
    }
  if ((size_t) io + f->stride * (size_t) f->h > size)
    {
      snprintf (err, en, "This sprite file is damaged (cut short?)");
      return -1;
    }
  f->img = off + io;
  f->npal = f->m.bpp <= 8 ? (int) ((io - 44) / 8) : 0;
  if (mo != io)
    {
      size_t ms = f->m.maskkind == 0 ? f->stride : f->m.maskkind == 1 ? (((size_t) f->pw + 31) / 32) * 4
                  : ((size_t) f->pw + 3) & ~(size_t) 3;
      if ((size_t) mo + ms * (size_t) f->h <= size)
        {
          f->mask = off + mo;
          f->mstride = ms;
        }
    }
  return 0;
}

/* The file read whole, and its biggest sprite. */
static unsigned char *read_file (FILE *f, size_t *len, char *err, size_t en)
{
  long size;
  unsigned char *d;
  if (fseek (f, 0, SEEK_END) != 0 || (size = ftell (f)) < 12 + 44 || size > MAX_FILE || fseek (f, 0, SEEK_SET) != 0)
    {
      snprintf (err, en, "This sprite file is too small or too big to read");
      return NULL;
    }
  d = malloc ((size_t) size);
  if (!d)
    {
      snprintf (err, en, "Not enough memory to read this sprite");
      return NULL;
    }
  if (fread (d, 1, (size_t) size, f) != (size_t) size)
    {
      free (d);
      snprintf (err, en, "This sprite file can't be read");
      return NULL;
    }
  *len = (size_t) size;
  return d;
}

static int biggest (const unsigned char *d, size_t len, found *best, int *count, char *err, size_t en)
{
  uint32_t n = le32 (d), first = le32 (d + 4), i;
  size_t off = first >= 4 ? first - 4 : 0;
  long long most = -1;
  char e1[160] = "";
  *count = 0;
  for (i = 0; i < n && off + 44 <= len; i++)
    {
      found f;
      uint32_t size = le32 (d + off);
      char e[160];
      if (check_sprite (d, len, off, &f, e, sizeof e) == 0)
        {
          long long area = (long long) f.pw * f.h;
          (*count)++;
          if (area > most)
            most = area, *best = f;
        }
      else if (!e1[0])
        snprintf (e1, sizeof e1, "%s", e);
      if (size < 44)
        break;
      off += size;
    }
  if (most < 0)
    {
      snprintf (err, en, "%s", e1[0] ? e1 : "There's no sprite in this file");
      return -1;
    }
  return 0;
}

static void info_of (const found *f, int count, sprite_info *si)
{
  int rx = f->m.ydpi == 2 * f->m.xdpi ? 2 : f->m.ydpi == 4 * f->m.xdpi ? 4 : 1;
  int ry = f->m.xdpi == 2 * f->m.ydpi ? 2 : f->m.xdpi == 4 * f->m.ydpi ? 4 : 1;
  memset (si, 0, sizeof *si);
  si->w = f->pw * rx;
  si->h = f->h * ry;
  si->bpp = f->m.bpp;
  si->masked = f->mask != 0 || f->m.alpha;
  si->nsprites = count;
  snprintf (si->name, sizeof si->name, "%s", f->name);
  si->xdpi = f->m.xdpi;
  si->ydpi = f->m.ydpi;
}

int sprite_read_info (FILE *f, sprite_info *si, char *err, size_t en)
{
  size_t len;
  unsigned char *d = read_file (f, &len, err, en);
  found b;
  int count, r;
  if (!d)
    return -1;
  r = biggest (d, len, &b, &count, err, en);
  if (r == 0)
    info_of (&b, count, si);
  free (d);
  return r;
}

static unsigned pixel_at (const unsigned char *row, int first, int bpp, int x)
{
  size_t bit = (size_t) first + (size_t) x * (size_t) bpp;
  const unsigned char *p = row + bit / 8;
  switch (bpp)
    {
    case 1: case 2: case 4:
      return (unsigned) (*p >> (bit % 8)) & ((1u << bpp) - 1);
    case 8:
      return *p;
    case 16:
      return (unsigned) p[0] | (unsigned) p[1] << 8;
    default:
      return le32 (p);
    }
}

int sprite_load (FILE *fp, rgb_image *img, sprite_info *si, char *err, size_t en)
{
  size_t len;
  unsigned char *d = read_file (fp, &len, err, en), pal[256][3];
  found f;
  int count, x, y, rx, ry, k;
  unsigned char *line;
  if (!d)
    return -1;
  if (biggest (d, len, &f, &count, err, en))
    {
      free (d);
      return -1;
    }
  info_of (&f, count, si);
  rx = si->w / f.pw;
  ry = si->h / f.h;
  img->w = si->w;
  img->h = si->h;
  img->rgb = malloc ((size_t) img->w * img->h * 3);
  line = malloc ((size_t) f.pw * 3);
  if (!img->rgb || !line)
    {
      free (img->rgb);
      free (line);
      free (d);
      img->rgb = NULL;
      snprintf (err, en, "Not enough memory for this sprite");
      return -1;
    }
  if (f.m.bpp <= 8)
    {
      default_palette (f.m.bpp, pal);
      for (k = 0; k < f.npal && k < 256; k++)
        {
          uint32_t w = le32 (d + f.off + 44 + 8 * (size_t) k);
          pal[k][0] = (unsigned char) (w >> 8);
          pal[k][1] = (unsigned char) (w >> 16);
          pal[k][2] = (unsigned char) (w >> 24);
        }
    }
  for (y = 0; y < f.h; y++)
    {
      const unsigned char *row = d + f.img + (size_t) y * f.stride;
      const unsigned char *mrow = f.mask ? d + f.mask + (size_t) y * f.mstride : NULL;
      for (x = 0; x < f.pw; x++)
        {
          unsigned v = pixel_at (row, f.first, f.m.bpp, x), r, g, b, a = 255;
          unsigned char *o = line + 3 * x;
          switch (f.m.fmt)
            {
            case 0:
              r = pal[v & 255][0]; g = pal[v & 255][1]; b = pal[v & 255][2];
              break;
            case 1:
              r = (v & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; b = ((v >> 10) & 31) * 255 / 31;
              if (f.m.alpha)
                a = v & 0x8000 ? 255 : 0;
              break;
            case 2:
              r = (v & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = ((v >> 11) & 31) * 255 / 31;
              break;
            case 3:
              r = (v & 15) * 17; g = ((v >> 4) & 15) * 17; b = ((v >> 8) & 15) * 17; a = ((v >> 12) & 15) * 17;
              break;
            default:
              r = v & 255; g = (v >> 8) & 255; b = (v >> 16) & 255;
              if (f.m.alpha)
                a = v >> 24;
              break;
            }
          if (f.m.bgr)
            {
              unsigned t = r;
              r = b;
              b = t;
            }
          if (mrow)
            {
              unsigned mv = f.m.maskkind == 0 ? pixel_at (mrow, f.first, f.m.bpp, x)
                            : f.m.maskkind == 1 ? (mrow[x / 8] >> (x % 8)) & 1 : mrow[x];
              if (f.m.maskkind == 2)
                a = a * mv / 255;
              else if (!mv)
                a = 0;
            }
          if (a < 255)
            {
              r = (r * a + BG * (255 - a) + 127) / 255;
              g = (g * a + BG * (255 - a) + 127) / 255;
              b = (b * a + BG * (255 - a) + 127) / 255;
            }
          o[0] = (unsigned char) r;
          o[1] = (unsigned char) g;
          o[2] = (unsigned char) b;
        }
      for (k = 0; k < ry; k++)
        {
          unsigned char *out = img->rgb + ((size_t) y * ry + k) * img->w * 3;
          if (rx == 1)
            memcpy (out, line, (size_t) f.pw * 3);
          else
            for (x = 0; x < img->w; x++)
              memcpy (out + 3 * x, line + 3 * (x / rx), 3);
        }
    }
  free (line);
  free (d);
  return 0;
}

/* --- writing --- */

struct sprite_writer
{
  FILE *f;
  int w, h, y, bad;
  unsigned char *row;
};

sprite_writer *sprite_write_start (FILE *f, int w, int h, const char *name, char *err, size_t en)
{
  sprite_writer *sw;
  unsigned char hd[12 + 44];
  size_t data;
  int k;
  if (w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE)
    {
      snprintf (err, en, "Too big for a sprite");
      return NULL;
    }
  data = (size_t) w * h * 4;
  if (data > (size_t) MAX_FILE)
    {
      snprintf (err, en, "Too big for a sprite");
      return NULL;
    }
  sw = calloc (1, sizeof *sw);
  if (!sw || !(sw->row = malloc ((size_t) w * 4)))
    {
      free (sw);
      snprintf (err, en, "Not enough memory");
      return NULL;
    }
  sw->f = f;
  sw->w = w;
  sw->h = h;
  memset (hd, 0, sizeof hd);
  put32 (hd, 1);                         /* one sprite */
  put32 (hd + 4, 16);                    /* the first, after the area's 16 bytes */
  put32 (hd + 8, (uint32_t) (16 + 44 + data));   /* the free space */
  put32 (hd + 12, (uint32_t) (44 + data));
  for (k = 0; k < 12 && name && name[k]; k++)
    {
      int c = tolower ((unsigned char) name[k]);
      hd[16 + k] = (unsigned char) (c <= 32 || c > 126 ? '_' : c);
    }
  if (!k)
    memcpy (hd + 16, "picture", 7);
  put32 (hd + 28, (uint32_t) (w - 1));    /* words across, less one */
  put32 (hd + 32, (uint32_t) (h - 1));
  put32 (hd + 36, 0);                     /* first bit */
  put32 (hd + 40, 31);                    /* last bit */
  put32 (hd + 44, 44);                    /* the picture, straight after */
  put32 (hd + 48, 44);                    /* no mask */
  put32 (hd + 52, (6u << 27) | (90u << 14) | (90u << 1) | 1u);   /* 32 bits a pixel, 90 dpi */
  if (fwrite (hd, 1, sizeof hd, f) != sizeof hd)
    sw->bad = 1;
  return sw;
}

int sprite_write_row (sprite_writer *sw, const unsigned char *rgb)
{
  int x;
  if (sw->y >= sw->h)
    return -1;
  for (x = 0; x < sw->w; x++, rgb += 3)
    put32 (sw->row + 4 * x, (uint32_t) rgb[0] | (uint32_t) rgb[1] << 8 | (uint32_t) rgb[2] << 16);
  if (fwrite (sw->row, 4, (size_t) sw->w, sw->f) != (size_t) sw->w)
    sw->bad = 1;
  sw->y++;
  return sw->bad ? -1 : 0;
}

void sprite_write_free (sprite_writer *sw)
{
  if (!sw)
    return;
  free (sw->row);
  free (sw);
}

int sprite_write_finish (sprite_writer *sw, char *err, size_t en)
{
  int r = sw->bad || sw->y != sw->h ? -1 : 0;
  if (r)
    snprintf (err, en, "The sprite couldn't be written (is the disc full?)");
  sprite_write_free (sw);
  return r;
}

int sprite_save (const rgb_image *img, const char *path, const char *name, char *err, size_t en)
{
  FILE *f = fopen (path, "wb");
  sprite_writer *sw;
  int y, r;
  if (!f)
    {
      snprintf (err, en, "Can't write %s", path);
      return -1;
    }
  sw = sprite_write_start (f, img->w, img->h, name, err, en);
  if (!sw)
    {
      fclose (f);
      remove (path);
      return -1;
    }
  for (y = 0; y < img->h; y++)
    sprite_write_row (sw, img->rgb + (size_t) y * img->w * 3);
  r = sprite_write_finish (sw, err, en);
  if (fclose (f) != 0 && !r)
    {
      snprintf (err, en, "Can't write %s (is the disc full?)", path);
      r = -1;
    }
  if (r)
    remove (path);
  return r;
}
