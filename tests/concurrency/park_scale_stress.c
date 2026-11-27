// park-scale-probe: 10,000 parked goroutines at GOMAXPROCS=2 (design 6.3).
//
// Usage: park_scale_stress <shape> <n>
//   chan-each    each goroutine receives on its OWN unbuffered channel
//   chan-one     all goroutines receive on ONE channel of capacity n
//                (an unbuffered channel would broadcast to every parked
//                receiver on every send, about 10^8 wake-ups at n = 10,000,
//                Ruling 1 of the plan; plan ruling 7)
//   chan-unbuf   all goroutines receive on ONE UNBUFFERED channel. The script
//                runs it with n = 1000, so that the unbuffered wake path gets
//                stress too
//   mutex        main holds a sync.Mutex, n goroutines Lock, count, Unlock
//   wg           main holds a WaitGroup count, n goroutines Wait, then count
//
// THE PEAK is "the blocked set holds n goroutines": blocked_goroutines is read
// under the scheduler mutex, polled each 1 ms, for at most 5 s. At the peak the
// process holds at most GOMAXPROCS + 2 threads (the workers, the timer thread,
// main). Then main releases every goroutine and checks an exact total.
//
// On a runtime that holds a worker thread for each blocked goroutine, the peak
// is never reached (at most GOMAXPROCS goroutines park, and wg.Wait is not in
// the blocked set at all), so the program fails by its own message.
//
// Exit 0 prints "park_scale_stress OK <shape> n=<n> threads=<t>". Exit 1
// prints the reason: "sum", "threads", or "peak not reached: blocked=<b>
// want=<n>".
//
// Compile-time faults, for the self-test of scripts/park_scale_probe.sh:
//   -DPARK_SCALE_FAULT_SUM     adds 1 to the total before the check
//   -DPARK_SCALE_FAULT_THREAD  starts two extra sleeping pthreads before the
//                              peak read (one would fit the margin of a
//                              runtime that has no timer thread)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern goo_scheduler_t* g_scheduler;

#define PEAK_WAIT_MS 5000

typedef enum { SHAPE_CHAN_EACH, SHAPE_CHAN_ONE, SHAPE_CHAN_UNBUF, SHAPE_MUTEX, SHAPE_WG } shape_t;

typedef struct {
    int index;
} ctx_t;

static goo_channel_t** g_chans;   // chan-each: one for each goroutine
static goo_channel_t* g_one;      // chan-one, chan-unbuf
static void* g_mutex_slot;
static void* g_wg_slot;
static atomic_long g_total;
static long g_plain_counter;      // mutex shape: guarded by the sync.Mutex
static shape_t g_shape;

static void recv_each(void* arg) {
    ctx_t* c = arg;
    int v = -1;
    goo_chan_recv(g_chans[c->index], &v);
    atomic_fetch_add(&g_total, v);
}

static void recv_one(void* arg) {
    (void)arg;
    int v = -1;
    goo_chan_recv(g_one, &v);
    atomic_fetch_add(&g_total, v);
}

static void lock_count(void* arg) {
    (void)arg;
    goo_sync_mutex_lock(&g_mutex_slot);
    g_plain_counter++;
    goo_sync_mutex_unlock(&g_mutex_slot);
}

static void wg_wait_count(void* arg) {
    (void)arg;
    goo_sync_wg_wait(&g_wg_slot);
    atomic_fetch_add(&g_total, 1);
}

static int blocked_now(void) {
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    int b = g_scheduler->deadlock_detector.blocked_goroutines;
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    return b;
}

// Waits for the blocked set to reach n. Returns the last value read.
static int wait_for_peak(int n) {
    struct timespec ms = {0, 1000000};
    int b = 0;
    for (int waited = 0; waited < PEAK_WAIT_MS; waited++) {
        b = blocked_now();
        if (b >= n) {
            return b;
        }
        nanosleep(&ms, NULL);
    }
    return b;
}

static int thread_count(void) {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) {
        return -1;
    }
    char line[256];
    int t = -1;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "Threads: %d", &t) == 1) {
            break;
        }
    }
    fclose(f);
    return t;
}

#ifdef PARK_SCALE_FAULT_THREAD
static void* sleeper(void* arg) {
    (void)arg;
    sleep(60);
    return NULL;
}
#endif

static int fail(const char* why) {
    fprintf(stderr, "park_scale_stress FAIL %s\n", why);
    return 1;
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: park_scale_stress <chan-each|chan-one|chan-unbuf|mutex|wg> <n>\n");
        return 2;
    }
    const char* name = argv[1];
    int n = atoi(argv[2]);
    if (n <= 0) {
        fprintf(stderr, "park_scale_stress: bad n\n");
        return 2;
    }
    if (strcmp(name, "chan-each") == 0) {
        g_shape = SHAPE_CHAN_EACH;
    } else if (strcmp(name, "chan-one") == 0) {
        g_shape = SHAPE_CHAN_ONE;
    } else if (strcmp(name, "chan-unbuf") == 0) {
        g_shape = SHAPE_CHAN_UNBUF;
    } else if (strcmp(name, "mutex") == 0) {
        g_shape = SHAPE_MUTEX;
    } else if (strcmp(name, "wg") == 0) {
        g_shape = SHAPE_WG;
    } else {
        fprintf(stderr, "park_scale_stress: unknown shape %s\n", name);
        return 2;
    }

    int workers = goo_default_thread_count();
    goo_scheduler_init(workers);

    ctx_t* ctx = calloc((size_t)n, sizeof *ctx);
    if (!ctx) {
        return fail("out of memory");
    }
    for (int i = 0; i < n; i++) {
        ctx[i].index = i;
    }

    switch (g_shape) {
    case SHAPE_CHAN_EACH:
        g_chans = calloc((size_t)n, sizeof *g_chans);
        for (int i = 0; i < n; i++) {
            g_chans[i] = goo_make_chan(sizeof(int), 0);
            goo_go(recv_each, &ctx[i]);
        }
        break;
    case SHAPE_CHAN_ONE:
        g_one = goo_make_chan(sizeof(int), (size_t)n);
        for (int i = 0; i < n; i++) {
            goo_go(recv_one, NULL);
        }
        break;
    case SHAPE_CHAN_UNBUF:
        g_one = goo_make_chan(sizeof(int), 0);
        for (int i = 0; i < n; i++) {
            goo_go(recv_one, NULL);
        }
        break;
    case SHAPE_MUTEX:
        goo_sync_mutex_lock(&g_mutex_slot);
        for (int i = 0; i < n; i++) {
            goo_go(lock_count, NULL);
        }
        break;
    case SHAPE_WG:
        goo_sync_wg_add(&g_wg_slot, 1);
        for (int i = 0; i < n; i++) {
            goo_go(wg_wait_count, NULL);
        }
        break;
    }

#ifdef PARK_SCALE_FAULT_THREAD
    // TWO threads, not one: before parking the process holds no timer thread,
    // so it has main + GOMAXPROCS threads and a limit of GOMAXPROCS + 2 leaves
    // a margin of one. A single extra thread would stay inside the limit there.
    for (int i = 0; i < 2; i++) {
        pthread_t extra;
        pthread_create(&extra, NULL, sleeper, NULL);
        pthread_detach(extra);
    }
#endif

    int peak = wait_for_peak(n);
    if (peak < n) {
        char why[96];
        snprintf(why, sizeof why, "peak not reached: blocked=%d want=%d", peak, n);
        return fail(why);
    }
    int threads = thread_count();
    if (threads < 0 || threads > workers + 2) {
        char why[96];
        snprintf(why, sizeof why, "threads=%d limit=%d", threads, workers + 2);
        return fail(why);
    }

    // Release every goroutine.
    switch (g_shape) {
    case SHAPE_CHAN_EACH:
        for (int i = 0; i < n; i++) {
            goo_chan_send(g_chans[i], &i);
        }
        break;
    case SHAPE_CHAN_ONE:
    case SHAPE_CHAN_UNBUF:
        for (int i = 0; i < n; i++) {
            goo_chan_send(g_one, &i);
        }
        break;
    case SHAPE_MUTEX:
        goo_sync_mutex_unlock(&g_mutex_slot);
        break;
    case SHAPE_WG:
        goo_sync_wg_done(&g_wg_slot);
        break;
    }
    goo_scheduler_wait();

    long got;
    long want;
    if (g_shape == SHAPE_MUTEX) {
        got = g_plain_counter;
        want = n;
    } else if (g_shape == SHAPE_WG) {
        got = atomic_load(&g_total);
        want = n;
    } else {
        got = atomic_load(&g_total);
        want = (long)n * (n - 1) / 2;
    }
#ifdef PARK_SCALE_FAULT_SUM
    got += 1;
#endif
    if (got != want) {
        char why[96];
        snprintf(why, sizeof why, "sum=%ld want=%ld", got, want);
        return fail(why);
    }
    printf("park_scale_stress OK %s n=%d threads=%d\n", name, n, threads);
    return 0;
}
