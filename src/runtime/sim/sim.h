/* src/runtime/sim/sim.h — the deterministic simulator's scheduler, virtual clock
 * and trace ring (spec: docs/superpowers/specs/2026-09-03-deterministic-
 * simulation-design.md, section 6). Every simulated OS thread is a ucontext
 * coroutine on ONE real thread; every seam call ends in sim_yield_point(),
 * where a seeded xorshift64* picks the next runnable coroutine. All storage
 * is static and sized by the constants below: nothing is allocated after
 * sim_init(), except the one mapping of the guard-paged coroutine stacks (see
 * sim_thread_t). */
#ifndef GOO_SIM_H
#define GOO_SIM_H
#include <stddef.h>
#include <stdint.h>
#include <ucontext.h>

#include "sim_faults.h"
#include "goo_os.h"         /* goo_worker_tls_t: each coroutine holds its own copy */

/* GOO_MAX_THREADS (400: 16 workers, and a spare for each goroutine that waits
 * in a foreign call) + main + the timer thread. */
#define SIM_THREADS_MAX    402u
#define SIM_STACK_BYTES    262144u
#define SIM_WAITERS_MAX    402u
/* Live mutexes. The scheduler mutex plus one per channel, and codegen frees
 * no channel, so a program that makes many channels holds many mutexes. The
 * sim build of the heaviest program (fanin_stress) needs about 129; 16,384
 * is a power of two that leaves headroom for programs not yet written.
 * History: 64 until Task 7 fix round 1, because the full fanin_stress (8,001
 * mutexes) stopped at limit-mutexes in batch 64. */
#define SIM_MUTEXES_MAX    16384u
/* Mutexes freed over a run. A freed mutex keeps its storage (sim_os.c), so
 * the count bounds that memory: about 16,384 times sizeof(goo_mutex_t).
 * The next free past it is the verdict limit-freed-mutexes. */
#define SIM_QUARANTINE_MAX 16384u
#define SIM_TRACE_ENTRIES  65536u
#define SIM_EVENTS_MAX     4096u    /* sim_trace_event */
/* The simulated worker count: GOO_SIM_WORKERS, within these bounds. */
#define SIM_WORKERS_DEFAULT 8
#define SIM_FAULT_ONE_IN    64u
#define SIM_WORKERS_MIN     1
#define SIM_WORKERS_MAX     16

/* Seeded preemption (spec section 6, "Seeded preemption"): at each
 * scheduling decision the seed deschedules the picked coroutine with
 * probability ppm / SIM_PPM_ONE, for a log-uniform d: an exponent e uniform
 * in [SIM_PREEMPT_EXPONENT_MIN, SIM_PREEMPT_EXPONENT_MAX], then d uniform in
 * [2^e, 2^(e+1)) ns, so about 1 us to 16.8 ms. Fixed by the Task 6a brief
 * before any measurement. SIM_PREEMPT_NS_MAX is written out, not derived
 * from the exponent, so that a raised exponent trips the bound assertion
 * at run time instead of moving the bound with it. */
#define SIM_PPM_ONE               1000000u
#define SIM_PREEMPT_PPM_DEFAULT   15625u    /* 1 in 64 decisions; GOO_SIM_PREEMPT_PPM=0 is off */
#define SIM_PREEMPT_EXPONENT_MIN  10u
#define SIM_PREEMPT_EXPONENT_MAX  23u
#define SIM_PREEMPT_NS_MAX        16777215u /* 2^(SIM_PREEMPT_EXPONENT_MAX + 1) - 1 */
/* With the model on (ppm > 0) each scheduling decision costs this much
 * virtual time, and every sleeper due by then is runnable before the pick.
 * Without it a coroutine that spins through seam calls holds the clock
 * still, and a sleeper or a preempted coroutine never resumes (fix round 1,
 * I1). Off at ppm 0, so a ppm-0 trace keeps its pre-model bytes. */
#define SIM_STEP_COST_NS          1000u

enum sim_verdict {
    SIM_PASS = 0, SIM_DEADLOCK = 10, SIM_INVARIANT = 11,
    SIM_STEP_LIMIT = 12, SIM_TIME_LIMIT = 13, SIM_REPLAY_MISMATCH = 14, SIM_LIMIT = 15,
    SIM_STOPPED = SIM_STOPPED_CODE,   /* disk_stop.h: the driver starts the program again */
};
/* The detail of a SIM_DEADLOCK that the runtime reported (goo_deadlock_abort).
 * A deadlock that the simulator found has the name of the last decision. */
#define SIM_DETAIL_RUNTIME_DEADLOCK "runtime-detector"
/* SIM_WAIT_PEER: a wait for the simulated network (sim_far.c). */
enum sim_state {
    SIM_RUNNABLE, SIM_WAIT_COND, SIM_WAIT_MUTEX, SIM_WAIT_JOIN, SIM_WAIT_PEER, SIM_SLEEP, SIM_EXITED,
};

typedef struct sim_thread {
    ucontext_t       ctx;
    enum sim_state   state;
    uint32_t         id;
    const void*      wait_on;        /* the cond, mutex, or thread it waits for */
    uint64_t         wake_at_ns;     /* SIM_SLEEP, or a wait state with a deadline (sim_block_until); 0 = none */
    uint32_t         released;       /* sim_thread_release: a new thread can take the place after the exit */
    uint32_t         timed_out;      /* set when a clock advance ended a timed block */
    void*          (*func)(void*);
    void*            arg;
    void*            result;
    /* The top of this coroutine's stack: SIM_STACK_BYTES (256 KiB, for every
     * coroutine, main included; production main has 8 MiB) above one
     * PROT_NONE guard page. An overflow faults on the guard page (SIGSEGV,
     * exit 139) where an array inside this struct would overwrite the thread
     * table. Every stack lies in ONE mapping (sim_sched.c, stacks_map). */
    unsigned char*   stack;
    goo_worker_tls_t tls;            /* goo_os_tls() of this coroutine; zeroed at spawn */
} sim_thread_t;

/* trace_dir must be non-NULL and shorter than 256 bytes; the trace goes to
 * <trace_dir>/<seed>.trace. preempt_ppm is at most SIM_PPM_ONE; 0 turns the
 * preemption model off, and then the run draws exactly the random numbers
 * it drew before the model existed. */
void      sim_init(uint64_t seed, uint64_t step_limit, uint64_t time_limit_ns,
                   uint32_t preempt_ppm, const char* trace_dir);
/* Returns the new thread's id. A full table is the verdict SIM_LIMIT
 * ("limit-threads"): sim_exit_with, never a return. A new thread takes
 * the place of one that ended only after sim_thread_release, so an exited thread's
 * result stays readable for a join. */
uint32_t  sim_thread_spawn(void* (*func)(void*), void* arg);
/* The threads that have not ended, coroutine 0 included. */
/* Nobody asks for `id` again (a detach), so its place in the table is free when
 * the thread has ended. Before or after the end. */
void      sim_thread_release(uint32_t id);
uint32_t  sim_threads_live(void);
/* The threads that wait in the state `why` with no deadline. */
uint32_t  sim_threads_waiting(enum sim_state why);
sim_thread_t* sim_current(void);
void      sim_yield_point(const char* what);      /* the scheduling point; every seam call ends here */
void      sim_block(enum sim_state why, const void* on);   /* park the current thread, then switch */
uint32_t  sim_wake_one(const void* on, enum sim_state why);   /* seed-chosen waiter; returns count woken (0 or 1) */
uint32_t  sim_wake_all(const void* on, enum sim_state why);
/* A timed park: like sim_block, with a deadline on the virtual clock.
 * Returns 1 if the clock reached deadline_ns with no wake, 0 if a
 * sim_wake_one or sim_wake_all on `on` came first. A deadline at or before
 * now returns 1 after one scheduling point. */
uint32_t  sim_block_until(enum sim_state why, const void* on, uint64_t deadline_ns);
void      sim_sleep_until(uint64_t wake_at_ns);
uint64_t  sim_now_ns(void);
uint32_t  sim_random_below(uint32_t n);          /* seeded; n > 0 */
/* Log-uniform, from 2^exponent_min to 2^(exponent_max + 1): two draws. Short times and
 * long ones are both common. */
uint64_t  sim_random_ns(uint32_t exponent_min, uint32_t exponent_max);
/* The same xorshift64* stream as sim_random_below: one draw is one step in
 * the scheduling sequence, so a seed fixes the program's randomness too. */
uint64_t  sim_random_u64(void);
/* `start` counts the starts of the program for one seed, from 0. Each start has its own
 * random numbers. `name` is a part of the name of the trace file, or nullptr:
 * <trace_dir>/<seed>.<name>.trace. Once per process, before sim_init. */
void      sim_set_start(uint32_t start, const char* name);
/* The faults of the run, one bit for each sim_fault_t (sim_faults.h). Once per
 * process, before sim_init. The trace header names them. */
void      sim_set_faults(uint32_t set);
bool      sim_fault_on(sim_fault_t fault);
/* True in 1 call of SIM_FAULT_ONE_IN, from the seed. A fault that is off draws
 * nothing, so a run without it keeps its schedule. */
bool      sim_fault_draw(sim_fault_t fault);
/* One trace record (name, a, b). It takes no step and moves no thread. The
 * ring keeps the last SIM_TRACE_ENTRIES records. */
void      sim_trace_note(const char* what, uint64_t a, uint64_t b);
/* A note that the trace file keeps when the ring drops it: the last
 * SIM_EVENTS_MAX of them. For the rare record that explains a verdict, such as
 * a message that a close lost long before the end of the run. */
void      sim_trace_event(const char* what, uint64_t a, uint64_t b);
/* FNV-1a 64 over the bytes of EVERY record at the moment it is recorded, so
 * it covers records that the ring later drops. The header prints it. */
uint64_t  sim_trace_hash(void);
/* `hook` runs one time, when sim_exit_with starts and before it writes the
 * trace. A model says there what its threads wait for: the notes of the waits
 * themselves can be gone from the ring. One hook per process. */
void      sim_at_verdict(void (*hook)(void));
/* `hook` runs when the program ended with status 0, on a coroutine, before the trace. It can
 * end the run with another verdict. One hook per process. */
void      sim_at_success(void (*hook)(void));
/* Flushes stdio, writes the trace, then _exit: a verdict never runs the
 * atexit handlers, but the program's output survives it. */
[[noreturn]] void sim_exit_with(enum sim_verdict verdict, const char* detail);
void      sim_run_until_done(void);              /* Task 5's main loop: returns when every thread exited */
/* The program's main returned status. Ends the process the way C does,
 * exit(status) on the calling coroutine, so the program's atexit handlers
 * and the stdio flush run where a seam call is legal, never on the real
 * thread. The trace header names verdict=pass for 0, program-exit for any
 * other status. Call only from a coroutine. */
[[noreturn]] void sim_exit_program(int status);

/* src/runtime/sim/sim_os.c, the seam over this scheduler. Faults are off until
 * this call turns one on; sim_main.c reads them from the environment. */
void      sim_os_set_faults(bool spurious_wake, bool thread_create_eagain);
/* The simulated scheduler's worker count, 1..16, default 8 (it does not read
 * GOMAXPROCS, so a seed means the same on every machine). sim_main.c sets it
 * from GOO_SIM_WORKERS before the first seam call. */
void      sim_os_set_workers(int workers);

/* src/runtime/sim/sim_disk.c: the program can stop, for the faults SIM_STOP_FAULTS. See
 * disk_stop_begin in disk_stop.h. Once per process, after sim_init. */
void      sim_disk_begin(const char* image, uint32_t start, uint64_t stop_at);
#endif
