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
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "goo_file.h"
#include "runtime.h"

static int sys_read_byte_cstr(const char* path, int64_t offset) {
    if (offset < 0) return -EINVAL;
    const int64_t file = goo_file_open(path, O_RDONLY, 0);
    if (file < 0) return (int)file;

    unsigned char byte = 0;
    const int64_t n = goo_file_pread(file, &byte, 1, offset);
    (void)goo_file_close(file);
    if (n < 0) return (int)n;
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
    const int64_t result = goo_file_path_size(name);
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

// Read at most cap bytes from fd into buf, retrying EINTR. Returns the count, 0
// at end of file, or -errno on failure. Only os.ReadLine calls it: descriptor 0 has
// no number of goo_file.h.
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

// os.ReadFile(path) -> ![]byte: read the whole file into a fresh heap
// buffer, which codegen hands to the result slice as its backing array. Uses the size of the file + a read loop (never strlen) so the returned
// length is byte-honest — embedded NULs in the file survive in *out.
// Returns 1 on success (*out holds the content), 0 on failure (*out holds
// "os.ReadFile <path>: <strerror>").
static int os_read_file_cstr(const char* path, goo_string_t* out) {
    const int64_t file = goo_file_open(path, O_RDONLY, 0);
    if (file < 0) {
        *out = goo_os_io_error("os.ReadFile", path, (int)-file);
        return 0;
    }

    const int64_t hint = goo_file_size(file);
    if (hint < 0) {
        (void)goo_file_close(file);
        *out = goo_os_io_error("os.ReadFile", path, (int)-hint);
        return 0;
    }
    size_t size = (size_t)hint;

    // The size is a HINT, not the truth: /proc and /sys pseudo-files, devices,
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
        (void)goo_file_close(file);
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
                (void)goo_file_close(file);
                *out = goo_os_io_error("os.ReadFile", path, ENOMEM);
                return 0;
            }
            buf = grown;
            cap = grown_cap;
        }
        const int64_t n = goo_file_read(file, buf + off, cap - 1 - off);
        if (n < 0) {
            goo_free(buf);
            (void)goo_file_close(file);
            *out = goo_os_io_error("os.ReadFile", path, (int)-n);
            return 0;
        }
        if (n == 0) break; // genuine EOF
        off += (size_t)n;
    }
    (void)goo_file_close(file);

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

static _Atomic(goo_gmutex_t*) g_stdin_lock;
static unsigned char g_stdin_buf[GOO_STDIN_BUFSZ];
static size_t g_stdin_pos;     // next unread byte of g_stdin_buf
static size_t g_stdin_end;     // end of the valid bytes of g_stdin_buf
static int g_stdin_eof;        // set once read(2) returned 0, never cleared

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
    goo_gmutex_t* const lock = goo_gmutex_once(&g_stdin_lock);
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
// The output of the programs that the stage 1 compiler makes: stage1/emitter.goo emits
// these names. Every other program uses goo_os_stdout and goo_os_stderr.
struct goo_os_file { int64_t fd; };

struct goo_os_file goo_os_stdout_file = { 1 };
struct goo_os_file goo_os_stderr_file = { 2 };

// Gives the count of the bytes, or -errno.
int64_t goo_os_file_write(void* file, const void* buf, int64_t n) {
    if (!file || (n > 0 && !buf)) return -EINVAL;
    struct goo_os_file* f = (struct goo_os_file*)file;
    return goo_fd_write_all((int)f->fd, (const char*)buf, n);
}
