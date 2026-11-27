// park-lost-wake-probe, timer rows: sleeping goroutines park on the timer
// thread (design 4b "Sleep", goroutine parking plan Task B5, Review Focus 3
// and 4).
//
// Usage: park_timer_test <shape>. The worker count comes from GOMAXPROCS
// (goo_default_thread_count()). Shapes:
//   sleepers             1,000 goroutines each goo_sched_sleep_ns(10 ms). At
//                        GOMAXPROCS=1 they must sleep TOGETHER: all finish
//                        within 2 s. A sleep that holds its worker takes 10 s.
//   short-sleeps         4 goroutines each sleep 1 us, SHORT_SLEEPS times. The
//                        deadline is due before the park can finish, so the
//                        timer thread reaches the entry at once: with the park
//                        delay on, a park that releases timer_mu before the
//                        swap lets it wake a goroutine whose context is not
//                        saved (the self-test's EARLY_UNLOCK row).
//   new-earliest         goroutine 1 sleeps 300 ms. 20 ms later goroutine 2
//                        sleeps 1 ms, which is the new earliest deadline. It
//                        must wake within 100 ms of the start of its sleep:
//                        the push of a new earliest entry must wake the timer
//                        thread out of its wait for the 300 ms deadline.
//   sleep-zero           goo_time_sleep_ns(0), goo_time_sleep_ns(-5) and
//                        goo_sched_sleep_ns(0) in a goroutine return at once
//                        (Review Focus 3).
//   select-deadline      goroutine A runs goo_select with a 20 ms timeout on a
//                        channel that nobody feeds. It returns -1 after at
//                        least 20 ms and before 1 s. Goroutine B counts to a
//                        fixed total with a yield at each step, and must have
//                        run while A waited (Review Focus 3). A select that
//                        sleeps on its worker starves B at GOMAXPROCS=1.
//   after                goo_time_after(10 ms) in a goroutine, received by a
//                        goo_select with no default. It returns case 0.
//   sleeper-not-counted  one goroutine sleeps 300 ms while main waits in
//                        goo_scheduler_wait. Exit 0, never the deadlock
//                        abort (exit 2): a sleeper is live (design 4d).
//   shutdown             a goroutine sleeps 10 ms, main waits, then calls
//                        goo_scheduler_shutdown, which must stop and join the
//                        timer thread and return.
//   exit-while-sleeping  a goroutine sleeps 10 s, and main returns 0 after
//                        20 ms. scripts/park_lost_wake_probe.sh requires the
//                        process to end within 1 s with exit 0 (Review
//                        Focus 4).
//
// Exit 0 prints "park_timer_test OK <shape>". Exit 1 prints
// "park_timer_test FAIL <shape>: <reason>" on stderr.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include "goo_os.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

enum {
    SLEEPERS = 1000,
    SHORT_SLEEPERS = 4,
    SHORT_SLEEPS = 500,
    COUNT_TOTAL = 100000,
};
static const uint64_t MS = 1000000U;

static atomic_int g_bad;
static const char* g_bad_why;

static void note_bad(const char* why) {
    g_bad_why = why;
    atomic_store(&g_bad, 1);
}

static void sleeper_300ms(void* arg);

static int finish(const char* shape) {
    if (atomic_load(&g_bad)) {
        fprintf(stderr, "park_timer_test FAIL %s: %s\n", shape, g_bad_why);
        return 1;
    }
    printf("park_timer_test OK %s\n", shape);
    fflush(stdout);
    return 0;
}

// ---------------------------------------------------------------- sleepers
static atomic_long g_slept;

static void sleeper_10ms(void* arg) {
    (void)arg;
    goo_sched_sleep_ns(10U * MS);
    atomic_fetch_add(&g_slept, 1);
}

static int run_sleepers(const char* shape) {
    uint64_t t0 = goo_platform_time_ns();
    for (int i = 0; i < SLEEPERS; i++) {
        goo_go(sleeper_10ms, NULL);
    }
    goo_scheduler_wait();
    uint64_t took = goo_platform_time_ns() - t0;
    if (atomic_load(&g_slept) != SLEEPERS) {
        note_bad("not every sleeper finished");
    } else if (took >= 2000U * MS) {
        fprintf(stderr, "park_timer_test: %d sleepers of 10 ms took %llu ms\n",
                SLEEPERS, (unsigned long long)(took / MS));
        note_bad("the sleepers did not sleep together (2 s or more)");
    }
    return finish(shape);
}

// ------------------------------------------------------------ short-sleeps
static void short_sleeper(void* arg) {
    (void)arg;
    for (int k = 0; k < SHORT_SLEEPS; k++) {
        goo_sched_sleep_ns(1000U);
    }
    atomic_fetch_add(&g_slept, 1);
}

static int run_short_sleeps(const char* shape) {
    for (int i = 0; i < SHORT_SLEEPERS; i++) {
        goo_go(short_sleeper, NULL);
    }
    goo_scheduler_wait();
    if (atomic_load(&g_slept) != SHORT_SLEEPERS) {
        note_bad("not every short sleeper finished");
    }
    return finish(shape);
}

// ------------------------------------------------------------ new-earliest
static atomic_ullong g_short_took_ns;

static void sleeper_1ms_timed(void* arg) {
    (void)arg;
    uint64_t t0 = goo_platform_time_ns();
    goo_sched_sleep_ns(1U * MS);
    atomic_store(&g_short_took_ns, goo_platform_time_ns() - t0);
    atomic_fetch_add(&g_slept, 1);
}

static int run_new_earliest(const char* shape) {
    goo_go(sleeper_300ms, NULL);
    // A thread sleep, not a timer entry: when goroutine 2 pushes, the heap
    // holds only the 300 ms entry, and the timer thread waits for it.
    goo_platform_sleep_ns(20U * MS);
    goo_go(sleeper_1ms_timed, NULL);
    goo_scheduler_wait();
    uint64_t took = atomic_load(&g_short_took_ns);
    if (atomic_load(&g_slept) != 2) {
        note_bad("not every sleeper finished");
    } else if (took >= 100U * MS) {
        fprintf(stderr, "park_timer_test: the 1 ms sleep took %llu ms\n",
                (unsigned long long)(took / MS));
        note_bad("a new earliest deadline did not wake the timer thread");
    }
    return finish(shape);
}

// -------------------------------------------------------------- sleep-zero
static void zero_sleeps(void* arg) {
    (void)arg;
    uint64_t t0 = goo_platform_time_ns();
    goo_time_sleep_ns(0);
    goo_time_sleep_ns(-5);
    goo_sched_sleep_ns(0);
    uint64_t took = goo_platform_time_ns() - t0;
    if (took >= 100U * MS) {
        note_bad("a zero or negative sleep did not return at once");
    }
    atomic_fetch_add(&g_slept, 1);
}

static int run_sleep_zero(const char* shape) {
    goo_go(zero_sleeps, NULL);
    goo_scheduler_wait();
    if (atomic_load(&g_slept) != 1) {
        note_bad("the goroutine did not finish");
    }
    return finish(shape);
}

// --------------------------------------------------------- select-deadline
static goo_channel_t* g_idle;
static atomic_long g_count;
static long g_count_at_return = -1;

static void select_with_deadline(void* arg) {
    (void)arg;
    int d = -1;
    goo_select_case_t cases[1] = {{g_idle, &d, 0, 0}};
    uint64_t t0 = goo_platform_time_ns();
    int i = goo_select(cases, 1, (int64_t)(20U * MS));
    uint64_t took = goo_platform_time_ns() - t0;
    g_count_at_return = atomic_load(&g_count);
    if (i != -1) {
        note_bad("a select on a channel that nobody feeds did not return -1");
    } else if (took < 20U * MS) {
        note_bad("the select returned before its deadline");
    } else if (took >= 1000U * MS) {
        note_bad("the select returned 1 s or more after a 20 ms deadline");
    }
}

static void counter(void* arg) {
    (void)arg;
    for (int k = 0; k < COUNT_TOTAL; k++) {
        atomic_fetch_add(&g_count, 1);
        goo_yield();
    }
}

static int run_select_deadline(const char* shape) {
    g_idle = goo_make_chan(sizeof(int), 0);
    // Spawn order is the ready-queue order (FIFO): A runs first and enters
    // its select before B starts to count.
    goo_go(select_with_deadline, NULL);
    goo_go(counter, NULL);
    goo_scheduler_wait();
    if (atomic_load(&g_bad) == 0) {
        if (atomic_load(&g_count) != COUNT_TOTAL) {
            note_bad("the counter did not reach its total");
        } else if (g_count_at_return <= 0) {
            note_bad("the counter did not run while the select waited");
        }
    }
    return finish(shape);
}

// ------------------------------------------------------------------- after
static atomic_int g_after_index = -2;

static void select_on_after(void* arg) {
    (void)arg;
    goo_channel_t* ch = goo_time_after((int64_t)(10U * MS));
    if (ch == NULL) {
        note_bad("goo_time_after returned NULL");
        return;
    }
    int64_t fired = 0;
    goo_select_case_t cases[1] = {{ch, &fired, 0, 0}};
    atomic_store(&g_after_index, goo_select(cases, 1, -1));
}

static int run_after(const char* shape) {
    goo_go(select_on_after, NULL);
    goo_scheduler_wait();
    if ((atomic_load(&g_bad) == 0) && (atomic_load(&g_after_index) != 0)) {
        note_bad("the select on time.After did not return case 0");
    }
    return finish(shape);
}

// ----------------------------------------------------- sleeper-not-counted
static void sleeper_300ms(void* arg) {
    (void)arg;
    goo_sched_sleep_ns(300U * MS);
    atomic_fetch_add(&g_slept, 1);
}

static int run_sleeper_not_counted(const char* shape) {
    uint64_t t0 = goo_platform_time_ns();
    goo_go(sleeper_300ms, NULL);
    goo_scheduler_wait();   // the deadlock abort would end the process with 2
    uint64_t took = goo_platform_time_ns() - t0;
    if (atomic_load(&g_slept) != 1) {
        note_bad("the sleeper did not finish");
    } else if (took < 300U * MS) {
        note_bad("the sleeper woke before its deadline");
    }
    return finish(shape);
}

// ---------------------------------------------------------------- shutdown
static int run_shutdown(const char* shape) {
    goo_go(sleeper_10ms, NULL);
    goo_scheduler_wait();
    goo_scheduler_shutdown();   // joins the timer thread and the workers
    if (atomic_load(&g_slept) != 1) {
        note_bad("the sleeper did not finish before the shutdown");
    }
    return finish(shape);
}

// ----------------------------------------------------- exit-while-sleeping
static void sleeper_10s(void* arg) {
    (void)arg;
    goo_sched_sleep_ns(10000U * MS);
    note_bad("the 10 s sleeper woke before the process ended");
}

static int run_exit_while_sleeping(const char* shape) {
    goo_go(sleeper_10s, NULL);
    goo_platform_sleep_ns(20U * MS);   // the sleeper is on the timer by now
    return finish(shape);              // main returns at once: exit(0)
}

typedef struct {
    const char* name;
    int (*run)(const char* shape);
} shape_entry_t;

static const shape_entry_t SHAPES[] = {
    {"sleepers", run_sleepers},
    {"short-sleeps", run_short_sleeps},
    {"new-earliest", run_new_earliest},
    {"sleep-zero", run_sleep_zero},
    {"select-deadline", run_select_deadline},
    {"after", run_after},
    {"sleeper-not-counted", run_sleeper_not_counted},
    {"shutdown", run_shutdown},
    {"exit-while-sleeping", run_exit_while_sleeping},
};

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: park_timer_test <shape>\n");
        return 2;
    }
    goo_scheduler_init(goo_default_thread_count());
    for (size_t i = 0; i < sizeof SHAPES / sizeof SHAPES[0]; i++) {
        if (strcmp(argv[1], SHAPES[i].name) == 0) {
            return SHAPES[i].run(SHAPES[i].name);
        }
    }
    fprintf(stderr, "park_timer_test: unknown shape %s\n", argv[1]);
    return 2;
}
