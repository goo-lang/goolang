// The body of goo_file.h on a real computer.

#include "goo_file.h"
#include "goo_os.h"
#include "runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <unistd.h>

// A file number is the descriptor, with this bit for a file on a disk. A call on each
// other file, such as a FIFO or a terminal, can wait for another goroutine.
static const int64_t k_on_disk = 4294967296;   // bit 32

static int descriptor(int64_t file) {
    GOO_ASSERT(file >= 0);
    return (int)(file & INT32_MAX);
}

static bool is_on_disk(int64_t file) {
    return (file & k_on_disk) != 0;
}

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

static void wait_begin(bool on_disk) {
    if (on_disk) {
        place_take();
    }
    goo_sched_enter_blocking();
}

// The result of a system call, or -errno.
static int64_t code_of(int64_t result) {
    return (result < 0) ? -(int64_t)errno : result;
}

// A signal is not a failure.
static bool is_interrupted(int64_t code) {
    return code == -(int64_t)EINTR;
}

static bool is_not_ready(int64_t code) {
    return code == -(int64_t)EAGAIN;
}

#define UNTIL_NOT_INTERRUPTED(code, call) \
    do { (code) = code_of(call); } while (is_interrupted(code))

// Gives the code of a system call. The caller reads errno before the token comes back,
// because the goroutine can continue on another thread. The place is free last, because
// until then the call still uses its thread.
static int64_t wait_end(bool on_disk, int64_t code) {
    goo_sched_exit_blocking();
    if (on_disk) {
        place_leave();
    }
    return code;
}

static bool is_disk_kind(const struct stat* st) {
    return S_ISREG(st->st_mode) || S_ISDIR(st->st_mode) || S_ISBLK(st->st_mode);
}

// A program can close its standard output. The next file must not get that number, or
// fmt.Println would write into the file.
static int64_t above_standard_files(int64_t fd) {
    if ((fd < 0) || (fd > STDERR_FILENO)) {
        return fd;
    }
    const int64_t moved = code_of(fcntl((int)fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1));
    (void)close((int)fd);
    return moved;
}

int64_t goo_file_open(const char* path, int flags, uint32_t perm) {
    // An open of a FIFO waits for the other side, so it must not keep a place that the
    // other side needs. To ask for the kind walks the path a second time, which costs
    // half as much as the open. So the call asks only when most places are in use, and
    // each disk call still gets one.
    struct stat st;
    bool has_place = true;
    wait_begin(has_place);
    const int free_places = atomic_load(&g_places.free);
    if ((free_places < (GOO_FILE_CALLS_MAX / 2)) && (stat(path, &st) == 0) && !is_disk_kind(&st)) {
        (void)wait_end(has_place, 0);
        has_place = false;
        wait_begin(has_place);
    }
    int64_t fd = -1;
    UNTIL_NOT_INTERRUPTED(fd, open(path, flags | O_CLOEXEC, (mode_t)perm));
    fd = wait_end(has_place, above_standard_files(fd));
    const bool on_disk = (fd >= 0) && (fstat((int)fd, &st) == 0) && is_disk_kind(&st);
    return on_disk ? (fd | k_on_disk) : fd;
}

// Above this size, the copy costs much more than to give the token away.
enum { k_first_try_max = 64 * 1024 };

// The number at the start of `text`. *rest is the text behind it.
static int leading_number(const char* text, const char** rest) {
    int number = 0;
    size_t i = 0;
    while ((text[i] >= '0') && (text[i] <= '9') && (number < 1000)) {
        number = (number * 10) + (text[i] - '0');
        i++;
    }
    *rest = &text[i];
    return number;
}

// Linux 5.9 and 5.10 can answer a first try with 0 bytes before the end of the file. So
// a 0 is the end only from 5.11, or a program would lose data with no error.
static bool zero_is_the_end(void) {
    enum { UNKNOWN, NO, YES };
    static _Atomic int g_answer;
    int answer = atomic_load_explicit(&g_answer, memory_order_relaxed);
    if (answer == UNKNOWN) {
        struct utsname name;
        const char* rest = "";
        const int major = (uname(&name) == 0) ? leading_number(name.release, &rest) : 0;
        const int minor = (*rest == '.') ? leading_number(&rest[1], &rest) : 0;
        answer = ((major > 5) || ((major == 5) && (minor >= 11))) ? YES : NO;
        atomic_store_explicit(&g_answer, answer, memory_order_relaxed);
    }
    return answer == YES;
}

// Reads bytes of a file on a disk that are in memory now. Gives -1 when only a normal
// read can tell.
static int64_t read_from_memory(int64_t file, void* data, size_t size, off_t offset) {
    if (!is_on_disk(file) || (size > (size_t)k_first_try_max)) {
        return -1;
    }
    const struct iovec part = { .iov_base = data, .iov_len = size };
    const ssize_t n = preadv2(descriptor(file), &part, 1, offset, RWF_NOWAIT);
    if ((n < 0) || ((n == 0) && !zero_is_the_end())) {
        return -1;
    }
    goo_sched_kept_token();
    return n;
}

int64_t goo_file_read(int64_t file, void* data, size_t size) {
    const off_t current_position = -1;
    int64_t n = read_from_memory(file, data, size, current_position);
    if (n >= 0) {
        return n;
    }
    wait_begin(is_on_disk(file));
    UNTIL_NOT_INTERRUPTED(n, read(descriptor(file), data, size));
    return wait_end(is_on_disk(file), n);
}

// A program can get a non-blocking pipe as its output, and a full one is no error in Go.
// When poll fails, the next write tells the reason.
static int64_t write_when_ready(int fd, const void* data, size_t size) {
    int64_t n = 0;
    UNTIL_NOT_INTERRUPTED(n, write(fd, data, size));
    while (is_not_ready(n)) {
        struct pollfd full = { .fd = fd, .events = POLLOUT };
        (void)poll(&full, 1, -1);
        UNTIL_NOT_INTERRUPTED(n, write(fd, data, size));
    }
    return n;
}

int64_t goo_file_write(int64_t file, const void* data, size_t size) {
    wait_begin(is_on_disk(file));
    return wait_end(is_on_disk(file), write_when_ready(descriptor(file), data, size));
}

int64_t goo_file_pread(int64_t file, void* data, size_t size, int64_t offset) {
    // A negative offset is an error here, and preadv2 has another meaning for -1.
    int64_t n = (offset >= 0) ? read_from_memory(file, data, size, (off_t)offset) : -1;
    if (n >= 0) {
        return n;
    }
    wait_begin(is_on_disk(file));
    UNTIL_NOT_INTERRUPTED(n, pread(descriptor(file), data, size, (off_t)offset));
    return wait_end(is_on_disk(file), n);
}

int64_t goo_file_pwrite(int64_t file, const void* data, size_t size, int64_t offset) {
    int64_t n = 0;
    wait_begin(is_on_disk(file));
    UNTIL_NOT_INTERRUPTED(n, pwrite(descriptor(file), data, size, (off_t)offset));
    return wait_end(is_on_disk(file), n);
}

int64_t goo_file_truncate(int64_t file, int64_t size) {
    int64_t code = 0;
    wait_begin(is_on_disk(file));
    UNTIL_NOT_INTERRUPTED(code, ftruncate(descriptor(file), (off_t)size));
    return wait_end(is_on_disk(file), code);
}

int64_t goo_file_sync(int64_t file) {
    int64_t code = 0;
    wait_begin(is_on_disk(file));
    UNTIL_NOT_INTERRUPTED(code, fsync(descriptor(file)));
    return wait_end(is_on_disk(file), code);
}

// rename(2) replaces an empty directory, and Go does not. As in Go, a missing `from` is
// the first reason, and two names of one directory go to the system.
static int64_t refuse_directory(const char* from, const char* to) {
    struct stat old;
    struct stat new;
    if ((lstat(to, &new) != 0) || !S_ISDIR(new.st_mode)) {
        return 0;
    }
    if (lstat(from, &old) != 0) {
        return -(int64_t)errno;
    }
    const bool is_same = (old.st_dev == new.st_dev) && (old.st_ino == new.st_ino);
    return (is_same && (strcmp(from, to) != 0)) ? 0 : -(int64_t)EEXIST;
}

int64_t goo_file_rename(const char* from, const char* to) {
    wait_begin(true);
    int64_t code = refuse_directory(from, to);
    if (code == 0) {
        UNTIL_NOT_INTERRUPTED(code, rename(from, to));
    }
    return wait_end(true, code);
}

int64_t goo_file_path_size(const char* path) {
    struct stat st;
    wait_begin(true);
    const int64_t code = wait_end(true, code_of(stat(path, &st)));
    return (code < 0) ? code : (int64_t)st.st_size;
}

// The last two calls move no data, so they keep the token. To give it away would cost
// more than the call.
int64_t goo_file_size(int64_t file) {
    struct stat st;
    const int64_t code = code_of(fstat(descriptor(file), &st));
    return (code < 0) ? code : (int64_t)st.st_size;
}

int64_t goo_file_close(int64_t file) {
    // No second close after a signal: Linux closed the descriptor.
    return code_of(close(descriptor(file)));
}
