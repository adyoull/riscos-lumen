/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* simd.c: see simd.h. */
#include <stdlib.h>
#include "fsys.h"
#include "simd.h"

static int neon = -1;

int simd_built (void)
{
#if defined(__arm__)
  return 1;
#else
  return 0;
#endif
}

int simd_neon (void)
{
  int n = __atomic_load_n (&neon, __ATOMIC_ACQUIRE);   /* (worker threads too, MT) */
  if (n < 0)
    {
#ifdef __riscos
      const char *v = getenv ("Lumen$NEON");
#else
      const char *v = getenv ("LUMEN_NEON");
#endif
      if (!simd_built ())
        n = 0;
      else if (v && (*v == '0' || *v == '1'))
        n = *v == '1';
      else
        n = fsys_neon ();
      __atomic_store_n (&neon, n, __ATOMIC_RELEASE);
    }
  return n;
}

void simd_force (int on)
{
  __atomic_store_n (&neon, on < 0 ? -1 : simd_built () ? on != 0 : 0, __ATOMIC_RELEASE);
}
