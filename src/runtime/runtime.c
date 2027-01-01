#include "runtime.h"
#include "float_format.h"
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
// malloc_usable_size, for the poison-on-free debug mode below. glibc/musl put
// it here; it is used ONLY on that path, so a platform without it needs no
// substitute for ordinary operation.
#include <malloc.h>
#include <unistd.h>
#include <math.h>

// Global runtime state
static struct {
    int argc;
    char** argv;
    int initialized;
} goo_runtime = {0};

// Program initialization and cleanup

void goo_init(int argc, char** argv) {
    if (goo_runtime.initialized) {
        return;  // Already initialized
    }
    
    goo_runtime.argc = argc;
    goo_runtime.argv = argv;
    goo_runtime.initialized = 1;
    
    // Initialize deadlock detection
    goo_deadlock_init();
    
    // Platform-specific initialization could go here
}

void goo_exit(int code) {
    // Cleanup runtime resources
    goo_deadlock_shutdown();
    goo_runtime.initialized = 0;
    exit(code);
}

// Memory management

// Definition of the shared zero-size-allocation sentinel declared in
// runtime.h (see the comment there). A single static byte: its address is
// what's shared, never its contents, so it never needs writing or reading.
unsigned char goo_zerobase;

// ARC object header (ADR 0002 step 1). Sits immediately before the payload;
// see include/runtime.h for the layout contract and for the two header-less
// pointer kinds every operation here tolerates.
typedef struct GooObjHeader {
    uint64_t rc;
    uint64_t reserved;  // pads to GOO_OBJ_HEADER_SIZE; future flags/type tag
} GooObjHeader;

static_assert(sizeof(GooObjHeader) == GOO_OBJ_HEADER_SIZE,
              "the ARC header must exactly fill GOO_OBJ_HEADER_SIZE, or the "
              "payload loses its 16-byte alignment");

// True for the pointer kinds that have no header. An arena pointer is NOT
// detectable here and is excluded statically instead — see runtime.h.
static inline int goo_obj_headerless(const void* ptr) {
    return ptr == NULL || ptr == (const void*)&goo_zerobase;
}

static inline GooObjHeader* goo_obj_header(void* payload) {
    return (GooObjHeader*)((unsigned char*)payload - GOO_OBJ_HEADER_SIZE);
}

void* goo_alloc(size_t size) {
    if (size == 0) {
        return &goo_zerobase;
    }

    // The header push makes this arithmetic reachable, so it is checked. A
    // plain add wraps, under-allocates, and hands back a buffer the caller
    // writes past — the same class the calloc overflow check used to cover
    // for goo_slice_alloc for free.
    if (size > SIZE_MAX - GOO_OBJ_HEADER_SIZE) {
        goo_panic("Out of memory");
    }

    unsigned char* base = malloc(GOO_OBJ_HEADER_SIZE + size);
    if (!base) {
        goo_panic("Out of memory");
    }

    GooObjHeader* h = (GooObjHeader*)base;
    h->rc = 1;
    h->reserved = 0;

    return base + GOO_OBJ_HEADER_SIZE;
}

void* goo_realloc(void* ptr, size_t size) {
    // The sentinel was never handed to malloc(), so it must never be handed
    // to realloc() either — that would be undefined behavior. Growing
    // "from" it is really just a fresh allocation: by construction, every
    // zero-size allocation has nothing to preserve.
    if (ptr == &goo_zerobase) {
        ptr = NULL;
    }

    if (size == 0) {
        goo_free(ptr);
        return NULL;
    }

    // A constant table is data of the program, and malloc did not make it.
    GOO_ASSERT(ptr == NULL || goo_obj_refcount(ptr) != GOO_RC_IMMORTAL);

    if (size > SIZE_MAX - GOO_OBJ_HEADER_SIZE) {
        goo_panic("Out of memory");
    }

    // Move the BASE, not the payload. Handing the payload pointer to realloc()
    // would offset a pointer libc never returned. The header sits at the front
    // of the block, so realloc preserves the count across the move for free.
    unsigned char* base = ptr ? (unsigned char*)ptr - GOO_OBJ_HEADER_SIZE : NULL;
    unsigned char* new_base = realloc(base, GOO_OBJ_HEADER_SIZE + size);
    if (!new_base) {
        goo_panic("Out of memory");
    }

    if (!ptr) {
        // Grew from nothing: there was no header to preserve.
        GooObjHeader* h = (GooObjHeader*)new_base;
        h->rc = 1;
        h->reserved = 0;
    }

    return new_base + GOO_OBJ_HEADER_SIZE;
}

// ---------------------------------------------------------------------------
// POISON ON FREE — turning a SILENT use-after-free into a LOUD one
// ---------------------------------------------------------------------------
//
// WHY THIS EXISTS, measured. The golden corpus (494 programs under examples/)
// already catches any release defect that CHANGES OUTPUT -- re-introducing the
// #284 self-append defect fails closure_probe and composite_slice_range_probe.
// What it cannot see is a use-after-free that reads freed-but-not-yet-recycled
// memory, because the stale bytes are still the RIGHT bytes and the program
// prints the right answer over a defect.
//
// Poisoning closes exactly that gap and costs no new corpus: a freed payload
// becomes 0xDE bytes, so a read after free produces visible garbage, an
// invalid string, or a segfault on a non-canonical 0xDEDE... pointer. The 494
// programs we already have then catch the silent class the same way they catch
// the loud one.
//
// OFF BY DEFAULT, and gated at RUNTIME rather than by a build flag, so one
// runtime archive serves both modes and the golden runner only has to set an
// environment variable. `GOO_ARC_POISON=1`.
//
// A CORRECT PROGRAM CANNOT NOTICE. Nothing may read a block after it is freed,
// so overwriting it changes no defined behaviour. That is the whole argument
// for running the corpus under it.
#define GOO_POISON_BYTE 0xDE

static int goo_poison_enabled(void) {
    // Benign race: two threads may both compute this and they compute the same
    // answer. Relaxed is enough -- there is no other state to order against.
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("GOO_ARC_POISON");
        v = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}

void goo_free(void* ptr) {
    // The sentinel is a static byte, not a heap allocation — freeing it
    // would be undefined behavior. Every zero-size allocation aliases it,
    // so this is reached routinely (e.g. releasing an empty slice literal's
    // backing "allocation") and must be a silent no-op, not a bug.
    if (goo_obj_headerless(ptr)) {
        return;
    }
    // An IMMORTAL object is not heap memory at all — a string literal's bytes
    // live in a constant global. goo_release never reaches here for one
    // (its count never falls), but a direct goo_free would otherwise hand
    // .rodata to free(). Guarded here so the whole class is closed in the one
    // place that does the base-pointer arithmetic.
    if (goo_obj_refcount(ptr) == GOO_RC_IMMORTAL) {
        return;
    }
    unsigned char* base = (unsigned char*)ptr - GOO_OBJ_HEADER_SIZE;

    if (goo_poison_enabled()) {
        // THE PAYLOAD ONLY, and the header is handled separately below. Sized
        // with malloc_usable_size because the header carries no length --
        // `reserved` is documented as free for a future type tag and writing a
        // size there would cost every allocation for a debug-only feature.
        // usable_size is >= the requested size and every byte of it is ours
        // until free() returns, so filling all of it is in bounds.
        size_t usable = malloc_usable_size(base);
        if (usable > GOO_OBJ_HEADER_SIZE) {
            memset(base + GOO_OBJ_HEADER_SIZE, GOO_POISON_BYTE,
                   usable - GOO_OBJ_HEADER_SIZE);
        }
        // rc = 0 RATHER THAN POISON, deliberately. Filling the count with 0xDE
        // would make a second release decrement a huge number quietly; zero
        // makes it hit goo_release's `prev == 0` panic, which names the defect.
        // Poisoning must not cost a diagnostic that already exists.
        ((GooObjHeader*)base)->rc = 0;
    }

    free(base);
}

// A count that is not lock-free calls into libatomic and takes a LOCK, which
// would put a lock inside every retain — a performance defect nobody would see
// by reading this file.
// ATOMIC_*_LOCK_FREE == 2 means "always lock-free". They are integer constant
// expressions, which __atomic_always_lock_free is not under -Wpedantic.
static_assert((sizeof(uint64_t) == sizeof(long) ? ATOMIC_LONG_LOCK_FREE
                                                : ATOMIC_LLONG_LOCK_FREE) == 2,
              "the ARC reference count must be lock-free on this target");

// ADVISORY ONLY. In a program with two goroutines the answer is stale the
// instant it is returned, so this is for tests and debugging, never for a
// decision inside the runtime. Relaxed is therefore the honest order: a
// stronger one would imply a guarantee the value cannot carry.
uint64_t goo_obj_refcount(const void* ptr) {
    if (goo_obj_headerless(ptr)) {
        return 0;
    }
    return __atomic_load_n(&goo_obj_header((void*)ptr)->rc, __ATOMIC_RELAXED);
}

// ATOMIC, and the reason is measured rather than assumed. Goroutines are not
// cooperative coroutines on one thread: goo_scheduler_init spawns
// goo_default_thread_count() OS threads (GOMAXPROCS or NCPU, capped at 16),
// and a yielded goroutine is republished to a SHARED ready queue that any
// worker may take. So two goroutines genuinely run at once, and one goroutine
// can even move between OS threads — which is also why no scheme keyed on "the
// OS thread that owns this object" would be sound here.
//
// RELAXED is correct and is not laziness: you must already hold a valid
// reference in order to retain one, so the increment itself synchronises
// nothing.
void goo_retain(void* ptr) {
    if (goo_obj_headerless(ptr)) {
        return;
    }
    // IMMORTAL objects (string literals) are never freed, so counting them is
    // pointless AND wrong: the global is a CONSTANT in .rodata, so an
    // increment would fault. Relaxed matches the increment below — this load
    // synchronises nothing, and the sentinel never changes once emitted.
    if (__atomic_load_n(&goo_obj_header(ptr)->rc, __ATOMIC_RELAXED) == GOO_RC_IMMORTAL) {
        return;
    }
    __atomic_fetch_add(&goo_obj_header(ptr)->rc, 1, __ATOMIC_RELAXED);
}

// The whole of goo_release's body lives here, and goo_release is the dtor-less
// wrapper. ONE copy of the read-modify-write below, deliberately: a second copy
// of that decrement for one object type would put the double free documented on
// it back within reach.
void goo_release_with(void* ptr, GooObjDtor dtor) {
    if (goo_obj_headerless(ptr)) {
        return;
    }

    GooObjHeader* h = goo_obj_header(ptr);

    // IMMORTAL: never decrement, never free. Checked BEFORE the fetch_sub,
    // because the sentinel lives in a constant global and the read-modify-write
    // would fault on it.
    if (__atomic_load_n(&h->rc, __ATOMIC_RELAXED) == GOO_RC_IMMORTAL) {
        return;
    }

    // ONE operation, not three. This used to read rc, compare it against 0,
    // and then decrement — so two goroutines could each observe 1 and each
    // decrement, which is a double free. Measured before the fix: 8 threads
    // doing 100k retains each landed on 146,667 of 800,001, and the unwind
    // then aborted with "free(): double free detected in tcache 2".
    //
    // RELEASE order puts every write this goroutine made to the object before
    // another goroutine's destruction of it.
    uint64_t prev = __atomic_fetch_sub(&h->rc, 1, __ATOMIC_RELEASE);

    // Loud, not clamped. An over-release is always a compiler defect, never a
    // user program's doing. rc has already wrapped to a colossal value by this
    // point, and that does not matter, because the process stops here.
    if (prev == 0) {
        goo_panic("release of an object with reference count 0");
    }

    if (prev == 1) {
        // This goroutine took the count to zero, so it owns the destruction.
        // The ACQUIRE fence pairs with every other goroutine's RELEASE above,
        // making their writes visible before the memory is reused. Standard
        // Rust Arc / Boost shared_ptr shape.
        __atomic_thread_fence(__ATOMIC_ACQUIRE);

        // Through goo_free, not a raw free(): the base-pointer arithmetic then
        // lives in exactly ONE place, and Goo-visible memory keeps leaving by
        // the single door alloc-doors-probe gates. (That probe caught this
        // line as a raw free() when it was first written.)
        // The destructor runs BEFORE the payload is freed, and only on the
        // release that reached zero -- so an object with a live reference keeps
        // its contents. This is why the map's entry walk is here and not at the
        // codegen call site: emitting `goo_map_clear_sv(m); goo_release(m);`
        // there is correct only while every count is exactly 1. A `go` call
        // retains the locals that its goroutine reads (issue #597), so a map
        // can have two holders, and the first release must not empty it.
        if (dtor) dtor(ptr);

        goo_free(ptr);
    }
}

void goo_release(void* ptr) {
    goo_release_with(ptr, NULL);
}

// Release the first `len` elements of a slice buffer, then leave the buffer to
// the caller's own goo_release.
//
// WHY THIS IS NOT A GooObjDtor, unlike goo_map_dtor. A destructor is handed
// only the object pointer, and freeing elements needs the LENGTH. The object
// header is {rc, reserved} and carries no size. Even a size would be the WRONG
// number: it covers CAP, and the elements between len and cap are
// uninitialised, so a size-driven walk would release garbage pointers. `len`
// lives in field 1 of the slice value and only codegen can read it at the
// release point, so codegen passes it in.
//
// `stride` is sizeof(element). The releasable pointer must sit at element
// offset 0, which is true of the two element shapes codegen permits here: a
// bare pointer (stride 8) and a string, whose {i8*, i64} puts its data pointer
// first (stride 16). codegen_arc_slice_owns_elems refuses everything else, the
// same way codegen_arc_note_local refuses a slot that is not a pointer or a
// fat value.
//
// goo_release is a no-op on NULL, on a headerless pointer and on an IMMORTAL
// one, so a zero element or a string literal costs nothing here.
void goo_slice_release_elems(void* buf, int64_t len, int64_t stride) {
    if (!buf || len <= 0 || stride <= 0) return;
    for (int64_t i = 0; i < len; i++) {
        void* elem = *(void**)((char*)buf + i * stride);
        goo_release(elem);
    }
}

// Error handling

// Decode the UTF-8 rune at data[i] (caller guarantees i < len). Writes the rune
// to *rune_out and returns its byte width (1..4). On an invalid lead byte,
// truncated sequence, or bad continuation byte, writes 0xFFFD (utf8.RuneError)
// and returns width 1 — matching Go's for-range-over-string behavior. v1
// limitation: overlong encodings and surrogate halves are decoded as-is rather
// than mapped to RuneError; valid UTF-8 (the common case) is exact.
int32_t goo_utf8_decode(const char* data, int64_t len, int64_t i, int32_t* rune_out) {
    unsigned char b0 = (unsigned char)data[i];
    if (b0 < 0x80) { *rune_out = (int32_t)b0; return 1; }
    int n;
    int32_t r;
    if ((b0 & 0xE0) == 0xC0)      { n = 2; r = b0 & 0x1F; }
    else if ((b0 & 0xF0) == 0xE0) { n = 3; r = b0 & 0x0F; }
    else if ((b0 & 0xF8) == 0xF0) { n = 4; r = b0 & 0x07; }
    else { *rune_out = 0xFFFD; return 1; }          // invalid lead byte
    if (i + n > len) { *rune_out = 0xFFFD; return 1; } // truncated
    for (int k = 1; k < n; k++) {
        unsigned char bk = (unsigned char)data[i + k];
        if ((bk & 0xC0) != 0x80) { *rune_out = 0xFFFD; return 1; } // bad continuation
        r = (r << 6) | (bk & 0x3F);
    }
    *rune_out = r;
    return (int32_t)n;
}

// Go-conformant default: an unrecovered panic prints to stderr and exits
// with status 2 (no core dump). GOO_PANIC_ABORT=1 restores the old abort()
// behavior — SIGABRT + core dump — as a debugging escape hatch so a panic
// can still be caught live in a debugger or produce a core for postmortem
// analysis.
//
// The env var is read exactly once, via a constructor that runs before
// main() (same pattern as the self-registering test fixtures in
// test_framework.h) rather than a check on every goo_panic call. A
// repeated getenv() per panic would be harmless — panics are by
// definition not a hot path — but it would also make g_panic_abort racy
// under concurrent goroutines calling goo_panic on separate OS threads
// (this runtime is multithreaded; see concurrency.c). Resolving it once,
// before any thread exists, sidesteps that entirely rather than relying on
// the race being benign.
static int g_panic_abort = 0;

__attribute__((constructor))
static void goo_panic_init_abort_flag(void) {
    const char* env = getenv("GOO_PANIC_ABORT");
    g_panic_abort = (env != NULL && strcmp(env, "1") == 0);
}

static size_t goo_bounded_len(const char* p, int64_t len);

// The ONE way a Go panic ends the process: every panic path (goo_panic,
// goo_panic_n, and the helpers that call them) ends here after it printed the
// message. Go runs the deferred calls of the panicking goroutine first, so the
// chain runs before exit(2). A panic inside a deferred call reaches this
// function again with the unwind already running, and exits at once.
// os.Exit, the deadlock abort, a stack overflow and a failed GOO_ASSERT do not
// come here, so they run no deferred call.
static void goo_panic_finish(void) __attribute__((noreturn));
static void goo_panic_finish(void) {
    if (g_panic_abort) {
        abort();
    }
    goo_defer_unwind_all();
    exit(2);
}

void goo_panic(const char* message) {
    fprintf(stderr, "panic: %s\n", message ? message : "unknown error");
    fflush(stderr);
    goo_panic_finish();
}

// panic(s) with a Goo string: (pointer, length), because a substring has no
// NUL byte after it and a C %s would print the rest of the parent string
// (issue #529). fwrite takes the length, so a NUL inside the message prints
// as a byte, and no copy is needed.
void goo_panic_n(const char* message, int64_t len) {
    const size_t n = goo_bounded_len(message, len);
    fputs("panic: ", stderr);
    if (n > 0U) {
        (void)fwrite(message, 1U, n, stderr);
    }
    fputc('\n', stderr);
    fflush(stderr);
    goo_panic_finish();
}

const struct goo_fixed_error goo_io_eof = {
    .header = {GOO_RC_IMMORTAL, 0},
    .error = {.message = goo_io_eof.text, .code = -1, .cause = NULL},
    .text_header = {GOO_RC_IMMORTAL, 0},
    .text = "EOF",
};

// The error and the text each come directly after their header, as in goo_alloc.
static_assert(sizeof goo_io_eof.header == GOO_OBJ_HEADER_SIZE, "the header has the size of an object header");

goo_error_t* goo_new_error(const char* message) {
    return goo_new_error_with_code(message, -1);
}

goo_error_t* goo_new_error_with_code(const char* message, int code) {
    goo_error_t* error = goo_alloc(sizeof(goo_error_t));
    
    if (message) {
        size_t len = strlen(message);
        char* msg_copy = goo_alloc(len + 1);
        strcpy(msg_copy, message);
        error->message = msg_copy;
    } else {
        error->message = NULL;
    }
    
    error->code = code;
    error->cause = NULL;
    
    return error;
}

// Build a heap goo_error from a goo_string message with an explicit cause.
// Copies length bytes plus a trailing NUL (goo_string.data is not assumed
// NUL-terminated). code=-1.
goo_error_t* goo_error_wrap(goo_string_t msg, goo_error_t* cause) {
    goo_error_t* error = goo_alloc(sizeof(goo_error_t));
    size_t len = msg.length;
    char* copy = goo_alloc(len + 1);
    if (msg.data && len > 0) {
        memcpy(copy, msg.data, len);
    }
    copy[len] = '\0';
    error->message = copy;
    error->code = -1;
    error->cause = cause;
    return error;
}

// Unchanged behavior: box a message with no cause.
goo_error_t* goo_error_from_string(goo_string_t msg) {
    return goo_error_wrap(msg, NULL);
}

// Return the wrapped cause (or NULL if none / e is NULL).
goo_error_t* goo_error_unwrap(goo_error_t* e) {
    return e ? e->cause : NULL;
}

// errors.Is: does `err`, or anything it wraps, have the same IDENTITY as
// `target`? An error is a heap pointer, so pointer equality is exactly Go's
// sentinel semantics — two errors.New calls with identical text are distinct
// and must not match.
//
// The nil-target case is Go's, not an edge we invented: errors.Is checks
// `err == target` directly when target is nil rather than walking the chain,
// so Is(nil, nil) is TRUE while Is(err, nil) is false. A loop that simply
// scanned the chain would return false for both.
//
// Go additionally consults an `Is(error) bool` method on each link. That hook
// is unreachable here for the same reason errors.As is: `error` is a concrete
// type in v1, so no error can carry methods of its own.
int goo_error_is(goo_error_t* err, goo_error_t* target) {
    if (!target) return err == target;
    while (err) {
        if (err == target) return 1;
        err = err->cause;
    }
    return 0;
}

// Return the message as a goo_string. strlen on read (embedded-NUL truncates —
// accepted v1 edge; error messages are ASCII in practice).
goo_string_t goo_error_message(goo_error_t* e) {
    goo_string_t s;
    if (e && e->message) {
        s.data = (char*)e->message;
        s.length = strlen(e->message);
    } else {
        s.data = NULL;
        s.length = 0;
    }
    return s;
}

void goo_error_free(goo_error_t* error) {
    if (!error) return;

    if (error->message) {
        goo_free((void*)error->message);
    }

    if (error->cause) {
        goo_error_free(error->cause);
    }

    goo_free(error);
}

// An error OWNS its message and nothing else. goo_error_wrap goo_allocs the
// struct AND a copy of the message, so one goo_free reaches only the struct
// -- the same shape goo_map_dtor exists for.
//
// THE CAUSE IS NOT OURS. goo_error_wrap stores `cause` VERBATIM and the
// caller's own local still names it, so releasing it here would free a
// value with another owner. Exactly why goo_map_dtor leaves keys and
// values alone. Whoever built the chain owns its links.
//
// GooObjDtor adapter: see include/runtime.h.
void goo_error_dtor(void* obj) {
    goo_error_t* e = (goo_error_t*)obj;
    if (!e) return;
    // goo_release, not goo_free: the message came from goo_alloc, so it
    // carries an ARC header (goo_map_entry_release_key follows the same
    // convention for a map's owned key). goo_release is a no-op on NULL.
    goo_release((void*)e->message);
    e->message = NULL;
}

// I/O functions

int64_t goo_fd_write_all(int fd, const char* p, int64_t n) {
    // Each caller rejects a NULL buffer with bytes to write before this.
    GOO_ASSERT((n <= 0) || (p != NULL));
    int64_t written = 0;
    while (written < n) {
        const int64_t left = n - written;
        ssize_t w = write(fd, p + written, (size_t)left);
        if (w < 0) {
            int e = errno;
            if (e == EINTR) {
                continue;  // a signal, not a failure
            }
            if (e == EAGAIN) {
                // The descriptor is non-blocking and full. Go waits for it too.
                // If poll fails, the next write decides.
                struct pollfd full = { .fd = fd, .events = POLLOUT };
                (void)poll(&full, 1, -1);
                continue;
            }
            return -(int64_t)e;
        }
        if (w == 0) {
            break;  // no progress; report what was written
        }
        // write(2) never reports more than it was asked for.
        GOO_ASSERT((int64_t)w <= left);
        written += (int64_t)w;
    }
    return written;
}

// Write n bytes to stdout, zero bytes included. It does not go through the stdio
// buffer: after an error, fwrite and fflush do not say how many bytes arrived, so
// a full non-blocking pipe lost text. The flush keeps the order with text that C
// code printed, and the lock keeps the text of two goroutines apart.
//
// An error has no reader. fmt.Print gives no result in Goo, and a Go program that
// ignores the result continues too.
static void print_bytes(const char* data, size_t n) {
    flockfile(stdout);
    fflush(stdout);
    (void)goo_fd_write_all(fileno(stdout), data, (int64_t)n);
    funlockfile(stdout);
}

// For a number and its newline, which are shorter than the buffer.
__attribute__((format(printf, 1, 2)))
static void print_number(const char* format, ...) {
    char text[64];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    GOO_ASSERT((n > 0) && ((size_t)n < sizeof text));
    print_bytes(text, (size_t)n);
}

void goo_print(const char* message) {
    if (message) {
        print_bytes(message, strlen(message));
    }
}

void goo_println(const char* message) {
    flockfile(stdout);  // no other text comes between the message and its newline
    goo_print(message);
    print_bytes("\n", 1);
    funlockfile(stdout);
}

void goo_print_string(goo_string_t str) {
    if (str.data) {
        print_bytes(str.data, str.length);
    }
}

void goo_println_string(goo_string_t str) {
    flockfile(stdout);
    goo_print_string(str);
    print_bytes("\n", 1);
    funlockfile(stdout);
}

void goo_println_int(int64_t value) {
    print_number("%lld\n", (long long)value);
}

void goo_println_bool(int value) {
    goo_println(value ? "true" : "false");
}

// Unsigned integer printers: a uint64 value above INT64_MAX would print as a
// negative number through the signed goo_print_int, so unsigned types
// (uint/uint8/16/32/64, byte) route here. Codegen zero-extends the value to
// u64 before the call.
void goo_println_uint(uint64_t value) {
    print_number("%llu\n", (unsigned long long)value);
}

void goo_println_float(double value) {
    print_number("%g\n", value);
}

// Print-without-newline variants, used by variadic fmt.Println codegen
// (M10-variadic-println) to emit each arg, then a single trailing
// newline. Without these, codegen had to call the println variant per
// arg, producing N newlines for an N-arg call — wrong shape.
void goo_print_int(int64_t value) {
    print_number("%lld", (long long)value);
}

void goo_print_bool(int value) {
    goo_print(value ? "true" : "false");
}

void goo_print_uint(uint64_t value) {
    print_number("%llu", (unsigned long long)value);
}

// bits is 32 for a float32 widened to double, else 64.
void goo_print_float(double value, int32_t bits) {
    goo_string_t s = goo_format_float(value, 'g', -1, bits);
    goo_print_string(s);
}

// String operations

goo_string_t goo_string_new(const char* data) {
    if (!data) {
        return (goo_string_t){NULL, 0};
    }
    
    return goo_string_new_with_length(data, strlen(data));
}

goo_string_t goo_string_new_with_length(const char* data, size_t length) {
    if (!data || length == 0) {
        return (goo_string_t){NULL, 0};
    }
    
    char* copy = goo_alloc(length + 1);  // +1 for null terminator
    memcpy(copy, data, length);
    copy[length] = '\0';
    
    return (goo_string_t){copy, length};
}

void goo_string_free(goo_string_t str) {
    if (str.data) {
        goo_free(str.data);
    }
}

goo_string_t goo_string_concat(goo_string_t a, goo_string_t b) {
    if (!a.data || a.length == 0) {
        return goo_string_new_with_length(b.data, b.length);
    }
    
    if (!b.data || b.length == 0) {
        return goo_string_new_with_length(a.data, a.length);
    }
    
    size_t total_length = a.length + b.length;
    char* result = goo_alloc(total_length + 1);
    
    memcpy(result, a.data, a.length);
    memcpy(result + a.length, b.data, b.length);
    result[total_length] = '\0';

    return (goo_string_t){result, total_length};
}

// Scalar-to-string conversions — heap-allocated via goo_alloc (same allocator
// as goo_string_concat). Used by fmt.Sprintf / strconv.
goo_string_t goo_int_to_string(int64_t value) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)value);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        goo_panic("goo_int_to_string: snprintf overflow");
    }
    char* data = (char*)goo_alloc((size_t)n + 1);
    memcpy(data, buf, (size_t)n + 1);
    goo_string_t s; s.data = data; s.length = (size_t)n; return s;
}

goo_string_t goo_uint_to_string(uint64_t value) {
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)value);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        goo_panic("goo_uint_to_string: snprintf overflow");
    }
    return goo_string_new_with_length(buf, (size_t)len);
}

goo_string_t goo_float_to_string(double value, int32_t bits) {
    return goo_format_float(value, 'g', -1, bits);
}

int goo_string_to_int(goo_string_t s, int64_t* out) {
    if (!out || s.length == 0) return 0;
    // Copy to a NUL-terminated stack buffer (s.data may be a non-terminated slice).
    char buf[32];
    if (s.length >= sizeof(buf)) return 0;  // too long to be a valid int64
    memcpy(buf, s.data, s.length);
    buf[s.length] = '\0';
    errno = 0;
    char* end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (errno != 0) return 0;          // overflow/underflow
    if (end == buf || *end != '\0') return 0;  // empty or trailing junk
    *out = (int64_t)v;
    return 1;
}

goo_string_t goo_bool_to_string(int value) {
    const char* lit = value ? "true" : "false";
    size_t n = strlen(lit);
    char* data = (char*)goo_alloc(n + 1);
    memcpy(data, lit, n + 1);
    goo_string_t s; s.data = data; s.length = n; return s;
}

// UTF-8-encode a single Unicode code point into buf (which must have room for
// at least 4 bytes). Returns the byte width written (1-4). Mirrors Go's
// utf8.EncodeRune, and is the inverse of goo_utf8_decode above. An invalid
// code point — negative, a UTF-16 surrogate half (D800-DFFF, which can never
// be a real Unicode scalar value), or beyond the max code point 10FFFF — is
// replaced with U+FFFD (the Unicode replacement character), matching Go's
// string(rune) behavior for an out-of-range conversion.
static int goo_utf8_encode_rune(int32_t r, unsigned char buf[4]) {
    uint32_t cp = (uint32_t)r;
    if (r < 0 || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
        cp = 0xFFFD;
    }
    if (cp <= 0x7F) {
        buf[0] = (unsigned char)cp;
        return 1;
    }
    if (cp <= 0x7FF) {
        buf[0] = (unsigned char)(0xC0 | (cp >> 6));
        buf[1] = (unsigned char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF) {
        buf[0] = (unsigned char)(0xE0 | (cp >> 12));
        buf[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (unsigned char)(0x80 | (cp & 0x3F));
        return 3;
    }
    buf[0] = (unsigned char)(0xF0 | (cp >> 18));
    buf[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = (unsigned char)(0x80 | (cp & 0x3F));
    return 4;
}

// goo_string_t goo_string_from_rune(int32_t r): backs the `string(rune)` /
// `string(byte)` conversion (Go: converting any integer type to string
// yields the UTF-8 encoding of that value's Unicode code point — see
// goo_utf8_encode_rune's doc comment for the invalid-code-point rule).
// Allocates and returns by the SAME by-value {ptr,len} convention as
// goo_string_new/goo_string_new_with_length above (mirrored exactly, not
// reinvented — this 16-byte struct is the proven precedent for the C-ABI
// struct-return boundary codegen crosses for every string-producing runtime
// call, e.g. goo_int_to_string).
goo_string_t goo_string_from_rune(int32_t r) {
    unsigned char buf[4];
    int n = goo_utf8_encode_rune(r, buf);
    return goo_string_new_with_length((const char*)buf, (size_t)n);
}

// P1-1: byte-wise string value equality for `==`/`!=`. Two strings are equal
// iff they have the same length and the same bytes. A nil/empty data pointer
// is treated as the empty string, so "" == "" and nil == "" are equal.
int goo_string_eq(goo_string_t a, goo_string_t b) {
    if (a.length != b.length) return 0;
    if (a.length == 0) return 1;            // both empty
    if (!a.data || !b.data) return a.data == b.data;
    return memcmp(a.data, b.data, a.length) == 0;
}

// P1-2: lexicographic comparison. Compare the common prefix; if equal there,
// the shorter string sorts first. Returns -1 / 0 / 1.
int goo_string_cmp(goo_string_t a, goo_string_t b) {
    size_t n = a.length < b.length ? a.length : b.length;
    int c = 0;
    if (n > 0 && a.data && b.data) c = memcmp(a.data, b.data, n);
    if (c != 0) return c < 0 ? -1 : 1;
    if (a.length < b.length) return -1;
    if (a.length > b.length) return 1;
    return 0;
}

// Stdlib package backings

// A Goo string is {data, length}, and a substring shares the buffer of its
// parent, so no NUL byte follows the last byte of `s[a:b]`. Every string shim
// below takes the length with the pointer and never calls strlen, strstr or
// strchr on an argument: those read to the end of the PARENT string, and
// stop early at a NUL byte inside one (issue #529). A NULL pointer is the
// empty string, and a negative length reads as zero.
static size_t goo_bounded_len(const char* p, int64_t len) {
    if (p == NULL || len <= 0) {
        return 0U;
    }
    return (size_t)len;
}

// Byte offset of `p` from `base`, where p points into the buffer at base.
static size_t goo_offset(const char* base, const char* p) {
    const ptrdiff_t d = p - base;
    return (size_t)d;
}

static int goo_bytes_equal(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

// First occurrence of needle[0..nl) in hay[0..hl), or NULL. memchr finds each
// candidate start; the GNU memmem is not in C23.
static const char* goo_mem_find(const char* hay, size_t hl, const char* needle, size_t nl) {
    if (nl == 0U) {
        return hay;
    }
    if (nl > hl) {
        return NULL;
    }
    const size_t last = hl - nl;
    size_t i = 0U;
    while (i <= last) {
        const char* q = memchr(hay + i, (unsigned char)needle[0], (last - i) + 1U);
        if (q == NULL) {
            return NULL;
        }
        if (goo_bytes_equal(q, needle, nl) != 0) {
            return q;
        }
        i = goo_offset(hay, q) + 1U;
    }
    return NULL;
}

// Copy `len` bytes of an OS-facing name into a fresh NUL-terminated buffer
// (free it with goo_free), or return NULL when the name is NULL (a zero-value
// string, which every caller reports as EINVAL, as before issue #529), holds
// a NUL byte, or has a negative length. A C call such as open(2) or getenv(3) would read only
// up to that byte and act on a different name, where Go refuses such a name
// (open returns EINVAL). The explicit length is what makes the check
// possible, and it is also why a substring needs the copy at all.
char* goo_os_name_copy(const char* p, int64_t len) {
    if (p == NULL || len < 0) {
        return NULL;
    }
    const size_t n = goo_bounded_len(p, len);
    if (n > 0U && memchr(p, '\0', n) != NULL) {
        return NULL;
    }
    char* copy = goo_alloc(n + 1U);
    if (n > 0U) {
        memcpy(copy, p, n);
    }
    copy[n] = '\0';
    return copy;
}

int goo_strings_contains(const char* haystack, int64_t haystack_len,
                         const char* needle, int64_t needle_len) {
    const size_t nl = goo_bounded_len(needle, needle_len);
    if (nl == 0U) {
        return 1;  // Go: Contains(s, "") is true, even for an empty s
    }
    return goo_mem_find(haystack, goo_bounded_len(haystack, haystack_len), needle, nl) != NULL;
}

// Case-mapping helper shared by ToUpper/ToLower. A NULL or empty input
// yields an empty string with a real, NUL-terminated buffer rather than a
// NULL data pointer, so downstream printing never has to null-check.
static goo_string_t goo_strings_map_case(const char* s, int64_t len, int (*mapper)(int)) {
    size_t n = goo_bounded_len(s, len);
    char* out = goo_alloc(n + 1);
    for (size_t i = 0; i < n; i++) {
        out[i] = (char)mapper((unsigned char)s[i]);
    }
    out[n] = '\0';
    return (goo_string_t){out, n};
}

goo_string_t goo_strings_to_upper(const char* s, int64_t len) {
    return goo_strings_map_case(s, len, toupper);
}

goo_string_t goo_strings_to_lower(const char* s, int64_t len) {
    return goo_strings_map_case(s, len, tolower);
}

goo_string_t goo_os_getenv(const char* name, int64_t name_len) {
    // Go's Getenv contract: unset (and NULL-name) yields "". A name with a
    // NUL byte names no variable, so it yields "" too.
    char* key = goo_os_name_copy(name, name_len);
    const char* v = key ? getenv(key) : NULL;
    goo_string_t result = goo_string_new(v ? v : "");
    if (key != NULL) {
        goo_free(key);
    }
    return result;
}

// os.Args: raw argc/argv, captured once by the generated executable's
// entry point (function_codegen.c's is_entry_main prologue — the only
// caller). Deliberately independent of the `goo_runtime` struct/goo_init
// above: goo_init is declared but never called from codegen today (see
// the comment at its call site), so piggy-backing on it would leave
// os.Args silently empty until that changes.
static struct {
    int argc;
    char** argv;
} goo_os_args_raw = {0, NULL};

void goo_os_args_init(int argc, char** argv) {
    goo_os_args_raw.argc = argc;
    goo_os_args_raw.argv = argv;
}

void goo_os_args(goo_slice_t* out) {
    if (!out) return;
    // Cached on first read: argv's backing storage is stable for the
    // process lifetime (the OS/libc owns it), so the []string built from
    // it needs building only once.
    static goo_string_t* built = NULL;
    static size_t built_count = 0;
    static int built_done = 0;
    if (!built_done) {
        size_t count = goo_os_args_raw.argc > 0 ? (size_t)goo_os_args_raw.argc : 0;
        if (count > 0) {
            built = goo_alloc(sizeof(goo_string_t) * count);
            for (size_t i = 0; i < count; i++) {
                const char* a = goo_os_args_raw.argv[i];
                built[i] = goo_string_new(a ? a : "");
            }
        }
        built_count = count;
        built_done = 1;
    }
    *out = (goo_slice_t){built, built_count, built_count};
}

void goo_strings_split(goo_slice_t* out, const char* s, int64_t s_len,
                       const char* sep, int64_t sep_len_arg) {
    // MVP contract: empty/NULL sep yields the whole string as a single
    // element (Go's per-rune split for "" is future work). Result is a
    // []string: a 3-field goo_slice_t whose `data` points at a goo_string_t
    // array, with capacity == length (Split allocates exactly `count`).
    // Written through `out` (by pointer) to avoid by-value 24-byte ABI.
    if (out == NULL) {
        return;
    }
    const size_t n = goo_bounded_len(s, s_len);
    const size_t sep_len = goo_bounded_len(sep, sep_len_arg);
    if (sep_len == 0U) {
        goo_string_t* one = goo_alloc(sizeof(goo_string_t));
        one[0] = goo_string_new_with_length(s, n);
        *out = (goo_slice_t){one, 1, 1};
        return;
    }

    size_t count = 1U;
    size_t pos = 0U;
    for (;;) {
        const char* p = goo_mem_find(s + pos, n - pos, sep, sep_len);
        if (p == NULL) {
            break;
        }
        count++;
        pos = goo_offset(s, p) + sep_len;
    }

    goo_string_t* parts = goo_alloc(sizeof(goo_string_t) * count);
    size_t i = 0U;
    size_t start = 0U;
    for (;;) {
        const char* p = goo_mem_find(s + start, n - start, sep, sep_len);
        if (p == NULL) {
            break;
        }
        const size_t at = goo_offset(s, p);
        parts[i] = goo_string_new_with_length(s + start, at - start);
        i++;
        start = at + sep_len;
    }
    // The counting loop and the filling loop find the same separators, so
    // exactly one slot is left for the final part.
    GOO_ASSERT(i == (count - 1U));
    parts[i] = goo_string_new_with_length(s + start, n - start);
    *out = (goo_slice_t){parts, count, count};
}

goo_string_t goo_strings_join(const goo_slice_t* parts, const char* sep, int64_t sep_len_arg) {
    // parts is a []string (by pointer): data points at a goo_string_t array.
    if (!parts) return goo_string_new("");
    goo_string_t* elems = (goo_string_t*)parts->data;
    if (parts->length == 0 || !elems) return goo_string_new("");
    const size_t sep_len = goo_bounded_len(sep, sep_len_arg);

    size_t total = 0;
    for (size_t i = 0; i < parts->length; i++) total += elems[i].length;
    total += sep_len * (parts->length - 1);

    char* out = goo_alloc(total + 1);
    char* w = out;
    for (size_t i = 0; i < parts->length; i++) {
        memcpy(w, elems[i].data, elems[i].length);
        w += elems[i].length;
        if (sep_len && i + 1 < parts->length) {
            memcpy(w, sep, sep_len);
            w += sep_len;
        }
    }
    *w = '\0';
    return (goo_string_t){out, total};
}

goo_string_t goo_strings_trim_space(const char* s, int64_t len) {
    const size_t n_all = goo_bounded_len(s, len);
    size_t first = 0U;
    size_t last = n_all;  // one past the last byte kept
    while (first < last && isspace((unsigned char)s[first])) {
        first++;
    }
    while (last > first && isspace((unsigned char)s[last - 1U])) {
        last--;
    }
    const size_t n = last - first;
    char* out = goo_alloc(n + 1);
    if (s != NULL) {  // a NULL s is the empty string, with nothing to copy
        memcpy(out, s + first, n);
    }
    out[n] = '\0';
    return (goo_string_t){out, n};
}

double goo_math_sqrt(double x) {
    return sqrt(x);
}

double goo_math_sin(double x) {
    return sin(x);
}

double goo_math_cos(double x) {
    return cos(x);
}

double goo_math_pow(double x, double y) {
    return pow(x, y);
}

double goo_math_abs(double x) {
    return fabs(x);
}

// C's exp and log give Go's results on the edge cases too: log(0) is -Inf,
// log of a negative number is NaN, and exp overflows to +Inf and underflows
// to 0. examples/math_exp_log.goo pins each against Go's output.
double goo_math_exp(double x) {
    return exp(x);
}

double goo_math_log(double x) {
    return log(x);
}

// Map runtime: linked-list {int64_t key slot → int64_t value slot}. Linear
// scan. The key slot holds either a char* (STRING key_kind) or the key's
// raw bits (INLINE key_kind); the value slot holds an integer or any
// pointer. Codegen casts each slot per the declared map K/V types.

// Interface-typed map keys (Task 2): compare two boxed `{vtable, data}` key
// slots. Each of a/b is a pointer to one such heap-copied pair (see
// codegen_map_key_to_slot's TYPE_INTERFACE arm). Go interface equality: same
// dynamic type (vtable identity) AND equal dynamic value (dispatched through
// the vtable's slot 0 — now the per-type descriptor, whose field 0 is the
// concrete's value-equality comparator, codegen_get_or_emit_type_eq) on the
// two data words.
int goo_iface_key_eq(int64_t a, int64_t b) {
    void** ia = (void**)(intptr_t)a;  // -> { vtable, data }
    void** ib = (void**)(intptr_t)b;
    void* vta = ia[0]; void* vtb = ib[0];
    if (vta == NULL && vtb == NULL) return 1;   // both nil interfaces
    if (vta != vtb) return 0;                    // different dynamic type (or one nil)
    void* desc = ((void**)vta)[0];          // vtable slot 0 -> descriptor
    // ISO C forbids an object-pointer to function-pointer cast; POSIX requires
    // it (dlsym), so __extension__ marks this one as deliberate for -Wpedantic.
    // The descriptor slot holds the function address.
    GooKeyEqFn eq = __extension__ (GooKeyEqFn)((void**)desc)[0];  // descriptor field 0 -> eq_fn
    return eq((int64_t)(intptr_t)ia[1], (int64_t)(intptr_t)ib[1]); // compare the data words
}

// The vtable of the same dynamic type for another interface: the entry `column`
// of the row in field 3 of the type descriptor (codegen/interface_convert.c).
void* goo_iface_convert(void* vtable, int64_t column) {
    if (vtable == NULL) {
        return NULL;
    }
    void** desc = ((void**)vtable)[0];
    void** row = desc[3];
    return row[column];
}

// Format an interface value {vtable,data} as its %v string. nil vtable -> "<nil>".
// Encapsulates the null-check + descriptor hop so both fmt.Println's codegen
// site (call_codegen.c) and a later fmt.Sprintf site can share it.
goo_string_t goo_iface_format(void* vtable, void* data) {
    if (!vtable) return goo_string_new("<nil>");
    void* desc = ((void**)vtable)[0];              // vtable slot 0 -> descriptor
    typedef goo_string_t (*GooFmtFn)(void*);
    GooFmtFn fmt = __extension__ (GooFmtFn)((void**)desc)[2];  // descriptor field 2 -> fmt_fn (__extension__: see goo_iface_key_eq)
    return fmt(data);
}

// Task 4: failed type-assertion panic naming the DYNAMIC (actually held)
// type. Reads descriptor field 1 (type_name) behind the same vtable slot-0
// hop as goo_iface_key_eq/goo_iface_format above; a NULL vtable (nil
// interface) renders as "<nil>". Builds the message at RUNTIME because the
// dynamic type is only known then — the static source/target names are
// still baked in by codegen as C-string globals, matching Go's own
// "interface conversion: X is Y, not Z" wording.
void goo_panic_iface_conversion(const char* iface_name, void* vtable,
                                 const char* target_name) {
    const char* dynamic = "<nil>";
    if (vtable) {
        void* desc = ((void**)vtable)[0];       // vtable slot 0 -> descriptor
        dynamic = ((const char**)desc)[1];      // descriptor field 1 -> type_name
    }
    char buf[320];
    snprintf(buf, sizeof(buf), "interface conversion: %s is %s, not %s",
             iface_name ? iface_name : "interface", dynamic,
             target_name ? target_name : "?");
    goo_panic(buf);
}

// Interface-target RTTI, Task 1: failed `x.(I)` where I is an INTERFACE —
// see the doc comment on the declaration (runtime.h) for why this is a
// distinct format from goo_panic_iface_conversion above rather than a second
// call to it (that fixed "X is Y, not Z" format has no way to render Go's
// "is not" phrasing).
void goo_panic_iface_notimpl(void* vtable, const char* target_name) {
    const char* dynamic = "<nil>";
    if (vtable) {
        void* desc = ((void**)vtable)[0];       // vtable slot 0 -> descriptor
        dynamic = ((const char**)desc)[1];      // descriptor field 1 -> type_name
    }
    char buf[320];
    snprintf(buf, sizeof(buf), "interface conversion: %s is not %s",
             dynamic, target_name ? target_name : "?");
    goo_panic(buf);
}

// make([]T, len, cap) range-check failures; codegen branches here (see
// call_codegen.c). Go's makeslice wording.
void goo_panic_makeslice_len(void) {
    goo_panic("makeslice: len out of range");
}

void goo_panic_makeslice_cap(void) {
    goo_panic("makeslice: cap out of range");
}

// Compare two int64 key slots per the map's key_kind. STRING: the slots hold
// GooStrKey*, compared by length and then bytes -- never strcmp, which stops
// at the first NUL and so merged "x\0y" with "x\0z", and which read past a
// substring's end into the rest of its parent. INLINE: the slots hold the
// key's bits -- direct ==. STRUCT: dispatch to the map's per-map comparator.
// IFACE: dispatch to the map's per-map comparator (goo_iface_key_eq, set at
// map-creation time).
static int goo_strkey_eq(const GooStrKey* a, const GooStrKey* b) {
    if (a == b) { return 1; }
    if (!a || !b) { return 0; }
    if (a->len != b->len) { return 0; }
    // memcmp with a NULL pointer is undefined even for n == 0, and an empty
    // string's data pointer is NULL (goo_string_new_with_length).
    if (a->len == 0) { return 1; }
    return memcmp((const unsigned char*)a->ptr, (const unsigned char*)b->ptr, (size_t)a->len) == 0;
}

// Heap copy of a string key: header and bytes in ONE allocation, so releasing
// the key is one goo_release. The bytes are copied because the caller's string
// may be a substring of a larger buffer, or may die before the map does (a
// goroutine's temporary), and a bare pointer would then dangle or alias.
// A trailing NUL is kept so the bytes stay usable as a C string.
static GooStrKey* goo_strkey_copy(const GooStrKey* k) {
    size_t len = (k && k->len > 0) ? (size_t)k->len : 0U;
    // len is at most INT64_MAX, so the sum cannot wrap. The check on the sum
    // itself states that for the analysers, which otherwise reach goo_alloc's
    // size 0 path and its one-byte sentinel.
    size_t size = sizeof(*k) + len + 1U;   // sizeof does not evaluate k
    if (size <= sizeof(*k)) {
        goo_panic("map key too large");
    }
    GooStrKey* copy = goo_alloc(size);
    char* bytes = (char*)(copy + 1);
    for (size_t i = 0; i < len; i++) {
        bytes[i] = k->ptr[i];
    }
    bytes[len] = '\0';
    copy->ptr = (len > 0U) ? bytes : NULL;
    copy->len = (int64_t)len;
    return copy;
}

static int goo_map_key_eq(const GooMapSV* m, int64_t a, int64_t b) {
    if (m->key_kind == GOO_MAPKEY_STRING) {
        return goo_strkey_eq((const GooStrKey*)(intptr_t)a,
                             (const GooStrKey*)(intptr_t)b);
    }
    if (m->key_kind == GOO_MAPKEY_STRUCT) {
        // Struct keys are stored as pointers to heap copies; a synthesized
        // per-field comparator does value-equality. NULL key_eq should never
        // happen for a STRUCT map (codegen always supplies it) -- fall back to
        // pointer identity defensively.
        return m->key_eq ? m->key_eq(a, b) : (a == b);
    }
    if (m->key_kind == GOO_MAPKEY_IFACE) {
        return m->key_eq ? m->key_eq(a, b) : (a == b);
    }
    return a == b;
}

typedef struct GooMapEntrySV {
    int64_t key;
    int64_t value;
    struct GooMapEntrySV* next;
    struct GooMapEntrySV* prev;
    // The next entry of the same bucket (goo_map_index_add).
    struct GooMapEntrySV* chain;
    uint32_t hash;
    // Does THIS entry own its key storage? Per-entry, not per-map, and that is
    // the whole reason key ownership works at all: one map can be written from
    // several sites, and only some of them hand over a fresh temporary. The
    // daemon's `counts` is exactly that shape -- `counts[f]` passes a local
    // (borrowed) while `counts[strings.ToUpper(f)]` passes a fresh allocation
    // (owned). A per-MAP flag would have to refuse the whole map, and would
    // reclaim nothing there.
    //
    // For a STRING map the flag is always 1: the entry holds its own GooStrKey
    // copy (goo_strkey_copy), whichever setter made it. For a STRUCT map it is
    // set ONLY by goo_map_set_sv_owning, and goo_map_set_sv leaves it 0.
    bool owns_key;
    // Deleted while a range loop held a cursor into the list. The entry stays
    // linked so the cursor never dangles; lookup and the iterator skip it, and
    // goo_map_iter_end_sv frees it when the last iterator ends.
    bool dead;
} GooMapEntrySV;

// Release an entry's key IF the entry owns it. Central, because three call
// sites need it and a fourth copy of "should I free this key" is how the two
// drift defects in the escape passes started.
//
// Guarded on the key KIND as well as the flag, and that is deliberate
// belt-and-braces. An INLINE key slot holds the key's BITS, not a pointer, so
// releasing one would hand an integer to free(). Codegen already refuses to
// emit the owning setter for a non-pointer key, and this is the second layer.
static void goo_map_entry_release_key(const GooMapSV* m, GooMapEntrySV* e) {
    if (!e || !e->owns_key) return;
    if (m->key_kind != GOO_MAPKEY_STRING && m->key_kind != GOO_MAPKEY_STRUCT) return;
    // goo_release is a no-op on NULL, on a headerless pointer, and on an
    // IMMORTAL one, so a string literal that reached here frees nothing.
    goo_release((void*)(intptr_t)e->key);
    e->owns_key = false;
}

// ---------------------------------------------------------------------------
// The index of a map.
//
// THE LIST IS THE MAP. It holds each entry, it fixes the iteration order (newest
// first), and so a replay of a program reads nothing else. The index only finds
// an entry in less work than a walk of the list: a table of buckets, each the
// head of a chain through GooMapEntrySV.chain. It can be dropped at any time and
// built again from the list, and no result of a program changes.
//
// The hash has no random seed. A program that gets hostile keys can thus have
// long chains, which cost what the list alone costs.
// ---------------------------------------------------------------------------

// A list of this many entries or fewer has no index. The walk is short, and a
// small map then needs no second block of memory. The dead entries count too: a
// range loop that deletes and inserts keeps them in the list until it ends.
#define GOO_MAP_INDEX_MIN 8

// An odd constant with an even mix of bits (2^64 divided by the golden ratio).
#define GOO_HASH_FACTOR 0x9E3779B97F4A7C15ULL

uint64_t goo_hash_word(uint64_t h, uint64_t word) {
    h = (h ^ word) * GOO_HASH_FACTOR;
    // The product mixes upwards only, and a bucket number takes the low bits.
    return h ^ (h >> 32U);
}

// `count` bytes (8 or fewer) as one word. Shifts and not memcpy, so a hash is the
// same on each byte order. The compiler makes one load of it when `count` is 8.
static inline uint64_t goo_hash_load(const char* bytes, int64_t count) {
    uint64_t word = 0;
    for (int64_t i = 0; i < count; i++) {
        word |= (uint64_t)(unsigned char)bytes[i] << ((uint64_t)i * 8U);
    }
    return word;
}

uint64_t goo_hash_bytes(uint64_t h, const char* bytes, int64_t len) {
    // The length goes in first: the last word of "a" and of "a\0" is the same.
    h = goo_hash_word(h, (uint64_t)len);
    int64_t i = 0;
    for (; (len - i) >= 8; i += 8) { h = goo_hash_word(h, goo_hash_load(bytes + i, 8)); }
    return (i < len) ? goo_hash_word(h, goo_hash_load(bytes + i, len - i)) : h;
}

// Keys that are equal (goo_map_key_eq) have equal hashes. A kind that has no hash
// function gives 0 for each key, and goo_map_has_hash keeps its map on the list.
static uint32_t goo_map_hash(const GooMapSV* m, int64_t k) {
    uint64_t h = 0;
    if (m->key_kind == GOO_MAPKEY_INLINE) {
        h = goo_hash_word(GOO_HASH_SEED, (uint64_t)k);
    } else if (m->key_kind == GOO_MAPKEY_STRING) {
        const GooStrKey* s = (const GooStrKey*)(intptr_t)k;
        h = (s != NULL) ? goo_hash_bytes(GOO_HASH_SEED, s->ptr, s->len) : 0U;
    } else {
        h = (m->key_hash != NULL) ? m->key_hash(k) : 0U;
    }
    return (uint32_t)h;
}

static bool goo_map_has_hash(const GooMapSV* m) {
    return (m->key_kind == GOO_MAPKEY_INLINE) || (m->key_kind == GOO_MAPKEY_STRING) ||
           (m->key_hash != NULL);
}

// The live entry of the key `k` with the hash `h`, or NULL. It writes nothing:
// goroutines can read one map at the same time.
static GooMapEntrySV* goo_map_find(const GooMapSV* m, int64_t k, uint32_t h) {
    if (m->buckets != NULL) {
        GooMapEntrySV* e = m->buckets[h & m->bucket_mask];
        while ((e != NULL) && ((e->hash != h) || !goo_map_key_eq(m, e->key, k))) { e = e->chain; }
        return e;
    }
    GooMapEntrySV* e = m->head;
    // A dead entry is a deleted key: re-inserting it makes a NEW entry.
    while ((e != NULL) && (e->dead || (e->hash != h) || !goo_map_key_eq(m, e->key, k))) { e = e->next; }
    return e;
}

static void goo_map_index_add(GooMapSV* m, GooMapEntrySV* e) {
    GooMapEntrySV** bucket = &m->buckets[e->hash & m->bucket_mask];
    e->chain = *bucket;
    *bucket = e;
}

static void goo_map_index_remove(const GooMapSV* m, const GooMapEntrySV* e) {
    if (m->buckets == NULL) { return; }
    GooMapEntrySV** at = &m->buckets[e->hash & m->bucket_mask];
    while (*at != e) {
        GOO_ASSERT(*at != NULL);   // each live entry is in the index
        at = &(*at)->chain;
    }
    *at = e->chain;
}

static void goo_map_index_drop(GooMapSV* m) {
    goo_free(m->buckets);
    m->buckets = NULL;
    m->bucket_mask = 0;
}

// Make the index from the list, with two buckets or more for each entry.
static void goo_map_index_build(GooMapSV* m) {
    size_t buckets = (size_t)GOO_MAP_INDEX_MIN * 4U;
    while (buckets < (size_t)m->count * 2U) { buckets *= 2U; }
    goo_map_index_drop(m);
    m->buckets = goo_alloc(buckets * sizeof(*m->buckets));
    for (size_t i = 0; i < buckets; i++) { m->buckets[i] = NULL; }
    m->bucket_mask = (uint32_t)(buckets - 1U);
    for (GooMapEntrySV* e = m->head; e != NULL; e = e->next) {
        if (!e->dead) { goo_map_index_add(m, e); }
    }
}

// Does the map need an index, or a larger one?
static bool goo_map_needs_index(const GooMapSV* m) {
    if (m->buckets != NULL) { return m->count > (int64_t)m->bucket_mask; }
    return goo_map_has_hash(m) && ((m->count + m->dead_count) > GOO_MAP_INDEX_MIN);
}

// A new entry at the head of the list. The caller found no entry for the key.
static void goo_map_insert(GooMapSV* m, int64_t k, uint32_t h, int64_t v, bool owns_key) {
    GooMapEntrySV* e = goo_alloc(sizeof(*e));
    e->key = k;
    e->value = v;
    e->next = m->head;
    e->prev = NULL;
    e->chain = NULL;
    e->hash = h;
    e->owns_key = owns_key;
    e->dead = false;
    // The index first: the list then holds the entry when this function ends.
    if (m->buckets != NULL) { goo_map_index_add(m, e); }
    if (e->next != NULL) { e->next->prev = e; }
    m->head = e;
    m->count++;
    if (goo_map_needs_index(m)) { goo_map_index_build(m); }
    // A lookup now finds the entry. Only a key with a NaN in it is not equal to
    // itself, and no lookup finds that one. A map with no hash has no index to
    // check, and the comparison of two interface keys can panic.
    GOO_ASSERT(!goo_map_has_hash(m) || (goo_map_find(m, k, h) == e) || !goo_map_key_eq(m, k, k));
}

// Take an entry out of the list, and free it with the key that it owns.
static void goo_map_free_entry(GooMapSV* m, GooMapEntrySV* e) {
    if (e->prev != NULL) { e->prev->next = e->next; } else { m->head = e->next; }
    if (e->next != NULL) { e->next->prev = e->prev; }
    goo_map_entry_release_key(m, e);
    goo_free(e);
}

GooMapSV* goo_map_new_sv(int32_t key_kind, GooKeyEqFn key_eq, GooKeyHashFn key_hash) {
    GooMapSV* m = goo_alloc(sizeof(GooMapSV));
    *m = (GooMapSV){ .key_kind = key_kind, .key_eq = key_eq, .key_hash = key_hash };
    return m;
}

void goo_map_set_sv(GooMapSV* m, int64_t k, int64_t v) {
    // Go parity (P3.9, user-decided): writing to a nil map panics — unlike
    // every read-shaped op below (get/get_ok/len/delete/iter), which stay
    // NULL-tolerant and zero-value/no-op on purpose. Compound assign
    // (m[k]+=1) routes get-then-set, so this single guard covers both direct
    // and compound writes without touching codegen. Message is Go's exact
    // wording (see nil_map_write_abort_probe).
    if (!m) goo_panic("assignment to entry in nil map");
    const uint32_t h = goo_map_hash(m, k);
    GooMapEntrySV* e = goo_map_find(m, k, h);
    if (e != NULL) {
        e->value = v;
        return;
    }
    if (m->key_kind == GOO_MAPKEY_STRING) {
        // The caller keeps its own key; the entry owns a copy.
        const GooStrKey* copy = goo_strkey_copy((const GooStrKey*)(intptr_t)k);
        goo_map_insert(m, (int64_t)(intptr_t)copy, h, v, true);
    } else {
        goo_map_insert(m, k, h, v, false);
    }
}

// goo_map_set_sv, and the map TAKES the key.
//
// Codegen emits this instead of goo_map_set_sv in two cases: the key is a box
// that codegen made for this store (a struct key), or the key expression is a
// fresh temporary string with no name (release_plan_key_is_owned). Nothing else
// may free the key after that.
//
// A STRING KEY DIES HERE, and not with the map. The entry copies the bytes, so
// the caller's buffer has no reader left. A buffer that the program can still
// name must therefore NEVER come to this function: `m[k] = 1; use(k)` read
// freed memory while it did (issue #602).
//
// For the other kinds the entry keeps the pointer. On a duplicate, goo_map_set_sv
// keeps the key of the entry and drops the caller's `k`, which is a LEAK once the
// caller has handed it over. So this function releases the incoming key and keeps
// the one in the entry, which is equal by goo_map_key_eq.
void goo_map_set_sv_owning(GooMapSV* m, int64_t k, int64_t v) {
    if (!m) goo_panic("assignment to entry in nil map");
    if (m->key_kind == GOO_MAPKEY_STRING) {
        // A string key slot is a GooStrKey* to the CALLER's stack header, and
        // the thing handed over is the string DATA it points at. The entry
        // copies the bytes (goo_map_set_sv), so on a duplicate and on a new
        // entry alike the caller's data is now unreferenced and ours to free.
        const GooStrKey* caller = (const GooStrKey*)(intptr_t)k;
        void* data = caller->ptr;
        goo_map_set_sv(m, k, v);
        goo_release(data);
        return;
    }
    const uint32_t h = goo_map_hash(m, k);
    GooMapEntrySV* e = goo_map_find(m, k, h);
    if (e == NULL) {
        goo_map_insert(m, k, h, v, true);
        return;
    }
    e->value = v;
    // The map already holds an equal key. We were handed ownership of this one,
    // so it is ours to free and nobody else will.
    if ((m->key_kind == GOO_MAPKEY_STRUCT) && (k != e->key)) {
        goo_release((void*)(intptr_t)k);
    }
}

int64_t goo_map_get_sv(const GooMapSV* m, int64_t k) {
    if (!m) return 0;
    const GooMapEntrySV* e = goo_map_find(m, k, goo_map_hash(m, k));
    return (e != NULL) ? e->value : 0;  // zero-value default (goo_map_get_sv_ok tells the two apart)
}

void goo_map_get_sv_ok(const GooMapSV* m, int64_t k, int64_t* out, int* found) {
    *out = 0;
    *found = 0;
    if (!m) { return; }
    const GooMapEntrySV* e = goo_map_find(m, k, goo_map_hash(m, k));
    if (e != NULL) {
        *out = e->value;
        *found = 1;
    }
}

// Entry count: backs len(m).
int64_t goo_map_len_sv(const GooMapSV* m) {
    return m ? m->count : 0;
}

// Map iteration cursor advance. See include/runtime.h for the full contract
// (deterministic reverse-insertion order, mid-iteration delete caveat). On
// entry *cursor is either NULL (end) or a live GooMapEntrySV*; a NULL-map
// caller passes an already-NULL cursor (never dereferences GooMapSV here).
// Returns 1 with *key_out/*val_out filled and *cursor advanced to the next
// entry; returns 0 (outs untouched) once the list is exhausted.
int goo_map_iter_next_sv(GooMapEntrySV** cursor, int64_t* key_out, int64_t* val_out) {
    if (!cursor) { return 0; }
    // Skip entries deleted while an iterator was live (see GooMapEntrySV.dead).
    while (*cursor && (*cursor)->dead) { *cursor = (*cursor)->next; }
    if (!*cursor) { return 0; }
    if (key_out) *key_out = (*cursor)->key;
    if (val_out) *val_out = (*cursor)->value;
    *cursor = (*cursor)->next;
    return 1;
}

// Cursor init: NULL-safe head read. See include/runtime.h — a nil map
// (Go zero value, never made) must range as zero iterations, so the NULL
// check lives here rather than in every generated range loop.
//
// Also registers the iterator: while active_iters > 0, delete and clear mark
// entries dead instead of freeing them, so the cursor never points at freed
// memory. Every iter_init must be paired with one goo_map_iter_end_sv.
//
// active_iters is a plain field. A range in one goroutine racing a write from
// another is already a Go data race, and no lock guards the map, so an atomic
// here would not make that program correct.
GooMapEntrySV* goo_map_iter_init_sv(GooMapSV* m) {
    if (!m) { return NULL; }
    m->active_iters++;
    return (GooMapEntrySV*)m->head;
}

// Ends one iterator. The last one to end unlinks and frees every dead entry,
// releasing its key through goo_map_entry_release_key exactly once.
//
// Codegen emits this at normal loop end and at break, labelled break/continue
// out of the loop, goto and return. A PANIC out of the loop skips it, so the
// dead entries (and the raised count) leak for that map. That is accepted:
// the leak is bounded by what the loop deleted, and it is never a use-after-free.
// NULL map (a nil-map range) is a no-op, matching goo_map_iter_init_sv.
void goo_map_iter_end_sv(GooMapSV* m) {
    if (!m || m->active_iters <= 0) { return; }
    if (--m->active_iters > 0) { return; }
    // The count stops the walk at the last dead entry. A loop that takes one
    // entry and breaks deletes at the head, so it does not walk the list.
    GooMapEntrySV* e = m->head;
    while (m->dead_count > 0) {
        GOO_ASSERT(e != NULL);
        GooMapEntrySV* next = e->next;
        if (e->dead) {
            goo_map_free_entry(m, e);
            m->dead_count--;
        }
        e = next;
    }
}

// Unlinks and frees the entry for key k, if present (no-op if absent or m
// is NULL). Backs delete(m, k).
//
// Key ownership: a STRING entry owns its GooStrKey copy and releases it here
// (goo_map_entry_release_key). Other kinds store the caller's slot verbatim and
// release it only if goo_map_set_sv_owning made the entry.
void goo_map_delete_sv(GooMapSV* m, int64_t k) {
    if (!m) { return; }
    GooMapEntrySV* e = goo_map_find(m, k, goo_map_hash(m, k));
    if (e == NULL) { return; }
    goo_map_index_remove(m, e);
    m->count--;
    if (m->active_iters > 0) {
        // A range loop may hold a cursor on this entry. Free it at
        // goo_map_iter_end_sv instead.
        e->dead = true;
        m->dead_count++;
        return;
    }
    // An owned key dies with its entry. Without this, delete(m, k) on an owning
    // map leaks the key -- a lost reclamation, never an unsafe free, but there is
    // no reason to accept it.
    goo_map_free_entry(m, e);
}

// Unlinks and frees every entry (no-op if m is NULL or already empty).
// Backs clear(m) (Go 1.21) — one linear pass instead of clear's naive "delete
// every key" O(n^2) equivalent.
//
// KEY OWNERSHIP IS PER ENTRY (GooMapEntrySV.owns_key). A string entry owns its
// copy, and an entry of goo_map_set_sv_owning owns the key that it took. Those
// keys die with the entry. A borrowed key stays, because someone else holds it.
// Go's clear drops every entry in the same way.
// GooObjDtor adapter: see include/runtime.h.
static void goo_map_free_entries(GooMapSV* m);
void goo_map_dtor(void* obj) {
    goo_map_free_entries((GooMapSV*)obj);
}

static void goo_map_free_entries(GooMapSV* m) {
    if (!m) { return; }
    goo_map_index_drop(m);
    GooMapEntrySV* e = m->head;
    while (e) {
        GooMapEntrySV* next = e->next;
        goo_map_entry_release_key(m, e);
        goo_free(e);
        e = next;
    }
    m->head = NULL;
    m->count = 0;
    m->dead_count = 0;
}

void goo_map_clear_sv(GooMapSV* m) {
    if (!m) { return; }
    if (m->active_iters > 0) {
        // Same deferral as goo_map_delete_sv: a cursor may point anywhere.
        for (GooMapEntrySV* e = m->head; e; e = e->next) { e->dead = true; }
        m->dead_count += m->count;
        m->count = 0;
        if (m->buckets != NULL) { goo_map_index_build(m); }
        return;
    }
    goo_map_free_entries(m);
}

// Slice operations

// Zero-initialized backing store for make([]T, n[, cap]).
//
// Goes through goo_alloc, NOT a raw calloc. It used to call calloc directly,
// while goo_slice_append grew the SAME buffer with goo_realloc. That is fine
// only while both are bare libc calls. The moment anything puts a header in
// front of the payload — a refcount for ARC, or a region tag — goo_realloc
// would offset a pointer that never had a header and corrupt the heap. One
// door in, one door out. Asserted by scripts/alloc_doors_probe.sh.
//
// Three properties the previous calloc gave, all preserved deliberately:
//   1. Zeroed memory, because Go guarantees zero values for made elements.
//      memset does that now.
//   2. Never NULL, and never the goo_zerobase sentinel. `bytes` is at least 1,
//      so goo_alloc always returns real, uniquely-owned, writable memory. A
//      zero-length slice therefore keeps a non-NULL data pointer, which is
//      what goo_slice_get's null-slice panic convention relies on.
//   3. OOM panics rather than handing codegen a NULL — goo_alloc already does.
//
// The overflow check is the one thing calloc did for free and a plain multiply
// does not: calloc detects count * elem_size overflowing and fails, where a
// wrapped multiply would under-allocate and hand back a buffer the caller then
// writes past.
void* goo_slice_alloc(int64_t count, int64_t elem_size) {
    // Defence in depth for callers that bypass codegen's make() checks: a
    // negative count would otherwise skip the multiply and return a 1-byte
    // block that the caller treats as count elements.
    if (count < 0) {
        goo_panic_makeslice_len();
    }
    size_t bytes = 1;
    if (count > 0 && elem_size > 0) {
        if ((uint64_t)count > (uint64_t)SIZE_MAX / (uint64_t)elem_size) {
            goo_panic("Out of memory");
        }
        bytes = (size_t)count * (size_t)elem_size;
    }
    void* data = goo_alloc(bytes);
    memset(data, 0, bytes);
    return data;
}

// []byte(s) / string(b) conversion cores (Task 2, stdlib unblocker). Go
// copies on both conversions — codegen builds the destination header
// ({ptr,len,cap} slice or {ptr,len} string) around whatever buffer these
// return, so the result never aliases the source's backing store.
void* goo_bytes_from_string(const char* p, int64_t len) {
    if (len < 0) len = 0;
    void* data = goo_alloc(len > 0 ? (size_t)len : 1);
    if (len > 0) memcpy(data, p, (size_t)len);
    return data;
}

char* goo_cstr_from_bytes(void* data, int64_t len) {
    if (len < 0) len = 0;
    char* s = (char*)goo_alloc((size_t)len + 1);
    if (len > 0) memcpy(s, data, (size_t)len);
    s[len] = '\0';   // known rep limitation: embedded NULs truncate downstream C-string ops
    return s;
}

goo_slice_t goo_slice_new(size_t element_size, size_t capacity) {
    if (capacity == 0 || element_size == 0) {
        return (goo_slice_t){NULL, 0, 0};
    }
    
    void* data = goo_alloc(element_size * capacity);
    return (goo_slice_t){data, 0, capacity};
}

void goo_slice_free(goo_slice_t slice) {
    if (slice.data) {
        goo_free(slice.data);
    }
}

void* goo_slice_get(goo_slice_t slice, size_t index, size_t element_size) {
    if (!slice.data) {
        goo_panic("slice access on null slice");
    }
    
    if (index >= slice.length) {
        goo_panic("slice index out of bounds");
    }
    
    return (char*)slice.data + (index * element_size);
}

// Capacity-doubling policy shared by goo_slice_append and
// goo_slice_append_bulk: double from `capacity` (or start at 1 if empty),
// looping until it covers `need`. A single-element append only ever needs
// one doubling step, but a bulk append's src_len can outgrow that in one
// call, hence the loop (a no-op when one step already covers `need`).
static size_t goo_slice_grow_capacity(size_t capacity, size_t need) {
    size_t new_capacity = capacity * 2;
    if (new_capacity == 0) {
        new_capacity = 1;
    }
    while (new_capacity < need) {
        new_capacity *= 2;
    }
    return new_capacity;
}

// Move `slice` onto a NEW backing array of at least `need` elements.
//
// NEVER goo_realloc, and NEVER a free of the old array. In Go several slices
// share one backing array -- `u := s` copies the header, and `t := s[1:]` keeps
// a data pointer into the MIDDLE of the block. append that outgrows the
// capacity gives only the RESULT a new array; every other slice keeps the old
// one. realloc broke all three shapes, measured on main before this change:
//   - `t := s[1:]; t = append(t, 5)` handed an interior pointer to realloc,
//     and glibc aborted with `realloc(): invalid pointer` (exit 134).
//   - `u := s; s = append(s, 1); s[0] = 8` grew in place, so u saw the write
//     (Goo printed `8 8`, Go prints `7 8`).
//   - the same with 600 appends moved the block, and u read freed memory
//     (valgrind: invalid read through u).
// tests/arc_uaf/append_alias_move.goo and examples/append_shared_*.goo pin them.
//
// WHO FREES THE OLD ARRAY. Not this function: it cannot see who else holds the
// array, and no slice copy retains (a count of 1 says nothing about aliases).
// The caller can. For `L = append(L, ...)` on a local the release plan approved
// -- non-escaping, owned, and with no other local and no range loop holding
// its value (condition 7, which now runs for a self-appended local too) --
// codegen releases the replaced array after the call
// (codegen_arc_release_replaced_buffer). Every other array stays live, which
// leaks when nothing else frees it, and never frees memory a slice still
// reads. The first version trusted condition 7 before it ran for a
// self-append and freed live arrays (PR #376 review,
// tests/arc_uaf/append_alias_*.goo).
//
// Also headerless memory (goo_zerobase, an arena block) is only READ here now,
// never handed to the allocator, which closes trusted-stdlib case C7.
static void goo_slice_grow_to(goo_slice_t* slice, size_t need, size_t element_size) {
    // Both callers grow only a FULL slice. A call with room left would copy the
    // array for nothing and give the caller a second owner to account for.
    GOO_ASSERT(need > slice->capacity);
    GOO_ASSERT(slice->length <= slice->capacity);
    size_t new_capacity = goo_slice_grow_capacity(slice->capacity, need);
    GOO_ASSERT(new_capacity >= need);
    if (element_size > 0U && new_capacity > SIZE_MAX / element_size) {
        goo_panic("Out of memory");
    }
    size_t new_bytes = new_capacity * element_size;
    size_t used = slice->length * element_size;

    unsigned char* new_data = goo_alloc(new_bytes);
    if (used > 0U) {
        memcpy(new_data, slice->data, used);
    }
    // Go zeroes the whole new array: `s[:cap(s)]` reads zero values past len.
    if (new_bytes > used) {
        memset(new_data + used, 0, new_bytes - used);
    }

    slice->data = new_data;
    slice->capacity = new_capacity;
}

int goo_slice_append(goo_slice_t* slice, void* element, size_t element_size) {
    if (!slice || !element) {
        return 0;
    }

    if (slice->length >= slice->capacity) {
        goo_slice_grow_to(slice, slice->length + 1U, element_size);
    }

    void* dest = (char*)slice->data + (slice->length * element_size);
    memcpy(dest, element, element_size);
    slice->length++;

    return 1;
}

int64_t goo_slice_copy_raw(void* dst, int64_t dst_len,
                           const void* src, int64_t src_len, int64_t elem_size) {
    int64_t n = dst_len < src_len ? dst_len : src_len;
    if (n <= 0 || elem_size <= 0) {
        return 0;
    }
    memmove(dst, src, (size_t)(n * elem_size));
    return n;
}

void goo_slice_append_bulk(goo_slice_t* dst, const void* src,
                           int64_t src_len, int64_t elem_size) {
    if (!dst || src_len <= 0 || elem_size < 0) {
        return;
    }
    // A ZERO-SIZE element (struct{}) has no bytes to copy, but the length still
    // grows, as Go's does. Returning here before the length moved left
    // append(fs, more...) at len 0 (examples/append_zero_size_bulk.goo).
    if (elem_size == 0) {
        size_t zneed = dst->length + (size_t)src_len;
        if (zneed > dst->capacity) {
            goo_slice_grow_to(dst, zneed, 0U);
        }
        dst->length = zneed;
        GOO_ASSERT(dst->length <= dst->capacity);
        return;
    }
    if (!src) {
        return;
    }

    size_t bytes = (size_t)src_len * (size_t)elem_size;
    // Snapshot BEFORE growing dst. Growing no longer frees or moves the old
    // array, but when dst has room the copy lands in dst's CURRENT array, and
    // src may overlap the destination range: `append(b[:1], b...)`.
    void* snap = goo_alloc(bytes);
    memcpy(snap, src, bytes);

    size_t need = dst->length + (size_t)src_len;
    if (need > dst->capacity) {
        // Same capacity-doubling policy and the same no-realloc rule as
        // goo_slice_append, via the shared helper.
        goo_slice_grow_to(dst, need, (size_t)elem_size);
    }

    memcpy((char*)dst->data + dst->length * (size_t)elem_size, snap, bytes);
    dst->length += (size_t)src_len;
    goo_free(snap);
}

// Bounds and null checking
//
// arc-17: the unconditional-fail bodies below are what USED TO be inline in
// goo_bounds_check/goo_slice_bounds_check's `if` blocks. Codegen now emits
// the `index >= length` (resp. the three slice-bound comparisons) as an
// inline icmp + cond-br directly in the caller's IR and only calls into the
// runtime on the (cold, noreturn) failure edge — see
// codegen_emit_bounds_check in src/codegen/element_access.c for why: the
// runtime is a prebuilt archive (no LTO), so no attribute set on a
// conditionally-invoked opaque call can let LLVM treat the common case as
// branch-free or hoist/eliminate provably-safe checks. Message formats are
// BYTE-IDENTICAL to the pre-arc-17 text (golden probes pin them).
void goo_bounds_fail(size_t index, size_t length, const char* file, int line) {
    fprintf(stderr, "bounds check failed at %s:%d: index %zu >= length %zu\n",
            file, line, index, length);
    goo_panic("bounds check failed");
}

// ADR 0001: cold noreturn target of the inline nil checks
// (codegen_emit_nil_check) at pointer-deref/field/interface-dispatch
// sites — same shape as goo_bounds_fail above. The message text is Go's
// canonical nil-panic wording and is pinned by scripts/nil_deref_probe.sh;
// changing it is a contract change, not a wording tweak.
void goo_nil_deref_fail(const char* file, int line) {
    fprintf(stderr, "nil dereference at %s:%d\n", file, line);
    goo_panic("runtime error: invalid memory address or nil pointer dereference");
}

// F5 follow-up: bounds check for slice/substring EXPRESSIONS `base[low:high]`,
// the sibling of goo_bounds_fail (which guards single-element index reads/
// writes). Go's rule: 0 <= low <= high <= max, where max is cap(base) for a
// slice and len(base) for a string (strings have no cap). Signed int64_t
// params (not size_t) because a negative low must compare as negative, not
// wrap to a huge unsigned value — the caller widens each bound by its own
// signedness, so a literal -1 arrives here as -1, and low < 0 catches it.
void goo_slice_bounds_fail(int64_t low, int64_t high, int64_t max, const char* file, int line) {
    fprintf(stderr,
            "slice bounds out of range at %s:%d: [%lld:%lld] with max %lld\n",
            file, line, (long long)low, (long long)high, (long long)max);
    goo_panic("slice bounds out of range");
}

// Thin conditional wrappers kept for ABI/source compatibility (any
// pre-arc-17-compiled object, or a caller outside codegen's own emitter,
// still links and behaves identically) — codegen itself no longer emits
// calls to these; see goo_bounds_fail/goo_slice_bounds_fail above.
void goo_bounds_check(size_t index, size_t length, const char* file, int line) {
    if (index >= length) {
        goo_bounds_fail(index, length, file, line);
    }
}

void goo_slice_bounds_check(int64_t low, int64_t high, int64_t max, const char* file, int line) {
    if (low < 0 || high < low || high > max) {
        goo_slice_bounds_fail(low, high, max, file, line);
    }
}
