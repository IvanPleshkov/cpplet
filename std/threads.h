#pragma once

// C11 <threads.h>. No C++ counterpart (C++ uses <thread>/<mutex>); this is
// a minimal stub for parsing snippets that use the C11 threading API.
// Bodies are placeholders.

#include "time.h"  // struct timespec

#ifndef __STDC_NO_THREADS__

typedef int thrd_t;
typedef int mtx_t;
typedef int cnd_t;
typedef int tss_t;
typedef int once_flag;
typedef int (*thrd_start_t)(void*);
typedef void (*tss_dtor_t)(void*);

enum {
    thrd_success  = 0,
    thrd_busy     = 1,
    thrd_error    = 2,
    thrd_nomem    = 3,
    thrd_timedout = 4,
};

enum {
    mtx_plain     = 0,
    mtx_recursive = 1,
    mtx_timed     = 2,
};

#define TSS_DTOR_ITERATIONS 4
#define ONCE_FLAG_INIT 0
#ifndef __cplusplus   // a keyword there
#define thread_local _Thread_local
#endif

// thrd_*
int     thrd_create(thrd_t*, thrd_start_t, void*) { throw 0; }
int     thrd_equal(thrd_t, thrd_t)               { throw 0; }
thrd_t  thrd_current(void)                       { throw 0; }
int     thrd_sleep(const struct timespec*, struct timespec*) { throw 0; }
void    thrd_yield(void)                         { throw 0; }
int     thrd_detach(thrd_t)                      { throw 0; }
int     thrd_join(thrd_t, int*)                  { throw 0; }
void    thrd_exit(int)                           { throw 0; }

// mtx_*
int   mtx_init(mtx_t*, int)                       { throw 0; }
int   mtx_lock(mtx_t*)                            { throw 0; }
int   mtx_trylock(mtx_t*)                         { throw 0; }
int   mtx_timedlock(mtx_t*, const struct timespec*) { throw 0; }
int   mtx_unlock(mtx_t*)                          { throw 0; }
void  mtx_destroy(mtx_t*)                         { throw 0; }

// cnd_*
int   cnd_init(cnd_t*)                            { throw 0; }
int   cnd_signal(cnd_t*)                          { throw 0; }
int   cnd_broadcast(cnd_t*)                       { throw 0; }
int   cnd_wait(cnd_t*, mtx_t*)                    { throw 0; }
int   cnd_timedwait(cnd_t*, mtx_t*, const struct timespec*) { throw 0; }
void  cnd_destroy(cnd_t*)                         { throw 0; }

// tss_*
int   tss_create(tss_t*, tss_dtor_t)              { throw 0; }
void* tss_get(tss_t)                              { throw 0; }
int   tss_set(tss_t, void*)                       { throw 0; }
void  tss_delete(tss_t)                           { throw 0; }

// call_once
void  call_once(once_flag*, void (*)(void))       { throw 0; }

#endif  // !__STDC_NO_THREADS__
