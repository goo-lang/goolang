// park-lost-wake-probe: lost-wake and wake-order shapes for goroutine parking
// (design 6.4, Review Focus items 1 and 2 of the parking plan).
//
// Usage: park_lost_wake_stress [<shape>]
// With no argument the program runs every shape in turn. The simulator gate
// (Task B6) runs that form. Shapes:
//   pingpong-unbuf, pingpong-cap1   two goroutines pass a counter back and
//                                   forth, PINGPONG_N round trips
//   fanin-unbuf, fanin-cap1         3 senders, 2 receivers, FANIN_V values,
//                                   exact sum
//   close-race                      8 receivers park on an unbuffered channel,
//                                   main closes it. Every receiver returns the
//                                   closed result (goo_chan_recv returns 0).
//                                   CLOSE_ROUNDS rounds
//   select-s1                       4 goroutines each goo_select over two
//                                   channels of capacity 1 (select-unbuf
//                                   has the unbuffered form) with no default
//                                   (timeout -1), 2
//                                   producers feed both channels, exact sum
//   select-unbuf                    Ruling 10 (Task B5). (a) 4 goroutines
//                                   each goo_select a RECEIVE over two
//                                   UNBUFFERED channels, and 2 plain senders
//                                   feed both. (b) 4 goroutines each
//                                   goo_select a SEND to one unbuffered
//                                   channel (and to one that nobody
//                                   receives), and 2 plain receivers take
//                                   the values. Exact sums. A select against
//                                   a select on one unbuffered channel
//                                   cannot meet until select S2, so no shape
//                                   tries it
//   mutex-chain                     goroutine i locks a sync.Mutex (shim calls)
//                                   and passes the lock to goroutine i+1
//                                   through a channel. Goroutine i+1 unlocks
//                                   it. This is a cross-goroutine unlock,
//                                   which Go permits (G6). CHAIN_LINKS links
//   mutex-cross                     Review Focus 2 (Task B4). (a) a goroutine
//                                   locks a sync.Mutex and main unlocks it.
//                                   (b) main locks one and a goroutine unlocks
//                                   it. Each Mutex then locks again at once.
//   mutex-park                      Ruling 12 (Task B4). G1 locks a sync.Mutex
//                                   and parks on an unbuffered send. G2 and
//                                   G3 call Lock, and main receives late. With
//                                   a sync.Mutex that is an OS mutex, G2 and G3
//                                   hold both workers at GOMAXPROCS=2, and G1
//                                   has no worker to run on. The program hangs
//
// The worker count comes from GOMAXPROCS (goo_default_thread_count()). The
// environment variable GOO_TEST_PARK_DELAY_NS widens the park window in the
// runtime of Task B2. The runtime before parking ignores it.
//
// Exit 0 prints "park_lost_wake_stress OK <shape>" for each shape that ran.
// Exit 1 prints "park_lost_wake_stress FAIL <shape>: <reason>" on stderr.
//
// Compile-time fault, for the self-test of scripts/park_lost_wake_probe.sh:
//   -DPARK_LOST_WAKE_FAULT_SUM   adds 1 to every total before it is checked
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include "goo_os.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef GOO_SIM_BUILD
// Sim sizes. Under the deterministic simulator one seed covers FEWER iterations
// than production (see the sizing note in tests/concurrency/fanin_stress.c).
// These sizes are about 1% of production. MEASURED by Task B6 (sim-park-probe,
// every shape in one seed, GOMAXPROCS=2, default model, seeds 1..128): the
// worst seed took 45,542 steps (4.6% of the default limit of 1,000,000) and
// 1.21 s of virtual time (12.1% of the default 10 s). Both are well below
// their limit, so the sizes stay.
enum { PINGPONG_N = 200, FANIN_V = 100, CLOSE_ROUNDS = 10, SELECT_T = 40, CHAIN_LINKS = 20 };
#else
enum { PINGPONG_N = 20000, FANIN_V = 10000, CLOSE_ROUNDS = 500, SELECT_T = 2000, CHAIN_LINKS = 1000 };
#endif
enum { FANIN_SENDERS = 3, FANIN_RECEIVERS = 2, CLOSE_RECEIVERS = 8, SELECT_WORKERS = 4 };

static atomic_int g_bad;              // set by a goroutine that sees a broken invariant
static const char* g_bad_why;

static void note_bad(const char* why) {
    g_bad_why = why;
    atomic_store(&g_bad, 1);
}

// ---------------------------------------------------------------- pingpong
static goo_channel_t* g_ab;
static goo_channel_t* g_ba;
static atomic_long g_pp_result;

static void pp_a(void* arg) {
    (void)arg;
    long c = 0;
    for (int i = 0; i < PINGPONG_N; i++) {
        goo_chan_send(g_ab, &c);
        goo_chan_recv(g_ba, &c);
    }
    atomic_store(&g_pp_result, c);
}

static void pp_b(void* arg) {
    (void)arg;
    for (int i = 0; i < PINGPONG_N; i++) {
        long v = 0;
        goo_chan_recv(g_ab, &v);
        v++;
        goo_chan_send(g_ba, &v);
    }
}

// ------------------------------------------------------------------ fan-in
static goo_channel_t* g_fan;
static atomic_long g_fan_sum;

static void fan_send(void* arg) {
    long s = (long)(intptr_t)arg;
    for (long v = s; v < FANIN_V; v += FANIN_SENDERS) {
        int iv = (int)v;
        goo_chan_send(g_fan, &iv);
    }
}

static void fan_recv(void* arg) {
    (void)arg;
    for (int i = 0; i < FANIN_V / FANIN_RECEIVERS; i++) {
        int v = -1;
        goo_chan_recv(g_fan, &v);
        atomic_fetch_add(&g_fan_sum, v);
    }
}

// -------------------------------------------------------------- close-race
static goo_channel_t* g_cl;
static atomic_long g_cl_closed;

static void cl_recv(void* arg) {
    (void)arg;
    int v = 12345;
    int rc = goo_chan_recv(g_cl, &v);
    if (rc == 0 && v == 0) {
        atomic_fetch_add(&g_cl_closed, 1);
    }
}

// --------------------------------------------------------------- select-s1
static goo_channel_t* g_sel[2];
static atomic_long g_sel_sum;

static void sel_produce(void* arg) {
    long p = (long)(intptr_t)arg;
    for (int k = 0; k < SELECT_T / 2; k++) {
        int v = (int)(p * (SELECT_T / 2) + k);
        goo_chan_send(g_sel[k % 2], &v);
    }
}

static void sel_consume(void* arg) {
    (void)arg;
    for (int k = 0; k < SELECT_T / SELECT_WORKERS; k++) {
        int d0 = -1;
        int d1 = -1;
        goo_select_case_t cases[2] = {
            {g_sel[0], &d0, 0, 0},
            {g_sel[1], &d1, 0, 0},
        };
        int i = goo_select(cases, 2, -1);
        if (i < 0) {
            note_bad("goo_select with no default returned -1");
            return;
        }
        atomic_fetch_add(&g_sel_sum, i == 0 ? d0 : d1);
    }
}

// ------------------------------------------------------------ select-unbuf
static goo_channel_t* g_su[2];       // (a): select receives, plain sends
static goo_channel_t* g_su_out;      // (b): select sends, plain receives
static goo_channel_t* g_su_idle;     // (b): a send case that never meets
static atomic_long g_su_recv_sum;    // (a)
static atomic_long g_su_send_sum;    // (b)

static void su_plain_send(void* arg) {
    long p = (long)(intptr_t)arg;
    for (int k = 0; k < SELECT_T / 2; k++) {
        int v = (int)(p * (SELECT_T / 2) + k);
        goo_chan_send(g_su[k % 2], &v);
    }
}

static void su_select_recv(void* arg) {
    (void)arg;
    for (int k = 0; k < SELECT_T / SELECT_WORKERS; k++) {
        int d0 = -1;
        int d1 = -1;
        goo_select_case_t cases[2] = {
            {g_su[0], &d0, 0, 0},
            {g_su[1], &d1, 0, 0},
        };
        int i = goo_select(cases, 2, -1);
        if (i < 0) {
            note_bad("select-unbuf: a receive select with no default returned -1");
            return;
        }
        atomic_fetch_add(&g_su_recv_sum, i == 0 ? d0 : d1);
    }
}

static void su_select_send(void* arg) {
    long w = (long)(intptr_t)arg;
    for (int k = 0; k < SELECT_T / SELECT_WORKERS; k++) {
        int v = (int)(w * (SELECT_T / SELECT_WORKERS) + k);
        int unused = -1;
        goo_select_case_t cases[2] = {
            {g_su_idle, &unused, 1, 0},
            {g_su_out, &v, 1, 0},
        };
        int i = goo_select(cases, 2, -1);
        if (i != 1) {
            note_bad("select-unbuf: a send select did not take the case with a receiver");
            return;
        }
    }
}

static void su_plain_recv(void* arg) {
    (void)arg;
    for (int k = 0; k < SELECT_T / 2; k++) {
        int v = -1;
        goo_chan_recv(g_su_out, &v);
        atomic_fetch_add(&g_su_send_sum, v);
    }
}

// ------------------------------------------------------------- mutex-chain
static void* g_mx_slot;
static goo_channel_t** g_links;
static long g_chain_next;           // guarded by the sync.Mutex
static atomic_long g_chain_done;

static void chain_link(void* arg) {
    long i = (long)(intptr_t)arg;
    if (i > 0) {
        int token = 0;
        goo_chan_recv(g_links[i - 1], &token);
        goo_sync_mutex_unlock(&g_mx_slot);   // the lock belongs to goroutine i-1
    }
    goo_sync_mutex_lock(&g_mx_slot);
    if (g_chain_next != i) {
        note_bad("mutex-chain links ran out of order");
    }
    g_chain_next = i + 1;
    atomic_fetch_add(&g_chain_done, 1);
    if (i < CHAIN_LINKS - 1) {
        int token = 1;
        goo_chan_send(g_links[i], &token);   // capacity 1: never blocks
    } else {
        goo_sync_mutex_unlock(&g_mx_slot);
    }
}

// ------------------------------------------------------------- mutex-cross
static void* g_xa_slot;             // (a): locked by a goroutine, unlocked by main
static void* g_xb_slot;             // (b): locked by main, unlocked by a goroutine
static goo_channel_t* g_xa_token;
static atomic_long g_cross_done;

static void cross_a_locker(void* arg) {
    (void)arg;
    goo_sync_mutex_lock(&g_xa_slot);
    int token = 1;
    goo_chan_send(g_xa_token, &token);   // capacity 1: never blocks
    atomic_fetch_add(&g_cross_done, 1);
}

static void cross_b_unlocker(void* arg) {
    (void)arg;
    goo_sync_mutex_unlock(&g_xb_slot);   // main locked it
    atomic_fetch_add(&g_cross_done, 1);
}

// ------------------------------------------------------------- mutex-park
static void* g_pk_slot;
static goo_channel_t* g_pk_ch;
static atomic_long g_pk_done;

static void park_holder(void* arg) {
    (void)arg;
    goo_sync_mutex_lock(&g_pk_slot);
    int v = 7;
    goo_chan_send(g_pk_ch, &v);          // unbuffered: parks WHILE it holds the Mutex
    goo_sync_mutex_unlock(&g_pk_slot);
    atomic_fetch_add(&g_pk_done, 1);
}

static void park_contender(void* arg) {
    (void)arg;
    goo_sync_mutex_lock(&g_pk_slot);
    goo_sync_mutex_unlock(&g_pk_slot);
    atomic_fetch_add(&g_pk_done, 1);
}

// ------------------------------------------------------------------ driver
static int check(const char* shape, long got, long want) {
#ifdef PARK_LOST_WAKE_FAULT_SUM
    got += 1;
#endif
    if (atomic_load(&g_bad)) {
        fprintf(stderr, "park_lost_wake_stress FAIL %s: %s\n", shape, g_bad_why);
        return 1;
    }
    if (got != want) {
        fprintf(stderr, "park_lost_wake_stress FAIL %s: sum=%ld want=%ld\n", shape, got, want);
        return 1;
    }
    printf("park_lost_wake_stress OK %s\n", shape);
    fflush(stdout);
    return 0;
}

static int run_pingpong(const char* shape, size_t cap) {
    g_ab = goo_make_chan(sizeof(long), cap);
    g_ba = goo_make_chan(sizeof(long), cap);
    atomic_store(&g_pp_result, -1);
    goo_go(pp_a, NULL);
    goo_go(pp_b, NULL);
    goo_scheduler_wait();
    return check(shape, atomic_load(&g_pp_result), PINGPONG_N);
}

static int run_fanin(const char* shape, size_t cap) {
    g_fan = goo_make_chan(sizeof(int), cap);
    atomic_store(&g_fan_sum, 0);
    for (long s = 0; s < FANIN_SENDERS; s++) {
        goo_go(fan_send, (void*)(intptr_t)s);
    }
    for (int r = 0; r < FANIN_RECEIVERS; r++) {
        goo_go(fan_recv, NULL);
    }
    goo_scheduler_wait();
    return check(shape, atomic_load(&g_fan_sum), (long)FANIN_V * (FANIN_V - 1) / 2);
}

static int run_close_race(const char* shape) {
    atomic_store(&g_cl_closed, 0);
    for (int round = 0; round < CLOSE_ROUNDS; round++) {
        g_cl = goo_make_chan(sizeof(int), 0);
        for (int r = 0; r < CLOSE_RECEIVERS; r++) {
            goo_go(cl_recv, NULL);
        }
        if (round % 2 == 1) {
            // Odd rounds: let the receivers reach their wait before the close.
            struct timespec t = {0, 200000};
            nanosleep(&t, NULL);
        }
        goo_chan_close(g_cl);
        goo_scheduler_wait();
        long want = (long)CLOSE_RECEIVERS * (round + 1);
        if (atomic_load(&g_cl_closed) != want) {
            fprintf(stderr, "park_lost_wake_stress FAIL %s: round %d closed=%ld want=%ld\n",
                    shape, round, (long)atomic_load(&g_cl_closed), want);
            return 1;
        }
    }
    return check(shape, atomic_load(&g_cl_closed), (long)CLOSE_RECEIVERS * CLOSE_ROUNDS);
}

static int run_select(const char* shape) {
    // Capacity 1: the buffered select path. Before Task B5 goo_chan_try_recv
    // took only buffered data, so a select could not meet a sender on an
    // unbuffered channel. select-unbuf covers that path since ruling 10.
    g_sel[0] = goo_make_chan(sizeof(int), 1);
    g_sel[1] = goo_make_chan(sizeof(int), 1);
    atomic_store(&g_sel_sum, 0);
    for (long p = 0; p < 2; p++) {
        goo_go(sel_produce, (void*)(intptr_t)p);
    }
    for (int w = 0; w < SELECT_WORKERS; w++) {
        goo_go(sel_consume, NULL);
    }
    goo_scheduler_wait();
    return check(shape, atomic_load(&g_sel_sum), (long)SELECT_T * (SELECT_T - 1) / 2);
}

static int run_select_unbuf(const char* shape) {
    // (a) a select receive against a plain send.
    g_su[0] = goo_make_chan(sizeof(int), 0);
    g_su[1] = goo_make_chan(sizeof(int), 0);
    atomic_store(&g_su_recv_sum, 0);
    for (long p = 0; p < 2; p++) {
        goo_go(su_plain_send, (void*)(intptr_t)p);
    }
    for (int w = 0; w < SELECT_WORKERS; w++) {
        goo_go(su_select_recv, NULL);
    }
    goo_scheduler_wait();
    long want = (long)SELECT_T * (SELECT_T - 1) / 2;
    if (atomic_load(&g_su_recv_sum) != want) {
        fprintf(stderr, "park_lost_wake_stress FAIL %s: (a) select recv sum=%ld want=%ld\n",
                shape, (long)atomic_load(&g_su_recv_sum), want);
        return 1;
    }
    // (b) a select send against a plain receive.
    g_su_out = goo_make_chan(sizeof(int), 0);
    g_su_idle = goo_make_chan(sizeof(int), 0);
    atomic_store(&g_su_send_sum, 0);
    for (long w = 0; w < SELECT_WORKERS; w++) {
        goo_go(su_select_send, (void*)(intptr_t)w);
    }
    for (int r = 0; r < 2; r++) {
        goo_go(su_plain_recv, NULL);
    }
    goo_scheduler_wait();
    return check(shape, atomic_load(&g_su_send_sum), want);
}

static int run_mutex_chain(const char* shape) {
    g_links = calloc(CHAIN_LINKS, sizeof *g_links);
    for (int i = 0; i < CHAIN_LINKS; i++) {
        g_links[i] = goo_make_chan(sizeof(int), 1);
    }
    g_chain_next = 0;
    atomic_store(&g_chain_done, 0);
    for (long i = 0; i < CHAIN_LINKS; i++) {
        goo_go(chain_link, (void*)(intptr_t)i);
    }
    goo_scheduler_wait();
    return check(shape, atomic_load(&g_chain_done), CHAIN_LINKS);
}

static int run_mutex_cross(const char* shape) {
    atomic_store(&g_cross_done, 0);
    // (a) a goroutine locks, main unlocks.
    g_xa_token = goo_make_chan(sizeof(int), 1);
    goo_go(cross_a_locker, NULL);
    int token = 0;
    goo_chan_recv(g_xa_token, &token);
    goo_sync_mutex_unlock(&g_xa_slot);   // main did not lock it
    goo_sync_mutex_lock(&g_xa_slot);     // free again: must not wait
    goo_sync_mutex_unlock(&g_xa_slot);
    // (b) main locks, a goroutine unlocks.
    goo_sync_mutex_lock(&g_xb_slot);
    goo_go(cross_b_unlocker, NULL);
    goo_scheduler_wait();
    goo_sync_mutex_lock(&g_xb_slot);     // free again: must not wait
    goo_sync_mutex_unlock(&g_xb_slot);
    return check(shape, atomic_load(&g_cross_done), 2);
}

static int run_mutex_park(const char* shape) {
    atomic_store(&g_pk_done, 0);
    g_pk_ch = goo_make_chan(sizeof(int), 0);
    // Spawn order is the ready-queue order (FIFO): the holder runs first, takes
    // the Mutex and parks on the send. The two contenders then call Lock.
    goo_go(park_holder, NULL);
    goo_go(park_contender, NULL);
    goo_go(park_contender, NULL);
    // Main receives late, so the holder is parked while both contenders wait.
    goo_platform_sleep_ns(50000000);
    int v = 0;
    goo_chan_recv(g_pk_ch, &v);
    goo_scheduler_wait();
    if (v != 7) {
        note_bad("mutex-park received the wrong value");
    }
    return check(shape, atomic_load(&g_pk_done), 3);
}

typedef struct {
    const char* name;
    int (*run)(const char* shape);
} shape_entry_t;

static int run_pp_unbuf(const char* s) { return run_pingpong(s, 0); }
static int run_pp_cap1(const char* s) { return run_pingpong(s, 1); }
static int run_fan_unbuf(const char* s) { return run_fanin(s, 0); }
static int run_fan_cap1(const char* s) { return run_fanin(s, 1); }

static const shape_entry_t SHAPES[] = {
    {"pingpong-unbuf", run_pp_unbuf},
    {"pingpong-cap1", run_pp_cap1},
    {"fanin-unbuf", run_fan_unbuf},
    {"fanin-cap1", run_fan_cap1},
    {"close-race", run_close_race},
    {"select-s1", run_select},
    {"select-unbuf", run_select_unbuf},
    {"mutex-chain", run_mutex_chain},
    {"mutex-cross", run_mutex_cross},
    {"mutex-park", run_mutex_park},
};

int main(int argc, char** argv) {
    const char* only = argc > 1 ? argv[1] : NULL;
    int ran = 0;
#ifdef GOO_SIM_BUILD
    // The simulator gate (sim-park-probe) sets GOMAXPROCS=2, as the native
    // gate's middle row does. Unset, the sim build keeps 4 workers and does
    // not read the CPU count, so a seed names the same run on every machine.
    goo_scheduler_init(getenv("GOMAXPROCS") != NULL ? goo_default_thread_count() : 4);
#else
    goo_scheduler_init(goo_default_thread_count());
#endif
    for (size_t i = 0; i < sizeof SHAPES / sizeof SHAPES[0]; i++) {
        if (only && strcmp(only, SHAPES[i].name) != 0) {
            continue;
        }
        ran++;
        if (SHAPES[i].run(SHAPES[i].name) != 0) {
            return 1;
        }
    }
    if (ran == 0) {
        fprintf(stderr, "park_lost_wake_stress: unknown shape %s\n", only);
        return 2;
    }
    return 0;
}
