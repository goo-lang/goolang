// Guarded: a build with -D_GNU_SOURCE already makes <features.h> define
// this, and a newer glibc defines a different value (gcc warns on a redefinition).
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700  // For ucontext functions
#endif

#include "goo_file.h"
#include "runtime.h"
#include "platform.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include <stdatomic.h>

#ifdef GOO_PLATFORM_UNIX
    #include "goo_os.h"
    #include <unistd.h>
    #include <sys/mman.h>
    #include <signal.h>
    #include <ucontext.h>
#endif

// Goroutine stack size: 1 MiB of usable stack (H1). The stack is an mmap
// region, so an untouched page costs address space and no memory.
#define GOO_GOROUTINE_STACK_SIZE (1024 * 1024)

// H1: the PROT_NONE guard below each stack. It is 1 MiB, not one page, for two
// reasons. A frame larger than the guard could step over it and write into the
// neighbouring mapping with no fault, and a larger guard costs only address
// space. Valgrind also treats an SP change of more than 2,000,000 bytes as a
// stack switch and treats a smaller one as ordinary stack growth. Without the
// client request VALGRIND_STACK_REGISTER, a guard + stack mapping under that
// distance makes valgrind report invalid reads on a goroutine stack that sits
// next to another stack. 1 MiB + 1 MiB is 2 MiB, above that threshold.
// goo_stack_alloc rounds the guard up to whole pages.
#define GOO_GOROUTINE_GUARD_SIZE (1024 * 1024)

// Alternate signal stack per worker thread, so the SIGSEGV handler can run
// when the faulting goroutine stack is the thing that overflowed.
#define GOO_ALTSTACK_SIZE (64 * 1024)

// Maximum number of OS threads in scheduler
#define GOO_MAX_OS_THREADS 16

// RUN TOKENS AND THE HANDOFF (design 4c). GOO_MAX_OS_THREADS clamps GOMAXPROCS,
// so it clamps the tokens. GOO_MAX_THREADS bounds all worker threads, spares
// included: the workers with a token, 2 * FAR_MAX_SOCKETS calls on sockets, and the
// calls on files. The timer thread is not in that count. A worker without a token that waits longer than
// GOO_SPARE_IDLE_NS, while more workers exist than tokens, retires.
#define GOO_MAX_THREADS (GOO_MAX_OS_THREADS + 128 + GOO_FILE_CALLS_MAX)
#define GOO_SPARE_IDLE_NS 100000000ULL

#ifdef GOO_PLATFORM_UNIX
// The worker slot table: one entry for each worker thread that exists. The
// scheduler mutex guards it. The creator of a worker stores the handle while
// it holds that mutex, so the new thread cannot read its slot first. A spare
// that retires frees its slot and detaches itself, so goo_scheduler_shutdown
// joins only the ATTACHED slots.
enum { GOO_SLOT_FREE = 0, GOO_SLOT_ATTACHED = 1 };
typedef struct goo_worker_slot {
    goo_thread_t* handle;
    int           state;
} goo_worker_slot_t;
static goo_worker_slot_t g_worker_slots[GOO_MAX_THREADS];
#endif

// Structure definitions are now in runtime.h

// Global scheduler instance
goo_scheduler_t* g_scheduler = NULL;

// The private lock of goo_sched_park_forever. No waker ever takes it, so a
// goroutine that parks on it stays parked. Made in goo_scheduler_init.
static goo_mutex_t* g_park_forever_lock = NULL;

// M8c: per-worker scheduler state. Each OS worker thread has its own scheduler
// return context and "currently running goroutine", in goo_worker_tls_t. A
// single shared pair across N workers was the multi-thread corruption
// (stomped return context / wrong current), and the shared fields are gone.
//
// The worker decides a goroutine's disposition after the swap WITHOUT
// dereferencing it, via three mutually-exclusive worker-local fields: a
// goroutine that EXITS sets reap to itself (it is never re-enqueued, so only
// this worker references it, and this worker frees it); a goroutine that
// YIELDS sets requeue to itself (the worker re-enqueues it AFTER the swap has
// saved its context, never before, or another worker could swap into a
// half-saved context); a goroutine that PARKS sets park_unlock to its
// wait-list lock (the worker releases the lock after the swap, for the same
// reason: a waker can find the goroutine only through that lock). The worker
// asserts that at most one is set (the EARLY_UNLOCK mutant swaps back with
// zero dispositions, and the wake-site on_cpu check exists to catch it).
// ucontext keeps the same OS thread across the switch, so the goroutine and
// its worker share these fields.
//
// This worker-local state lives behind the seam: goo_os_tls() (declared in
// include/goo_os.h) returns this OS thread's own goo_worker_tls_t.

// Forward declarations
static void* scheduler_main_loop(void* arg);
static void goroutine_wrapper(void);
static goo_goroutine_t* scheduler_get_next_goroutine(goo_worker_tls_t* tls, goo_thread_t** detach_me);
static void sched_kick_locked(void);
#ifdef GOO_PLATFORM_UNIX
static void worker_start_locked(void);
#endif
static void sched_fatal(const char* msg) __attribute__((noreturn));
static void scheduler_add_goroutine(goo_goroutine_t* goroutine);
static void scheduler_requeue(goo_worker_tls_t* tls);
#ifdef GOO_PLATFORM_UNIX
static void timer_init(void);
static void timer_shutdown(void);
#endif

// Resolve the default OS-thread count for lazy scheduler init.
// Policy (Go-faithful): GOMAXPROCS env if it parses to an integer >= 1 (honored
// even above NCPU), else the online CPU count; clamped to [1, GOO_MAX_OS_THREADS].
// Side-effect-free. Exposed (non-static) so the resolver is unit-testable.
int goo_default_thread_count(void) {
    const char* env = getenv("GOMAXPROCS");
    if (env && env[0] != '\0') {
        char* end = NULL;
        long n = strtol(env, &end, 10);
        // Whole string must be a valid integer >= 1; otherwise fall through.
        if (end != env && *end == '\0' && n >= 1) {
            return (n > GOO_MAX_OS_THREADS) ? GOO_MAX_OS_THREADS : (int)n;
        }
        // invalid / < 1 -> NCPU (Go ignores an invalid GOMAXPROCS)
    }
#ifdef GOO_PLATFORM_UNIX
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;                 // sysconf failure -> safe floor
    return (ncpu > GOO_MAX_OS_THREADS) ? GOO_MAX_OS_THREADS : (int)ncpu;
#else
    return 1;
#endif
}

#ifdef GOO_PLATFORM_UNIX
// ---------------------------------------------------------------------------
// H1: guarded goroutine stacks.
// ---------------------------------------------------------------------------
static size_t goo_round_to_pages(size_t n) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        goo_panic("goroutine stack: sysconf(_SC_PAGESIZE) failed");
    }
    size_t p = (size_t)page;
    return (n + p - 1U) / p * p;
}

// One mmap of guard + stack, then the lowest guard bytes become PROT_NONE.
// It never falls back to an unguarded stack: a failure is a panic.
static void goo_stack_alloc(goo_goroutine_t* g) {
    size_t guard = goo_round_to_pages(GOO_GOROUTINE_GUARD_SIZE);
    size_t usable = goo_round_to_pages(GOO_GOROUTINE_STACK_SIZE);
    size_t total = guard + usable;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#ifdef MAP_STACK
    flags |= MAP_STACK;
#endif
    void* map = mmap(NULL, total, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (map == MAP_FAILED) {
        goo_panic("goroutine stack: mmap failed");
    }
    if (mprotect(map, guard, PROT_NONE) != 0) {
        goo_panic("goroutine stack: mprotect of the guard region failed");
    }
    g->stack_map = map;
    g->stack_map_size = total;
    g->stack = (char*)map + guard;
    g->stack_size = usable;
    GOO_ASSERT((char*)g->stack == (char*)g->stack_map + guard);
}

static void goo_stack_free(goo_goroutine_t* g) {
    if (!g->stack_map) {
        return;
    }
    if (munmap(g->stack_map, g->stack_map_size) != 0) {
        goo_panic("goroutine stack: munmap failed");
    }
    g->stack_map = NULL;
    g->stack = NULL;
}

// Async-signal-safe: only write, _exit and sigaction. A fault inside the guard
// of the goroutine that runs on this thread is a stack overflow. Any other
// fault gets the default action back, and the faulting instruction runs
// again, so the process stops as it did before the handler existed.
static void goo_segv_handler(int sig, siginfo_t* info, void* ctx) {
    (void)ctx;
    const goo_goroutine_t* cur = goo_os_tls()->current;
    if (cur && cur->stack_map && info) {
        uintptr_t addr = (uintptr_t)info->si_addr;
        uintptr_t lo = (uintptr_t)cur->stack_map;
        uintptr_t hi = (uintptr_t)cur->stack;
        if (addr >= lo && addr < hi) {
            static const char msg[] = "fatal error: stack overflow\n";
            ssize_t w = write(2, msg, sizeof msg - 1U);
            (void)w;
            _exit(2);
        }
    }
    struct sigaction dfl = {0};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
}

static void goo_install_segv_handler(void) {
    struct sigaction sa = {0};
    sa.sa_sigaction = goo_segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, NULL) != 0) {
        goo_panic("runtime: cannot install the SIGSEGV handler");
    }
}

// An alternate signal stack is per thread. Install one per real thread, one
// time. The simulator runs every worker as a coroutine on one real thread, so
// the kernel's own record answers "does this thread have one": sigaltstack
// with a NULL new stack only reads it. (No _Thread_local here: the
// runtime-seam-probe keeps concurrency.c free of raw TLS.)
static void goo_install_altstack(goo_worker_tls_t* tls) {
    GOO_ASSERT((tls != NULL) && (tls->altstack == NULL));
    stack_t cur;
    if (sigaltstack(NULL, &cur) != 0) {
        goo_panic("runtime: sigaltstack query failed");
    }
    if (!(cur.ss_flags & SS_DISABLE)) {
        return;
    }
    size_t size = GOO_ALTSTACK_SIZE;
    if (size < (size_t)SIGSTKSZ) {
        size = (size_t)SIGSTKSZ;
    }
    size = goo_round_to_pages(size);
    void* mem = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        goo_panic("runtime: mmap of the alternate signal stack failed");
    }
    stack_t ss;
    ss.ss_sp = mem;
    ss.ss_size = size;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) {
        goo_panic("runtime: sigaltstack failed");
    }
    // Only the worker that mapped the stack owns it and frees it.
    tls->altstack = mem;
    tls->altstack_size = size;
}

// The reverse of goo_install_altstack, run by a worker before its thread
// returns. A retiring spare would otherwise leak its mapping, 64 KB for each
// retire. The kernel's record is read first: in the simulator every worker
// shares one real thread, so another worker may have replaced the stack, and
// then this worker must not disable or unmap one that is in use.
static void goo_release_altstack(goo_worker_tls_t* tls) {
    GOO_ASSERT(tls != NULL);
    if (tls->altstack == NULL) {
        return;
    }
    stack_t cur;
    if (sigaltstack(NULL, &cur) != 0) {
        goo_panic("runtime: sigaltstack query failed");
    }
    if (((cur.ss_flags & SS_DISABLE) == 0) && (cur.ss_sp == tls->altstack)) {
        stack_t off;
        off.ss_sp = NULL;
        off.ss_size = 0;
        off.ss_flags = SS_DISABLE;
        if (sigaltstack(&off, NULL) != 0) {
            goo_panic("runtime: sigaltstack disable failed");
        }
    }
    if (munmap(tls->altstack, tls->altstack_size) != 0) {
        goo_panic("runtime: munmap of the alternate signal stack failed");
    }
    tls->altstack = NULL;
    tls->altstack_size = 0;
}
#endif

// Scheduler initialization
void goo_scheduler_init(int num_threads) {
    if (g_scheduler) {
        return;  // Already initialized
    }
    
    if (num_threads <= 0) {
        num_threads = 1;  // Default to single-threaded
    }
    if (num_threads > GOO_MAX_OS_THREADS) {
        num_threads = GOO_MAX_OS_THREADS;
    }
    
#ifdef GOO_PLATFORM_UNIX
    // Before g_scheduler is set: goo_sched_sleep_ns reads the timer whenever
    // g_scheduler is non-NULL, so no thread may see a scheduler with a timer
    // that is not made yet.
    timer_init();
#endif

    g_scheduler = goo_alloc(sizeof(goo_scheduler_t));
    memset(g_scheduler, 0, sizeof(goo_scheduler_t));
    
    g_scheduler->num_threads = num_threads;
    g_scheduler->running = 1;
    g_scheduler->next_goroutine_id = 1;
    g_scheduler->next_channel_id = 1;
    g_scheduler->scheduler_mutex = goo_mutex_new();
    g_scheduler->idle_cond = goo_cond_new();
    g_scheduler->token_cond = goo_cond_new();
    // Every token is free at first, and each new worker takes one.
    g_scheduler->gomaxprocs = num_threads;
    g_scheduler->tokens_free = num_threads;
    g_park_forever_lock = goo_mutex_new();
    
#ifdef GOO_PLATFORM_UNIX
    // H1: one handler for the process, before any worker can run a goroutine.
    static atomic_flag segv_installed = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set(&segv_installed)) {
        goo_install_segv_handler();
    }

    // The gomaxprocs workers. Each one takes a token when it starts.
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    for (int i = 0; i < num_threads; i++) {
        worker_start_locked();
    }
    GOO_ASSERT(g_scheduler->nthreads == num_threads);
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
#endif
}

void goo_scheduler_shutdown(void) {
    if (!g_scheduler) {
        return;
    }

#ifdef GOO_PLATFORM_UNIX
    // First, so that no timer pushes to a ready queue whose workers stop.
    timer_shutdown();
#endif
    
    // running changes and idle workers wake under the scheduler mutex, so a
    // worker that checked `running` under it cannot sleep past this store.
    // The ATTACHED workers are collected in the same section. A spare that
    // retired freed its slot and detached itself, so it is not joined. A
    // worker that sees running == 0 returns and does not retire.
#ifdef GOO_PLATFORM_UNIX
    goo_thread_t* attached[GOO_MAX_THREADS];
    int nattached = 0;
#endif
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    g_scheduler->running = 0;
    goo_cond_broadcast(g_scheduler->idle_cond);
    goo_cond_broadcast(g_scheduler->token_cond);
#ifdef GOO_PLATFORM_UNIX
    for (int i = 0; i < GOO_MAX_THREADS; i++) {
        if (g_worker_slots[i].state == GOO_SLOT_ATTACHED) {
            GOO_ASSERT(g_worker_slots[i].handle != NULL);
            attached[nattached] = g_worker_slots[i].handle;
            nattached++;
            g_worker_slots[i].handle = NULL;
            g_worker_slots[i].state = GOO_SLOT_FREE;
        }
    }
    GOO_ASSERT(nattached == g_scheduler->nthreads);
#endif
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    
#ifdef GOO_PLATFORM_UNIX
    for (int i = 0; i < nattached; i++) {
        goo_thread_join(attached[i]);
    }
#endif
    
    goo_mutex_free(g_park_forever_lock);
    g_park_forever_lock = NULL;
    goo_cond_free(g_scheduler->token_cond);
    goo_cond_free(g_scheduler->idle_cond);
    goo_mutex_free(g_scheduler->scheduler_mutex);
    goo_free(g_scheduler);
    g_scheduler = NULL;
}

// Run-to-completion barrier: block the calling thread until all spawned
// goroutines have finished. Generated main() calls this before returning so
// goroutine side effects are observable. Polls under the scheduler mutex,
// matching the scheduler loop's existing sleep-based idiom. Returns immediately
// if no scheduler exists (no goroutine was ever spawned), and bails out if the
// scheduler has stopped (e.g. deadlock detector tripped) to avoid hanging.
void goo_scheduler_wait(void) {
    if (!g_scheduler) {
        return;  // No goroutines were ever started.
    }

    // THE DEADLOCK DETECTOR. `blocked_goroutines` is the size of a SET, and a
    // goroutine leaves that set at the instant its waker decides to wake it
    // (goo_sched_wake_waiters), in the same scheduler-mutex section that
    // pushes it to the ready queue, never when it is next scheduled. So
    // (blocked_goroutines == num_goroutines) with an empty ready queue means
    // every live goroutine is parked and NO waker has released any of them:
    // nothing in the process can change that state, and it is a real deadlock.
    //
    // WHAT THIS REPLACES, and why the old numbers are gone. Until 2026-09-02 a
    // goroutine counted as blocked from its registration until it returned
    // from goo_cond_wait and unregistered itself. That interval is
    // scheduler latency, which the OS does not bound, so the equality was
    // transiently true for LIVE programs and the threshold was a bet on how
    // long a wake takes: 3 polls first, then 100 after 3 proved too few under 4
    // workers. SPIN proved the bet cannot be won — for every finite threshold
    // there is a live program the detector aborts — and proved the protocol
    // above correct at a threshold of ONE. tests/models/README.md carries both
    // results, the model, and the three rulings this code implements.
    //
    // WHY 3 AND NOT 1. The model says a threshold of 1 is enough, and 1 is what
    // correctness needs. The README recommends a small streak anyway, for a
    // reason outside the model: a mistake in the new accounting then shows up
    // as an abort 1.5 ms late instead of a wrong abort, and 1.5 ms is not a
    // human-visible delay on a program that is already dead. It buys nothing
    // the count does not already give, and it costs 3 polls.
    //
    // THE DECISION AND THE ABORT ARE BOTH UNDER THE MUTEX (ruling 3). The old
    // loop dropped the mutex between reading the three conjuncts and calling
    // goo_deadlock_abort, so the state could move in between. goo_deadlock_abort
    // is one fprintf, one fflush and exit(2); it takes no lock, so it cannot
    // deadlock against the mutex it holds, and the process is ending anyway.
    // The `done || stopped` break stays outside: it makes no claim about a
    // state that must not move.
    const int GOO_DEADLOCK_POLL_STREAK = 3;
    int asleep_streak = 0;

    for (;;) {
        goo_platform_sleep_ns(500000);  // 0.5ms

        goo_mutex_lock(g_scheduler->scheduler_mutex);
        int done = (g_scheduler->stats.num_goroutines == 0 &&
                    g_scheduler->ready_queue == NULL);
        int stopped = !g_scheduler->running;
        // Every live goroutine is parked, none is runnable, and no waker has
        // released any of them.
        int all_asleep = (g_scheduler->stats.num_goroutines > 0) &&
                         ((g_scheduler->deadlock_detector.blocked_goroutines + goo_os_quiet_waits()) ==
                          (int)g_scheduler->stats.num_goroutines) &&
                         (g_scheduler->ready_queue == NULL);
        if (all_asleep) {
            asleep_streak++;
        } else {
            asleep_streak = 0;
        }
        if (asleep_streak >= GOO_DEADLOCK_POLL_STREAK) {
            goo_deadlock_abort();   // noreturn: exit(2) with the mutex held
        }
        goo_mutex_unlock(g_scheduler->scheduler_mutex);

        if (done || stopped) {
            break;
        }
    }
}

// Goroutine creation
goo_goroutine_t* goo_go(goo_goroutine_func_t func, void* arg) {
    if (!g_scheduler) {
        // The OS layer may fix the count (the simulator does, so a seed does
        // not depend on the machine); 0 means GOMAXPROCS/NCPU decides.
        int fixed = goo_os_fixed_worker_count();
        goo_scheduler_init(fixed > 0 ? fixed : goo_default_thread_count());
    }
    
    goo_goroutine_t* goroutine = goo_alloc(sizeof(goo_goroutine_t));
    memset(goroutine, 0, sizeof(goo_goroutine_t));
    
    goroutine->state = GOO_GOROUTINE_READY;
    goroutine->function = func;
    goroutine->arg = arg;
    goroutine->creation_time = goo_platform_time_ns();
    
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    goroutine->id = g_scheduler->next_goroutine_id++;
    g_scheduler->stats.num_goroutines++;
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    
#ifdef GOO_PLATFORM_UNIX
    // Allocate the guarded stack (H1); it sets stack and stack_size.
    goo_stack_alloc(goroutine);

    // Set up goroutine context
    // Note: ucontext functions are deprecated on macOS 10.6+ but still functional
    // 
    // Future alternatives to consider:
    // - Grand Central Dispatch (libdispatch) for task-based concurrency
    // - Custom pthread + setjmp/longjmp implementation
    // - Assembly-based context switching for performance
    // - Third-party libraries (libco, boost::context, libtask)
    //
    // The current implementation works on all Unix-like systems and provides
    // the necessary goroutine functionality for the Goo language runtime.
#ifdef __clang__ // gcc has no "clang diagnostic" pragma
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
    if (getcontext(&goroutine->context) == -1) {
        goo_panic("Failed to get goroutine context");
    }
    
    goroutine->context.uc_stack.ss_sp = goroutine->stack;
    goroutine->context.uc_stack.ss_size = goroutine->stack_size;
    goroutine->context.uc_link = NULL;  // overridden by scheduler_main_loop before each swap
    
    makecontext(&goroutine->context, goroutine_wrapper, 0);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#endif
    
    // Add to scheduler
    scheduler_add_goroutine(goroutine);
    
    return goroutine;
}

// The one switch from a running goroutine back to its worker, for a yield
// and for a park. The caller set exactly one disposition in *tls first. When
// this returns, the goroutine runs again, maybe on a different worker, so
// the caller must not use *tls after it.
static void goroutine_swap_to_worker(goo_goroutine_t* self, goo_worker_tls_t* tls) {
    GOO_ASSERT(self != NULL);
    GOO_ASSERT(tls != NULL);
    GOO_ASSERT(tls->current == self);
#ifdef GOO_PLATFORM_UNIX
#ifdef __clang__ // gcc has no "clang diagnostic" pragma
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
    if (swapcontext(&self->context, &tls->sched_ctx) == -1) {
        goo_panic("Failed to switch from a goroutine to its worker");
    }
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#endif
}

void goo_yield(void) {
    goo_worker_tls_t* tls = goo_os_tls();
    goo_goroutine_t* current = tls->current;
    if (!g_scheduler || !current) {
        return;
    }

    current->state = GOO_GOROUTINE_READY;
    tls->requeue = current;   // scheduler re-enqueues AFTER the swap saves our context
    goroutine_swap_to_worker(current, tls);
}

goo_goroutine_t* goo_current_goroutine(void) {
    return goo_os_tls()->current;
}

// ---------------------------------------------------------------------------
// THE WAIT PROTOCOL: wait queues, the park, the wake (design 4a and 4b).
//
// A waiter checks its predicate, links its node and joins the blocked set, all
// while it holds the wait-list lock `lk`. A waker changes the predicate and
// walks the queue while it holds `lk`. A goroutine releases `lk` only through
// its WORKER, after swapcontext saved its context (the deferred unlock). So a
// waker that changed the predicate before the check is seen by the check, a
// waker that changed it after the check finds the node on the queue, and every
// goroutine that a waker makes ready has a complete saved context.
//
// Lock order: wait-list lock, then the timer lock, then the scheduler mutex.
// ---------------------------------------------------------------------------

// The node is a local of the waiter, and the queue keeps its address. That is safe: the
// waiter returns only after a waker removed the node. gcc sees the store at -O2 when it
// puts this function into its caller, and it cannot see the waker.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif
// Tail append, so that a wake of the head node (goo_sched_wake_one) is FIFO.
// The caller holds the lock of *q.
static void waitq_link(goo_waitq_t* q, goo_waiter_t* node) {
    GOO_ASSERT(q != NULL);
    GOO_ASSERT(node != NULL);
    GOO_ASSERT(node->next == NULL);
    GOO_ASSERT((q->head == NULL) == (q->tail == NULL));
    if (q->tail != NULL) {
        GOO_ASSERT(q->tail->next == NULL);
        q->tail->next = node;
    } else {
        q->head = node;
    }
    q->tail = node;
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

// Removes the head node and clears its link, or returns NULL if *q is empty.
// The caller holds the lock of *q.
static goo_waiter_t* waitq_pop(goo_waitq_t* q) {
    GOO_ASSERT(q != NULL);
    goo_waiter_t* node = q->head;
    if (node == NULL) {
        GOO_ASSERT(q->tail == NULL);
        return NULL;
    }
    q->head = node->next;
    if (q->head == NULL) {
        GOO_ASSERT(q->tail == node);
        q->tail = NULL;
    }
    node->next = NULL;
    return node;
}

// Removes one node by identity. Returns 1 if the node was on *q, else 0. Only
// the GOO_NEVER branch of sched_block_end calls it: the waker unlinks every
// node it wakes, but a node that is still linked when its stack frame ends
// would leave a dangling link in the queue.
static int waitq_unlink(goo_waitq_t* q, goo_waiter_t* node) {
    GOO_ASSERT(q != NULL);
    GOO_ASSERT(node != NULL);
    goo_waiter_t* prev = NULL;
    goo_waiter_t* cur = q->head;
    // MISRA 14.2: the body moves `cur`, so this is a while and not a for.
    while (cur != NULL) {
        if (cur == node) {
            if (prev != NULL) {
                prev->next = cur->next;
            } else {
                q->head = cur->next;
            }
            if (q->tail == cur) {
                q->tail = prev;
            }
            cur->next = NULL;
            return 1;
        }
        prev = cur;
        cur = cur->next;
    }
    return 0;
}

// Prints msg and ends the process with exit 2. The caller may hold the
// scheduler mutex: exit takes no runtime lock, and the process is ending.
static void sched_fatal(const char* msg) {
    fprintf(stderr, "%s\n", msg);
    fflush(stderr);
    exit(2);
}

// THE ONE WAKE RULE (design 4c, with the two condvars of plan ruling 2). It
// runs after every push to the ready queue and after every token release, with
// the scheduler mutex held. Signalling a condvar takes no lock.
//   - A goroutine is ready and a worker with a token sleeps: wake it.
//   - Else, a goroutine is ready and a token is free: if threads already on
//     their way (awake without a token, or a signalled spare) can take every
//     free token, do nothing; else wake a worker that waits for a token, or
//     start one. So a burst of pushes against one free token starts one
//     thread, not one for each push.
//   - At the thread bound, stop with the A4 message when NO thread can run
//     the goroutine: no thread holds a token (tokens_free == gomaxprocs), and
//     no thread is on its way. Every thread is then in a foreign call. The
//     bound stops AT ONCE: it does not wait for a foreign call to return,
//     which may never happen (design 4c, "The bound"; anti-goal A4). A token
//     holder, asleep or running, runs the goroutine later, so it is no stop.
//     (The plan stopped only on a kick from an enter. That left a hang: the
//     last enter at the bound found an empty ready queue, and the push after
//     it found the bound. The first count of b94fda86 had no holder term and
//     stopped while a holder could run the goroutine.)
// A signal counts in idle_signals or spare_signals until its waiter consumes
// it, so a kick wakes a waiter that no earlier signal claimed. I-H, asserted
// at the end: a ready goroutine and a free token mean that a worker was woken
// or started, or that threads on their way take every free token, or that
// nthreads is at the bound.
// Threads that will look for a free token with no signal: awake, no token, not
// in a foreign call, not in the token_cond wait. Every thread holds a token, is
// in a foreign call, waits on token_cond, or is one of these.
static int awake_tokenless_locked(void) {
    const int holders = g_scheduler->gomaxprocs - g_scheduler->tokens_free;
    const int n = g_scheduler->nthreads - g_scheduler->nblocking - holders - g_scheduler->nspare_wait;
    GOO_ASSERT((holders >= 0) && (n >= 0));
    return n;
}

static void sched_kick_locked(void) {
    GOO_ASSERT((g_scheduler->nidle >= 0) && (g_scheduler->idle_signals >= 0));
    GOO_ASSERT((g_scheduler->nspare_wait >= 0) && (g_scheduler->spare_signals >= 0));
    int ready = 0;
    if (g_scheduler->ready_queue != NULL) {
        ready = 1;
    }
    // The head and the tail of the ready queue agree.
    GOO_ASSERT((ready != 0) == (g_scheduler->ready_tail != NULL));
    int woke = 0;
    if ((ready != 0) && (g_scheduler->nidle > g_scheduler->idle_signals)) {
        g_scheduler->idle_signals++;
        goo_cond_signal(g_scheduler->idle_cond);
        woke = 1;
    } else if ((ready != 0) && (g_scheduler->tokens_free > 0) && (g_scheduler->running != 0)) {
        const int on_the_way = awake_tokenless_locked() + g_scheduler->spare_signals;
        if (on_the_way >= g_scheduler->tokens_free) {
            woke = 1;   // the threads on their way take every free token
        } else if (g_scheduler->nspare_wait > g_scheduler->spare_signals) {
            g_scheduler->spare_signals++;
            goo_cond_signal(g_scheduler->token_cond);
            woke = 1;
        } else if (g_scheduler->nthreads < GOO_MAX_THREADS) {
#ifdef GOO_PLATFORM_UNIX
            worker_start_locked();
            woke = 1;
#endif
        } else if ((g_scheduler->tokens_free == g_scheduler->gomaxprocs) && (on_the_way == 0)) {
            // Every thread is in a foreign call: no holder, none awake, and no
            // spare waits (the branch above signals a waiting spare).
            GOO_ASSERT(g_scheduler->nblocking == g_scheduler->nthreads);
            sched_fatal("fatal error: runtime: too many goroutines in blocking calls");
        } else {
            // At the bound, but a token holder runs the goroutine later.
        }
    } else {
        // Nothing is ready, or no token is free: no worker could run it.
    }
    GOO_ASSERT((ready == 0) || (g_scheduler->tokens_free <= 0) || (woke != 0) ||
               (g_scheduler->nthreads >= GOO_MAX_THREADS) || (g_scheduler->running == 0));
}

#ifdef GOO_PLATFORM_UNIX
// Starts one worker in a free slot. The caller holds the scheduler mutex, and
// the handle goes into the slot before that mutex is released.
static void worker_start_locked(void) {
    GOO_ASSERT(g_scheduler->nthreads < GOO_MAX_THREADS);
    int slot = -1;
    for (int i = 0; (i < GOO_MAX_THREADS) && (slot < 0); i++) {
        if (g_worker_slots[i].state == GOO_SLOT_FREE) {
            slot = i;
        }
    }
    // Every worker that exists holds a slot, so nthreads < GOO_MAX_THREADS
    // leaves a free one.
    GOO_ASSERT(slot >= 0);
    goo_thread_t* handle = goo_thread_create(scheduler_main_loop, (void*)(intptr_t)slot);
    if (handle == NULL) {
        sched_fatal("fatal error: runtime: failed to create new OS thread");
    }
    g_worker_slots[slot].handle = handle;
    g_worker_slots[slot].state = GOO_SLOT_ATTACHED;
    g_scheduler->nthreads++;
}
#endif

static void ready_push_locked(goo_goroutine_t* goroutine) {
    GOO_ASSERT(goroutine != NULL);
    GOO_ASSERT(goroutine->next == NULL);
    // FIFO (risk 9): append at the tail, so a goroutine that yields or wakes
    // waits behind the ones already ready.
    if (g_scheduler->ready_tail != NULL) {
        GOO_ASSERT(g_scheduler->ready_queue != NULL);
        g_scheduler->ready_tail->next = goroutine;
    } else {
        GOO_ASSERT(g_scheduler->ready_queue == NULL);
        g_scheduler->ready_queue = goroutine;
    }
    g_scheduler->ready_tail = goroutine;
    sched_kick_locked();
}

// With 8 goroutines that compute for 1 ms, a call that goes to the end takes 8 ms,
// and a call that goes to the front takes 1 ms. The limit is for the other goroutines:
// calls that end all the time must not keep them in the queue for ever.
#define RETURNED_IN_ROW_MAX 8

static void ready_push_returned_locked(goo_goroutine_t* goroutine) {
    if (g_scheduler->returned_in_row >= RETURNED_IN_ROW_MAX) {
        ready_push_locked(goroutine);
        return;
    }
    GOO_ASSERT(goroutine->next == NULL);
    g_scheduler->returned_in_row++;
    goo_goroutine_t** const place =
        (g_scheduler->returned_tail != NULL) ? &g_scheduler->returned_tail->next : &g_scheduler->ready_queue;
    goroutine->next = *place;
    *place = goroutine;
    if (goroutine->next == NULL) {
        g_scheduler->ready_tail = goroutine;
    }
    g_scheduler->returned_tail = goroutine;
    sched_kick_locked();
}

static goo_goroutine_t* ready_pop_locked(void) {
    goo_goroutine_t* const goroutine = g_scheduler->ready_queue;
    g_scheduler->ready_queue = goroutine->next;
    if (g_scheduler->ready_queue == NULL) {
        g_scheduler->ready_tail = NULL;
    }
    goroutine->next = NULL;
    if (g_scheduler->returned_tail == NULL) {
        g_scheduler->returned_in_row = 0;
    } else if (goroutine == g_scheduler->returned_tail) {
        g_scheduler->returned_tail = NULL;
    }
    return goroutine;
}

// A goroutine or a thread went quiet or ended. Its last act can have changed a
// channel, so no poll round before this point counts any more. The caller
// holds the scheduler mutex. The rule is at sched_no_progress_check_locked.
static void sched_went_quiet_locked(void) {
    g_scheduler->deadlock_detector.quiet_epoch++;
    g_scheduler->deadlock_detector.pollers_quiet = 0;
}

// The main instant check (design 4d). A thread that is not a goroutine is
// about to wait. If no goroutine exists and none is ready, nothing can ever
// wake it, and that is a deadlock. KNOWN LIMITATION, structural: if main waits
// while every goroutine is itself parked (num_goroutines > 0), this check
// cannot decide, and main is not in the poll loop of goo_scheduler_wait yet.
// Go avoids the gap because its main is a goroutine (decision 5: unreported).
// The simulator closes it: see sched_no_progress_check_locked.
static void sched_main_instant_check_locked(void) {
    if ((g_scheduler->stats.num_goroutines == 0U) && (g_scheduler->ready_queue == NULL)) {
        goo_deadlock_abort();   // noreturn, with the mutex held, as the poll loop does
    }
}

// A thread that is not a goroutine starts a wait. Its waker takes it out of
// threads_waiting (wake_node_locked), as with the blocked set.
static void sched_thread_wait_begin(void) {
    if (g_scheduler == NULL) {
        // No scheduler means that no goroutine was ever spawned.
        goo_deadlock_abort();
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    sched_main_instant_check_locked();
    g_scheduler->deadlock_detector.threads_waiting++;
    sched_went_quiet_locked();
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

// The caller is about to wait in a foreign call that goo_os_quiet_waits can
// count. The call itself changes no channel, so the thread's last change came
// before this point: one step of the epoch covers the whole wait, also when the
// thread wakes and waits again in the same call.
void goo_sched_foreign_wait_begin(void) {
    if (g_scheduler == NULL) {
        return;   // no goroutine, so no select of another thread can poll
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    sched_went_quiet_locked();
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

// NO PROGRESS (#549). A select waits by polling (goo_select), so the clock
// moves and no thread looks blocked, although nothing can ever change. This
// check proves that case, and it needs to know every thread of the process
// (goo_os_live_threads). In production that is not known, so there the check
// never runs and a select costs no scheduler lock.
//
// THE RULE. A goroutine or a thread is QUIET when it waits for a wake, when it
// is in a foreign call that only another thread can end (goo_os_quiet_waits), or
// when it is in a select with no deadline. A quiet one changes no channel, except a
// select whose round finds a ready case. So the state can never change when
//   (a) every goroutine is quiet, and every thread outside the runtime is; and
//   (b) every select failed one whole round that STARTED after the last
//       goroutine or thread went quiet, and that looked at every channel.
// (b) needs the epoch: a goroutine can fill a buffered channel and then park,
// and a round that failed before the send says nothing about the state after
// it. So quiet_epoch steps whenever a goroutine or a thread goes quiet or ends,
// and a failed round counts only if the epoch did not step since its start.
//
// One failed round counts for the REST of its epoch, although the select polls
// again. Within an epoch the quiet ones can only become fewer, so if (a) is true
// now, it was true since the epoch began, and only a select changed a channel
// since. (A thread in a foreign wait can wake and wait again in one epoch. It is
// in the same call, so it changed no channel, and it counts as quiet all the time.) Take the first select that did: it found a ready case that nobody made
// ready in this epoch, so it has no failed round in this epoch, and (b) is false
// until it leaves (goo_sched_select_done), and then (a) is. With a count that
// each new round cancels, a crowd of selects is never counted at one moment.
//
// (b) needs the look: a goroutine that parks is quiet BEFORE its worker releases
// the channel lock. A poll that does not get that lock did not look at the
// channel, so goo_select does not report its round.
//
// A goroutine that sleeps, that is ready, that runs, or that is in any other
// foreign call is not quiet, so (a) is false while one exists. A thread that ends is in
// goo_os_live_threads until it is gone, which also makes (a) false: the error is
// on the safe side, and the next failed round checks again.
//
// LIMIT, inherited from select S1: two selects on the two sides of one
// unbuffered channel never meet, which is correct Go. This check reports that
// hang of the runtime as a deadlock.
static void sched_no_progress_check_locked(void) {
    const int live = goo_os_live_threads();
    if (live <= 0) {
        return;
    }
    const goo_deadlock_detector_t* d = &g_scheduler->deadlock_detector;
    GOO_ASSERT((d->pollers_quiet >= 0) && (d->pollers_quiet <= d->pollers));
    // One sum decides (a) for both kinds, because neither kind can have more
    // quiet members than members.
    const int outside = live - g_scheduler->nthreads - d->timer_threads;
    const int members = (int)g_scheduler->stats.num_goroutines + outside;
    const int quiet = d->blocked_goroutines + d->threads_waiting + d->pollers + goo_os_quiet_waits();
    GOO_ASSERT(quiet <= members);
    if ((quiet == members) && (d->pollers_quiet == d->pollers)) {
        goo_deadlock_abort();   // noreturn, with the mutex held, as the poll loop does
    }
}

void goo_sched_select_round(goo_select_watch_t* w) {
    GOO_ASSERT(w != NULL);
    if ((goo_os_live_threads() <= 0) || (g_scheduler == NULL)) {
        return;
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    goo_deadlock_detector_t* d = &g_scheduler->deadlock_detector;
    if (w->joined == 0) {
        w->joined = 1;
        d->pollers++;
        sched_went_quiet_locked();   // so an epoch is never 0
    }
    w->round_epoch = d->quiet_epoch;
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

void goo_sched_select_failed(goo_select_watch_t* w) {
    GOO_ASSERT(w != NULL);
    if (goo_os_live_threads() <= 0) {
        return;
    }
    if (g_scheduler == NULL) {
        // No goroutine was ever started, so main is the only thread.
        goo_deadlock_abort();
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    goo_deadlock_detector_t* d = &g_scheduler->deadlock_detector;
    GOO_ASSERT(w->joined != 0);
    if (w->round_epoch == d->quiet_epoch) {
        if (w->failed_epoch != d->quiet_epoch) {
            w->failed_epoch = d->quiet_epoch;
            d->pollers_quiet++;
        }
        sched_no_progress_check_locked();   // each time: a thread can end with no step
    }
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

void goo_sched_select_done(goo_select_watch_t* w) {
    GOO_ASSERT(w != NULL);
    if (w->joined == 0) {
        return;
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    goo_deadlock_detector_t* d = &g_scheduler->deadlock_detector;
    if (w->failed_epoch == d->quiet_epoch) {
        GOO_ASSERT(d->pollers_quiet > 0);
        d->pollers_quiet--;
    }
    GOO_ASSERT(d->pollers > 0);
    d->pollers--;
    w->joined = 0;
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

// The condvar of this OS thread, made at its first wait. Only the owner
// thread waits on it, so it can pair with a different lock at each wait,
// which POSIX permits when the waits do not overlap.
static goo_tparker_t* this_thread_parker(void) {
    goo_worker_tls_t* tls = goo_os_tls();
    GOO_ASSERT(tls != NULL);
    if (tls->parker.cond == NULL) {
        tls->parker.cond = goo_cond_new();
    }
    GOO_ASSERT(tls->parker.cond != NULL);
    return &tls->parker;
}

// Join the blocked set: a SET INSERTION, with the membership bit. The caller
// holds its wait-list lock and its node is linked (or, for
// goo_sched_park_forever, no node exists).
//
// RULING 11 of the parking plan. The registration (counted_blocked,
// blocked_goroutines) and the change to the waiting state are ONE critical
// section under the scheduler mutex. No reader of the scheduler state can see
// this goroutine counted and in a running state. From here to the swap the
// goroutine holds `lk`, so no waker can reach it, and it runs only the park
// steps. The SPIN model makes the same claim as ONE step (register_self inside
// park, tests/models/deadlock_detector.pml, FIX == 2).
static void sched_block_begin(goo_goroutine_t* self) {
    GOO_ASSERT(self != NULL);
    // The caller is this goroutine, on its CPU, and it has not set a park
    // disposition yet: it registers BEFORE it parks, never after.
    GOO_ASSERT(goo_os_tls()->current == self);
    GOO_ASSERT(atomic_load_explicit(&self->on_cpu, memory_order_relaxed) == 1);
    GOO_ASSERT(goo_os_tls()->park_unlock == NULL);
    GOO_ASSERT((self->state != GOO_GOROUTINE_READY) && (self->state != GOO_GOROUTINE_DONE));
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    // The waker cleared the bit of every earlier wait, so the bit is clear
    // here. GOO_NEVER keeps the guard under GOO_ASSERT_OFF: a wrong belief
    // becomes a no-op and not a double count.
    const int already = GOO_NEVER(self->counted_blocked != 0);
    if (already == 0) {
        self->counted_blocked = 1;
        g_scheduler->deadlock_detector.blocked_goroutines++;
        sched_went_quiet_locked();
    }
    self->state = GOO_GOROUTINE_BLOCKED;
    // The ruling-11 point: counted and BLOCKED together, in this section.
    GOO_ASSERT((self->counted_blocked == 1) && (self->state == GOO_GOROUTINE_BLOCKED));
    GOO_ASSERT(g_scheduler->deadlock_detector.blocked_goroutines > 0);
    GOO_ASSERT((size_t)g_scheduler->deadlock_detector.blocked_goroutines <=
               g_scheduler->stats.num_goroutines);
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

// The return from a park, with `lk` held again. A park returns only after a
// waker made this goroutine ready, and that waker cleared the bit and
// unlinked the node: a parked goroutine has no spurious return (the model's
// block_end assertion, FIX == 2). GOO_NEVER keeps the unregister, so a wrong
// belief degrades into a correct count, and the node is unlinked too, because
// its stack frame ends when the caller returns.
static void sched_block_end(goo_goroutine_t* self, goo_waitq_t* q, goo_waiter_t* node) {
    GOO_ASSERT(self != NULL);
    GOO_ASSERT(q != NULL);
    GOO_ASSERT(node != NULL);
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    const int stale = GOO_NEVER(self->counted_blocked != 0);
    if (stale != 0) {
        self->counted_blocked = 0;
        int removed = waitq_unlink(q, node);
        (void)removed;
        g_scheduler->deadlock_detector.blocked_goroutines--;
    }
    // next == NULL and not the tail: the node is on no queue.
    GOO_ASSERT(node->next == NULL);
    GOO_ASSERT(q->tail != node);
    GOO_ASSERT(self->state == GOO_GOROUTINE_RUNNING);
    GOO_ASSERT(g_scheduler->deadlock_detector.blocked_goroutines >= 0);
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

// TEST HOOKS THAT EVERY PRODUCTION BINARY HONOURS (F3 of the Phase B review).
// There is no test build mode: the gates link the normal archive and set one
// of these two variables, so the shipped runtime reads them too. Each hook
// reads a nanosecond count from the environment once and caches it. A
// positive value makes the runtime sleep that long at one point, which only
// slows a program that sets it. Unset, the cost is one relaxed atomic load.
// An out-of-range or unparsable value counts as unset. No Goo program needs
// either variable, and a user who sets one only widens a race window.
//
//   GOO_TEST_WAKE_DELAY_NS  in the worker, after it pops a goroutine and
//       before it swaps in: the interval between a wake and the run. The
//       woken goroutine is then out of the blocked set and out of the ready
//       queue. tests/concurrency/false_deadlock_test.c holds that window open
//       past the poll streak and requires the program to survive.
//   GOO_TEST_PARK_DELAY_NS  in goo_sched_park, immediately before
//       swapcontext, with `lk` held: the interval between the registration
//       and the save of the context. tests/concurrency/park_lost_wake_stress.c
//       widens it, so that a park step in the wrong order shows itself.
//
// The cache is written at most once with the same value from the same
// environment, so two threads that race here store the same number; getenv
// is only ever read, never written, by this runtime.
static uint64_t goo_test_delay_ns(const char* name, _Atomic long* cached) {
    long v = atomic_load_explicit(cached, memory_order_relaxed);
    if (v < 0) {
        const char* s = getenv(name);
        long parsed = 0;
        if (s && *s) {
            // MISRA 22.8/22.9 (2026-09-03): errno must be zeroed before, and
            // tested after, an errno-setting Standard Library call. strtol
            // sets errno on overflow (ERANGE); treat an out-of-range or
            // unparsable value the same as "unset" -- this is a test-only
            // delay knob, so there is nothing else a bad value could mean.
            errno = 0;
            parsed = strtol(s, NULL, 10);
            if (errno != 0) {
                parsed = 0;
            }
        }
        v = (parsed > 0) ? parsed : 0;
        atomic_store_explicit(cached, v, memory_order_relaxed);
    }
    return (uint64_t)v;
}

static uint64_t goo_test_wake_delay_ns(void) {
    static _Atomic long cached = -1;   // -1 = not read yet
    return goo_test_delay_ns("GOO_TEST_WAKE_DELAY_NS", &cached);
}

static uint64_t goo_test_park_delay_ns(void) {
    static _Atomic long cached = -1;   // -1 = not read yet
    return goo_test_delay_ns("GOO_TEST_PARK_DELAY_NS", &cached);
}

// THE PARK (design 4a, "The park call"). The caller is a goroutine. It holds
// *lk, and its node is on a queue that *lk guards (or no node exists, for
// goo_sched_park_forever). Returns when a waker made it ready, WITHOUT *lk.
// The steps, in this order:
//   1. state = BLOCKED;
//   2. the worker-local park_unlock = lk;
//   3. swapcontext to the worker;
//   4. the worker, back on its own stack, releases lk and clears park_unlock,
//      and does not touch the goroutine after that.
// The signature stays on ONE line: the park-starvation self-test edits it.
static void goo_sched_park(goo_mutex_t* lk) {
    goo_worker_tls_t* tls = goo_os_tls();
    GOO_ASSERT(tls != NULL);
    GOO_ASSERT(lk != NULL);
    goo_goroutine_t* self = tls->current;
    GOO_ASSERT(self != NULL);
    GOO_ASSERT(atomic_load_explicit(&self->on_cpu, memory_order_relaxed) == 1);
    // Ruling 11, seen from the park: a counted goroutine is BLOCKED already.
    GOO_ASSERT((self->counted_blocked == 0) || (self->state == GOO_GOROUTINE_BLOCKED));
    // No other disposition is set: the worker reads at most one after the swap.
    GOO_ASSERT((tls->reap == NULL) && (tls->requeue == NULL) && (tls->park_unlock == NULL));
    // Not between goo_sched_enter_blocking and goo_sched_exit_blocking: a
    // goroutine parks only on a worker that holds a token. The worker keeps
    // that token across the park; the worker is free for another goroutine
    // only after the swap, at the deferred unlock (plan ruling 13).
    GOO_ASSERT(tls->has_token == 1);

    self->state = GOO_GOROUTINE_BLOCKED;
    tls->park_unlock = lk;
    uint64_t delay = goo_test_park_delay_ns();
    if (delay != 0U) {
        goo_platform_sleep_ns(delay);
    }

    goroutine_swap_to_worker(self, tls);
    // Resumed, maybe on a different worker: `tls` names the OLD worker's state
    // and must not be used again. The new worker set current before the swap.
    GOO_ASSERT(goo_os_tls()->current == self);
    GOO_ASSERT(self->state == GOO_GOROUTINE_RUNNING);
}

void goo_sched_wait_on(goo_waitq_t* q, goo_mutex_t* lk) {
    GOO_ASSERT(q != NULL);
    GOO_ASSERT(lk != NULL);
    goo_goroutine_t* self = goo_current_goroutine();
    goo_waiter_t node = { .g = self, .tp = NULL, .next = NULL, .woken = 0 };
    if (self == NULL) {
        // A thread waiter is not in the blocked set. The instant check runs first.
        sched_thread_wait_begin();
        node.tp = this_thread_parker();
    }
    waitq_link(q, &node);
    if (self != NULL) {
        sched_block_begin(self);
        goo_sched_park(lk);
        goo_mutex_lock(lk);
        sched_block_end(self, q, &node);
        return;
    }
    // The thread parker: the standard condvar loop under lk, so a spurious
    // return checks `woken` again. The node stays valid: the waker sets
    // woken under lk, and this thread cannot leave before it has lk again.
    while (node.woken == 0) {
        goo_cond_wait(node.tp->cond, lk);
    }
    GOO_ASSERT(node.next == NULL);
    GOO_ASSERT(q->tail != &node);
}

// One node leaves its queue (the caller unlinked it). The caller holds the
// wait-list lock and the scheduler mutex.
static void wake_node_locked(goo_waiter_t* node) {
    GOO_ASSERT(node != NULL);
    GOO_ASSERT(node->next == NULL);
    goo_goroutine_t* g = node->g;
    goo_tparker_t* tp = node->tp;
    GOO_ASSERT((g == NULL) != (tp == NULL));   // exactly one waiter kind
    if (g == NULL) {
        node->woken = 1;
        GOO_ASSERT(g_scheduler->deadlock_detector.threads_waiting > 0);
        g_scheduler->deadlock_detector.threads_waiting--;
        goo_cond_signal(tp->cond);
        return;
    }
    // The waker found the node under lk, and the worker of g released lk only
    // after the swap saved g's context and cleared on_cpu. So g is parked.
    // The model makes the same claim (parked_at_wake in wake_all).
    GOO_ASSERT(atomic_load_explicit(&g->on_cpu, memory_order_relaxed) == 0);
    GOO_ASSERT(g->state == GOO_GOROUTINE_BLOCKED);
    // Remove from the set, then wake: the two happen in this one
    // scheduler-mutex section, so the detector never sees g out of the set
    // and out of the ready queue.
    const int counted = GOO_ALWAYS(g->counted_blocked != 0);
    if (counted != 0) {
        GOO_ASSERT(g_scheduler->deadlock_detector.blocked_goroutines > 0);
        g->counted_blocked = 0;
        g_scheduler->deadlock_detector.blocked_goroutines--;
    }
    g->state = GOO_GOROUTINE_READY;
    ready_push_locked(g);
    // Do not touch `node` or `g` after this line: the node is on the stack of
    // g, and g can run now.
}

// Why every channel wake is a broadcast (ruling 1). The waker removes from
// the blocked set exactly the waiters it wakes, so the set it empties is the
// set it wakes. A broadcast also keeps the two predicate classes on
// send_waiters safe (a free slot, and a consumed value).
void goo_sched_wake_waiters(goo_waitq_t* q) {
    GOO_ASSERT(q != NULL);
    if (q->head == NULL) {
        return;
    }
    // A linked node passed the instant check or belongs to a goroutine, and
    // both need a scheduler.
    GOO_ASSERT(g_scheduler != NULL);
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    goo_waiter_t* node = waitq_pop(q);
    while (node != NULL) {
        wake_node_locked(node);
        node = waitq_pop(q);
    }
    GOO_ASSERT((q->head == NULL) && (q->tail == NULL));
    GOO_ASSERT(g_scheduler->deadlock_detector.blocked_goroutines >= 0);
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

int goo_sched_wake_one(goo_waitq_t* q) {
    GOO_ASSERT(q != NULL);
    if (q->head == NULL) {
        return 0;
    }
    GOO_ASSERT(g_scheduler != NULL);
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    goo_waiter_t* node = waitq_pop(q);
    GOO_ASSERT(node != NULL);
    wake_node_locked(node);
    GOO_ASSERT(g_scheduler->deadlock_detector.blocked_goroutines >= 0);
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    return 1;
}

// A wait that no wake site can ever reach (a nil channel). A goroutine joins
// the blocked set and parks on a private lock, holding no worker: it stays in
// the set, which is the truth about it. A thread (main) holds only its own
// thread, so it keeps the instant check and the sleep loop.
void goo_sched_park_forever(void) {
    goo_goroutine_t* self = goo_current_goroutine();
    if (self == NULL) {
        sched_thread_wait_begin();
        for (;;) {
            goo_platform_sleep_ns(1000000000);  // 1 s; nothing can ever wake this.
            // The last goroutine can block after main: look again at each step.
            goo_mutex_lock(g_scheduler->scheduler_mutex);
            sched_no_progress_check_locked();
            goo_mutex_unlock(g_scheduler->scheduler_mutex);
        }
    }
    GOO_ASSERT(g_park_forever_lock != NULL);
    goo_mutex_lock(g_park_forever_lock);
    sched_block_begin(self);
    goo_sched_park(g_park_forever_lock);
    // No wake site can reach a goroutine that has no wait node.
    goo_panic("runtime: a goroutine that parked for ever was woken");
}

// ---------------------------------------------------------------------------
// THE TIMER (design 4b, "Sleep"). A sleeping goroutine puts {deadline, g} in a
// binary heap under timer_mu and parks with goo_sched_park(timer_mu), so its
// WORKER releases timer_mu after the swap saved its context. The timer thread
// pops an entry only while it holds timer_mu, so it never sees a goroutine
// whose context is not saved.
//
// One OS thread, started at the first sleep. It waits on its own condvar until
// the earliest deadline (a timed wait on the monotonic clock), and at each
// expiry it makes the goroutine ready under the scheduler mutex. Lock order:
// timer_mu, then the scheduler mutex. It never runs a goroutine, and it is
// not a goroutine: it never changes num_goroutines.
//
// A sleeper is NOT in the blocked set (design 4d): the timer will wake it, so
// it is live, as in Go.
// ---------------------------------------------------------------------------
#ifdef GOO_PLATFORM_UNIX
typedef struct goo_timer_entry {
    uint64_t         deadline_ns;   // absolute, on the goo_platform_time_ns clock
    uint64_t         seq;           // equal deadlines wake in the order they slept
    goo_goroutine_t* g;
} goo_timer_entry_t;

typedef struct goo_timer_state {
    goo_mutex_t*       mu;          // timer_mu: guards every field below
    goo_cond_t*        cond;        // the timer thread waits here
    goo_timer_entry_t* heap;        // a min-heap on (deadline_ns, seq)
    size_t             len;
    size_t             cap;
    uint64_t           next_seq;
    goo_thread_t*      thread;      // NULL until the first sleep
    int                stop;        // goo_scheduler_shutdown sets it
} goo_timer_state_t;

// goo_scheduler_init makes mu and cond, so the lazy start races nothing.
static goo_timer_state_t g_timer;

static int timer_before(const goo_timer_entry_t* a, const goo_timer_entry_t* b) {
    if (a->deadline_ns != b->deadline_ns) {
        return (a->deadline_ns < b->deadline_ns) ? 1 : 0;
    }
    return (a->seq < b->seq) ? 1 : 0;
}

static void timer_swap(size_t i, size_t j) {
    goo_timer_entry_t t = g_timer.heap[i];
    g_timer.heap[i] = g_timer.heap[j];
    g_timer.heap[j] = t;
}

// Adds one entry. Returns 1 if it is the new earliest. The caller holds mu.
static int timer_heap_push(uint64_t deadline_ns, goo_goroutine_t* g) {
    GOO_ASSERT(g != NULL);
    GOO_ASSERT(g_timer.len <= g_timer.cap);
    if (g_timer.len == g_timer.cap) {
        size_t cap = (g_timer.cap == 0U) ? 64U : (g_timer.cap * 2U);
        GOO_ASSERT(cap > g_timer.cap);
        g_timer.heap = goo_realloc(g_timer.heap, cap * sizeof *g_timer.heap);
        GOO_ASSERT(g_timer.heap != NULL);
        g_timer.cap = cap;
    }
    size_t i = g_timer.len;
    g_timer.heap[i] = (goo_timer_entry_t){ .deadline_ns = deadline_ns,
                                           .seq = g_timer.next_seq, .g = g };
    g_timer.next_seq++;
    g_timer.len++;
    while (i > 0U) {
        size_t parent = (i - 1U) / 2U;
        if (timer_before(&g_timer.heap[i], &g_timer.heap[parent]) == 0) {
            break;
        }
        timer_swap(i, parent);
        i = parent;
    }
    return (i == 0U) ? 1 : 0;
}

// Removes and returns the earliest entry. The caller holds mu, and len > 0.
static goo_timer_entry_t timer_heap_pop(void) {
    GOO_ASSERT(g_timer.len > 0U);
    goo_timer_entry_t top = g_timer.heap[0];
    g_timer.len--;
    g_timer.heap[0] = g_timer.heap[g_timer.len];
    size_t i = 0U;
    for (;;) {
        size_t l = (2U * i) + 1U;
        size_t r = l + 1U;
        size_t m = i;
        if ((l < g_timer.len) && (timer_before(&g_timer.heap[l], &g_timer.heap[m]) != 0)) {
            m = l;
        }
        if ((r < g_timer.len) && (timer_before(&g_timer.heap[r], &g_timer.heap[m]) != 0)) {
            m = r;
        }
        if (m == i) {
            break;
        }
        timer_swap(i, m);
        i = m;
    }
    GOO_ASSERT((g_timer.len == 0U) || (timer_before(&top, &g_timer.heap[0]) != 0));
    return top;
}

// The caller holds mu and the scheduler mutex (in that order).
static void timer_wake_locked(goo_goroutine_t* g) {
    GOO_ASSERT(g != NULL);
    // The sleeper's worker released mu only after the swap saved g's context
    // and cleared on_cpu, and this thread holds mu. So g is parked.
    GOO_ASSERT(atomic_load_explicit(&g->on_cpu, memory_order_relaxed) == 0);
    GOO_ASSERT(g->state == GOO_GOROUTINE_BLOCKED);
    // A sleeper is never in the blocked set (design 4d).
    GOO_ASSERT(g->counted_blocked == 0);
    g->state = GOO_GOROUTINE_READY;
    ready_push_locked(g);
}

// Makes every entry due at now_ns ready, in one scheduler-mutex section.
// The caller holds mu.
static void timer_expire_locked(uint64_t now_ns) {
    GOO_ASSERT(g_scheduler != NULL);
    goo_mutex_lock(g_scheduler->scheduler_mutex);   // lock order: mu, then this
    size_t woken = 0U;
    while ((g_timer.len > 0U) && (g_timer.heap[0].deadline_ns <= now_ns)) {
        goo_timer_entry_t e = timer_heap_pop();
        timer_wake_locked(e.g);
        woken++;
    }
    GOO_ASSERT(woken > 0U);   // the caller saw the head entry due
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

static void* timer_thread_main(void* arg) {
    (void)arg;
    goo_mutex_lock(g_timer.mu);
    while (g_timer.stop == 0) {
        if (g_timer.len == 0U) {
            goo_cond_wait(g_timer.cond, g_timer.mu);
            continue;
        }
        uint64_t now_ns = goo_platform_time_ns();
        uint64_t first_ns = g_timer.heap[0].deadline_ns;
        if (first_ns > now_ns) {
            // A timeout, a signal for a new earliest entry, a stop, or a
            // spurious return: each one goes back to the checks above.
            (void)goo_cond_timedwait(g_timer.cond, g_timer.mu, first_ns);
            continue;
        }
        timer_expire_locked(now_ns);
    }
    goo_mutex_unlock(g_timer.mu);
    return NULL;
}

// The lazy start. The caller holds mu, so only one sleeper starts the thread.
static void timer_start_locked(void) {
    if (g_timer.thread != NULL) {
        return;
    }
    g_timer.thread = goo_thread_create(timer_thread_main, NULL);
    if (g_timer.thread == NULL) {
        sched_fatal("fatal error: runtime: failed to create new OS thread");
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);   // lock order: mu, then this
    g_scheduler->deadlock_detector.timer_threads = 1;
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

static void timer_init(void) {
    memset(&g_timer, 0, sizeof g_timer);
    g_timer.mu = goo_mutex_new();
    g_timer.cond = goo_cond_new();
    GOO_ASSERT(g_timer.mu != NULL);
    GOO_ASSERT(g_timer.cond != NULL);
}

// Stops and joins the timer thread if it exists. A goroutine that still
// sleeps stays parked, as every other parked goroutine does at shutdown.
//
// PRECONDITION: the goroutines are quiescent. No goroutine may call
// goo_sched_sleep_ns during or after this call. Two interleavings break it:
//   - a sleeper locks timer_mu after this function freed it: a use after free.
//   - a sleeper pushes after the stop: no thread wakes it, and the free below
//     takes the heap that holds its entry (or its timer_start_locked starts a
//     new thread on freed state).
// goo_scheduler_shutdown has no caller in production (plan ruling 14). Only
// the gates call it. Before a production path calls it, it needs a bound.
static void timer_shutdown(void) {
    GOO_ASSERT(g_timer.mu != NULL);
    goo_mutex_lock(g_timer.mu);
    g_timer.stop = 1;
    goo_cond_signal(g_timer.cond);   // wakes the thread to see stop
    goo_thread_t* thread = g_timer.thread;
    goo_mutex_unlock(g_timer.mu);
    if (thread != NULL) {
        goo_thread_join(thread);
    }
    goo_free(g_timer.heap);
    goo_cond_free(g_timer.cond);
    goo_mutex_free(g_timer.mu);
    memset(&g_timer, 0, sizeof g_timer);
}
#endif

void goo_sched_sleep_ns(uint64_t ns) {
    if (ns == 0U) {
        return;
    }
    goo_goroutine_t* self = goo_current_goroutine();
    if ((self == NULL) || (g_scheduler == NULL)) {
        goo_platform_sleep_ns(ns);   // a thread (main): it holds no worker
        return;
    }
#ifdef GOO_PLATFORM_UNIX
    uint64_t now_ns = goo_platform_time_ns();
    uint64_t deadline_ns = (ns > (UINT64_MAX - now_ns)) ? UINT64_MAX : (now_ns + ns);
    GOO_ASSERT(deadline_ns > now_ns);   // ns > 0, and the sum saturates
    goo_mutex_lock(g_timer.mu);
    timer_start_locked();
    if (timer_heap_push(deadline_ns, self) != 0) {
        goo_cond_signal(g_timer.cond);   // the timer thread waits for a later one
    }
    // Not counted: sched_block_begin is NOT called. goo_sched_park marks the
    // goroutine BLOCKED, and its worker releases timer_mu after the swap.
    goo_sched_park(g_timer.mu);
    // Only the timer thread wakes a sleeper, and only at its deadline.
    GOO_ASSERT(goo_platform_time_ns() >= deadline_ns);
    GOO_ASSERT(self->counted_blocked == 0);
#else
    goo_platform_sleep_ns(ns);
#endif
}

// THE HANDOFF (design 4c). EAGER: each call takes the scheduler mutex once.
// The signatures stay on ONE line: the park-handoff self-test edits them.
void goo_sched_enter_blocking(void) {
    goo_worker_tls_t* tls = goo_os_tls();
    if ((g_scheduler == NULL) || (tls->current == NULL)) {
        return;   // a thread that is not a goroutine
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    GOO_ASSERT(tls->has_token == 1);
    tls->has_token = 0;
    g_scheduler->tokens_free++;
    g_scheduler->nblocking++;
    GOO_ASSERT(g_scheduler->tokens_free <= g_scheduler->gomaxprocs);
    sched_kick_locked();
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

// The goroutine can RESUME ON ANOTHER OS THREAD: with no free token it waits in
// the ready queue, and any worker runs it next. So a caller reads errno (and any
// other per-thread state of the foreign call) BEFORE it calls this function.
void goo_sched_exit_blocking(void) {
    goo_worker_tls_t* tls = goo_os_tls();
    goo_goroutine_t* self = tls->current;
    if ((g_scheduler == NULL) || (self == NULL)) {
        return;   // a thread that is not a goroutine
    }
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    GOO_ASSERT(tls->has_token == 0);
    GOO_ASSERT(g_scheduler->nblocking > 0);
    g_scheduler->nblocking--;
    if (g_scheduler->tokens_free > 0) {
        g_scheduler->tokens_free--;
        tls->has_token = 1;
        goo_mutex_unlock(g_scheduler->scheduler_mutex);
        return;
    }
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    // No token is free. The goroutine waits in the ready queue, before the ones
    // that did not wait for a call, and this thread goes back to its loop as a
    // worker without a token.
    self->state = GOO_GOROUTINE_READY;
    tls->requeue = self;
    tls->requeue_returned = 1;
    goroutine_swap_to_worker(self, tls);
    // Resumed on a worker that holds a token.
    GOO_ASSERT(goo_os_tls()->has_token == 1);
}

// Measured with 16 goroutines that read files from memory and one that computes, on one
// token: the last one gets 0 % of the time with no limit, 3 % with 256 and 11 % with 64.
#define KEPT_TOKEN_CALLS_MAX 64U

void goo_sched_kept_token(void) {
    goo_goroutine_t* self = goo_current_goroutine();
    if (self == NULL) {
        return;   // a thread that is not a goroutine
    }
    self->kept_token_calls++;
    if (self->kept_token_calls >= KEPT_TOKEN_CALLS_MAX) {
        self->kept_token_calls = 0;
        goo_yield();
    }
}

void goo_goroutine_exit(void) {
    goo_goroutine_t* current = goo_os_tls()->current;
    if (!g_scheduler || !current) {
        return;
    }

    current->state = GOO_GOROUTINE_DONE;

    goo_mutex_lock(g_scheduler->scheduler_mutex);
    g_scheduler->stats.num_goroutines--;
    sched_went_quiet_locked();
    goo_mutex_unlock(g_scheduler->scheduler_mutex);

    // Hand this goroutine to the worker for reaping. Do NOT free current->stack
    // or current here: this code is executing ON current->stack. Setting goo_os_tls()->reap
    // (this OS thread's thread-local) tells the worker — after swapcontext
    // returns onto its own stack — to free us. A yielding goroutine leaves
    // goo_os_tls()->reap NULL, so it is never freed from under another worker.
    goo_os_tls()->reap = current;

    // Return control to this worker's scheduler context.
#ifdef GOO_PLATFORM_UNIX
#ifdef __clang__ // gcc has no "clang diagnostic" pragma
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
    setcontext(&goo_os_tls()->sched_ctx);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#endif
}

// Goroutine wrapper function
static void goroutine_wrapper(void) {
    goo_goroutine_t* current = goo_os_tls()->current;
    if (current && current->function) {
        current->function(current->arg);
    }
    goo_goroutine_exit();
}

// Scheduler internal functions
static void* scheduler_main_loop(void* arg) {
    goo_worker_tls_t* tls = goo_os_tls();
    GOO_ASSERT(tls != NULL);
    tls->slot = (int)(intptr_t)arg;
    tls->has_token = 0;   // the first pass of the loop takes one
    GOO_ASSERT((tls->slot >= 0) && (tls->slot < GOO_MAX_THREADS));
    
#ifdef GOO_PLATFORM_UNIX
    goo_install_altstack(tls);   // H1: before this worker runs any goroutine
#endif
    for (;;) {
        goo_thread_t* detach_me = NULL;
        goo_goroutine_t* goroutine = scheduler_get_next_goroutine(tls, &detach_me);
        if (goroutine == NULL) {
#ifdef GOO_PLATFORM_UNIX
            // Before the thread returns: no goroutine runs on it any more, so
            // no signal handler needs the stack (F1 of the Phase B review).
            goo_release_altstack(tls);
#endif
            // Shutdown, or a spare that retires: it freed its slot and
            // detaches itself, so goo_scheduler_shutdown does not join it.
            if (detach_me != NULL) {
                goo_thread_detach(detach_me);
            }
            break;
        }
        GOO_ASSERT(tls->has_token == 1);   // a worker runs goroutines only with a token
        {
            // The test hook GOO_TEST_WAKE_DELAY_NS: the window between a wake
            // and the run of the woken goroutine (see goo_test_delay_ns).
            uint64_t wake_delay = goo_test_wake_delay_ns();
            if (wake_delay != 0U) {
                goo_platform_sleep_ns(wake_delay);
            }

            // One read of the worker state (at the top of this function),
            // held across the swap. This loop never changes thread: only this
            // worker swaps back into its own sched_ctx, so the pointer stays
            // this worker's. A goroutine writes tls->reap, tls->requeue,
            // tls->park_unlock or tls->has_token through its own goo_os_tls()
            // call, and the swap's &tls->sched_ctx argument tells a reader
            // (and cppcheck, which reported each repeated goo_os_tls()->reap
            // read as "always false") that the call can change the struct.
            GOO_ASSERT(tls->current == NULL);
            GOO_ASSERT((tls->reap == NULL) && (tls->requeue == NULL) && (tls->park_unlock == NULL));
            // Before each swap-in. A goroutine reaches the ready queue only
            // READY, and only after its last worker saved its context and
            // cleared on_cpu. on_cpu == 1 here is a second worker about to
            // run a context that is not saved yet: the double run (risk 1).
            GOO_ASSERT(goroutine->state == GOO_GOROUTINE_READY);
            GOO_ASSERT(atomic_load_explicit(&goroutine->on_cpu, memory_order_relaxed) == 0);
            atomic_store_explicit(&goroutine->on_cpu, 1, memory_order_relaxed);
            tls->current = goroutine;
            goroutine->state = GOO_GOROUTINE_RUNNING;

            goo_mutex_lock(g_scheduler->scheduler_mutex);
            g_scheduler->stats.context_switches++;
            goo_mutex_unlock(g_scheduler->scheduler_mutex);

#ifdef GOO_PLATFORM_UNIX
#ifdef __clang__ // gcc has no "clang diagnostic" pragma
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
            // Return to THIS worker's scheduler context when the goroutine
            // exits, yields or parks.
            goroutine->context.uc_link = &tls->sched_ctx;
            if (swapcontext(&tls->sched_ctx, &goroutine->context) == -1) {
                goo_panic("Failed to switch to goroutine");
            }
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#endif

            // Back on this worker's own stack, and the goroutine's context is
            // saved. The three dispositions are exclusive: reap (it exited),
            // requeue (it yielded) or park_unlock (it parked). The check is
            // "at most one" (plan Task B2), so that the EARLY_UNLOCK self-test
            // mutant, which clears park_unlock itself, is caught by the
            // on_cpu checks it exists to test and not by this count.
            goo_goroutine_t* reap = tls->reap;
            const goo_goroutine_t* requeue = tls->requeue;
            goo_mutex_t* park_lk = tls->park_unlock;
            int dispositions = 0;
            if (reap != NULL) {
                GOO_ASSERT(reap == goroutine);
                dispositions++;
            }
            if (requeue != NULL) {
                GOO_ASSERT(requeue == goroutine);
                dispositions++;
            }
            if (park_lk != NULL) {
                dispositions++;
            }
            GOO_ASSERT(dispositions <= 1);
            tls->current = NULL;
            // In this order: on_cpu, then the deferred unlock, then reap, then
            // requeue. on_cpu goes to 0 before any other worker can reach the
            // goroutine: a parked one through the lock released next, a
            // yielded one through the ready queue below.
            atomic_store_explicit(&goroutine->on_cpu, 0, memory_order_relaxed);
            if (park_lk != NULL) {
                // The deferred unlock (design 4a, step 4). The goroutine locked
                // park_lk on THIS thread, so this unlock is legal for a POSIX
                // mutex. After it a waker can make the goroutine ready, and
                // another worker can run it: do not touch `goroutine` again.
                goo_mutex_unlock(park_lk);
                tls->park_unlock = NULL;
            }
            // A DONE goroutine is never re-enqueued, so tls->reap is ours alone.
            if (reap != NULL) {
                goo_stack_free(reap);
                goo_free(reap->qir_state);   // NULL for almost every goroutine
                goo_free(reap);
                tls->reap = NULL;
            }
            // A yielded goroutine is published to the ready queue ONLY here —
            // after swapcontext has fully saved its context — so no other worker
            // can swap into a half-saved context. A goroutine that left
            // goo_sched_exit_blocking with no token comes here too, and this
            // worker then has no token.
            if (requeue != NULL) {
                scheduler_requeue(tls);
            }
        }
        // The idle wait and the token wait are inside
        // scheduler_get_next_goroutine. (Deadlock detection happens at channel
        // block points and in goo_scheduler_wait, not here.)
        
        goo_mutex_lock(g_scheduler->scheduler_mutex);
        g_scheduler->stats.scheduler_cycles++;
        goo_mutex_unlock(g_scheduler->scheduler_mutex);
    }
    
    return NULL;
}

// A worker without a token may retire when more workers exist than tokens.
// The signature stays on ONE line: the park-handoff self-test edits it.
static int spare_may_retire_locked(void) {
    return (g_scheduler->nthreads > g_scheduler->gomaxprocs) ? 1 : 0;
}

#ifdef GOO_PLATFORM_UNIX
// The retire of a spare, under the scheduler mutex: the slot is free again,
// and the caller detaches the returned handle after it releases the mutex.
static goo_thread_t* worker_retire_locked(const goo_worker_tls_t* tls) {
    const int slot = tls->slot;
    GOO_ASSERT((slot >= 0) && (slot < GOO_MAX_THREADS));
    GOO_ASSERT(g_worker_slots[slot].state == GOO_SLOT_ATTACHED);
    goo_thread_t* handle = g_worker_slots[slot].handle;
    GOO_ASSERT(handle != NULL);
    g_worker_slots[slot].handle = NULL;
    g_worker_slots[slot].state = GOO_SLOT_FREE;
    g_scheduler->nthreads--;
    GOO_ASSERT(g_scheduler->nthreads >= g_scheduler->gomaxprocs);
    return handle;
}
#endif

// The next goroutine for this worker, popped while the worker holds a token.
// Returns NULL when the worker must stop: at shutdown, or a spare that
// retires, which sets *detach_me to its own handle. The waits:
//   - no token: take a free one, or wait on token_cond with a deadline of
//     GOO_SPARE_IDLE_NS, and retire at the deadline if spare_may_retire_locked;
//   - a token and an empty ready queue: wait on idle_cond.
// The check and the wait share the scheduler mutex, and a pusher pushes and
// kicks under it, so no wake is lost. A spurious wake goes back to the checks.
static goo_goroutine_t* scheduler_get_next_goroutine(goo_worker_tls_t* tls, goo_thread_t** detach_me) {
    GOO_ASSERT((tls != NULL) && (detach_me != NULL));
    goo_mutex_t* mu = g_scheduler->scheduler_mutex;
    goo_goroutine_t* goroutine = NULL;
    int spare_waiting = 0;
    uint64_t spare_deadline_ns = 0;
    int stop = 0;
    goo_mutex_lock(mu);
    while (stop == 0) {
        if (g_scheduler->running == 0) {
            stop = 1;
        } else if (tls->has_token == 0) {
            const uint64_t now_ns = goo_platform_time_ns();
            if (g_scheduler->tokens_free > 0) {
                g_scheduler->tokens_free--;
                tls->has_token = 1;
                spare_waiting = 0;
            } else if ((spare_waiting != 0) && (now_ns >= spare_deadline_ns) &&
                       (spare_may_retire_locked() != 0)) {
#ifdef GOO_PLATFORM_UNIX
                *detach_me = worker_retire_locked(tls);
#endif
                stop = 1;
            } else {
                if ((spare_waiting == 0) || (now_ns >= spare_deadline_ns)) {
                    spare_waiting = 1;   // a new wait, or no excess thread yet
                    spare_deadline_ns = now_ns + GOO_SPARE_IDLE_NS;
                }
                g_scheduler->nspare_wait++;
                (void)goo_cond_timedwait(g_scheduler->token_cond, mu, spare_deadline_ns);
                g_scheduler->nspare_wait--;
                if (g_scheduler->spare_signals > 0) {
                    g_scheduler->spare_signals--;
                }
            }
        } else if (g_scheduler->ready_queue != NULL) {
            goroutine = ready_pop_locked();
            stop = 1;
        } else {
            g_scheduler->nidle++;
            goo_cond_wait(g_scheduler->idle_cond, mu);
            g_scheduler->nidle--;
            if (g_scheduler->idle_signals > 0) {
                g_scheduler->idle_signals--;
            }
        }
    }
    GOO_ASSERT((g_scheduler->nidle >= 0) && (g_scheduler->nspare_wait >= 0));
    GOO_ASSERT((goroutine == NULL) || (tls->has_token == 1));
    goo_mutex_unlock(mu);
    return goroutine;
}

static void scheduler_add_goroutine(goo_goroutine_t* goroutine) {
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    ready_push_locked(goroutine);
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
}

static void scheduler_requeue(goo_worker_tls_t* tls) {
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    if (tls->requeue_returned != 0) {
        ready_push_returned_locked(tls->requeue);
    } else {
        ready_push_locked(tls->requeue);
    }
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    tls->requeue = NULL;
    tls->requeue_returned = 0;
}
