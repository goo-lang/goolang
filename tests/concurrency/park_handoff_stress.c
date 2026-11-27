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
//   retire   GOMAXPROCS=2. RETIRE_N goroutines block in read(), then main
//            writes to every pipe and waits for all of them. After 300 ms
//            (three times GOO_SPARE_IDLE_NS) the spares have retired:
//            "Threads:" in /proc/self/status is at most GOMAXPROCS + 2. Then
//            goo_scheduler_shutdown must return within 1 s.
//
// Exit 0 prints "park_handoff_stress OK <shape>". Exit 1 prints
// "park_handoff_stress FAIL <shape>: <reason>" on stderr.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include "goo_os.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { HANDOFF_BOUND_N = 200, RETIRE_N = 20 };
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

typedef struct {
    const char* name;
    int (*run)(const char* shape);
} shape_entry_t;

static const shape_entry_t SHAPES[] = {
    {"pipe", run_pipe},
    {"bound", run_bound},
    {"retire", run_retire},
};

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: park_handoff_stress <shape>\n");
        return 2;
    }
    goo_scheduler_init(goo_default_thread_count());
    for (size_t i = 0; i < sizeof SHAPES / sizeof SHAPES[0]; i++) {
        if (strcmp(argv[1], SHAPES[i].name) == 0) {
            return SHAPES[i].run(SHAPES[i].name);
        }
    }
    fprintf(stderr, "park_handoff_stress: unknown shape %s\n", argv[1]);
    return 2;
}
