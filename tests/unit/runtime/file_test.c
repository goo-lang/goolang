// The file calls of the runtime while other goroutines run (src/runtime/file_posix.c).
// The linker sends open, read, preadv2 and write to the functions below, so a row decides
// how many bytes a call moves and how long it takes. A row that hangs ends with SIGALRM.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../goo_check.h"
#include "goo_file.h"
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
#include <sys/uio.h>
#include <sys/utsname.h>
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
static atomic_int  g_full_writes;   // writes that ended with EAGAIN
// What preadv2 with RWF_NOWAIT does: 0 gives the data as if it is in memory, a positive
// number is errno, and NO_DATA is a 0, which Linux 5.9 and 5.10 can give before the end.
enum { IN_MEMORY = 0, NO_DATA = -1 };
// file_old_kernel_test sets another release.
#ifndef KERNEL_RELEASE
#define KERNEL_RELEASE "5.11.0-rc1"
#define KERNEL_IS_OLD false
#endif
static atomic_int  g_first_try = EAGAIN;
static atomic_int  g_first_tries;
static atomic_int  g_normal_reads;

ssize_t __real_read(int fd, void* buf, size_t size);
ssize_t __wrap_read(int fd, void* buf, size_t size);
ssize_t __real_preadv2(int fd, const struct iovec* parts, int count, off_t offset, int flags);
ssize_t __wrap_preadv2(int fd, const struct iovec* parts, int count, off_t offset, int flags);
int     __wrap_uname(struct utsname* name);
ssize_t __real_write(int fd, const void* buf, size_t size);
ssize_t __wrap_write(int fd, const void* buf, size_t size);
int     __real_open(const char* path, int flags, ...);
ssize_t __real_pwrite(int fd, const void* buf, size_t size, off_t offset);
ssize_t __wrap_pwrite(int fd, const void* buf, size_t size, off_t offset);
int     __real_fsync(int fd);
int     __wrap_fsync(int fd);
int     __wrap_open(const char* path, int flags, ...);

static bool is_interrupted(void) {
    return atomic_load(&g_short_calls) && ((atomic_fetch_add(&g_call_number, 1) % 2) == 0);
}

static size_t shortened(size_t size) {
    return (atomic_load(&g_short_calls) && (size > 3U)) ? 3U : size;
}

ssize_t __wrap_read(int fd, void* buf, size_t size) {
    atomic_fetch_add(&g_normal_reads, 1);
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

ssize_t __wrap_preadv2(int fd, const struct iovec* parts, int count, off_t offset, int flags) {
    goo_check((flags == RWF_NOWAIT) && (count == 1), "the first try must not wait");
    atomic_fetch_add(&g_first_tries, 1);
    const int result = atomic_load(&g_first_try);
    if (result == IN_MEMORY) {
        const struct iovec part = { parts[0].iov_base, shortened(parts[0].iov_len) };
        return __real_preadv2(fd, &part, 1, offset, 0);
    }
    errno = (result == NO_DATA) ? 0 : result;
    return (result == NO_DATA) ? 0 : -1;
}

int __wrap_uname(struct utsname* name) {
    *name = (struct utsname){ .release = KERNEL_RELEASE };
    return 0;
}

ssize_t __wrap_write(int fd, const void* buf, size_t size) {
    if (is_interrupted()) {
        errno = EINTR;
        return -1;
    }
    const ssize_t n = __real_write(fd, buf, shortened(size));
    if ((n < 0) && (errno == EAGAIN)) {
        atomic_fetch_add(&g_full_writes, 1);
    }
    return n;
}

// Each call that must give its token away does this. The other goroutine gets the token,
// or the row ends with SIGALRM.
static atomic_bool g_hold_calls;
static atomic_int  g_held;

static void wait_for_the_other_goroutine(void) {
    if (atomic_load(&g_hold_calls)) { atomic_fetch_add(&g_held, 1); }
    while (atomic_load(&g_hold_calls)) { usleep(1000); }
}

ssize_t __wrap_pwrite(int fd, const void* buf, size_t size, off_t offset) {
    if (is_interrupted()) {
        errno = EINTR;
        return -1;
    }
    wait_for_the_other_goroutine();
    return __real_pwrite(fd, buf, shortened(size), offset);
}

static atomic_int g_syncs;

int __wrap_fsync(int fd) {
    if (is_interrupted()) {
        errno = EINTR;
        return -1;
    }
    atomic_fetch_add(&g_syncs, 1);
    wait_for_the_other_goroutine();
    return __real_fsync(fd);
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

// Returns false when `count` does not reach `want` in 20 seconds.
static bool reaches(atomic_int* count, int want) {
    for (int i = 0; (i < 20000) && (atomic_load(count) != want); i++) {
        goo_platform_sleep_ns(MS);
    }
    return atomic_load(count) == want;
}

// `arg` is the file number of a non-blocking FIFO.
static void write_the_full_fifo(void* arg) {
    atomic_fetch_add(&g_right, (goo_file_write(*(int64_t*)arg, "last", 4) == 4) ? 1 : 0);
}
// The write gives the token away before its system call. So the turn of the reader does not
// show that the write found a full FIFO, and an early read would hide a lost EAGAIN.
static void read_a_page_after_a_full_write(void* arg) {
    static char page[4096];
    const bool was_full = reaches(&g_full_writes, 1);
    const bool is_read = goo_file_read(*(int64_t*)arg, page, sizeof page) == (int64_t)sizeof page;
    atomic_fetch_add(&g_right, (was_full && is_read) ? 1 : 0);
}
static void compute(void* arg) { (void)arg; atomic_store(&g_computed, 1); }
static void write_a_byte(void* arg) {
    atomic_fetch_add(&g_right, (goo_file_pwrite(*(int64_t*)arg, "x", 1, 0) == 1) ? 1 : 0);
}
static void sync_the_file(void* arg) { atomic_fetch_add(&g_right, (goo_file_sync(*(int64_t*)arg) == 0) ? 1 : 0); }
// The other goroutine can run before the call that gave its token away is in the system.
static void release_the_calls(void* arg) {
    (void)arg;
    while (atomic_load(&g_held) == 0) { usleep(100); }
    atomic_store(&g_hold_calls, false);
}

static bool is_file(const char* name) {
    struct stat st;
    return stat(name, &st) == 0;
}

// Reads the first byte of the file `reads` times while another goroutine is always ready.
struct loop {
    int reads;
    int first_turn;   // the read after which the other goroutine ran first, or 0
    int turns;        // how many times the other goroutine ran
};
static atomic_int  g_turns;
static atomic_bool g_loop_ended;

static void take_turns(void* arg) {
    (void)arg;
    while (!atomic_load(&g_loop_ended)) {
        atomic_fetch_add(&g_turns, 1);
        goo_yield();
    }
}

static void read_in_a_loop(void* arg) {
    struct loop* loop = arg;
    const int64_t file = goo_file_open(g_file, O_RDONLY, 0);
    atomic_store(&g_turns, 0);
    atomic_store(&g_loop_ended, false);
    goo_go(take_turns, NULL);
    for (int i = 1; i <= loop->reads; i++) {
        char byte = 0;
        atomic_fetch_add(&g_right, (goo_file_pread(file, &byte, 1, 0) == 1) ? 1 : 0);
        if ((loop->first_turn == 0) && (atomic_load(&g_turns) > 0)) { loop->first_turn = i; }
    }
    loop->turns = atomic_load(&g_turns);
    atomic_store(&g_loop_ended, true);
    (void)goo_file_close(file);
}

int main(void) {
    goo_check_expect(13);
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

    goo_check_row(5, "a read from memory keeps the token, and each 64th one gives it away");
    (void)alarm(ROW_LIMIT_S);
    atomic_store(&g_first_try, IN_MEMORY);
    atomic_store(&g_right, 0);
    struct loop few = { .reads = 63 };
    goo_go(read_in_a_loop, &few);
    goo_scheduler_wait();
    goo_check((few.turns == 0) && (atomic_load(&g_right) == few.reads), "63 reads keep the token");
    struct loop many = { .reads = 200 };
    goo_go(read_in_a_loop, &many);
    goo_scheduler_wait();
    goo_check(many.first_turn == 64, "the other goroutine runs after read 64");
    goo_check(many.turns == 3, "it runs 3 times in 200 reads");

    goo_check_row(6, "a first try with no data is not the end of the file");
    static const int no_data[] = { EAGAIN, EOPNOTSUPP, ENOSYS };
    for (size_t i = 0; i < sizeof no_data / sizeof no_data[0]; i++) {
        atomic_store(&g_first_try, no_data[i]);
        goo_check(reads(g_file, text), "os.ReadFile gives each byte after a first try with no data");
    }
    atomic_store(&g_first_try, NO_DATA);
    goo_check(reads(g_file, KERNEL_IS_OLD ? text : ""), "a first try with 0 bytes is the end, but not on an old kernel");
    atomic_store(&g_first_try, IN_MEMORY);
    atomic_store(&g_normal_reads, 0);
    goo_check(reads(g_file, text), "os.ReadFile gives each byte from memory");
    goo_check(atomic_load(&g_normal_reads) == (KERNEL_IS_OLD ? 1 : 0), "only an old kernel needs a normal read for the end");
    atomic_store(&g_short_calls, true);
    goo_check(reads(g_file, text), "os.ReadFile gives each byte when memory has only a part");
    atomic_store(&g_short_calls, false);

    goo_check_row(7, "a large read and a bad offset make no first try");
    static char large[(64 * 1024) + 1];
    const int64_t file = goo_file_open(g_file, O_RDONLY, 0);
    atomic_store(&g_first_tries, 0);
    // The position is not at the end, or a wrong read would give 0 bytes and stay hidden.
    goo_check(goo_file_pread(file, large, 1, -1) == -EINVAL, "the offset -1 is an error and not the current position");
    goo_check(goo_file_read(file, large, sizeof large) == (int64_t)strlen(text), "a large read gives the text");
    goo_check(atomic_load(&g_first_tries) == 0, "no first try");
    goo_check(goo_file_pread(file, large, 64U * 1024U, 0) == (int64_t)strlen(text), "a read of 64 KiB gives the text");
    goo_check(atomic_load(&g_first_tries) == 1, "one first try");
    (void)goo_file_close(file);

    goo_check_row(8, "a write to a full non-blocking FIFO waits for the goroutine that reads");
    (void)alarm(ROW_LIMIT_S);
    atomic_store(&g_right, 0);
    int64_t full = goo_file_open(g_fifo, O_RDWR | O_NONBLOCK, 0);
    while (__real_write((int)full, large, 4096) == 4096) { }
    goo_go(write_the_full_fifo, &full);
    goo_go(read_a_page_after_a_full_write, &full);
    goo_scheduler_wait();
    goo_check(atomic_load(&g_right) == 2, "the write gives its four bytes and not EAGAIN");
    (void)goo_file_close(full);

    goo_check_row(9, "a write at an offset and a sync give the token away, and a signal does not stop them");
    (void)alarm(ROW_LIMIT_S);
    int64_t rw = goo_file_open(g_file, O_RDWR, 0);
    static void (* const calls[])(void*) = { write_a_byte, sync_the_file };
    for (size_t i = 0; i < sizeof calls / sizeof calls[0]; i++) {
        atomic_store(&g_right, 0);
        atomic_store(&g_held, 0);
        atomic_store(&g_hold_calls, true);
        // The queue is in order: the second goroutine runs only after the first gave its token.
        goo_go(calls[i], &rw);
        goo_go(release_the_calls, NULL);
        goo_scheduler_wait();
        goo_check((atomic_load(&g_right) == 1) && (atomic_load(&g_held) == 1), "the call ended after the other goroutine ran");
    }
    atomic_store(&g_short_calls, true);
    atomic_store(&g_call_number, 0);
    goo_check(goo_file_pwrite(rw, "12345", 5, 2) == 3, "a write at an offset can be short");
    atomic_store(&g_call_number, 0);
    atomic_store(&g_syncs, 0);
    goo_check((goo_file_sync(rw) == 0) && (atomic_load(&g_syncs) == 1), "one sync after the signal");
    atomic_store(&g_short_calls, false);
    goo_check(reads(g_file, "xt123t of more than three bytes") || reads(g_file, "x 123t of more than three bytes"), "the bytes are at the offset");
    goo_check(goo_file_pwrite(rw, "x", 1, -1) == -EINVAL, "a negative offset is an error");

    goo_check_row(10, "a truncate changes the size, and the new bytes are zeros");
    char seven[7];
    goo_check((goo_file_truncate(rw, 3) == 0) && (goo_file_size(rw) == 3), "a shorter file");
    goo_check((goo_file_truncate(rw, 7) == 0) && (goo_file_pread(rw, seven, 7, 0) == 7), "a longer file");
    goo_check(memcmp(&seven[3], "\0\0\0\0", 4) == 0, "four zeros");
    goo_check(goo_file_truncate(rw, -1) == -EINVAL, "a negative size is an error");
    (void)goo_file_close(rw);

    goo_check_row(11, "a rename replaces a file and not a directory");
    char target[sizeof g_dir + 8];
    char folder[sizeof g_dir + 8];
    char folder_again[sizeof folder + 2];
    snprintf(target, sizeof target, "%s/new", g_dir);
    snprintf(folder, sizeof folder, "%s/d", g_dir);
    snprintf(folder_again, sizeof folder_again, "%s/.", g_dir);
    goo_check(writes(target, "old") && (mkdir(folder, 0700) == 0), "a file and an empty directory");
    goo_check(goo_file_rename(g_file, target) == 0, "a rename over a file");
    goo_check(!is_file(g_file) && !reads(target, "old"), "one file is left, and it has the new bytes");
    goo_check(goo_file_rename(g_file, target) == -ENOENT, "the old name is gone");
    goo_check(goo_file_rename(target, folder) == -EEXIST, "a directory is not replaced");
    goo_check(goo_file_rename(g_file, folder) == -ENOENT, "a missing file is the first reason");
    goo_check(goo_file_rename(g_dir, g_dir) == -EEXIST, "a directory over its own name");
    goo_check(goo_file_rename(g_dir, folder_again) != -EEXIST, "the system answers for another name of it");
    goo_check(goo_file_rename(target, g_file) == 0, "the name comes back");

    goo_check_row(12, "a file never gets the number of a standard file, and no child inherits it");
    const int input = dup(STDIN_FILENO);
    (void)close(STDIN_FILENO);
    const int64_t first = goo_file_open(g_file, O_RDONLY, 0);
    goo_check((int)first > STDERR_FILENO, "the number 0 was free, and the file has another one");
    goo_check(fcntl(STDIN_FILENO, F_GETFD) == -1, "the number 0 is free again");
    goo_check(fcntl((int)first, F_GETFD) == FD_CLOEXEC, "the moved file closes in a child");
    if (input >= 0) { (void)dup2(input, STDIN_FILENO); }
    const int64_t second = goo_file_open(g_file, O_RDONLY, 0);
    goo_check(fcntl((int)second, F_GETFD) == FD_CLOEXEC, "each file closes in a child");
    (void)goo_file_close(first);
    (void)goo_file_close(second);
    (void)alarm(0);
    rmdir(folder);

    unlink(g_file);
    unlink(g_fifo);
    rmdir(g_dir);
    return goo_check_done("file");
}
