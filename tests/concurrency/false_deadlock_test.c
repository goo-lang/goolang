// false-deadlock-probe: the deadlock detector must NOT abort a live program.
//
// WHAT THIS PINS. Before 2026-09-02 a goroutine counted as blocked from
// its registration until it returned from pthread_cond_wait AND unregistered
// itself. The interval between the wake and that return is
// scheduler latency: the OS owes no bound on it. So for EVERY finite poll
// threshold there is a live program the detector aborts, which is what the
// SPIN model in tests/models/ proves (tests/models/README.md, "The C-level
// fix"). The fix moves the unregister to the WAKE SITE, before the wake, so a
// woken goroutine leaves the blocked set at the instant its waker decides to
// wake it, not when it is next scheduled.
//
// HOW THE WINDOW IS FORCED OPEN, deterministically, on the rendezvous path:
//
//   1. The receiver goroutine parks on recv_waiters   -> blocked = 1 of 2.
//   2. The sender sleeps 1 ms, so step 1 always wins the race. It then parks
//      the value, wakes recv_waiters, and parks itself on send_waiters waiting for
//      the value to be consumed        -> blocked = 2 of 2, ready queue empty.
//   3. main, inside goo_scheduler_wait, now reads
//      blocked_goroutines == num_goroutines with nothing runnable. Under the
//      OLD accounting that is TRUE while the receiver is awake and holding
//      the channel mutex. Under the NEW accounting the sender unregistered
//      the receiver before it broadcast, so the count never reaches 2.
//   4. GOO_TEST_WAKE_DELAY_NS holds step 3 open for as long as the test asks.
//
// THE HOOK. Since goroutine parking (Task B2) the worker sleeps
// GOO_TEST_WAKE_DELAY_NS nanoseconds after it pops a goroutine from the ready
// queue and before it swaps in, when that variable is set and non-zero. That
// is the interval between the wake and the run: the woken goroutine is out of
// the blocked set and out of the ready queue, the window the old accounting
// mis-read, made long enough to measure.
// The production build REFUSES to run without it: with no delay the window is
// microseconds wide and a green result would mean nothing. The simulator build
// (GOO_SIM_BUILD) runs without it, because seeded preemption opens the window.
//
// RED (runtime before the fix, 100 ms delay): 100 polls of ~0.5 ms elapse
// inside one window, so the program dies with
//   fatal error: all goroutines are asleep - deadlock!
// and exit 2, with both goroutines alive and making progress.
// GREEN (runtime after the fix): exit 0 and the OK line below.
#define _GNU_SOURCE
#include "runtime.h"
#include "goo_os.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

// Each handover opens the window once. Four is enough to make a missed first
// window (main may not be in the poll loop yet) irrelevant, and keeps the
// green run near 4 x 2 x delay.
#define HANDOVERS 4

static goo_channel_t* g_ch;
static atomic_long g_sum;

// Long enough that the receiver is always parked on recv_waiters before the
// sender parks the value; far shorter than the wake delay, so it never
// dominates the run.
//
// Through the seam, not nanosleep: in production goo_platform_sleep_ns is
// the same nanosleep, and under tests/sim it is a sleep in VIRTUAL time.
// A direct nanosleep slept in real time under the simulator and cost no
// virtual time, so the sender never really waited for the receiver there.
static void nap_ms(long ms) {
    goo_platform_sleep_ns((uint64_t)ms * 1000000u);
}

static void sender(void* arg) {
    (void)arg;
    for (int i = 1; i <= HANDOVERS; i++) {
        nap_ms(1);            // let the receiver park first
        int v = i;
        goo_chan_send(g_ch, &v);
    }
}

static void receiver(void* arg) {
    (void)arg;
    for (int i = 0; i < HANDOVERS; i++) {
        int got = 0;
        goo_chan_recv(g_ch, &got);
        atomic_fetch_add(&g_sum, got);
    }
}

int main(void) {
    const char* delay = getenv("GOO_TEST_WAKE_DELAY_NS");
    // The refusal stays in the PRODUCTION build: there an unset hook leaves
    // the window microseconds wide, and false_deadlock_probe.sh's "never pass
    // blind" mutant needs the refusal. The SIM build (the Makefile's
    // build/sim/% rule sets GOO_SIM_BUILD) compiles it out: there seeded
    // preemption opens the window, and an unset hook is the pass bar's
    // condition (spec section 3).
#ifndef GOO_SIM_BUILD
    if (!delay || !*delay || atoll(delay) <= 0) {
        fprintf(stderr,
                "false_deadlock_test: GOO_TEST_WAKE_DELAY_NS must be set to a "
                "positive nanosecond count.\n"
                "Without it the wake-to-unregister window is microseconds wide "
                "and a pass proves nothing.\n");
        return 1;
    }
#endif
    const char* delay_label = (delay && *delay) ? delay : "unset";

    goo_scheduler_init(4);
    g_ch = goo_make_chan(sizeof(int), 0);   // UNBUFFERED: the rendezvous path
    atomic_store(&g_sum, 0);

    goo_go(receiver, NULL);
    goo_go(sender, NULL);
    goo_scheduler_wait();                   // the detector's poll loop lives here

    long expect = (long)HANDOVERS * (HANDOVERS + 1) / 2;
    long got = atomic_load(&g_sum);
    if (got != expect) {
        fprintf(stderr, "false_deadlock_test: sum=%ld expected %ld\n", got, expect);
        return 1;
    }
    printf("false-deadlock-probe OK (%d rendezvous handovers, wake delay %s ns, "
           "no abort)\n", HANDOVERS, delay_label);
    return 0;
}
