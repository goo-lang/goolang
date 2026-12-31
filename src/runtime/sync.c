#include "runtime.h"
#include "platform.h"
#include "goo_os.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// External scheduler reference
extern goo_scheduler_t* g_scheduler;

// Mutex implementation moved to src/runtime/goo_os_posix.c (deterministic-
// simulation task 1): goo_mutex_new/free/lock/unlock/try_lock are now seam
// calls, declared in include/goo_os.h.

goo_mutex_t* goo_mutex_once(goo_mutex_t* _Atomic* place) {
    goo_mutex_t* current = atomic_load_explicit(place, memory_order_acquire);
    if (current != NULL) {
        return current;
    }
    goo_mutex_t* const fresh = goo_mutex_new();
    // The exchange is outside the condition: the cppcheck of CI (2.13) does not
    // resolve a name declared with `_Atomic(T)` in a controlling expression.
    const bool installed = atomic_compare_exchange_strong(place, &current, fresh);
    if (installed) {
        return fresh;
    }
    goo_mutex_free(fresh);   // another thread was first
    return current;
}

// The goroutine-owned sync.Mutex (design 4b and 4e). It has no OS owner, so a
// goroutine that did not lock it, or main, can unlock it, which Go permits
// (G6). `lk` is the internal lock of the runtime and it is held for a short
// time only. A goroutine that waits for the Mutex parks on `waiters` and holds
// no worker, so a holder that is parked or ready can always get a worker.
goo_gmutex_t* goo_gmutex_new(void) {
    goo_gmutex_t* m = goo_alloc(sizeof(goo_gmutex_t));
    m->lk = goo_mutex_new();
    m->locked = 0;
    m->waiters = (goo_waitq_t){ .head = NULL, .tail = NULL };
    return m;
}

void goo_gmutex_free(goo_gmutex_t* m) {
    if (m == NULL) {
        return;
    }
    GOO_ASSERT(m->waiters.head == NULL);
    goo_mutex_free(m->lk);
    goo_free(m);
}

goo_gmutex_t* goo_gmutex_once(goo_gmutex_t* _Atomic* place) {
    goo_gmutex_t* current = atomic_load_explicit(place, memory_order_acquire);
    if (current != NULL) {
        return current;
    }
    goo_gmutex_t* const fresh = goo_gmutex_new();
    // Outside the condition for the cppcheck of CI (2.13), as in goo_mutex_once.
    const bool installed = atomic_compare_exchange_strong(place, &current, fresh);
    if (installed) {
        return fresh;
    }
    goo_gmutex_free(fresh);   // another thread was first
    return current;
}

void goo_gmutex_lock(goo_gmutex_t* m) {
    GOO_ASSERT(m != NULL);
    GOO_ASSERT(m->lk != NULL);
    goo_mutex_lock(m->lk);
    // The counted wait pattern. A woken waiter that lost the Mutex to a new
    // caller links a new node here and parks again. The next unlock wakes it.
    while (m->locked != 0) {
        goo_sched_wait_on(&m->waiters, m->lk);
    }
    m->locked = 1;
    goo_mutex_unlock(m->lk);
}

void goo_gmutex_unlock(goo_gmutex_t* m) {
    GOO_ASSERT(m != NULL);
    GOO_ASSERT(m->lk != NULL);
    goo_mutex_lock(m->lk);
    if (m->locked == 0) {
        // Release lk BEFORE the panic, so that no other thread blocks on it
        // while the process ends. Go's exact message, pinned by the
        // sync_unlock_unlocked golden fixture.
        goo_mutex_unlock(m->lk);
        goo_panic("sync: unlock of unlocked mutex");
        return;  // unreachable: goo_panic does not return
    }
    m->locked = 0;
    // Wake ONE waiter, in FIFO order. One predicate class makes this safe.
    (void)goo_sched_wake_one(&m->waiters);
    goo_mutex_unlock(m->lk);
}

// Wait group, on a wait queue (design 4b, "sync.WaitGroup"). A goroutine that
// calls Wait parks and holds no worker, and it is counted in the blocked set.
goo_waitgroup_t* goo_waitgroup_new(void) {
    goo_waitgroup_t* wg = goo_alloc(sizeof(goo_waitgroup_t));
    wg->mutex = goo_mutex_new();
    wg->waiters = (goo_waitq_t){ .head = NULL, .tail = NULL };
    wg->counter = 0;

    return wg;
}

void goo_waitgroup_free(goo_waitgroup_t* wg) {
    if (!wg) return;

    GOO_ASSERT(wg->waiters.head == NULL);
    goo_mutex_free(wg->mutex);
    goo_free(wg);
}

void goo_waitgroup_add(goo_waitgroup_t* wg, int delta) {
    if (!wg) return;

    goo_mutex_lock(wg->mutex);
    wg->counter += delta;

    if (wg->counter < 0) {
        // Go's exact message (sync/waitgroup.go) — review parity fix: the
        // earlier "WaitGroup counter went negative" wording diverged from
        // upstream. Pinned by sync_wg_negative (golden, exit 2 + stderr).
        // Leave the mutex first: goo_panic runs deferred calls, and a deferred
        // wg.Add or wg.Wait would block on a mutex that this thread holds.
        goo_mutex_unlock(wg->mutex);
        goo_panic("sync: negative WaitGroup counter");
        return;  // unreachable: goo_panic does not return
    }

    if (wg->counter == 0) {
        // Wake up all waiting goroutines (a broadcast: one predicate class).
        goo_sched_wake_waiters(&wg->waiters);
    }

    goo_mutex_unlock(wg->mutex);
}

void goo_waitgroup_done(goo_waitgroup_t* wg) {
    goo_waitgroup_add(wg, -1);
}

void goo_waitgroup_wait(goo_waitgroup_t* wg) {
    if (!wg) return;

    goo_mutex_lock(wg->mutex);

    while (wg->counter > 0) {
        goo_sched_wait_on(&wg->waiters, wg->mutex);
    }
    GOO_ASSERT(wg->counter <= 0);

    goo_mutex_unlock(wg->mutex);
}

// Runtime statistics
goo_runtime_stats_t goo_get_runtime_stats(void) {
    goo_runtime_stats_t stats = {0};
    
    if (g_scheduler) {
        goo_mutex_lock(g_scheduler->scheduler_mutex);
        stats = g_scheduler->stats;
        goo_mutex_unlock(g_scheduler->scheduler_mutex);
    }
    
    return stats;
}
