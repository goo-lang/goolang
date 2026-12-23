// park-handoff-probe: the run-token handoff around foreign blocking calls
// (design 4c, goroutine parking plan Task B7, anti-goal A4).
//
// Usage: park_handoff_stress <shape>. The worker count comes from GOMAXPROCS
// (goo_default_thread_count()). Shapes:
//   pipe     GOMAXPROCS=1. Goroutine A sets a flag, then blocks in read() on a
//            pipe between goo_sched_enter_blocking and goo_sched_exit_blocking.
//            Main waits for the flag, then starts goroutine B, which writes one
//            byte to the pipe. Without the handoff A holds the only worker and
//            B never runs.
//   bound    GOMAXPROCS=2. HANDOFF_BOUND_N goroutines each block in read() on
//            their own pipe. The thread bound GOO_MAX_THREADS (144) is reached,
//            and the process must stop with exit 2 and the message
//            "fatal error: runtime: too many goroutines in blocking calls".
//   bound-push   GOMAXPROCS=2. GOO_MAX_THREADS (144) goroutines each enter
//            their foreign call (a read() that nobody feeds), so every thread
//            is in a call and no thread holds a token. Then main starts one
//            more goroutine. That push must stop the process with exit 2 and
//            the A4 message: no thread can run the goroutine until a call
//            returns (design 4c: stop at once, do not wait).
//   bound-holder GOMAXPROCS=2. 143 goroutines enter their call. Goroutine X
//            then runs on the last thread, which holds a token, and starts f.
//            That push is at the bound, but the holder runs f after X, so
//            the process must NOT stop: f runs, main feeds every pipe, and
//            the program ends with exit 0.
//   retire   GOMAXPROCS=2. RETIRE_N goroutines block in read(), then main
//            writes to every pipe and waits for all of them. After 300 ms
//            (three times GOO_SPARE_IDLE_NS) the spares have retired:
//            "Threads:" in /proc/self/status is at most GOMAXPROCS + 2. Then
//            goo_scheduler_shutdown must return within 1 s.
//   retire-cycles GOMAXPROCS=2. One goroutine at a time does a 20 ms foreign
//            call, and its spare thread retires after each call, 80 times.
//            VmSize at cycle 80 is at most 1 MB above VmSize at cycle 10.
//            A retired spare that keeps its 64 KB alternate signal stack
//            makes VmSize grow by about 4.4 MB in 70 cycles.
//
// Exit 0 prints "park_handoff_stress OK <shape>". Exit 1 prints
// "park_handoff_stress FAIL <shape>: <reason>" on stderr.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include "goo_os.h"
#include <malloc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

// gcc defines __SANITIZE_ADDRESS__, and clang answers __has_feature.
#if defined(__SANITIZE_ADDRESS__)
#define PARK_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PARK_ASAN 1
#endif
#endif

enum { HANDOFF_BOUND_N = 200, RETIRE_N = 20, MAX_THREADS = 144 };
static const uint64_t MS = 1000000U;

static int fail(const char* shape, const char* why) {
    fprintf(stderr, "park_handoff_stress FAIL %s: %s\n", shape, why);
    return 1;
}

static int ok(const char* shape) {
    printf("park_handoff_stress OK %s\n", shape);
    fflush(stdout);
    return 0;
}

// One blocking read of one byte, inside the handoff. Returns the byte, or -1.
static int blocking_read_byte(int fd) {
    unsigned char b = 0;
    goo_sched_enter_blocking();
    ssize_t n = read(fd, &b, 1);
    goo_sched_exit_blocking();
    return (n == 1) ? (int)b : -1;
}

// -------------------------------------------------------------------- pipe
static int g_pipe[2];
static atomic_int g_a_blocking;
static atomic_int g_a_got = -2;
static atomic_int g_b_done;

static void pipe_reader(void* arg) {
    (void)arg;
    atomic_store(&g_a_blocking, 1);
    atomic_store(&g_a_got, blocking_read_byte(g_pipe[0]));
}

static void pipe_writer(void* arg) {
    (void)arg;
    unsigned char b = 42;
    if (write(g_pipe[1], &b, 1) == 1) {
        atomic_store(&g_b_done, 1);
    }
}

static int run_pipe(const char* shape) {
    if (pipe(g_pipe) != 0) {
        return fail(shape, "pipe() failed");
    }
    goo_go(pipe_reader, NULL);
    while (atomic_load(&g_a_blocking) == 0) {
        goo_platform_sleep_ns(1U * MS);
    }
    goo_platform_sleep_ns(1U * MS);   // A is in read() by now, or soon
    goo_go(pipe_writer, NULL);
    goo_scheduler_wait();
    if (atomic_load(&g_b_done) != 1) {
        return fail(shape, "the writer did not run");
    }
    if (atomic_load(&g_a_got) != 42) {
        return fail(shape, "the reader did not get the byte");
    }
    return ok(shape);
}

// ------------------------------------------------------------------- bound
static int g_bound_fds[HANDOFF_BOUND_N][2];

static void bound_reader(void* arg) {
    int i = (int)(intptr_t)arg;
    (void)blocking_read_byte(g_bound_fds[i][0]);   // nobody writes: blocks for ever
}

static int run_bound(const char* shape) {
    for (int i = 0; i < HANDOFF_BOUND_N; i++) {
        if (pipe(g_bound_fds[i]) != 0) {
            return fail(shape, "pipe() failed");
        }
    }
    for (int i = 0; i < HANDOFF_BOUND_N; i++) {
        goo_go(bound_reader, (void*)(intptr_t)i);
    }
    goo_scheduler_wait();   // the runtime must stop with exit 2 before this returns
    return fail(shape, "the thread bound was not enforced");
}

// ------------------------------------------------- bound-push, bound-holder
static int g_fds[MAX_THREADS][2];
static atomic_int g_entered;
static atomic_int g_f_ran;

// Enters the call first, then counts itself, so that main knows each counted
// goroutine is in its call (or about to block in read()).
static void entered_reader(void* arg) {
    int i = (int)(intptr_t)arg;
    unsigned char b = 0;
    goo_sched_enter_blocking();
    atomic_fetch_add(&g_entered, 1);
    ssize_t n = read(g_fds[i][0], &b, 1);
    goo_sched_exit_blocking();
    (void)n;
}

static int start_readers(const char* shape, int n) {
    for (int i = 0; i < n; i++) {
        if (pipe(g_fds[i]) != 0) {
            return fail(shape, "pipe() failed");
        }
    }
    for (int i = 0; i < n; i++) {
        goo_go(entered_reader, (void*)(intptr_t)i);
    }
    while (atomic_load(&g_entered) < n) {
        goo_platform_sleep_ns(1U * MS);
    }
    goo_platform_sleep_ns(10U * MS);   // each counted reader is in read() by now
    return 0;
}

static void push_one(void* arg) {
    (void)arg;
    atomic_store(&g_f_ran, 1);
}

static int run_bound_push(const char* shape) {
    if (start_readers(shape, MAX_THREADS) != 0) {
        return 1;
    }
    goo_go(push_one, NULL);   // the runtime must stop with exit 2 here
    goo_platform_sleep_ns(2000U * MS);
    return fail(shape, "the push at the bound with no token holder did not stop");
}

static void spawner_x(void* arg) {
    (void)arg;
    goo_go(push_one, NULL);   // a push at the bound while this thread holds a token
}

static int run_bound_holder(const char* shape) {
    if (start_readers(shape, MAX_THREADS - 1) != 0) {
        return 1;
    }
    goo_go(spawner_x, NULL);
    for (int k = 0; (k < 5000) && (atomic_load(&g_f_ran) == 0); k++) {
        goo_platform_sleep_ns(1U * MS);
    }
    if (atomic_load(&g_f_ran) == 0) {
        return fail(shape, "f did not run within 5 s");
    }
    for (int i = 0; i < MAX_THREADS - 1; i++) {
        unsigned char b = 1;
        if (write(g_fds[i][1], &b, 1) != 1) {
            return fail(shape, "write() failed");
        }
    }
    goo_scheduler_wait();
    return ok(shape);
}

// ------------------------------------------------------------------ retire
static int g_retire_fds[RETIRE_N][2];
static atomic_int g_retire_blocking;
static atomic_long g_retire_sum;

static void retire_reader(void* arg) {
    int i = (int)(intptr_t)arg;
    atomic_fetch_add(&g_retire_blocking, 1);
    int b = blocking_read_byte(g_retire_fds[i][0]);
    atomic_fetch_add(&g_retire_sum, b);
}

static long threads_now(void) {
    FILE* f = fopen("/proc/self/status", "r");
    if (f == NULL) {
        return -1;
    }
    char line[256];
    long n = -1;
    while (fgets(line, sizeof line, f) != NULL) {
        if (strncmp(line, "Threads:", 8) == 0) {
            n = strtol(line + 8, NULL, 10);
            break;
        }
    }
    fclose(f);
    return n;
}

static int run_retire(const char* shape) {
    for (int i = 0; i < RETIRE_N; i++) {
        if (pipe(g_retire_fds[i]) != 0) {
            return fail(shape, "pipe() failed");
        }
    }
    for (int i = 0; i < RETIRE_N; i++) {
        goo_go(retire_reader, (void*)(intptr_t)i);
    }
    while (atomic_load(&g_retire_blocking) < RETIRE_N) {
        goo_platform_sleep_ns(1U * MS);
    }
    long peak = threads_now();
    for (int i = 0; i < RETIRE_N; i++) {
        unsigned char b = (unsigned char)i;
        if (write(g_retire_fds[i][1], &b, 1) != 1) {
            return fail(shape, "write() failed");
        }
    }
    goo_scheduler_wait();
    if (atomic_load(&g_retire_sum) != (long)RETIRE_N * (RETIRE_N - 1) / 2) {
        return fail(shape, "a reader did not get its byte");
    }
    goo_platform_sleep_ns(300U * MS);   // three times GOO_SPARE_IDLE_NS
    long after = threads_now();
    long bound = (long)goo_default_thread_count() + 2;
    fprintf(stderr, "park_handoff_stress: threads %ld while %d goroutines blocked, %ld after 300 ms (bound %ld)\n",
            peak, RETIRE_N, after, bound);
    if (after < 0) {
        return fail(shape, "cannot read Threads: in /proc/self/status");
    }
    if (after > bound) {
        return fail(shape, "the spare threads did not retire");
    }
    uint64_t t0 = goo_platform_time_ns();
    goo_scheduler_shutdown();
    if (goo_platform_time_ns() - t0 >= 1000U * MS) {
        return fail(shape, "goo_scheduler_shutdown took 1 s or more");
    }
    return ok(shape);
}

// ----------------------------------------------------------- retire-cycles
// A spare that retires must give back its alternate signal stack. One cycle:
// a goroutine does a foreign call, a spare thread starts for it, and the spare
// retires after GOO_SPARE_IDLE_NS. A leak of 64 KB for each retire shows in
// VmSize, so the row compares VmSize at cycle 10 and cycle 80.
enum { CYCLES_WARM = 10, CYCLES_ALL = 80, CYCLES_GROWTH_MAX_KB = 1024 };
static atomic_int g_cycle_stop;
static atomic_int g_cycle_done;

static void cycle_spinner(void* arg) {   // stays ready, so a spare is needed
    (void)arg;
    while (atomic_load(&g_cycle_stop) == 0) {
        goo_yield();
    }
}

static void cycle_blocker(void* arg) {
    (void)arg;
    goo_sched_enter_blocking();
    goo_platform_sleep_ns(20U * MS);   // a foreign call of 20 ms
    goo_sched_exit_blocking();
    atomic_fetch_add(&g_cycle_done, 1);
}

static long vmsize_kb(void) {
    FILE* f = fopen("/proc/self/status", "r");
    if (f == NULL) {
        return -1;
    }
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f) != NULL) {
        if (strncmp(line, "VmSize:", 7) == 0) {
            kb = strtol(line + 7, NULL, 10);
            break;
        }
    }
    fclose(f);
    return kb;
}

static int run_retire_cycles(const char* shape) {
    goo_go(cycle_spinner, NULL);
    goo_platform_sleep_ns(10U * MS);
    long warm_kb = -1;
    for (int i = 1; i <= CYCLES_ALL; i++) {
        goo_go(cycle_blocker, NULL);
        while (atomic_load(&g_cycle_done) < i) {
            goo_platform_sleep_ns(1U * MS);
        }
        goo_platform_sleep_ns(130U * MS);   // past GOO_SPARE_IDLE_NS: the spare retires
        if (i == CYCLES_WARM) {
            warm_kb = vmsize_kb();
        }
    }
    const long end_kb = vmsize_kb();
    fprintf(stderr, "park_handoff_stress: VmSize %ld kB at cycle %d, %ld kB at cycle %d (growth %ld kB, limit %d kB)\n",
            warm_kb, CYCLES_WARM, end_kb, CYCLES_ALL, end_kb - warm_kb, CYCLES_GROWTH_MAX_KB);
    if ((warm_kb < 0) || (end_kb < 0)) {
        return fail(shape, "cannot read VmSize in /proc/self/status");
    }
    if ((end_kb - warm_kb) > CYCLES_GROWTH_MAX_KB) {
        return fail(shape, "VmSize grew: a retired spare leaks memory");
    }
    atomic_store(&g_cycle_stop, 1);
    goo_scheduler_wait();
    return ok(shape);
}

typedef struct {
    const char* name;
    int (*run)(const char* shape);
} shape_entry_t;

static const shape_entry_t SHAPES[] = {
    {"pipe", run_pipe},
    {"bound", run_bound},
    {"bound-push", run_bound_push},
    {"bound-holder", run_bound_holder},
    {"retire", run_retire},
    {"retire-cycles", run_retire_cycles},
};

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: park_handoff_stress <shape>\n");
        return 2;
    }
    // A mutant stops this program with abort(). No core dump, so the kernel
    // does not run the host's crash handler: Ubuntu's apport takes one crash at
    // a time and waits up to 30 s for its lock, longer than the row's timeout.
    // RLIMIT_CORE does not stop a handler that core_pattern names with a pipe.
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        return fail(argv[1], "prctl(PR_SET_DUMPABLE) failed");
    }
    // One malloc arena. glibc can give a new thread its own arena, which reserves
    // 64 MB of address space, and retire-cycles would read that as a leak.
    // AddressSanitizer replaces malloc and its mallopt always returns 0. It has no
    // arena for each thread, so there is nothing to limit.
#ifndef PARK_ASAN
    if (mallopt(M_ARENA_MAX, 1) != 1) {
        return fail(argv[1], "mallopt(M_ARENA_MAX) failed");
    }
#endif
    goo_scheduler_init(goo_default_thread_count());
    for (size_t i = 0; i < sizeof SHAPES / sizeof SHAPES[0]; i++) {
        if (strcmp(argv[1], SHAPES[i].name) == 0) {
            return SHAPES[i].run(SHAPES[i].name);
        }
    }
    fprintf(stderr, "park_handoff_stress: unknown shape %s\n", argv[1]);
    return 2;
}
