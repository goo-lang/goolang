#include "src/runtime/file_wait.h"

#include "goo_file.h"
#include "goo_os.h"
#include "runtime.h"

#include <stdatomic.h>
#include <stddef.h>

// The places for calls on a disk. Without a limit, many goroutines on a slow disk
// would take each thread that the scheduler can make, and that ends the process. A
// call that can wait for another goroutine takes no place: that goroutine can need
// one to go on.
static struct {
    _Atomic int free;   // below 0, it is the number of goroutines that wait
    _Atomic(goo_mutex_t*) lock;
    int given;          // places that a call left to a goroutine that waits
    goo_waitq_t waiters;
} g_places = { .free = GOO_FILE_CALLS_MAX };

static void place_take(void) {
    if (atomic_fetch_sub(&g_places.free, 1) > 0) {
        return;
    }
    goo_mutex_t* const lock = goo_mutex_once(&g_places.lock);
    goo_mutex_lock(lock);
    while (g_places.given == 0) {
        goo_sched_wait_on(&g_places.waiters, lock);
    }
    g_places.given--;
    goo_mutex_unlock(lock);
}

static void place_leave(void) {
    if (atomic_fetch_add(&g_places.free, 1) >= 0) {
        return;
    }
    goo_mutex_t* const lock = goo_mutex_once(&g_places.lock);
    goo_mutex_lock(lock);
    g_places.given++;
    (void)goo_sched_wake_one(&g_places.waiters);
    goo_mutex_unlock(lock);
}

void goo_file_wait_begin(bool on_disk) {
    if (on_disk) {
        place_take();
    }
    goo_sched_enter_blocking();
}

void goo_file_wait_end(bool on_disk) {
    goo_sched_exit_blocking();
    // The place is free last, because until then the call still uses its thread.
    if (on_disk) {
        place_leave();
    }
}

int goo_file_places_free(void) {
    return atomic_load(&g_places.free);
}
