// Unit test for goo_default_thread_count(): GOMAXPROCS/NCPU resolution policy.
// Pure function, no threads — deterministic. Mirrors the spec's resolution table.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>

#include "goo_os.h"

// Resolver under test (external linkage in src/runtime/concurrency.c).
extern int goo_default_thread_count(void);

#define CAP 16

// Expected NCPU-path result: online CPU count, floored to 1, clamped to CAP.
static int expected_ncpu(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > CAP) n = CAP;
    return (int)n;
}

static int fails = 0;
static void check(const char* name, int got, int want) {
    if (got != want) { printf("FAIL %s: got %d want %d\n", name, got, want); fails++; }
    else { printf("ok %s = %d\n", name, got); }
}

// The first goo_os_random_u64() of a fresh process with GOO_SEED=seed. The
// seed is read once, on the first draw, so each run needs a process of its own.
static int first_draw_in_child(const char* seed, uint64_t* out) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(fds[0]);
        setenv("GOO_SEED", seed, 1);
        uint64_t v = goo_os_random_u64();
        if (write(fds[1], &v, sizeof v) != (ssize_t)sizeof v) _exit(2);
        _exit(0);
    }
    close(fds[1]);
    ssize_t n = read(fds[0], out, sizeof *out);
    close(fds[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return (n == (ssize_t)sizeof *out && WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void check_seam(void) {
    check("posix fixed_worker_count", goo_os_fixed_worker_count(), 0);
    goo_os_trace_note("noop", 1, 2);   // a no-op that must link and return

    uint64_t a = 0, b = 0, c = 0;
    int rc = first_draw_in_child("7", &a) | first_draw_in_child("7", &b) | first_draw_in_child("8", &c);
    check("random_u64 children ran", rc, 0);
    check("random_u64 seed 7 replays across processes", a == b, 1);
    check("random_u64 seed 8 differs from seed 7", a != c, 1);
}

int main(void) {
    check_seam();
    setenv("GOMAXPROCS", "1", 1);
    check("gomaxprocs=1", goo_default_thread_count(), 1);

    setenv("GOMAXPROCS", "8", 1);          // honored even if NCPU < 8 (Go-faithful)
    check("gomaxprocs=8", goo_default_thread_count(), 8);

    setenv("GOMAXPROCS", "99", 1);         // above cap -> clamp to 16
    check("gomaxprocs=99->clamp", goo_default_thread_count(), CAP);

    setenv("GOMAXPROCS", "abc", 1);        // non-numeric -> NCPU
    check("gomaxprocs=garbage->ncpu", goo_default_thread_count(), expected_ncpu());

    setenv("GOMAXPROCS", "0", 1);          // < 1 -> NCPU
    check("gomaxprocs=0->ncpu", goo_default_thread_count(), expected_ncpu());

    unsetenv("GOMAXPROCS");                 // unset -> NCPU
    check("unset->ncpu", goo_default_thread_count(), expected_ncpu());

    if (fails) { printf("default-thread-count-test: FAIL (%d)\n", fails); return 1; }
    printf("default-thread-count-test: PASS\n");
    return 0;
}
