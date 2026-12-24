// The POSIX/Windows seam implementation (deterministic-simulation task 1).
//
// Everything below moved here verbatim from sync.c (the five mutex
// functions) and platform.c (struct goo_thread, thread_wrapper, the three
// thread functions, and the three clock/sleep functions). The condvar
// functions and goo_os_tls() are new: they replace every direct
// pthread_cond_* call in channels.c and sync.c. See include/goo_os.h for
// the seam this file implements, and src/runtime/sim/sim_os.c for the simulator's
// implementation of the same header.
// clock_gettime and nanosleep need POSIX visibility. No explicit
// _POSIX_C_SOURCE define here: the Makefile's global -D_GNU_SOURCE already
// implies it, and runtime.h (included first) defines _XOPEN_SOURCE 700
// under a guard for a build without it. platform.c keeps its own guarded
// _POSIX_C_SOURCE define, which no longer warns.
#include "runtime.h"
#include "goo_os.h"
#include "platform.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifdef GOO_PLATFORM_UNIX
    #include <pthread.h>
#endif

// ---------------------------------------------------------------------------
// Mutex implementation (moved verbatim from sync.c:14-70)
// ---------------------------------------------------------------------------
goo_mutex_t* goo_mutex_new(void) {
    goo_mutex_t* mutex = goo_alloc(sizeof(goo_mutex_t));
    mutex->locked = 0;

#ifdef GOO_PLATFORM_UNIX
    if (pthread_mutex_init(&mutex->mutex, NULL) != 0) {
        goo_free(mutex);
        return NULL;
    }
#endif

    return mutex;
}

void goo_mutex_free(goo_mutex_t* mutex) {
    if (!mutex) return;

#ifdef GOO_PLATFORM_UNIX
    pthread_mutex_destroy(&mutex->mutex);
#endif

    goo_free(mutex);
}

void goo_mutex_lock(goo_mutex_t* mutex) {
    if (!mutex) return;

#ifdef GOO_PLATFORM_UNIX
    pthread_mutex_lock(&mutex->mutex);
#endif

    mutex->locked = 1;
}

void goo_mutex_unlock(goo_mutex_t* mutex) {
    if (!mutex) return;

    mutex->locked = 0;

#ifdef GOO_PLATFORM_UNIX
    pthread_mutex_unlock(&mutex->mutex);
#endif
}

int goo_mutex_try_lock(goo_mutex_t* mutex) {
    if (!mutex) return 0;

#ifdef GOO_PLATFORM_UNIX
    if (pthread_mutex_trylock(&mutex->mutex) == 0) {
        mutex->locked = 1;
        return 1;  // Success
    }
#endif

    return 0;  // Failed to acquire
}

// A condvar call must succeed. This check replaces a GOO_ASSERT(rc == 0),
// which compiles away under GOO_ASSERT_OFF: that left a pthread_cond_*
// failure unchecked and rc unused (a warning, and the build uses -Werror).
// The kill switch turns off beliefs about the program, not error returns
// from the OS, so it does not reach this check. GOO_COVERAGE keeps
// goo_assert.h's carve-out: a check that never fails in a test run must not
// count as an uncovered branch, so that build only reads rc.
#if defined(GOO_COVERAGE)
#  define GOO_OS_REQUIRE_ZERO(rc) ((void)(rc))
#else
#  define GOO_OS_REQUIRE_ZERO(rc) \
     do { if ((rc) != 0) { goo_assert_fail("OS CALL", #rc " == 0", __FILE__, __LINE__, __func__); } } while (0)
#endif

// ---------------------------------------------------------------------------
// Condvar implementation (new: replaces pthread_cond_* in channels.c/sync.c)
// ---------------------------------------------------------------------------
goo_cond_t* goo_cond_new(void) {
    goo_cond_t* cond = goo_alloc(sizeof(goo_cond_t));
    GOO_ASSERT(cond != NULL);
#ifdef GOO_PLATFORM_UNIX
    // CLOCK_MONOTONIC on every condvar: goo_cond_timedwait takes a deadline on
    // goo_platform_time_ns(), which reads that clock.
    pthread_condattr_t attr;
    int rc = pthread_condattr_init(&attr);
    GOO_OS_REQUIRE_ZERO(rc);
    rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    GOO_OS_REQUIRE_ZERO(rc);
    rc = pthread_cond_init(&cond->cond, &attr);
    GOO_OS_REQUIRE_ZERO(rc);
    rc = pthread_condattr_destroy(&attr);
    GOO_OS_REQUIRE_ZERO(rc);
#endif
    return cond;
}
void goo_cond_free(goo_cond_t* cond) {
    GOO_ASSERT(cond != NULL);
#ifdef GOO_PLATFORM_UNIX
    int rc = pthread_cond_destroy(&cond->cond);
    GOO_OS_REQUIRE_ZERO(rc);
#endif
    goo_free(cond);
}
void goo_cond_wait(goo_cond_t* cond, goo_mutex_t* mutex) {
    GOO_ASSERT(cond != NULL);
    GOO_ASSERT(mutex != NULL);
#ifdef GOO_PLATFORM_UNIX
    int rc = pthread_cond_wait(&cond->cond, &mutex->mutex);
    GOO_OS_REQUIRE_ZERO(rc);
#endif
}
int goo_cond_timedwait(goo_cond_t* cond, goo_mutex_t* mutex, uint64_t deadline_ns) {
    GOO_ASSERT(cond != NULL);
    GOO_ASSERT(mutex != NULL);
#ifdef GOO_PLATFORM_UNIX
    const uint64_t sec = deadline_ns / 1000000000ULL;
    const uint64_t nsec = deadline_ns % 1000000000ULL;
    GOO_ASSERT(nsec < 1000000000ULL);   // EINVAL otherwise, which reads as a timeout
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)nsec;
    int rc = pthread_cond_timedwait(&cond->cond, &mutex->mutex, &ts);
    if (rc == 0) {
        return 0;
    }
    // Any other return is ETIMEDOUT or a failure. ETIMEDOUT comes only at or
    // after the deadline on the condvar's clock, CLOCK_MONOTONIC, which
    // goo_platform_time_ns also reads. So a nonzero return before the
    // deadline is a failure, and the check stops the process. The clock
    // decides, and not the errno macro, because the MISRA lane of the
    // findings gate cannot resolve ETIMEDOUT (misra-config).
    if (goo_platform_time_ns() < deadline_ns) {
        GOO_OS_REQUIRE_ZERO(rc);
    }
    return 1;
#else
    (void)deadline_ns;
    return 1;
#endif
}
void goo_cond_signal(goo_cond_t* cond) {
    GOO_ASSERT(cond != NULL);
#ifdef GOO_PLATFORM_UNIX
    int rc = pthread_cond_signal(&cond->cond);
    GOO_OS_REQUIRE_ZERO(rc);
#endif
}
void goo_cond_broadcast(goo_cond_t* cond) {
    GOO_ASSERT(cond != NULL);
#ifdef GOO_PLATFORM_UNIX
    int rc = pthread_cond_broadcast(&cond->cond);
    GOO_OS_REQUIRE_ZERO(rc);
#endif
}

// ---------------------------------------------------------------------------
// Thread support (moved verbatim from platform.c)
// ---------------------------------------------------------------------------

// Thread support structure
struct goo_thread {
#ifdef GOO_PLATFORM_UNIX
    pthread_t handle;
#elif defined(GOO_PLATFORM_WINDOWS)
    HANDLE handle;
    DWORD thread_id;
#endif
    goo_thread_func_t func;
    void* arg;
};

// Thread wrapper function
#ifdef GOO_PLATFORM_UNIX
static void* thread_wrapper(void* arg) {
    goo_thread_t* thread = (goo_thread_t*)arg;
    return thread->func(thread->arg);
}
#elif defined(GOO_PLATFORM_WINDOWS)
static DWORD WINAPI thread_wrapper(LPVOID arg) {
    goo_thread_t* thread = (goo_thread_t*)arg;
    thread->func(thread->arg);
    return 0;
}
#endif

// Thread functions
goo_thread_t* goo_thread_create(goo_thread_func_t func, void* arg) {
    goo_thread_t* thread = goo_alloc(sizeof(goo_thread_t));
    thread->func = func;
    thread->arg = arg;

#ifdef GOO_PLATFORM_UNIX
    int result = pthread_create(&thread->handle, NULL, thread_wrapper, thread);
    if (result != 0) {
        goo_free(thread);
        return NULL;
    }
#elif defined(GOO_PLATFORM_WINDOWS)
    thread->handle = CreateThread(NULL, 0, thread_wrapper, thread, 0, &thread->thread_id);
    if (thread->handle == NULL) {
        goo_free(thread);
        return NULL;
    }
#endif

    return thread;
}

void goo_thread_join(goo_thread_t* thread) {
    if (!thread) return;

#ifdef GOO_PLATFORM_UNIX
    const int join_rc = pthread_join(thread->handle, NULL);
    GOO_OS_REQUIRE_ZERO(join_rc);
#elif defined(GOO_PLATFORM_WINDOWS)
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
#endif

    goo_free(thread);
}

void goo_thread_detach(goo_thread_t* thread) {
    if (!thread) return;

#ifdef GOO_PLATFORM_UNIX
    const int detach_rc = pthread_detach(thread->handle);
    GOO_OS_REQUIRE_ZERO(detach_rc);
#elif defined(GOO_PLATFORM_WINDOWS)
    CloseHandle(thread->handle);
#endif

    goo_free(thread);
}

// ---------------------------------------------------------------------------
// Clock and sleep (moved verbatim from platform.c)
// ---------------------------------------------------------------------------

// Time functions
uint64_t goo_platform_time_ns(void) {
#ifdef GOO_PLATFORM_UNIX
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#elif defined(GOO_PLATFORM_WINDOWS)
    LARGE_INTEGER frequency, counter;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (uint64_t)(counter.QuadPart * 1000000000ULL / frequency.QuadPart);
#else
    // Fallback to standard clock
    return (uint64_t)clock() * (1000000000ULL / CLOCKS_PER_SEC);
#endif
}

// P4.6 (packages-C, C1): wall-clock (CLOCK_REALTIME) counterpart to
// goo_platform_time_ns's CLOCK_MONOTONIC — see platform.h's doc comment on
// why UnixNano needs this instead. Mirrors goo_platform_time_ns's per-
// platform structure exactly, just a different clock source.
uint64_t goo_platform_wall_time_ns(void) {
#ifdef GOO_PLATFORM_UNIX
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#elif defined(GOO_PLATFORM_WINDOWS)
    // FILETIME ticks are 100ns intervals since 1601-01-01; convert to
    // nanoseconds since 1970-01-01 (the Unix epoch offset in 100ns ticks is
    // the well-known constant 116444736000000000ULL).
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (ticks - 116444736000000000ULL) * 100ULL;
#else
    // Fallback: no wall-clock source available, so report the epoch. Better
    // than a garbage value; callers on this fallback path already accepted a
    // degraded goo_platform_time_ns above.
    return 0;
#endif
}

void goo_platform_sleep_ns(uint64_t ns) {
#ifdef GOO_PLATFORM_UNIX
    struct timespec ts;
    ts.tv_sec = ns / 1000000000ULL;
    ts.tv_nsec = ns % 1000000000ULL;
    nanosleep(&ts, NULL);
#elif defined(GOO_PLATFORM_WINDOWS)
    // Windows Sleep takes milliseconds
    DWORD ms = (DWORD)(ns / 1000000ULL);
    if (ms == 0 && ns > 0) ms = 1;  // Minimum 1ms
    Sleep(ms);
#else
    // Fallback using standard library
    struct timespec ts;
    ts.tv_sec = ns / 1000000000ULL;
    ts.tv_nsec = ns % 1000000000ULL;
    nanosleep(&ts, NULL);
#endif
}

// ---------------------------------------------------------------------------
// Per-worker TLS accessor (new: replaces the four _Thread_local variables in
// concurrency.c, wired up when task 2 routes concurrency.c through the seam)
// ---------------------------------------------------------------------------
static _Thread_local goo_worker_tls_t t_worker;
goo_worker_tls_t* goo_os_tls(void) {
    return &t_worker;
}

// ---------------------------------------------------------------------------
// Seeded random stream, trace note and worker count (hybrid-replay task 2).
// ---------------------------------------------------------------------------
// SplitMix64 over an atomic counter: each caller adds the golden gamma to the
// counter and mixes its own copy, so concurrent callers need no lock and no
// two calls get the same state.
#define GOO_OS_GOLDEN_GAMMA 0x9e3779b97f4a7c15ULL
enum { GOO_SEED_UNSET = 0, GOO_SEED_BUSY = 1, GOO_SEED_READY = 2 };

static _Atomic uint64_t g_random_counter;
static _Atomic int      g_random_state;

// GOO_SEED is decimal uint64. A malformed value ends the process: a typo
// must not quietly run a different experiment under seed 1.
static uint64_t goo_os_read_seed(void) {
    const char* text = getenv("GOO_SEED");
    if (text == NULL) {
        return 1;
    }
    char* end = NULL;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (text[0] < '0' || text[0] > '9' || end == text || *end != '\0' || errno != 0) {
        fprintf(stderr, "goo: GOO_SEED must be a decimal uint64, got \"%s\"\n", text);
        exit(64);
    }
    return (uint64_t)value;
}

// The first caller seeds the counter. A concurrent caller spins until the
// seed is in place, so no caller draws from an unseeded counter.
static void goo_os_ensure_seeded(void) {
    int expected = GOO_SEED_UNSET;
    // Plain atomic_load and atomic_store (sequentially consistent). The
    // weaker orders gain nothing on a path that runs its slow half once, and
    // the cppcheck of CI (2.13) does not know the memory_order names in a
    // controlling expression.
    if (atomic_load(&g_random_state) == GOO_SEED_READY) {
        return;
    }
    if (atomic_compare_exchange_strong(&g_random_state, &expected, GOO_SEED_BUSY)) {
        atomic_store(&g_random_counter, goo_os_read_seed());
        atomic_store(&g_random_state, GOO_SEED_READY);
        return;
    }
    while (atomic_load(&g_random_state) != GOO_SEED_READY) {
    }
    GOO_ASSERT(atomic_load(&g_random_state) == GOO_SEED_READY);
}

uint64_t goo_os_random_u64(void) {
    goo_os_ensure_seeded();
    GOO_ASSERT(atomic_load_explicit(&g_random_state, memory_order_acquire) == GOO_SEED_READY);
    uint64_t z = atomic_fetch_add(&g_random_counter, GOO_OS_GOLDEN_GAMMA) + GOO_OS_GOLDEN_GAMMA;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

// Production keeps no trace, so a note has nowhere to go.
void goo_os_trace_note(const char* what, uint64_t a, uint64_t b) {
    (void)what;
    (void)a;
    (void)b;
}

// 0 = not fixed: concurrency.c falls back to goo_default_thread_count().
int goo_os_fixed_worker_count(void) {
    return 0;
}

// 0 = not known: a thread that the runtime did not make can wake a goroutine.
int goo_os_live_threads(void) {
    return 0;
}

int goo_os_quiet_waits(void) {
    return 0;
}

void goo_os_deadlock_exit(void) {
    exit(2);
}
