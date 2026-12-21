/*
 * deadlock_detector.pml — a Promela model of the Goo runtime's deadlock
 * detector. ONE file, THREE protocols, selected by FIX:
 *
 *   FIX = 0   the detector AS IT IS TODAY (2026-09-02, branch
 *             build/bazel-phase4-probes). Task 5 proved it aborts a live
 *             program for every finite threshold.
 *   FIX = 1   the CORRECTED protocol. The blocked count is a SET of parked
 *             goroutines, not a count of block_begin calls. Every wake is a
 *             BROADCAST, so the set woken is the whole waiter set, and the
 *             broadcaster removes exactly that set from the blocked set, under
 *             the scheduler mutex. goo_sched_block_end no longer touches the
 *             count.
 *
 *             The broadcast is not decoration. pthread_cond_signal does not
 *             say WHICH waiter the OS woke, so no signal site can pair itself
 *             with the removal of one named waiter. See do_send.
 *
 *   FIX = 2   PARKING with a pool of W run tokens (goroutine parking design,
 *             docs/superpowers/specs/2026-11-25-goroutine-parking-design.md,
 *             section 4d). A goroutine that waits gives its worker back: in ONE
 *             atomic step it joins the blocked set, sets G_WAITING, returns
 *             its run token and releases the channel mutex (the C saves its
 *             context and the WORKER unlocks the wait-list lock afterwards;
 *             the model has no context, so these are one step; register_self
 *             says why the registration is in the step too). The waker walks a waiter
 *             LIST under the scheduler mutex, and for each waiter it clears
 *             the blocked-set bit, decrements the count, sets G_READY and
 *             pushes it to the ready queue, all in one step. A goroutine needs
 *             a token to leave G_READY, and returns it when it parks or exits.
 *             G_SIGNALLED is never used: the C has no state the detector
 *             cannot see.
 *
 * The protocols live in one file on purpose: a second file would drift. Every
 * FIX=2 line sits inside an #if FIX == 2 (or #elif), so the FIX=0 and FIX=1
 * token streams, and therefore their state vectors, do not change.
 *
 * Modelled C code
 * ---------------
 *   src/runtime/concurrency.c  goo_scheduler_wait()        (the poll loop)
 *   src/runtime/concurrency.c  goo_sched_block_begin()     (blocked_goroutines++)
 *   src/runtime/concurrency.c  goo_sched_block_end()       (blocked_goroutines--)
 *   src/runtime/concurrency.c  scheduler_get_next_goroutine() / goo_goroutine_exit()
 *   src/runtime/channels.c     goo_chan_send() / goo_chan_recv(), buffered path
 *   src/runtime/deadlock.c     goo_deadlock_abort()        (exit(2))
 *
 * The claim
 * ---------
 *   At the abort point, real_deadlock holds:
 *     every live goroutine is WAITING, none is SIGNALLED, and the ready
 *     queue is empty.
 *   assert(rd) at the abort point is the whole claim. A counterexample is an
 *   abort of a live program. The claim is the SAME for both protocols.
 *
 * Parameters (set with spin -D... -a):
 *   N          goroutines, 2..4          (default 2)
 *   K          asleep_streak threshold   (default 3; the C code uses 100)
 *   DETECTOR   1 = detector on, 0 = detector never aborts (positive control)
 *   FIX        0 = the protocol as it is, 1 = the corrected protocol,
 *              2 = parking with a token pool
 *   W          FIX=2 only, and REQUIRED there: run tokens, 1..N (GOMAXPROCS).
 *              No default on purpose: a missing W is a build failure, which
 *              the runner reports as INCONCLUSIVE, never a silent default.
 *   CAP        channel buffer capacity   (default 1)
 *   OPS        channel operations per goroutine (default 2)
 *
 * Teeth. Each of these is ONE change to the FIX=1 protocol and each must make
 * pan report an error. They exist so a reader can see the proof is not vacuous.
 *   DOUBLE_DEC 1  block_end decrements as well as the signaller. The count
 *                 then goes below zero. FIX=1 only.
 *   BCAST_ONE  1  a broadcast decrements by ONE however many waiters it woke,
 *                 instead of by the number woken. FIX=1 only.
 *
 * Teeth for FIX=2. Each is ONE change to the FIX=2 protocol and each must make
 * pan report an error. FIX=2 only; each one is refused under FIX 0 or 1.
 *   LOST_WAKE    1  after the predicate check the waiter unlocks and relocks
 *                   the channel mutex, then links and parks without a second
 *                   check. A waker in the gap finds nobody. Needs W >= 2: at
 *                   W=1 the waiter holds the only token, so no waker can run in
 *                   the gap. Expected: invalid end state (DETECTOR=0).
 *   EARLY_UNLOCK 1  the channel mutex is released one step BEFORE the park
 *                   step (register, G_WAITING, token). Needs W >= 2, for the same
 *                   reason. Expected: assertion violated parked_at_wake.
 *   WAKE_NO_PUSH 1  wake_all leaves out readyq++. The woken goroutine is
 *                   G_READY but in no ready queue. Expected: invalid end state
 *                   (DETECTOR=0).
 *   HOLD_WORKER  1  park keeps the token and the resume takes none: the waiter
 *                   holds its worker, which is the runtime before parking.
 *                   Expected at W < N: invalid end state (DETECTOR=0), the
 *                   measured starvation, by name.
 *
 * The worker pool under FIX=2 (Task B7, ruling 2 of the parking plan). The
 * workers are counters, because they are symmetric and every worker step is
 * one scheduler-mutex section: w_free (a token, awake, no goroutine), w_idle
 * (a token, asleep on idle_cond), w_spare (no token, asleep on token_cond),
 * w_spare_up (no token, awake), and tokens_free (tokens that no worker holds).
 * A goroutine leaves G_READY only on a w_free worker. kick() is the one wake
 * rule of the C with TWO condvars: after each push, wake an idle worker if one
 * sleeps; else, if a token is free, wake a spare or start one. It asserts I-H.
 * The process Pool takes the worker steps: sleep on an empty queue, take a
 * free token, wait for one, or retire past GOO_SPARE_IDLE_NS.
 *   FOREIGN    n  goroutine 0 makes n foreign blocking calls
 *                 (goo_sched_enter_blocking / goo_sched_exit_blocking), one
 *                 before each of its first n channel operations. Default 0.
 *   FOREIGN_ALL 1 every goroutine, not only goroutine 0, makes the FOREIGN
 *                 calls. Default 0.
 *   ONE_COND   1  TEETH mutant: idle and spare workers share ONE condvar, and
 *                 a signal wakes a spare first (POSIX lets it wake any
 *                 waiter). The spare finds no token and waits again, while
 *                 a worker with a token sleeps beside a non-empty queue.
 *                 Needs FOREIGN. Expected: invalid end state (DETECTOR=0)
 *                 at N=4 W=1 FOREIGN=2 FOREIGN_ALL=1. (With the burst rule
 *                 of the kick, goroutine 0 alone no longer reaches it.)
 *
 * Under FIX=2 with DETECTOR=0, Main is ONE blocking guard (every goroutine
 * done and the ready queue empty) instead of a poll loop. A polling Main never
 * stops, so a stuck program would be a cycle and never an invalid end state.
 * A blocking Main turns a stuck program into pan's "invalid end state".
 *
 * Spurious wakeups.
 *   SPURIOUS   1  pthread_cond_wait may return with no signal, which POSIX
 *                 permits. Every wait in channels.c sits inside a while loop
 *                 that re-checks the predicate and waits again (channels.c:280,
 *                 :336, :359, :425, :484), so the model re-checks too.
 *   END_UNREG  1  block_end unregisters this goroutine IF it is still in the
 *                 set. This is the amendment a spurious wakeup needs; with
 *                 SPURIOUS=0 it is dead code, and the SPURIOUS=0 runs prove
 *                 that with assert(counted[_pid] == 0) inside block_end.
 *   SPURIOUS is refused under FIX=2: a park has no spurious return, because
 *   only a waker sets G_READY.
 *
 * Goroutine i sends when i is even and receives when i is odd.
 */

#ifndef N
#define N 2
#endif

#ifndef K
#define K 3
#endif

#ifndef DETECTOR
#define DETECTOR 1
#endif

#ifndef FIX
#define FIX 0
#endif

#ifndef DOUBLE_DEC
#define DOUBLE_DEC 0
#endif

#ifndef BCAST_ONE
#define BCAST_ONE 0
#endif

#ifndef SPURIOUS
#define SPURIOUS 0
#endif

#ifndef END_UNREG
#define END_UNREG 0
#endif

#ifndef CAP
#define CAP 1
#endif

#ifndef OPS
#define OPS 2
#endif

#ifndef LOST_WAKE
#define LOST_WAKE 0
#endif

#ifndef EARLY_UNLOCK
#define EARLY_UNLOCK 0
#endif

#ifndef WAKE_NO_PUSH
#define WAKE_NO_PUSH 0
#endif

#ifndef HOLD_WORKER
#define HOLD_WORKER 0
#endif

#ifndef FOREIGN
#define FOREIGN 0
#endif

#ifndef ONE_COND
#define ONE_COND 0
#endif

#ifndef FOREIGN_ALL
#define FOREIGN_ALL 0
#endif

/* A define that the selected protocol does not read would give a row that
 * names a mutant and tests none, so each such pairing is a build failure. */
#if FIX == 2
#ifndef W
#error "FIX=2 needs W, the number of run tokens: pass -DW=<1..N>"
#endif
#if W < 1 || W > N
#error "FIX=2 needs 1 <= W <= N"
#endif
#if SPURIOUS
#error "SPURIOUS is refused under FIX=2: a park has no spurious return"
#endif
#if BCAST_ONE
#error "BCAST_ONE is a FIX=1 mutant: FIX=2 has no cond_broadcast"
#endif
#if ONE_COND && !FOREIGN
#error "ONE_COND needs FOREIGN: without a foreign call no worker waits for a token"
#endif
#else
#if LOST_WAKE || EARLY_UNLOCK || WAKE_NO_PUSH || HOLD_WORKER
#error "LOST_WAKE, EARLY_UNLOCK, WAKE_NO_PUSH and HOLD_WORKER are FIX=2 mutants"
#endif
#if FOREIGN || ONE_COND || FOREIGN_ALL
#error "FOREIGN, FOREIGN_ALL and ONE_COND are FIX=2 parameters"
#endif
#endif

/* Goroutine states. G_SIGNALLED has no counterpart in the C code: it is the
 * pthread condvar state "signalled, has not yet reacquired the channel mutex
 * and returned from pthread_cond_wait". The C code cannot see it, and that is
 * the point of the model. */
#define G_READY     0   /* in ready_queue, no worker has popped it yet */
#define G_RUNNING   1
#define G_WAITING   2   /* parked in pthread_cond_wait, not signalled */
#define G_SIGNALLED 3   /* signalled, not yet running */
#define G_DONE      4

#define CV_NOT_FULL  0
#define CV_NOT_EMPTY 1

/* ---- shared state ---- */

byte gstate[N];         /* goroutine->state, plus the condvar-internal G_SIGNALLED */
bit  wcv[N];            /* which condvar a G_WAITING goroutine parks on */

byte nlive   = N;       /* g_scheduler->stats.num_goroutines */
byte nblocked = 0;      /* g_scheduler->deadlock_detector.blocked_goroutines */
byte readyq  = N;       /* length of g_scheduler->ready_queue; 0 means NULL */
byte chan_len = 0;      /* ch->length */

bit chmx  = 0;          /* ch->mutex */
bit schmx = 0;          /* g_scheduler->scheduler_mutex */

bit main_in_wait = 0;   /* deadlock_detector.main_in_wait; the C never reads it */
bit prog_exit = 0;      /* goo_deadlock_abort() -> exit(2) kills every thread */

#if FIX
/* FIX=1 only. counted[i] is goroutine i's membership of the blocked SET, and
 * nblocked is the size of that set. The C has no such array today. The fix
 * needs one bit for each goroutine AND a waiter LIST on each condvar: the
 * broadcaster must clear the bit of each waiter it wakes, and a bare waiter
 * COUNT does not give it their identities. See the README section "The
 * C-level fix", finding 2. This array does not exist under FIX=0, so the
 * FIX=0 state vector is byte for byte the one task 5 measured. */
bit counted[N];
#endif

#if FIX == 2
/* FIX=2 only. tokens is the pool of run tokens (GOMAXPROCS): a goroutine needs
 * one to leave G_READY. linked[i] is goroutine i's node on the waiter list of
 * condvar wcv[i]; the waker walks the list, not gstate (ruling 2).
 * parked_at_wake is scratch for the wake-time assertion, named so that pan
 * prints "assertion violated parked_at_wake"; it is reset to 0 in the same
 * step, so the state vector carries no residue. */
bit  linked[N];
bit  parked_at_wake = 0;
/* The worker pool (see the header). At init the runtime starts W workers and
 * each one takes a token, so every token is held and every worker is free.
 * MAXT is GOO_MAX_THREADS for the model: one spare for each foreign call is
 * the most that can exist, so the bound is never the reason a row passes. */
#define MAXT (W + FOREIGN)
byte tokens_free = 0;
byte w_free = W;
byte w_idle = 0;
byte w_spare = 0;
byte w_spare_up = 0;
byte nthreads = W;
byte nblocking = 0;
bit  sg_k = 0;          /* scratch for kick(): 1 = a worker was woken or started */
#endif

/* scratch for the condvar inlines; always reset to 0 so the state vector
 * carries no residue */
byte sg_i = 0;
byte sg_n = 0;
byte sg_t = 0;
byte sg_c = 0;

/* ---- mutexes ---- */

inline lock(m)   { atomic { m == 0 -> m = 1 } }
inline unlock(m) { m = 0 }

/* ---- the scheduler-mutex block accounting ----
 *
 * goo_sched_block_begin(): the caller holds the CHANNEL mutex, takes the
 * SCHEDULER mutex, increments, releases the scheduler mutex. Lock order is
 * channel-then-scheduler. main takes the scheduler mutex only, so it can
 * observe the incremented counter while the caller still holds the channel
 * mutex and has not yet parked.
 *
 * FIX=0 keeps that as a TALLY of block_begin calls, which is what the C ships
 * and what task 5 broke. FIX=1 makes nblocked the SIZE OF THE SET counted[],
 * and moves the removal to the signaller. Both use the same lock and the same
 * order; only the arithmetic and the place of the decrement differ.
 */
#if FIX

/* FIX=1: registering is IDEMPOTENT. The count is the size of the blocked set,
 * so a second call with the bit already set adds nothing. Without this a
 * spurious return that re-waits would count the same goroutine twice. */
inline block_begin() {
    atomic { schmx == 0 -> schmx = 1;
             if
             :: counted[_pid] == 0 -> counted[_pid] = 1; nblocked++
             :: else -> skip
             fi;
             schmx = 0 }
}

#if DOUBLE_DEC
/* TEETH mutant, FIX=1 only: the wake-time decrement is put back BESIDE the
 * signal-time one. Both fire for one wake, so the count goes below zero. The
 * assertion is the never-below-zero rule, and it is what must break. */
inline block_end() {
    atomic { schmx == 0 -> schmx = 1;
             assert(nblocked > 0);
             nblocked--;
             schmx = 0 }
}
#elif END_UNREG
/* The amendment a spurious wakeup needs: leave the set only if still in it.
 * This can never drive the count below zero, and it is a no-op whenever the
 * signaller got there first. */
inline block_end() {
    atomic { schmx == 0 -> schmx = 1;
             if
             :: counted[_pid] == 1 -> counted[_pid] = 0;
                                      assert(nblocked > 0);
                                      nblocked--
             :: else -> skip
             fi;
             schmx = 0 }
}
#else
/* The corrected protocol as specified: block_end does not touch the count.
 * The assertion turns "it does not need to" into a THEOREM of the model: on
 * every reachable path the signaller has already cleared this goroutine's
 * bit. Under SPURIOUS=1 that theorem is false, and this assertion says so. */
inline block_end() {
    atomic { schmx == 0 -> schmx = 1;
             assert(counted[_pid] == 0);
             schmx = 0 }
}
#endif

#else

inline block_begin() {
    atomic { schmx == 0 -> schmx = 1; nblocked++; schmx = 0 }
}

inline block_end() {
    atomic { schmx == 0 -> schmx = 1;
             if :: nblocked > 0 -> nblocked-- :: else -> skip fi;
             schmx = 0 }
}

#endif

/* ---- condition variables ---- */

/* pthread_cond_signal: wake exactly one waiter on cv, if any waits. The
 * choice of which waiter is nondeterministic. Called with the channel mutex
 * held, exactly as goo_chan_send() calls it.
 *
 * FIX=0 ONLY. Under FIX=1 do_send broadcasts instead, and nothing calls this
 * inline. The reason is at the call site: the choice of waiter here is the
 * model MAKING a choice that POSIX leaves to the OS, so a decrement paired
 * with it would assume the answer. The FIX=1 decrement lives in
 * cond_broadcast, where the set woken is the whole waiter set. */
inline cond_signal(cv) {
    atomic {
#if FIX
        /* The caller already holds the CHANNEL mutex. Take the SCHEDULER mutex
         * as well, which keeps the channel-then-scheduler order that
         * block_begin uses, so the fix adds no new lock order. Taking the lock
         * is the FIRST statement of the atomic sequence, which makes it the
         * sequence's guard: if the mutex is busy the sequence is simply not
         * enabled, so no scratch variable is ever left half written. */
        schmx == 0 -> schmx = 1;
#endif
        sg_n = 0;
        sg_i = 0;
        do
        :: sg_i < N ->
             if
             :: (gstate[sg_i] == G_WAITING && wcv[sg_i] == cv) -> sg_n++
             :: else -> skip
             fi;
             sg_i++
        :: else -> break
        od;
        if
        :: sg_n > 0 ->
             /* pthread_cond_signal does not say WHICH waiter wakes. Choose an
              * ordinal in 0 .. sg_n-1 nondeterministically. The choice loop is
              * bounded by N, so the atomic sequence always terminates. */
             sg_t = 0;
             do
             :: sg_t < sg_n - 1 -> sg_t++
             :: break
             od;
             sg_i = 0;
             sg_c = 0;
             do
             :: sg_i < N ->
                  if
                  :: (gstate[sg_i] == G_WAITING && wcv[sg_i] == cv) ->
                       if
                       :: sg_c == sg_t ->
#if FIX
                            /* the woken waiter leaves the blocked set HERE,
                             * not when it later returns from the wait */
                            assert(counted[sg_i] == 1);
                            assert(nblocked > 0);
                            counted[sg_i] = 0;
                            nblocked--;
#endif
                            gstate[sg_i] = G_SIGNALLED; sg_i = N
                       :: else -> sg_c++; sg_i++
                       fi
                  :: else -> sg_i++
                  fi
             :: else -> break
             od
        :: else -> skip
        fi;
        sg_i = 0;
        sg_n = 0;
        sg_t = 0;
        sg_c = 0
#if FIX
        ; schmx = 0
#endif
    }
}

/* pthread_cond_broadcast: wake every waiter on cv. goo_chan_recv() already
 * broadcasts not_full because two predicate classes share that condvar
 * (the comments at channels.c:466-473 and :499-504 give the reason).
 *
 * Under FIX=1 this is the ONLY wake primitive: do_send broadcasts not_empty
 * too. That is what makes the set woken equal the set unregistered.
 *
 * A broadcast can wake more than one waiter, so under FIX=1 it must decrement
 * by the NUMBER it woke. BCAST_ONE=1 is the mutant that decrements by one. */
inline cond_broadcast(cv) {
    d_step {
#if FIX
        schmx == 0 -> schmx = 1;
        sg_n = 0;
#endif
        sg_i = 0;
        do
        :: sg_i < N ->
             if
             :: (gstate[sg_i] == G_WAITING && wcv[sg_i] == cv) ->
                  gstate[sg_i] = G_SIGNALLED
#if FIX
                  ; assert(counted[sg_i] == 1);
                  counted[sg_i] = 0;
                  sg_n++
#endif
             :: else -> skip
             fi;
             sg_i++
        :: else -> break
        od;
        sg_i = 0
#if FIX
        ;
#if BCAST_ONE
        /* TEETH mutant: one decrement, however many waiters woke. */
        if
        :: sg_n > 0 -> assert(nblocked > 0); nblocked--
        :: else -> skip
        fi;
#else
        assert(nblocked >= sg_n);
        nblocked = nblocked - sg_n;
#endif
        sg_n = 0;
        schmx = 0
#endif
    }
}

/* pthread_cond_wait(cv, chmx), given that gstate[_pid] is already G_WAITING
 * and wcv[_pid] is already cv (the C sets self->state = GOO_GOROUTINE_BLOCKED
 * before it calls goo_sched_block_begin(), while it still holds the channel
 * mutex, so no signaller can run in between).
 *
 * Releasing the mutex and parking is one atomic step, as POSIX requires.
 * Coming back is TWO steps: the condvar marks the waiter G_SIGNALLED, and the
 * waiter reacquires the channel mutex only when the OS scheduler runs it.
 * Promela's interleaving gives that second step no bound, which is exactly the
 * "wake interval has no limit" the model is here to test.
 */
inline cond_wait_park() {
    unlock(chmx);
#if SPURIOUS
    /* POSIX lets pthread_cond_wait return with no signal at all. The second
     * branch is that return: the goroutine is still G_WAITING and no signaller
     * touched the blocked set. Every wait in channels.c is inside a while loop
     * that re-checks the predicate (channels.c:280, :336, :359, :425, :484),
     * so the caller re-checks and waits again. */
    if
    :: (gstate[_pid] == G_SIGNALLED || prog_exit) -> skip
    :: skip
    fi;
#else
    (gstate[_pid] == G_SIGNALLED || prog_exit);
#endif
    if
    :: prog_exit -> goto dead
    :: else -> lock(chmx)
    fi
}

#if FIX == 2
/* ---- FIX=2: park, wake, and the token pool ---- */

/* goo_sched_wake_waiters (spec 4a, "How a waker makes a goroutine ready").
 * The caller holds the channel mutex. ONE scheduler-mutex section walks the
 * whole list (ruling 1: a broadcast) and, for each node, unlinks it, takes the
 * goroutine out of the blocked set and pushes it to the ready queue. The
 * waker can find a node only while it holds the channel mutex, and the waiter
 * releases that mutex only in the park step, so every linked waiter must be
 * G_WAITING here. parked_at_wake is that claim. */
/* sched_kick_locked with the two-condvar rule. The caller holds the
 * scheduler mutex, after a push to the ready queue or a token release. */
inline kick() {
    if
#if ONE_COND
    /* TEETH mutant: one condvar for both kinds of waiter, and the signal
     * reaches a spare first. */
    :: readyq > 0 && (w_spare > 0 || w_idle > 0) ->
         if
         :: w_spare > 0 -> w_spare--; w_spare_up++
         :: else -> w_idle--; w_free++
         fi;
         sg_k = 1
#else
    :: readyq > 0 && w_idle > 0 -> w_idle--; w_free++; sg_k = 1
    :: readyq > 0 && w_idle == 0 && tokens_free > w_spare_up && w_spare > 0 ->
         w_spare--; w_spare_up++; sg_k = 1
#endif
    /* A spare that is awake (w_spare_up) takes a free token on its own, so
     * the C wakes or starts a thread only for tokens that no awake spare
     * covers (the burst rule of the B7 fix round). */
    :: readyq > 0 && w_idle == 0 && w_spare == 0 && tokens_free > w_spare_up && nthreads < MAXT ->
         nthreads++; w_spare_up++; sg_k = 1
    :: else -> skip
    fi;
    /* I-H: a ready goroutine and a free token mean that a worker was woken
     * or started, or that awake spares take every free token, or that the
     * thread bound is reached. */
    assert(!(readyq > 0 && tokens_free > 0) || sg_k == 1 || w_spare_up >= tokens_free || nthreads == MAXT);
    sg_k = 0
}

inline wake_all(cv) {
    d_step {
        schmx == 0 -> schmx = 1;
        sg_i = 0;
        do
        :: sg_i < N ->
             if
             :: (linked[sg_i] && wcv[sg_i] == cv) ->
                  parked_at_wake = (gstate[sg_i] == G_WAITING);
                  assert(parked_at_wake);
                  parked_at_wake = 0;
                  linked[sg_i] = 0;
                  assert(counted[sg_i] == 1);
                  assert(nblocked > 0);
                  counted[sg_i] = 0;
                  nblocked--;
                  gstate[sg_i] = G_READY
#if !WAKE_NO_PUSH
                  ; readyq++
#endif
                  ; kick()
             :: else -> skip
             fi;
             sg_i++
        :: else -> break
        od;
        sg_i = 0;
        schmx = 0
    }
}

/* goo_sched_block_begin under FIX=2, as a part of the park step: join the
 * blocked set. A goroutine that parks is never still counted, because only a
 * waker makes it ready and the waker removed it; the assertion says so.
 *
 * Why the registration is INSIDE the park step, where the C registers one
 * scheduler-mutex section earlier (spec 4a: goo_sched_block_begin under lk,
 * then goo_sched_park). Between those two sections the goroutine holds the
 * channel mutex, so no waker can run, and only the detector can observe the
 * state. A split model finds an abort there: the goroutine is counted and
 * G_RUNNING, so real_deadlock reads it as not waiting. That abort is correct
 * (the goroutine found its predicate false under the lock and every other
 * live goroutine is parked), and the README records the check that proves
 * it. One step closes the window to the detector and changes nothing a waker
 * can see. */
inline register_self() {
    assert(counted[_pid] == 0);
    counted[_pid] = 1;
    nblocked++
}

/* goo_sched_park (spec 4a, "The park call"). The caller holds the channel
 * mutex and is linked. ONE step: join the blocked set, G_WAITING, the token
 * back to the pool, the channel mutex released. */
inline park() {
#if EARLY_UNLOCK
    /* TEETH mutant: the mutex goes one step early, so a waker can find the
     * node while the waiter still runs. */
    unlock(chmx);
    atomic { schmx == 0 -> schmx = 1;
             register_self();
             gstate[_pid] = G_WAITING;
             w_free++;
             schmx = 0 }
#elif HOLD_WORKER
    /* TEETH mutant: the waiter keeps its token, so it keeps its worker. */
    atomic { schmx == 0 -> schmx = 1;
             register_self();
             gstate[_pid] = G_WAITING;
             schmx = 0;
             unlock(chmx) }
#else
    atomic { schmx == 0 -> schmx = 1;
             register_self();
             gstate[_pid] = G_WAITING;
             w_free++;          /* the worker, with its token, is free again */
             schmx = 0;
             unlock(chmx) }
#endif
}

/* scheduler_get_next_goroutine() with a token pool: pop the ready queue AND
 * take a token, in one scheduler-mutex section. The readyq > 0 guard is what
 * makes WAKE_NO_PUSH visible: a G_READY goroutine that nobody pushed cannot
 * be popped. prog_exit (exit(2)) lets a waiter leave with no token. */
inline take_token() {
    atomic { schmx == 0 && ((readyq > 0 && w_free > 0) || prog_exit) ->
             schmx = 1;
             if
             :: !prog_exit -> readyq--; w_free--
             :: else -> skip
             fi;
             schmx = 0 };
    if
    :: prog_exit -> goto dead
    :: else -> skip
    fi
}

/* The resume after a park. HOLD_WORKER kept its token, so it only pops. */
inline resume() {
#if HOLD_WORKER
    atomic { schmx == 0 && (readyq > 0 || prog_exit) ->
             schmx = 1;
             if
             :: !prog_exit -> readyq--
             :: else -> skip
             fi;
             schmx = 0 };
    if
    :: prog_exit -> goto dead
    :: else -> skip
    fi
#else
    take_token()
#endif
}

/* The wait in goo_chan_send / goo_chan_recv under FIX=2, entered with the
 * channel mutex held and the predicate just found true. Link under the mutex,
 * park (which registers, see register_self), wait for a waker (or exit(2)),
 * take a token, lock the mutex again, then block_end, which asserts that the
 * waker already removed this goroutine from the blocked set. The caller's
 * loop re-checks the predicate. */
inline park_wait(cv) {
#if LOST_WAKE
    /* TEETH mutant: a gap between the check and the link. */
    unlock(chmx);
    lock(chmx);
#endif
    d_step { linked[_pid] = 1; wcv[_pid] = cv };
    park();
    (gstate[_pid] == G_READY || prog_exit);
    if
    :: prog_exit -> goto dead
    :: else -> skip
    fi;
    resume();
    lock(chmx);
    block_end();
    gstate[_pid] = G_RUNNING
}

/* A foreign blocking call between goo_sched_enter_blocking and
 * goo_sched_exit_blocking (spec 4c). The enter gives the token back and
 * kicks; the call itself touches no runtime state; the exit takes a free
 * token, or requeues the goroutine and makes its thread a spare without a
 * token. The goroutine holds no lock across the call and is not counted. */
inline foreign_call() {
    d_step { schmx == 0 -> schmx = 1;
             tokens_free++;
             nblocking++;
             kick();
             schmx = 0 };
    skip;   /* the call */
    atomic { schmx == 0 -> schmx = 1;
             assert(nblocking > 0);
             nblocking--;
             if
             :: tokens_free > 0 -> tokens_free--; requeued = 0
             :: else -> gstate[_pid] = G_READY; readyq++; kick(); w_spare_up++; requeued = 1
             fi;
             schmx = 0 };
    if
    :: requeued ->
         requeued = 0;
         take_token();
         gstate[_pid] = G_RUNNING
    :: else -> skip
    fi
}

#endif

/* ---- the channel, buffered path (ch->capacity > 0), no close ---- */

inline do_send() {
    lock(chmx);
    do
    :: chan_len >= CAP ->
#if FIX == 2
         park_wait(CV_NOT_FULL)
#else
         d_step { gstate[_pid] = G_WAITING; wcv[_pid] = CV_NOT_FULL };
         block_begin();
         cond_wait_park();
         block_end();
         gstate[_pid] = G_RUNNING
#endif
    :: else -> break
    od;
    chan_len++;
#if FIX == 2
    wake_all(CV_NOT_EMPTY);
#elif FIX
    /* 2026-09-02 review, finding 1. Under FIX=1 this site BROADCASTS, where
     * the C ships a pthread_cond_signal (channels.c:325, and :356 and :543 on
     * the paths this model does not carry).
     *
     * The reason is that pthread_cond_signal gives the caller no way to learn
     * WHICH waiter the OS woke. A signal paired with "clear the bit of the one
     * waiter this will wake" assumes an answer POSIX does not give: if the C
     * clears X's bit and the OS wakes Y, then Y is awake and still registered,
     * which is the shipped defect again. A broadcast removes the question,
     * because the set woken is then the whole waiter set, which is exactly the
     * set the signaller unregisters. */
    cond_broadcast(CV_NOT_EMPTY);
#else
    cond_signal(CV_NOT_EMPTY);
#endif
    unlock(chmx)
}

inline do_recv() {
    lock(chmx);
    do
    :: chan_len == 0 ->
#if FIX == 2
         park_wait(CV_NOT_EMPTY)
#else
         d_step { gstate[_pid] = G_WAITING; wcv[_pid] = CV_NOT_EMPTY };
         block_begin();
         cond_wait_park();
         block_end();
         gstate[_pid] = G_RUNNING
#endif
    :: else -> break
    od;
    chan_len--;
#if FIX == 2
    wake_all(CV_NOT_FULL);
#else
    cond_broadcast(CV_NOT_FULL);
#endif
    unlock(chmx)
}

/* ---- the goroutines ---- */

active [N] proctype Goroutine()
{
    byte ops = 0;
#if FIX == 2
    bit requeued = 0;
#endif

    assert(_pid < N);       /* instrument check: the pid is the goroutine index */

    /* scheduler_get_next_goroutine(): pop under the scheduler mutex, then set
     * the state. Two steps, as in the C. */
#if FIX == 2
    /* FIX=2: the pop also takes a run token. */
    take_token();
#else
    atomic { schmx == 0 -> schmx = 1; readyq--; schmx = 0 };
#endif
    gstate[_pid] = G_RUNNING;

    do
    :: ops < OPS ->
#if FIX == 2 && FOREIGN
         if
         :: (FOREIGN_ALL || _pid == 0) && ops < FOREIGN -> foreign_call()
         :: else -> skip
         fi;
#endif
         if
         :: (_pid % 2) == 0 -> do_send()
         :: else -> do_recv()
         fi;
         ops++
    :: else -> break
    od;

    /* goo_goroutine_exit(): state first, then the counter under the mutex. */
    gstate[_pid] = G_DONE;
#if FIX == 2
    /* FIX=2: the exit gives the token back in the same section. */
    atomic { schmx == 0 -> schmx = 1;
             nlive--;
             w_free++;
             schmx = 0 };
#else
    atomic { schmx == 0 -> schmx = 1; nlive--; schmx = 0 };
#endif

dead:
    skip
}

/* ---- main: goo_scheduler_wait() ---- */

/* real_deadlock: every live goroutine is WAITING, none is SIGNALLED (nor
 * READY nor RUNNING), and the ready queue is empty.
 *
 * "live" is read off gstate, not off nlive: goo_goroutine_exit() sets
 * goroutine->state = DONE one step before it decrements num_goroutines, and a
 * poll that lands in that window would otherwise satisfy "every live goroutine
 * is WAITING" vacuously with every goroutine already DONE. sg_c counts the
 * goroutines that are not DONE, and the model demands at least one. That test
 * only ever makes real_deadlock HARDER to satisfy, so it strengthens the
 * claim; it never excuses an abort. */
inline compute_real_deadlock(res) {
    d_step {
        res = 1;
        sg_i = 0;
        sg_c = 0;
        do
        :: sg_i < N ->
             if
             :: gstate[sg_i] == G_DONE -> skip
             :: gstate[sg_i] == G_WAITING -> sg_c++
             :: else -> sg_c++; res = 0
             fi;
             sg_i++
        :: else -> break
        od;
        if :: readyq != 0 -> res = 0 :: else -> skip fi;
        if :: nlive  == 0 -> res = 0 :: else -> skip fi;
        if :: sg_c   == 0 -> res = 0 :: else -> skip fi;
        sg_i = 0;
        sg_c = 0
    }
}

active proctype Main()
{
    byte streak = 0;
    bit done_f = 0;
    bit all_asleep = 0;
    bit rd = 0;

    assert(_pid == N);      /* instrument check: Main is the last process */

    atomic { schmx == 0 -> schmx = 1; main_in_wait = 1; schmx = 0 };

#if FIX == 2 && !DETECTOR
    /* FIX=2 with the detector off: ONE blocking guard. Main ends only when
     * every goroutine is done, so a stuck goroutine leaves the system with no
     * executable transition, and pan reports an invalid end state. At that
     * point every token is back in the pool and nobody is counted. */
    atomic { schmx == 0 && nlive == 0 && readyq == 0 -> skip };
    assert(nblocked == 0 && nblocking == 0);
    assert(tokens_free + w_free + w_idle == W);
#else
    do
    ::  /* one poll. The 0.5 ms sleep is not modelled: time is not in the
         * model, so a poll is a step main takes whenever it is scheduled. */
        atomic {
            schmx == 0 -> schmx = 1;
            done_f = (nlive == 0 && readyq == 0);
            all_asleep = (nlive > 0 && nblocked == nlive && readyq == 0);
            /* model invariants, checked on every poll under the same mutex the
             * C reads these fields under */
            assert(nblocked <= nlive);
            assert(chan_len <= CAP);
            assert(readyq <= N);
#if FIX == 2
            assert(tokens_free <= W);
#endif
            schmx = 0
        };

        if
        :: all_asleep ->
             /* clamped so the state space stays finite when DETECTOR is 0 */
             if :: streak < K -> streak++ :: else -> skip fi
        :: else -> streak = 0
        fi;

#if DETECTOR
        if
        :: streak >= K ->
             compute_real_deadlock(rd);
             assert(rd);            /* THE CLAIM */
             prog_exit = 1;         /* goo_deadlock_abort() -> exit(2) */
             goto stopped
        :: else -> skip
        fi;
#endif

        if
        :: done_f -> break
        :: else -> skip
        fi
    od;
#endif

stopped:
    skip
}

#if FIX == 2
/* After Main, so that the goroutines keep pids 0..N-1 and Main keeps pid N. */
/* The worker steps, one scheduler-mutex section each. */
active proctype Pool()
{
end_pool:
    do
    :: atomic { schmx == 0 && w_free > 0 && readyq == 0 && !prog_exit ->
                w_free--; w_idle++ }                 /* idle wait on idle_cond */
    :: atomic { schmx == 0 && w_spare_up > 0 && tokens_free > 0 ->
                w_spare_up--; tokens_free--; w_free++ }   /* take a free token */
    :: atomic { schmx == 0 && w_spare_up > 0 && tokens_free == 0 ->
                w_spare_up--; w_spare++ }            /* wait on token_cond */
    :: atomic { schmx == 0 && w_spare > 0 && nthreads > W ->
                w_spare--; nthreads-- }              /* retire past GOO_SPARE_IDLE_NS */
    od
}
#endif
