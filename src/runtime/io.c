// Goo runtime: minimal file I/O backing.
//
// These functions back the os.ReadByte / os.FileSize builtins
// that the compiler lowers in call_codegen.c. The interface is deliberately
// scalar (C strings and ints, no aggregate params/returns) so it crosses the
// Goo<->C ABI cleanly: Goo `string` args arrive as a NUL-terminated `char*`
// (the compiler extracts the pointer field) and Goo `int` maps to C `int`.
//
// This is the M1 milestone's "a program can read/write a file" capability, not
// a full os package (handles, []byte buffers, rich errors) — that depends on
// language features not yet implemented (methods, enums, slice-typed params).
// On error these return a negative value (typically -errno).
//
// P4.8 adds goo_os_read_file / goo_os_read_line, backing os.ReadFile(string)
// ![]byte and os.ReadLine() !string. These are NOT scalar-only like the
// functions above: the language now has a real !T error union, so these
// report success/failure via an i32 ok flag + a goo_string_t* out-param
// (mirroring goo_string_to_int's shape exactly — see call_codegen.c's
// codegen_generate_string_result_call) rather than a bare negative errno.
// goo_string_t is 16 bytes and crosses the C ABI by value fine (see
// goo_os_getenv above); the out-param exists so the SAME function signature
// can hand back either the success value or an error message depending on
// the ok flag, not because the struct itself is too large to return by value.

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "runtime.h"

static int sys_read_byte_cstr(const char* path, int64_t offset) {
    if (offset < 0) return -EINVAL;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;

    unsigned char byte = 0;
    ssize_t n = pread(fd, &byte, 1, (off_t)offset);
    int saved = errno;
    close(fd);
    if (n < 0) return -saved;
    if (n == 0) return -1; // past end of file
    return (int)byte;
}

// Return the byte at `offset` in `path` as 0..255, or a negative value on
// failure (-errno, or -1 if the offset is past end-of-file).
int goo_sys_read_byte(const char* path, int64_t path_len, int64_t offset) {
    char* name = goo_os_name_copy(path, path_len);
    if (!name) return -EINVAL;
    int result = sys_read_byte_cstr(name, offset);
    goo_free(name);
    return result;
}

// Return the size of `path` in bytes, or -errno on failure.
int64_t goo_sys_file_size(const char* path, int64_t path_len) {
    char* name = goo_os_name_copy(path, path_len);
    if (!name) return -EINVAL;
    struct stat st;
    const int64_t result = (stat(name, &st) < 0) ? -errno : st.st_size;
    goo_free(name);
    return result;
}

// Build a "<op>: <strerror>" (path == NULL) or "<op> <path>: <strerror>"
// message, heap-allocated so the error union's error slot owns a real
// buffer like every other goo_string_t producer in this runtime. Shared by
// goo_os_read_file and goo_os_read_line's read-error branch (never has a
// path — EOF is reported separately, see below).
// KNOWN DIVERGENCE from Go (documented, review-flagged): Go's os.ReadFile
// error is a PathError reading "open <path>: no such file or directory"
// (syscall op name, lowercase); ours reads "os.ReadFile <path>: No such
// file or directory" (goo op name, strerror capitalization — which is also
// locale-dependent). Callers string-matching Go error text will differ;
// aligning would need a fixed errno->text table, tracked as a follow-up.
static goo_string_t goo_os_io_error(const char* op, const char* path, int err) {
    const char* msg = strerror(err);
    size_t need = path
        ? strlen(op) + 1 + strlen(path) + 2 + strlen(msg) + 1
        : strlen(op) + 2 + strlen(msg) + 1;
    // goo_alloc, NOT malloc. Every goo_string_t this file hands back reaches
    // Goo code, and ARC releases a string by calling goo_free, which does
    // `ptr - GOO_OBJ_HEADER_SIZE` and frees THAT. A plain malloc'd buffer has
    // no header, so releasing one frees a pointer 16 bytes before the block.
    // Measured 2026-08-30 with valgrind on a real os.ReadFile result:
    //   "Invalid free() ... Address 0x... is 16 bytes before a block of size 12"
    //
    // The static out-of-memory fallback that used to sit here is gone for the
    // same reason: a .rodata pointer has no header either, so goo_free would
    // read constant data as a refcount. goo_alloc panics on exhaustion, which
    // is already this runtime's policy at 27 other sites in runtime.c.
    char* buf = goo_alloc(need);
    int n = path
        ? snprintf(buf, need, "%s %s: %s", op, path, msg)
        : snprintf(buf, need, "%s: %s", op, msg);
    return (goo_string_t){ .data = buf, .length = (n > 0) ? (size_t)n : 0 };
}

// Box a goo_os_io_error message as a goo_error. goo_error_from_string copies
// the message, so the original is freed here rather than leaked.
static goo_error_t* goo_os_path_error(const char* op, const char* path, int err) {
    goo_string_t msg = goo_os_io_error(op, path, err);
    goo_error_t* boxed = goo_error_from_string(msg);
    goo_free(msg.data);
    return boxed;
}

// Write all n bytes of p to fd, retrying EINTR and short writes. Returns the
// count written, which is less than n only if write(2) stopped making
// progress, or -errno on failure. The one write loop in this file: both
// os.File.Write and os.WriteFile call it.
static int64_t goo_fd_write_all(int fd, const char* p, int64_t n) {
    // Both callers reject a NULL buffer with bytes to write before this.
    GOO_ASSERT((n <= 0) || (p != NULL));
    int64_t written = 0;
    while (written < n) {
        ssize_t w = write(fd, p + written, (size_t)(n - written));
        if (w < 0) {
            int e = errno;
            if (e == EINTR) {
                continue;  // a signal, not a failure
            }
            return -(int64_t)e;
        }
        if (w == 0) {
            break;  // no progress; report what was written
        }
        // write(2) never reports more than it was asked for.
        GOO_ASSERT((int64_t)w <= (n - written));
        written += (int64_t)w;
    }
    return written;
}

// Read at most cap bytes from fd into buf, retrying EINTR. Returns the count, 0
// at end of file, or -errno on failure. The one read loop in this file: both
// os.ReadFile and os.ReadLine call it.
static int64_t goo_fd_read_some(int fd, void* buf, size_t cap) {
    GOO_ASSERT(buf != NULL);
    GOO_ASSERT(cap > 0U);   // read(2) of 0 bytes returns 0, which means EOF here
    for (;;) {
        errno = 0;   // MISRA 22.8
        const ssize_t n = read(fd, buf, cap);
        if (n >= 0) {
            // read(2) never reports more than it was asked for.
            GOO_ASSERT((size_t)n <= cap);
            return (int64_t)n;
        }
        const int e = errno;
        if (e != EINTR) {   // a signal is not a failure
            return -(int64_t)e;
        }
    }
}

// os.WriteFile(name, data, perm) -> error, with Go's signature. The op names
// in the message (open, write, close) are Go's; the reason after them is
// strerror's text, the divergence goo_os_io_error documents. perm goes to
// open(2), so the umask applies, as it does in Go. data's length is the
// slice's, never strlen: a NUL byte is written like any other.
static goo_error_t* os_write_file_cstr(const char* path, const goo_slice_t* data, int64_t perm) {
    if (!data) {
        return goo_os_path_error("open", path, EINVAL);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)(perm & 07777));
    if (fd < 0) {
        return goo_os_path_error("open", path, errno);
    }

    // A slice with bytes has a backing array; only an empty one may be NULL.
    GOO_ASSERT((data->length == 0U) || (data->data != NULL));
    int64_t want = (int64_t)data->length;
    int64_t got = goo_fd_write_all(fd, (const char*)data->data, want);
    if (got != want) {
        (void)close(fd);
        // A write that stopped making progress is reported as EIO. Go
        // returns io.ErrShortWrite there, a divergence in the text only.
        return goo_os_path_error("write", path, (got < 0) ? (int)-got : EIO);
    }
    if (close(fd) < 0) {
        return goo_os_path_error("close", path, errno);
    }
    return NULL;
}

goo_error_t* goo_os_write_file(const char* path, int64_t path_len, const goo_slice_t* data,
                               int64_t perm) {
    char* name = goo_os_name_copy(path, path_len);
    if (!name) {
        // The name holds a NUL byte, so no C string can carry it into the
        // message: report the failure with an empty path, as the NULL-path
        // case did.
        return goo_os_path_error("open", "", EINVAL);
    }
    goo_error_t* err = os_write_file_cstr(name, data, perm);
    goo_free(name);
    return err;
}

// os.ReadFile(path) -> ![]byte: read the whole file into a fresh heap
// buffer, which codegen hands to the result slice as its backing array. Uses fstat's st_size + a read loop (never strlen) so the returned
// length is byte-honest — embedded NULs in the file survive in *out.
// Returns 1 on success (*out holds the content), 0 on failure (*out holds
// "os.ReadFile <path>: <strerror>").
static int os_read_file_cstr(const char* path, goo_string_t* out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        *out = goo_os_io_error("os.ReadFile", path, errno);
        return 0;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = errno;
        close(fd);
        *out = goo_os_io_error("os.ReadFile", path, e);
        return 0;
    }
    size_t size = (st.st_size > 0) ? (size_t)st.st_size : 0;

    // st_size is a HINT, not the truth: /proc and /sys pseudo-files, devices,
    // and concurrently-growing files under-report it (usually as 0), and Go's
    // os.ReadFile likewise treats it only as the initial capacity. So: size
    // the first allocation from the hint (with a floor for the size==0 case),
    // but read until a genuine EOF, growing as needed. The +1/-1 dance keeps
    // one spare byte for the defensive NUL terminator (out->length stays the
    // honest byte count; embedded NULs survive — the explicit length is what
    // makes that correct, not the terminator).
    size_t cap = (size > 0) ? size + 1 : 4096;
    char* buf = goo_alloc(cap);
    if (!buf) {
        close(fd);
        *out = goo_os_io_error("os.ReadFile", path, ENOMEM);
        return 0;
    }

    size_t off = 0;
    for (;;) {
        if (off == cap - 1) {
            size_t grown_cap = cap * 2;
            char* grown = goo_realloc(buf, grown_cap);
            if (!grown) {
                goo_free(buf);
                close(fd);
                *out = goo_os_io_error("os.ReadFile", path, ENOMEM);
                return 0;
            }
            buf = grown;
            cap = grown_cap;
        }
        const int64_t n = goo_fd_read_some(fd, buf + off, cap - 1 - off);
        if (n < 0) {
            goo_free(buf);
            close(fd);
            *out = goo_os_io_error("os.ReadFile", path, (int)-n);
            return 0;
        }
        if (n == 0) break; // genuine EOF
        off += (size_t)n;
    }
    close(fd);

    buf[off] = '\0';
    out->data = buf;
    out->length = off;
    return 1;
}

int goo_os_read_file(const char* path, int64_t path_len, goo_string_t* out) {
    if (!out) return 0;
    char* name = goo_os_name_copy(path, path_len);
    if (!name) {
        // The ok=0 contract REQUIRES *out to hold the error message —
        // codegen's error branch loads it unconditionally, so returning
        // without writing *out hands the error union an uninitialized stack
        // slot (was a segfault). A name with a NUL byte cannot go into the
        // message as a C string, so the message names no path.
        *out = goo_os_io_error("os.ReadFile", NULL, EINVAL);
        return 0;
    }
    int ok = os_read_file_cstr(name, out);
    goo_free(name);
    return ok;
}

// os.ReadLine() -> !string: read one line from stdin, stripping the
// trailing \n (and a preceding \r, for CRLF input). A line read at EOF
// without a trailing newline is still a SUCCESSFUL read (matches Go's
// bufio.Scanner) — the error only surfaces on the NEXT call, once the
// stream is truly exhausted with zero bytes available. That next call is
// the loop-termination signal a cat-like program needs.
// Returns 1 on success (*out holds the line), 0 at EOF or on a read error
// (*out holds a message either way).
//
// WHY os.ReadLine DOES NOT USE stdio (goroutine parking, Task B8 fix round).
// A thread blocked in fgetc(stdin) holds the stdin lock of the C library, and
// glibc's exit() takes the lock of every stream, so exit() never returned
// while a goroutine waited in os.ReadLine. Waiting with poll(2) before fgetc
// needed glibc's private FILE fields, and it lost a buffered line or blocked
// after Ctrl-D. So the runtime reads descriptor 0 with read(2) into ONE
// process-wide buffer that it owns. exit() takes no lock of that buffer, so
// the exit hang is gone on every C library.
//
// THE LOCK. The goroutine-owned mutex stdin_lock() protects the buffer, the
// read position and the sticky end-of-file flag, and it is held for the whole
// line, so two goroutines never split one line and never get the same line. A
// goroutine takes it BEFORE goo_sched_enter_blocking and drops it AFTER
// goo_sched_exit_blocking, so the lock stays held across the foreign call. A
// goroutine that waits for the lock PARKS: it holds no run token and no OS
// thread, so 300 waiting readers need one thread, not 300 (F2 of the Phase B
// review: a raw pthread mutex taken inside the bracket held a thread for each
// waiter, and the A4 stop fired at 150 readers at GOMAXPROCS=1). A gmutex has
// no OS owner, so the unlock may run on another OS thread than the lock, and
// the exit of the bracket can move the goroutine to another thread.
//
// STICKY EOF. After read(2) returns 0, every later call returns EOF at once
// and does not read again. A terminal after Ctrl-D then behaves as it did with
// stdio, and as Go's bufio.Reader does. A read error is NOT sticky.
#define GOO_STDIN_BUFSZ 65536u

// Made on first use, by a compare-and-swap, because a gmutex has no static
// initializer. A thread that loses the race frees its copy.
static _Atomic(goo_gmutex_t*) g_stdin_lock;
static unsigned char g_stdin_buf[GOO_STDIN_BUFSZ];
static size_t g_stdin_pos;     // next unread byte of g_stdin_buf
static size_t g_stdin_end;     // end of the valid bytes of g_stdin_buf
static int g_stdin_eof;        // set once read(2) returned 0, never cleared

static goo_gmutex_t* stdin_lock(void) {
    goo_gmutex_t* cur = atomic_load_explicit(&g_stdin_lock, memory_order_acquire);
    if (cur != NULL) {
        return cur;
    }
    goo_gmutex_t* fresh = goo_gmutex_new();
    goo_gmutex_t* expected = NULL;
    // Outside the condition for the cppcheck of CI (2.13), as in qsim_lock.
    const bool installed = atomic_compare_exchange_strong(&g_stdin_lock, &expected, fresh);
    if (installed) {
        return fresh;
    }
    goo_gmutex_free(fresh);
    return expected;
}

// Fills the empty buffer. The caller holds the stdin lock. Returns 1 when the
// buffer has data, 0 at end of file, -1 on a read error (*err holds errno).
static int stdin_fill_locked(int* err) {
    if (g_stdin_eof != 0) {
        return 0;
    }
    const int64_t n = goo_fd_read_some(STDIN_FILENO, g_stdin_buf, sizeof g_stdin_buf);
    if (n < 0) {
        *err = (int)-n;
        return -1;
    }
    if (n == 0) {
        g_stdin_eof = 1;
        return 0;
    }
    g_stdin_pos = 0;
    g_stdin_end = (size_t)n;
    return 1;
}

int goo_os_read_line(goo_string_t* out) {
    if (!out) return 0;

    // goo_alloc and goo_realloc call malloc and panic on failure, so they
    // return no NULL and touch no scheduler state. The growth below is safe
    // inside the blocking section.
    size_t cap = 128, len = 0;
    char* buf = goo_alloc(cap);

    // THE HANDOFF (goroutine parking design 4c, Task B8): the read loop sits
    // between one goo_sched_enter_blocking and one goo_sched_exit_blocking, so
    // a goroutine that waits for input gives its run token to another thread.
    // The failure errno is saved BEFORE the exit (plan ruling 14): the exit
    // can resume the goroutine on another OS thread, whose errno is not this
    // one.
    int got_any = 0;
    int line_done = 0;
    int failed = 0;
    int read_errno = 0;
    goo_gmutex_t* const lock = stdin_lock();
    GOO_ASSERT(lock != NULL);
    goo_gmutex_lock(lock);
    goo_sched_enter_blocking();
    while (line_done == 0) {
        if (g_stdin_pos == g_stdin_end) {
            const int filled = stdin_fill_locked(&read_errno);
            if (filled == 0) {
                break;
            }
            if (filled < 0) {
                failed = 1;
                break;
            }
        }
        const unsigned char* start = g_stdin_buf + g_stdin_pos;
        const size_t avail = g_stdin_end - g_stdin_pos;
        const unsigned char* nl = memchr(start, '\n', avail);
        size_t take = avail;
        if (nl != NULL) {
            const ptrdiff_t line_len = nl - start;
            take = (size_t)line_len;
        }
        got_any = 1;
        while (len + take + 1 > cap) {
            if (cap > SIZE_MAX / 2) {
                goo_panic("Out of memory");
            }
            cap *= 2;
            buf = goo_realloc(buf, cap);
        }
        memcpy(buf + len, start, take);
        len += take;
        g_stdin_pos += take;
        if (nl != NULL) {
            g_stdin_pos++;   // consume the newline
            line_done = 1;
        }
    }
    // The buffer position never passes the end, whatever the loop did.
    GOO_ASSERT(g_stdin_pos <= g_stdin_end);
    goo_sched_exit_blocking();
    goo_gmutex_unlock(lock);

    if (!got_any) {
        // Nothing read at all before hitting EOF/error: the loop-termination
        // signal. Distinguish a genuine stream error from plain EOF so the
        // message isn't a misleading "EOF" when stdin actually failed.
        goo_free(buf);
        if (failed != 0) {
            *out = goo_os_io_error("os.ReadLine", NULL, read_errno);
        } else {
            static const char* eof_msg = "os.ReadLine: EOF";
            *out = (goo_string_t){ .data = (char*)eof_msg, .length = strlen(eof_msg) };
        }
        return 0;
    }

    if (len > 0 && buf[len - 1] == '\r') len--; // strip CRLF's \r
    GOO_ASSERT(len < cap);   // the loop keeps one byte free, so the NUL fits
    buf[len] = '\0';
    out->data = buf;
    out->length = len;
    return 1;
}

// ---------------------------------------------------------------------------
// os.File — the write side (io arc).
//
// An os.File value is one opaque machine word holding the file descriptor.
// The compiler seeds a matching one-field struct for the TYPE (see
// seed_os_package_exports in src/types/type_checker.c), so the two agree on
// exactly one thing: the fd sits at offset 0. Nothing else about the layout is
// shared, and no Goo program can name the field.
//
// os.Stdout and os.Stderr are *os.File, so they need real storage with a
// stable address. The runtime owns it: codegen emits a reference to these two
// globals rather than materializing a file object per use, which is what makes
// pointer identity work (`os.Stdout == os.Stdout` is true, and boxing one into
// an io.Writer carries the same address).
struct goo_os_file { int64_t fd; };

struct goo_os_file goo_os_stdout_file = { 1 };
struct goo_os_file goo_os_stderr_file = { 2 };

// Write `n` bytes from `buf` to `file`'s descriptor.
//
// SCALAR IN, SCALAR OUT, deliberately — this file's stated convention (see the
// header comment). Go's `Write(p []byte) (int, error)` returns a 24-byte tuple
// that would have to be ABI-matched by hand here. Instead the compiler emits a
// small adapter carrying the Goo method ABI, and that adapter calls this. The
// C side therefore never has to know what a Goo tuple looks like.
//
// Returns the byte count on success, or -errno on failure. A short write is
// retried, because write(2) may return early on a signal and Go's os.File.Write
// reports a short write as an error rather than silently losing bytes.
int64_t goo_os_file_write(void* file, const void* buf, int64_t n) {
    if (!file || (n > 0 && !buf)) return -EINVAL;
    struct goo_os_file* f = (struct goo_os_file*)file;
    return goo_fd_write_all((int)f->fd, (const char*)buf, n);
}
