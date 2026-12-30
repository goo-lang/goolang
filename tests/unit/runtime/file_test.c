// The file calls of the runtime while other goroutines run (src/runtime/file_posix.c).
// The linker sends open, read and write to the functions below, so a row decides how
// many bytes a call moves and how long it takes. A row that hangs ends with SIGALRM.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../goo_check.h"
#include "goo_os.h"
#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { CALLS_MAX = 256, READERS = 300, FIFO_READERS = 270, ROW_LIMIT_S = 25 };
static const uint64_t MS = 1000000U;

static char g_dir[256];
static char g_file[320];
static char g_fifo[320];

// ------------------------------------------------------------- the forced calls

static atomic_bool g_short_calls;   // each call moves 3 bytes, and each second call is interrupted
static atomic_int  g_call_number;
static atomic_bool g_hold_reads;    // a read waits until this is false
static atomic_int  g_reads_now;
static atomic_int  g_reads_most;
static atomic_int  g_opens_now;

ssize_t __real_read(int fd, void* buf, size_t size);
ssize_t __wrap_read(int fd, void* buf, size_t size);
ssize_t __real_write(int fd, const void* buf, size_t size);
ssize_t __wrap_write(int fd, const void* buf, size_t size);
int     __real_open(const char* path, int flags, ...);
int     __wrap_open(const char* path, int flags, ...);

static bool is_interrupted(void) {
    return atomic_load(&g_short_calls) && ((atomic_fetch_add(&g_call_number, 1) % 2) == 0);
}

static size_t shortened(size_t size) {
    return (atomic_load(&g_short_calls) && (size > 3U)) ? 3U : size;
}

ssize_t __wrap_read(int fd, void* buf, size_t size) {
    if (is_interrupted()) {
        errno = EINTR;
        return -1;
    }
    if (atomic_load(&g_hold_reads)) {
        const int now = atomic_fetch_add(&g_reads_now, 1) + 1;
        int most = atomic_load(&g_reads_most);
        while ((now > most) && !atomic_compare_exchange_weak(&g_reads_most, &most, now)) { }
        while (atomic_load(&g_hold_reads)) { usleep(1000); }
        atomic_fetch_sub(&g_reads_now, 1);
    }
    return __real_read(fd, buf, shortened(size));
}

ssize_t __wrap_write(int fd, const void* buf, size_t size) {
    if (is_interrupted()) {
        errno = EINTR;
        return -1;
    }
    return __real_write(fd, buf, shortened(size));
}

int __wrap_open(const char* path, int flags, ...) {
    va_list args;
    va_start(args, flags);
    const mode_t mode = ((flags & O_CREAT) != 0) ? va_arg(args, mode_t) : 0;
    va_end(args);
    atomic_fetch_add(&g_opens_now, 1);
    const int fd = __real_open(path, flags, mode);
    atomic_fetch_sub(&g_opens_now, 1);
    return fd;
}

// ------------------------------------------------------------------- goroutines

static atomic_int g_right;
static atomic_int g_computed;

static bool reads(const char* path, const char* want) {
    goo_string_t got = {0};
    const int ok = goo_os_read_file(path, (int64_t)strlen(path), &got);
    const bool same = (ok == 1) && (got.length == strlen(want)) && (memcmp(got.data, want, got.length) == 0);
    goo_free(got.data);
    return same;
}

static bool writes(const char* path, const char* text) {
    const goo_slice_t data = { .data = (void*)(uintptr_t)text, .length = strlen(text), .capacity = strlen(text) };
    goo_error_t* err = goo_os_write_file(path, (int64_t)strlen(path), &data, 0600);
    const bool ok = (err == NULL);
    goo_error_free(err);
    return ok;
}

static void read_the_file(void* arg) { atomic_fetch_add(&g_right, reads(g_file, arg) ? 1 : 0); }
static void read_the_fifo(void* arg) { atomic_fetch_add(&g_right, reads(g_fifo, arg) ? 1 : 0); }
static void write_the_fifo(void* arg) { atomic_fetch_add(&g_right, writes(g_fifo, arg) ? 1 : 0); }
static void compute(void* arg) { (void)arg; atomic_store(&g_computed, 1); }

// Returns false when `count` does not reach `want` in 20 seconds.
static bool reaches(atomic_int* count, int want) {
    for (int i = 0; (i < 20000) && (atomic_load(count) != want); i++) {
        goo_platform_sleep_ns(MS);
    }
    return atomic_load(count) == want;
}

int main(void) {
    goo_check_expect(5);
    const char* tmp = getenv("TEST_TMPDIR");
    snprintf(g_dir, sizeof g_dir, "%s/file_test.XXXXXX", tmp ? tmp : "/tmp");
    goo_check(mkdtemp(g_dir) != NULL, "a directory for the files");
    snprintf(g_file, sizeof g_file, "%s/data", g_dir);
    snprintf(g_fifo, sizeof g_fifo, "%s/fifo", g_dir);
    goo_check(mkfifo(g_fifo, 0600) == 0, "a FIFO");
    static const char text[] = "a text of more than three bytes";

    // One run token, so a call that keeps it stops each other goroutine.
    setenv("GOMAXPROCS", "1", 1);
    goo_scheduler_init(goo_default_thread_count());

    goo_check_row(0, "a short write and an interrupted write continue");
    (void)alarm(ROW_LIMIT_S);
    atomic_store(&g_short_calls, true);
    goo_check(writes(g_file, text), "os.WriteFile gives no error");
    atomic_store(&g_short_calls, false);
    goo_check(reads(g_file, text), "the file holds each byte");

    goo_check_row(1, "a short read and an interrupted read continue");
    atomic_store(&g_short_calls, true);
    goo_check(reads(g_file, text), "os.ReadFile gives each byte");
    atomic_store(&g_short_calls, false);

    goo_check_row(2, "a goroutine that waits for a FIFO gives its token to the goroutine that writes");
    (void)alarm(ROW_LIMIT_S);
    // The queue is in order, so the writer runs only after the reader gave up the one token.
    goo_go(read_the_fifo, (void*)(uintptr_t)"x");
    goo_go(write_the_fifo, (void*)(uintptr_t)"x");
    goo_scheduler_wait();
    goo_check(atomic_load(&g_right) == 2, "the reader got the byte of the writer");

    goo_check_row(3, "256 reads of a file run at one time, the others wait, and a goroutine that computes runs");
    (void)alarm(ROW_LIMIT_S);
    atomic_store(&g_right, 0);
    atomic_store(&g_hold_reads, true);
    for (int i = 0; i < READERS; i++) { goo_go(read_the_file, (void*)(uintptr_t)text); }
    goo_check(reaches(&g_reads_now, CALLS_MAX), "256 reads are in progress");
    goo_go(compute, NULL);
    goo_check(reaches(&g_computed, 1), "the goroutine that computes got the token");
    // With no limit, the other 44 reads are in progress now, or soon.
    goo_platform_sleep_ns(100U * MS);
    goo_check(atomic_load(&g_reads_most) == CALLS_MAX, "a read more than 256 waits");
    atomic_store(&g_hold_reads, false);
    goo_scheduler_wait();
    goo_check(atomic_load(&g_right) == READERS, "each goroutine read the file");

    goo_check_row(4, "goroutines that wait for a FIFO leave places for the calls on a disk");
    (void)alarm(ROW_LIMIT_S);
    atomic_store(&g_right, 0);
    for (int i = 0; i < FIFO_READERS; i++) { goo_go(read_the_fifo, (void*)(uintptr_t)""); }
    goo_check(reaches(&g_opens_now, FIFO_READERS), "each reader waits in open");
    goo_go(read_the_file, (void*)(uintptr_t)text);
    goo_check(reaches(&g_right, 1), "another goroutine reads a file on the disk");
    goo_go(write_the_fifo, (void*)(uintptr_t)"");
    goo_scheduler_wait();
    goo_check(atomic_load(&g_right) == FIFO_READERS + 2, "the writer released each reader");
    (void)alarm(0);

    unlink(g_file);
    unlink(g_fifo);
    rmdir(g_dir);
    return goo_check_done("file");
}
