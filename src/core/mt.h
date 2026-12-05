/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* mt: Lumen's worker threads, on the Raspberry Pi 4's other cores (MWC).

   Lumen does its slow work a little at a time on core 0, between Wimp
   polls (thumbgen_step, export_step...). With MWC loaded, whole jobs of
   that kind can instead run on worker cores, several at once, while the
   desktop only looks to see when each has finished:

     mt_start (-1);                       once, early (0 workers: none)
     j = mt_run (work, arg, cleanup);     from the main thread; NULL: do it
                                          the old way, a step at a time
     ... later, on a null event ...
     if (mt_done (j)) { use arg; mt_free (j); }

   A job's function runs to the end on a worker. It may read and write
   files (in big blocks: each call to the filing system goes back to core 0)
   and malloc, but must not call the Wimp, the library's catalogue
   (SQLite) or a plug-in (rawjob): those stay on the main thread. A job
   that's no longer wanted is given up with mt_free before it's done: its
   function is asked to stop (mt_stopping) and its cleanup is called when
   it has, on the worker.

   Without MWC (an older machine, Lumen$NoMWC set) there are no workers,
   mt_run returns NULL and everything is as it was. On Linux (the tests)
   the number of workers comes from LUMEN_WORKERS (default none).

   mt_lock guards the tables Lumen makes when they're first wanted
   (develop, colour, ICC...): see MT_ONCE. It can be taken again by the
   thread holding it. */
#ifndef LUMEN_MT_H
#define LUMEN_MT_H

/* Starts the workers: want < 0 decides (MWC's cores less one, at most
   MT_MAX), 0 none. Returns how many. Once; later calls return the same. */
#define MT_MAX 3
int mt_start (int want);
int mt_workers (void);                 /* 0 until mt_start, or without MWC */
const char *mt_why_not (void);         /* why there are none, for the Activity window */

typedef struct mt_job mt_job;
/* NULL if there are no workers (or no memory). */
mt_job *mt_run (void (*fn) (void *arg, mt_job *self), void *arg, void (*cleanup) (void *arg));
int mt_done (const mt_job *j);         /* 1 once fn has returned */
int mt_stopping (const mt_job *j);     /* for fn: 1 when it's no longer wanted */
/* Done: frees the job (cleanup is the caller's). Not done: asks it to
   stop; cleanup (if any) and the freeing happen on the worker when it
   has. */
void mt_free (mt_job *j);
int mt_busy (void);                    /* jobs queued or running */

/* A stdio buffer for a file a worker may read or write: with workers,
   big enough that the whole file is one call to the filing system (each
   SWI a worker makes waits for core 0 to serve it in Lumen's turn, 10-20
   ms on a Pi, whatever its size); 64 KB otherwise. size: the file's, for
   reading (0 if not known). */
#include <stdio.h>
void mt_file_buffer (FILE *f, long long size, int writing);

/* The lock for tables made when first wanted (recursive). */
void mt_lock (void);
void mt_unlock (void);
/* if (!MT_READY (made)) { mt_lock (); if (!made) { ...; MT_SET (made); } mt_unlock (); } */
#define MT_READY(flag) __atomic_load_n (&(flag), __ATOMIC_ACQUIRE)
#define MT_SET(flag) __atomic_store_n (&(flag), 1, __ATOMIC_RELEASE)

#endif
