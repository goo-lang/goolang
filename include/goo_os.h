/* include/goo_os.h — the seam. Production: src/runtime/goo_os_posix.c.
 * Simulator: src/runtime/sim/sim_os.c. The two never link together. */
#ifndef GOO_OS_H
#define GOO_OS_H
#include <stdint.h>
#include <ucontext.h>
#include "runtime.h"        /* goo_mutex_t, goo_cond_t, goo_goroutine_t,
                              * goo_thread_t (forward-declared in runtime.h) */

typedef void* (*goo_thread_func_t)(void* arg);

/* Mutex: names unchanged, definitions move from sync.c. */
goo_mutex_t* goo_mutex_new(void);
void         goo_mutex_free(goo_mutex_t* mutex);
void         goo_mutex_lock(goo_mutex_t* mutex);
void         goo_mutex_unlock(goo_mutex_t* mutex);
int          goo_mutex_try_lock(goo_mutex_t* mutex);

/* Condvar: new. Replaces every pthread_cond_* in channels.c and sync.c. */
goo_cond_t*  goo_cond_new(void);
void         goo_cond_free(goo_cond_t* cond);
void         goo_cond_wait(goo_cond_t* cond, goo_mutex_t* mutex);
void         goo_cond_signal(goo_cond_t* cond);
void         goo_cond_broadcast(goo_cond_t* cond);
/* A timed wait (Task B5: the timer thread). deadline_ns is absolute on the
 * goo_platform_time_ns() clock (CLOCK_MONOTONIC). Returns 1 on a timeout, 0
 * on a signal or a spurious return. goo_cond_new puts every condvar on the
 * monotonic clock, so a change of the wall clock moves no deadline. */
int          goo_cond_timedwait(goo_cond_t* cond, goo_mutex_t* mutex, uint64_t deadline_ns);

/* Threads: names unchanged, definitions move from platform.c. */
goo_thread_t* goo_thread_create(goo_thread_func_t func, void* arg);
void          goo_thread_join(goo_thread_t* thread);
void          goo_thread_detach(goo_thread_t* thread);

/* Clock and sleep: names unchanged, definitions move from platform.c. */
uint64_t goo_platform_time_ns(void);
uint64_t goo_platform_wall_time_ns(void);
void     goo_platform_sleep_ns(uint64_t ns);

/* The per-worker state that concurrency.c kept in four _Thread_local
 * variables. One real thread per worker in production; one coroutine per
 * worker in the simulator, each with its own copy (zeroed at spawn).
 *
 * reap, requeue and park_unlock are the three EXCLUSIVE dispositions of a
 * goroutine that swaps back to its worker: it exited, it yielded, or it
 * parked. park_unlock is the wait-list lock that the WORKER releases after
 * the swap saved the goroutine's context (the deferred unlock, design 4a).
 * parker is the condvar on which this OS thread waits when it is not a
 * goroutine (main, a C test thread); its cond is made at the first wait. */
typedef struct goo_worker_tls {
    ucontext_t       sched_ctx;
    goo_goroutine_t* current;
    goo_goroutine_t* reap;
    goo_goroutine_t* requeue;
    int              requeue_returned;   /* the blocking call of `requeue` ended */
    goo_defer_state_t defer;     /* defer chain of code that runs on no goroutine (main) */
    void*            qir_state;  /* quantum register of code that runs on no goroutine (main) */
    goo_mutex_t*     park_unlock;
    goo_tparker_t    parker;
    int              has_token;   /* this worker holds a run token (design 4c) */
    int              slot;        /* this worker's entry in the slot table */
    void*            altstack;    /* the alternate signal stack this worker mapped, or NULL */
    size_t           altstack_size; /* the length of that mapping */
} goo_worker_tls_t;
goo_worker_tls_t* goo_os_tls(void);

/* One seeded stream of 64-bit random numbers for the whole process. Production
 * reads GOO_SEED (decimal uint64, default 1) once. The simulator draws from
 * the run's scheduling stream, so a seed fixes these values too. Any thread
 * may call it. */
uint64_t goo_os_random_u64(void);

/* Adds one note to the run's trace (a, b are caller-chosen words). Production
 * ignores it. The simulator records it and folds it into the trace hash. */
void goo_os_trace_note(const char* what, uint64_t a, uint64_t b);

/* The scheduler's worker count when the OS layer fixes it, else 0 ("not
 * fixed": the runtime then reads GOMAXPROCS or the CPU count). The simulator
 * fixes it so that a seed does not depend on the machine. */
int goo_os_fixed_worker_count(void);

/* The number of threads that have not ended, when the OS layer knows EVERY
 * thread of the process, else 0. The simulator knows them all, so there the
 * runtime can prove that nothing will wake a waiter. In production a thread
 * that the runtime did not make can exist, so the answer is 0. */
int goo_os_live_threads(void);

/* The number of threads in a foreign call that only another thread of this
 * process can end. The simulated network knows them: a receive with no message
 * on its way. In production a peer process can end such a call, so the answer
 * is 0. */
int goo_os_quiet_waits(void);

/* Ends the process after the runtime reported a deadlock. Production exits 2,
 * as Go does. The simulator gives its deadlock verdict, so that a deadlock
 * does not read as a panic or os.Exit(2), which also exit 2. */
void goo_os_deadlock_exit(void) __attribute__((noreturn));
#endif
