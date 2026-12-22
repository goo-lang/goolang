// deadlock-poll-probe: a real deadlock must abort THROUGH THE POLL LOOP.
//
// WHY THIS EXISTS, and what no other gate reaches. The 2026-09-02 review of
// the detector rewrite (task 8) found that nothing in the tree exercised
// goo_scheduler_wait's poll loop, its `all_asleep` conjunction, or its
// GOO_DEADLOCK_POLL_STREAK threshold:
//
//   - //tests/probes:deadlock_probe (examples/deadlock_probe.goo) blocks MAIN on an empty
//     channel with no goroutine alive, so it aborts inside
//     the main instant check (sched_main_instant_check_locked). The poll loop never
//     runs.
//   - false-deadlock-probe requires the absence of an abort, so it proves the
//     count can stay BELOW num_goroutines. It cannot show the abort fires.
//
// So the positive control for the poll loop was missing, and the threshold of
// 3 that task 8 chose was unmeasured in C. This test is that control.
//
// THE SHAPE. Two goroutines park on the recv side of an unbuffered channel
// that nobody will ever send to. main spawns them and calls
// goo_scheduler_wait. Once both are parked:
//
//   blocked_goroutines == 2 == num_goroutines, and ready_queue == NULL
//
// and no waker exists, so the equality is permanent. The streak reaches
// GOO_DEADLOCK_POLL_STREAK and goo_deadlock_abort() runs: exit 2 with Go's
// message on stderr.
//
// WHICH ABORT SITE. main never blocks on a channel, so it never runs the
// main instant check; the two goroutines take the goroutine path of
// goo_sched_wait_on, which has no abort. goo_scheduler_wait holds the only abort this
// program can reach. scripts/deadlock_poll_probe.sh --self-test proves that
// claim rather than asserting it: with the threshold raised past the timeout
// the SAME program hangs, which no other abort site would allow.
//
// GREEN: exit 2 and "fatal error: all goroutines are asleep - deadlock!".
// RED (threshold unreachable, or the count wrong): goo_scheduler_wait spins
// for ever and the probe's timeout fires.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include <stdio.h>
#include <string.h>

#define PARKERS 2

// The shape comes from argv[1] (Task B4 of the parking plan, design 6.8):
//   chan   two goroutines receive on an unbuffered channel with no sender
//          (the default, and the original shape of this gate)
//   wg     two goroutines Wait on a WaitGroup with counter 1, and nobody
//          calls Done. Wait is a counted list wait since Task B4
//   mutex  main locks a sync.Mutex and never unlocks it, and two goroutines
//          Lock. Mutex.Lock is a counted list wait since Task B4
static goo_channel_t* g_ch;
static void* g_wg_slot;
static void* g_mx_slot;

// Parks on recv_waiters for ever: the channel is unbuffered and nothing sends.
static void parker(void* arg) {
    (void)arg;
    int got = 0;
    goo_chan_recv(g_ch, &got);
    // Unreachable in a correct run. If a lost wakeup ever delivers here, say
    // so on stdout: the probe asserts stdout is empty.
    printf("deadlock_poll_test: a parked goroutine woke with %d\n", got);
}

static void wg_parker(void* arg) {
    (void)arg;
    goo_sync_wg_wait(&g_wg_slot);
    printf("deadlock_poll_test: a goroutine left WaitGroup.Wait\n");
}

static void mutex_parker(void* arg) {
    (void)arg;
    goo_sync_mutex_lock(&g_mx_slot);
    printf("deadlock_poll_test: a goroutine took the held Mutex\n");
}

int main(int argc, char** argv) {
    const char* shape = (argc > 1) ? argv[1] : "chan";
    void (*body)(void*) = NULL;
    goo_scheduler_init(4);
    if (strcmp(shape, "chan") == 0) {
        g_ch = goo_make_chan(sizeof(int), 0);   // UNBUFFERED, and no sender exists
        body = parker;
    } else if (strcmp(shape, "wg") == 0) {
        goo_sync_wg_add(&g_wg_slot, 1);         // counter 1 and nobody calls Done
        body = wg_parker;
    } else if (strcmp(shape, "mutex") == 0) {
        goo_sync_mutex_lock(&g_mx_slot);        // main holds it for ever
        body = mutex_parker;
    } else {
        fprintf(stderr, "deadlock_poll_test: unknown shape %s\n", shape);
        return 3;
    }

    for (int i = 0; i < PARKERS; i++) {
        goo_go(body, NULL);
    }

    goo_scheduler_wait();   // the poll loop lives here, and must not return

    fprintf(stderr,
            "deadlock_poll_test: goo_scheduler_wait returned with %d parked "
            "goroutines. The detector did not fire.\n", PARKERS);
    return 1;
}
