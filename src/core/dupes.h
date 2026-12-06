/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* dupes: finding the same photo in the library twice.

   A file already in the library (the same bytes) isn't imported again, so
   what's left to find is the same picture in two different files: a copy
   saved again by another program or a phone, a resized copy, one whose
   EXIF was changed or taken out. Each photo's thumbnail gives a
   fingerprint (a difference hash: an 9 x 8 grey picture, a bit for each
   pair of neighbours, lighter on the left or not), which hardly changes
   when a picture is saved again, resized or compressed; two photos whose
   fingerprints differ in few bits look the same.

   So that the frames of a burst (taken a moment apart, of a scene that
   hardly moved) aren't counted, two photos that both say when they were
   taken must say the same second; and two from the same folder, at the
   same second, must be all but identical. */
#ifndef LUMEN_DUPES_H
#define LUMEN_DUPES_H
#include <stdint.h>
#include "catalog.h"

/* The fingerprint of an RGB picture (w x h, 3 bytes a pixel); DUPES_NONE
   for one too plain to tell from others (or too small). */
#define DUPES_NONE 0
uint64_t dupes_hash (const unsigned char *rgb, int w, int h);
int dupes_distance (uint64_t a, uint64_t b);   /* bits that differ */

#define DUPES_NEAR 6                   /* at most this many bits differ: the same picture */
#define DUPES_SAME_FOLDER 2            /* ... from the same folder, at the same second */

typedef struct
{
  cat_id version;
  uint64_t hash;
  int have_hash;
  char taken[20];                      /* "" if not known */
  unsigned folder;                     /* a hash of the folder its file is in */
} dupes_photo;

/* Puts the photos in groups of the same picture: group[i] is the group's
   number (from 0), or -1 for a photo like no other. Returns how many
   groups. */
int dupes_group (const dupes_photo *p, int n, int *group);

/* A folder's hash, from a file's path (all but its leaf). */
unsigned dupes_folder (const char *path);

#endif
