/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* mt.c: see mt.h. A small pool: MT_MAX threads at most, made at the
   start, each taking jobs from one queue. The main thread never waits for
   a worker (on RISC OS, core 0 waiting would hold up the very SWIs the
   worker is waiting on core 0 to run): it only looks. */
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mt.h"

#ifdef __riscos
/* UnixLib 5.0.3.13-rc9 and later (MWC). Weak, for the tests' fake
   RISC OS; in a real link they're there, in the same object as
   pthread_create. pthread_setname_np isn't weak: a weak reference in a
   static link doesn't pull a function out of libunixlib.a by itself, so
   the threads' names (for !Cores) were never set. */
int pthread_mwc_default_np (int on) __attribute__ ((weak));
int pthread_attr_setmwc_np (pthread_attr_t *attr, int on) __attribute__ ((weak));
int pthread_setname_np (pthread_t thread, const char *name);
#endif

#define STACK (512 * 1024)              /* libjpeg, libpng and Lumen's own: well under */

enum { QUEUED, RUNNING, DONE };

struct mt_job
{
  void (*fn) (void *, mt_job *);
  void *arg;
  void (*cleanup) (void *);
  int state;                           /* atomic */
  int stop;                            /* atomic: no longer wanted */
  int orphan;                          /* under the queue lock: freed by the worker */
  mt_job *next;
};

static int started, nworkers;
static char why[120] = "not started";
static pthread_t threads[MT_MAX];
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcond = PTHREAD_COND_INITIALIZER;
static mt_job *qhead, *qtail;
static int active;                     /* queued or running (under qlock) */
static pthread_mutex_t tlock;          /* mt_lock's: recursive */

/* Bands (mt_bands): the call being shared out, if any. */
typedef struct band_call
{
  mt_band_fn *fn;
  void *ctx;
  int y1, chunk;
  int next;                            /* the next row to hand out (atomic) */
  int refs;                            /* helpers inside it (under blk) */
} band_call;
static int nhelpers;
static pthread_t main_thread, helpers[MT_MAX];
static pthread_mutex_t blk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bwake = PTHREAD_COND_INITIALIZER, bdone = PTHREAD_COND_INITIALIZER;
static band_call *bcur;
static unsigned bgen;
static int band_owner;                 /* atomic: a call is sharing out (1) or not (0) */
static int bands_off;                  /* mt_bands_switch (0), Lumen$NoBands */

void mt_bands_switch (int on) { bands_off = !on; }

static void band_work (band_call *c, int slot)
{
  int a;
  while ((a = __atomic_fetch_add (&c->next, c->chunk, __ATOMIC_RELAXED)) < c->y1)
    c->fn (c->ctx, a, a + c->chunk < c->y1 ? a + c->chunk : c->y1, slot);
}

static void *helper (void *arg)
{
  int slot = (int) (long) arg;
  unsigned seen = 0;
  for (;;)
    {
      band_call *c;
      pthread_mutex_lock (&blk);
      while (bgen == seen)
        pthread_cond_wait (&bwake, &blk);
      seen = bgen;
      c = bcur;
      if (c)
        c->refs++;
      pthread_mutex_unlock (&blk);
      if (!c)
        continue;
      band_work (c, slot);
      pthread_mutex_lock (&blk);
      if (--c->refs == 0)
        pthread_cond_signal (&bdone);
      pthread_mutex_unlock (&blk);
    }
  return NULL;
}

static int mt_busy_jobs (void)
{
  int n;
  pthread_mutex_lock (&qlock);
  n = active;
  pthread_mutex_unlock (&qlock);
  return n;
}

int mt_band_slots (void) { return 1 + nhelpers; }

void mt_bands (mt_band_fn *fn, void *ctx, int y0, int y1, int grain)
{
  band_call c;
  int n = y1 - y0, parts;
  if (n <= 0)
    return;
  if (grain < 1)
    grain = 1;
  /* On one thread: without helpers; for a little; from a worker when
     other jobs are running too (they have the cores); and when a call is
     already sharing out (a band within a band, or another thread's). */
  if (!nhelpers || bands_off || n < 2 * grain
      || (!pthread_equal (pthread_self (), main_thread) && mt_busy_jobs () > 1)
      || __atomic_exchange_n (&band_owner, 1, __ATOMIC_ACQUIRE))
    {
      fn (ctx, y0, y1, 0);
      return;
    }
  /* Pieces: about four for each thread (so one held up costs little),
     no smaller than grain. */
  parts = 4 * (1 + nhelpers);
  c.fn = fn;
  c.ctx = ctx;
  c.y1 = y1;
  c.chunk = (n + parts - 1) / parts;
  if (c.chunk < grain)
    c.chunk = grain;
  c.next = y0;
  c.refs = 0;
  pthread_mutex_lock (&blk);
  bcur = &c;
  bgen++;
  pthread_cond_broadcast (&bwake);
  pthread_mutex_unlock (&blk);
  band_work (&c, 0);
  /* All handed out: no more helpers may join; wait for those inside. */
  pthread_mutex_lock (&blk);
  bcur = NULL;
  while (c.refs > 0)
    pthread_cond_wait (&bdone, &blk);
  pthread_mutex_unlock (&blk);
  __atomic_store_n (&band_owner, 0, __ATOMIC_RELEASE);
}

static void *worker (void *unused)
{
  (void) unused;
  for (;;)
    {
      mt_job *j;
      int orphan;
      pthread_mutex_lock (&qlock);
      while (!qhead)
        pthread_cond_wait (&qcond, &qlock);
      j = qhead;
      qhead = j->next;
      if (!qhead)
        qtail = NULL;
      __atomic_store_n (&j->state, RUNNING, __ATOMIC_RELEASE);
      pthread_mutex_unlock (&qlock);
      if (!__atomic_load_n (&j->stop, __ATOMIC_ACQUIRE))
        j->fn (j->arg, j);
      pthread_mutex_lock (&qlock);
      __atomic_store_n (&j->state, DONE, __ATOMIC_RELEASE);
      orphan = j->orphan;
      active--;
      pthread_mutex_unlock (&qlock);
      if (orphan)
        {
          if (j->cleanup)
            j->cleanup (j->arg);
          free (j);
        }
    }
  return NULL;
}

/* How many to have. */
static int decide (int want)
{
#ifdef __riscos
  long n;
  const char *v = getenv ("Lumen$NoMWC");
  if (want == 0)
    {
      strcpy (why, "switched off");
      return 0;
    }
  if (v && *v && *v != '0')
    {
      strcpy (why, "Lumen$NoMWC is set");
      return 0;
    }
  if (!pthread_mwc_default_np || !pthread_attr_setmwc_np)
    {
      strcpy (why, "this UnixLib has no MWC");
      return 0;
    }
  if (pthread_mwc_default_np (1) != 0)
    {
      strcpy (why, "MWC isn't loaded");
      return 0;
    }
  n = sysconf (_SC_NPROCESSORS_ONLN);  /* worker cores + 1 while the default is on */
  pthread_mwc_default_np (0);          /* only the threads made here go out */
  if (n < 2)
    {
      strcpy (why, "MWC has no worker cores");
      return 0;
    }
  n--;
  if ((v = getenv ("Lumen$Workers")) && *v)
    n = atoi (v);
  if (want > 0 && want < n)
    n = want;
  return n < 0 ? 0 : n > MT_MAX ? MT_MAX : (int) n;
#else
  const char *v = getenv ("LUMEN_WORKERS");
  int n = want >= 0 ? want : v ? atoi (v) : 0;
  if (n <= 0)
    strcpy (why, "LUMEN_WORKERS isn't set");
  return n < 0 ? 0 : n > MT_MAX ? MT_MAX : n;
#endif
}

/* MWC 1.17 and later (interface level 16) run the highest priority ready
   thread on the worker cores, and 1.18 starts one that wakes at once.
   The band helpers work while someone waits for the Viewer, so they go
   above normal (+4); the job workers make thumbnails and exports in the
   background, so they go below (-4): a redraw no longer waits for a
   slice of a thumbnail to end. UnixLib 5.0.3.15 gives the range -16..15
   only once a worker thread exists and MWC has priorities; otherwise it
   stays 0..0 and nothing is asked. Lumen$NoPriority leaves them all 0. */
static int prio_jobs, prio_bands;

static void set_priorities (void)
{
#ifdef __riscos
  struct sched_param sp;
  const char *v = getenv ("Lumen$NoPriority");
  int k;
  if ((v && *v && *v != '0') || sched_get_priority_max (SCHED_OTHER) < 4
      || sched_get_priority_min (SCHED_OTHER) > -4)
    return;
  for (k = 0; k < nworkers; k++)
    {
      sp.sched_priority = -4;
      if (pthread_setschedparam (threads[k], SCHED_OTHER, &sp) == 0)
        prio_jobs = -4;
    }
  for (k = 0; k < nhelpers; k++)
    {
      sp.sched_priority = 4;
      if (pthread_setschedparam (helpers[k], SCHED_OTHER, &sp) == 0)
        prio_bands = 4;
    }
#endif
}

void mt_priorities (int *jobs, int *bands)
{
  *jobs = prio_jobs;
  *bands = prio_bands;
}

int mt_start (int want)
{
  pthread_mutexattr_t ma;
  int n, k;
  if (started)
    return nworkers;
  started = 1;
  n = decide (want);
  if (n <= 0)
    return 0;
  pthread_mutexattr_init (&ma);
  pthread_mutexattr_settype (&ma, PTHREAD_MUTEX_RECURSIVE);
  if (pthread_mutex_init (&tlock, &ma) != 0)
    {
      pthread_mutexattr_destroy (&ma);
      strcpy (why, "no lock");
      return 0;
    }
  pthread_mutexattr_destroy (&ma);
  for (k = 0; k < n; k++)
    {
      pthread_attr_t a;
      int r;
      pthread_attr_init (&a);
      pthread_attr_setstacksize (&a, STACK);
      pthread_attr_setdetachstate (&a, PTHREAD_CREATE_DETACHED);
#ifdef __riscos
      pthread_attr_setmwc_np (&a, 1);
#endif
      r = pthread_create (&threads[k], &a, worker, NULL);
      pthread_attr_destroy (&a);
      if (r != 0)
        break;
#ifdef __riscos
      {
        char name[16] = "Lumen worker 1";
        name[13] = (char) ('1' + k);
        pthread_setname_np (threads[k], name);
      }
#endif
    }
  nworkers = k;
  if (!k)
    strcpy (why, "no threads could be made");
  else
    why[0] = '\0';
  /* The band helpers: as many again, waiting for mt_bands */
  main_thread = pthread_self ();
#ifdef __riscos
  {
    const char *v = getenv ("Lumen$NoBands");
    bands_off = v && *v && *v != '0';
  }
#else
  bands_off = getenv ("LUMEN_NOBANDS") != NULL;
#endif
  for (k = 0; k < nworkers; k++)
    {
      pthread_attr_t a;
      int r;
      pthread_attr_init (&a);
      pthread_attr_setstacksize (&a, STACK);
      pthread_attr_setdetachstate (&a, PTHREAD_CREATE_DETACHED);
#ifdef __riscos
      pthread_attr_setmwc_np (&a, 1);
#endif
      r = pthread_create (&helpers[k], &a, helper, (void *) (long) (k + 1));
      pthread_attr_destroy (&a);
      if (r != 0)
        break;
#ifdef __riscos
      {
        char name[16] = "Lumen bands 1";
        name[12] = (char) ('1' + k);
        pthread_setname_np (helpers[k], name);
      }
#endif
    }
  nhelpers = k;
  set_priorities ();
  return nworkers;
}

int mt_workers (void) { return nworkers; }

const char *mt_why_not (void) { return why; }

mt_job *mt_run (void (*fn) (void *, mt_job *), void *arg, void (*cleanup) (void *))
{
  mt_job *j;
  if (!nworkers || !(j = calloc (1, sizeof *j)))
    return NULL;
  j->fn = fn;
  j->arg = arg;
  j->cleanup = cleanup;
  pthread_mutex_lock (&qlock);
  if (qtail)
    qtail->next = j;
  else
    qhead = j;
  qtail = j;
  active++;
  pthread_cond_signal (&qcond);
  pthread_mutex_unlock (&qlock);
  return j;
}

int mt_done (const mt_job *j)
{
  return __atomic_load_n (&j->state, __ATOMIC_ACQUIRE) == DONE;
}

int mt_stopping (const mt_job *j)
{
  return __atomic_load_n (&j->stop, __ATOMIC_ACQUIRE);
}

void mt_free (mt_job *j)
{
  int done;
  if (!j)
    return;
  __atomic_store_n (&j->stop, 1, __ATOMIC_RELEASE);
  pthread_mutex_lock (&qlock);
  done = j->state == DONE;
  if (!done)
    j->orphan = 1;
  pthread_mutex_unlock (&qlock);
  if (done)
    free (j);
}

int mt_busy (void)
{
  int n;
  if (!nworkers)
    return 0;
  pthread_mutex_lock (&qlock);
  n = active;
  pthread_mutex_unlock (&qlock);
  return n > 0;
}

void mt_file_buffer (FILE *f, long long size, int writing)
{
  size_t n = 64 * 1024;
  if (nworkers)
    {
      if (writing)
        n = 4u << 20;
      else if (size <= 0)
        n = 1u << 20;
      else
        n = size > (32 << 20) ? 32u << 20 : (size_t) size + 64;
      if (n < 64 * 1024)
        n = 64 * 1024;
    }
  setvbuf (f, NULL, _IOFBF, n);
}

void mt_lock (void)
{
  if (nworkers)
    pthread_mutex_lock (&tlock);
}

void mt_unlock (void)
{
  if (nworkers)
    pthread_mutex_unlock (&tlock);
}
