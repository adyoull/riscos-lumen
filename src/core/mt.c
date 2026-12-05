/* Copyright (c) 2026 Andrew Youll
   Released under the MIT licence: see the LICENSE file.
   SPDX-License-Identifier: MIT */
/* mt.c: see mt.h. A small pool: MT_MAX threads at most, made at the
   start, each taking jobs from one queue. The main thread never waits for
   a worker (on RISC OS, core 0 waiting would hold up the very SWIs the
   worker is waiting on core 0 to run): it only looks. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mt.h"

#ifdef __riscos
/* UnixLib 5.0.3.13-rc9 and later (MWC). Weak: an older UnixLib still
   links, and then there are no workers. */
int pthread_mwc_default_np (int on) __attribute__ ((weak));
int pthread_attr_setmwc_np (pthread_attr_t *attr, int on) __attribute__ ((weak));
int pthread_setname_np (pthread_t thread, const char *name) __attribute__ ((weak));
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
      if (pthread_setname_np)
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
