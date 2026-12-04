/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* cms: colour management with Little CMS (third_party/lcms2, MIT).

   Lumen's pictures are sRGB. This module turns them into what a monitor
   shows correctly (its ICC profile, from Choices), and shows how a
   printer and paper will print them (soft-proofing: through the
   printer's profile, which may have a smaller range of colours, and back
   to the monitor), optionally marking the colours the printer can't
   reach. It also converts to and from ProPhoto RGB for colour.c.

   Profiles are ICC files of any version and class that Little CMS
   reads: a monitor's (matrix and curves, or tables), a printer's (RGB
   or CMYK, as printing services and paper makers give them). */
#ifndef LUMEN_CMS_H
#define LUMEN_CMS_H
#include <stddef.h>
#include <stdint.h>

enum { CMS_PERCEPTUAL = 0, CMS_RELATIVE = 1 };

/* The monitor's profile: path, or NULL or "" for none (sRGB, as RISC OS
   shows). 0, or -1 with a message (it stays as it was). */
int cms_set_display (const char *path, char *err, size_t n);
/* The printer's profile for soft-proofing, and how colours it can't
   print are brought in (CMS_PERCEPTUAL or CMS_RELATIVE). */
int cms_set_proof (const char *path, int intent, char *err, size_t n);
int cms_has_proof (void);
/* Soft-proofing on or off, and the gamut warning (colours the printer
   can't reach shown in magenta) with it. No effect without a printer
   profile. */
void cms_set_proofing (int on, int gamut_warning);
int cms_proofing (void);
int cms_gamut_warning (void);
/* 1 if the pixels shown need cms_display32 (a monitor profile, or
   soft-proofing). */
int cms_display_active (void);
/* n pixels for the screen, in place: 32-bit words, red in the low byte
   (Lumen's sprites); and 8-bit RGB. As they are when nothing's active. */
void cms_display32 (uint32_t *px, size_t n);
void cms_display24 (unsigned char *rgb, size_t n);
/* For the monitor's profile only, never soft-proofed (thumbnails). */
void cms_monitor24 (unsigned char *rgb, size_t n);
/* A profile's description ("Dell U2723QE", "SC-P900 Premium Luster"...)
   and its colour space ("RGB", "CMYK"...), for Choices. 0, or -1 if it
   isn't a profile Lumen can use. */
int cms_profile_describe (const char *path, char *desc, size_t dn, char *space, size_t sn);

/* ProPhoto RGB (ROMM RGB: D50, gamma 1.8), for colour.c: n pixels of
   8-bit RGB converted in place. */
void cms_srgb_to_prophoto (unsigned char *rgb, size_t n);
void cms_prophoto_to_srgb (unsigned char *rgb, size_t n);
/* The same at 16 bits a sample. */
void cms_srgb16_to_prophoto (uint16_t *rgb, size_t n);
void cms_prophoto16_to_srgb (uint16_t *rgb, size_t n);

#endif
