// The order in which goroutines run that are ready (src/runtime/concurrency.c), on one run
// token. The goroutine with the token ends one blocking call at a time, and it waits until
// the caller is in the ready queue. So no row depends on the time.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../goo_check.h"
#include "goo_os.h"
#include "runtime.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern goo_scheduler_t* g_scheduler;

enum { CALLS_MAX = 16, ROW_LIMIT_S = 25 };
static const uint64_t SHORT_WAIT_NS = 100000U;

static atomic_bool g_ended[CALLS_MAX];
static atomic_int  g_in_call;
static char        g_order[32];   // one letter for each goroutine, at its first step with the token
static atomic_int  g_ran;

static void ran(char name) {
    g_order[atomic_load(&g_ran)] = name;
    atomic_fetch_add(&g_ran, 1);
}

static int ready_goroutines(void) {
    int count = 0;
    goo_mutex_lock(g_scheduler->scheduler_mutex);
    for (const goo_goroutine_t* g = g_scheduler->ready_queue; g != NULL; g = g->next) count++;
    goo_mutex_unlock(g_scheduler->scheduler_mutex);
    return count;
}

// The calls have the names a, b, c and so on.
static void call(void* arg) {
    const int number = (int)(intptr_t)arg;
    goo_sched_enter_blocking();
    atomic_fetch_add(&g_in_call, 1);
    while (!atomic_load(&g_ended[number])) goo_platform_sleep_ns(SHORT_WAIT_NS);
    goo_sched_exit_blocking();
    ran((char)('a' + number));
}

static void start_calls(int count) {
    for (int i = 0; i < count; i++) goo_go(call, (void*)(intptr_t)i);
    while (atomic_load(&g_in_call) < count) goo_yield();
}

static void end_call(int number) {
    const int before = ready_goroutines();
    atomic_store(&g_ended[number], true);
    while (ready_goroutines() == before) goo_platform_sleep_ns(SHORT_WAIT_NS);
}

static void compute(void* arg) { ran(*(const char*)arg); }
static void compute_x_and_end_call_10(void* arg) {
    (void)arg;
    ran('X');
    end_call(10);
}

static void calls_first(void* arg) {
    (void)arg;
    start_calls(3);
    goo_go(compute, "X");
    goo_go(compute, "Y");
    for (int i = 0; i < 3; i++) end_call(i);
    goo_yield();
    ran('Z');
}

static void calls_in_a_queue_of_calls(void* arg) {
    (void)arg;
    start_calls(3);
    end_call(0);
    end_call(1);
    goo_go(compute, "X");
    end_call(2);
}

static void many_calls(void* arg) {
    (void)arg;
    start_calls(11);
    goo_go(compute_x_and_end_call_10, NULL);
    goo_go(compute, "Y");
    for (int i = 0; i < 10; i++) end_call(i);
}

static void row(int number, const char* rule, goo_goroutine_func_t body, const char* want) {
    goo_check_row(number, rule);
    alarm(ROW_LIMIT_S);
    atomic_store(&g_ran, 0);
    atomic_store(&g_in_call, 0);
    for (int i = 0; i < CALLS_MAX; i++) atomic_store(&g_ended[i], false);
    memset(g_order, 0, sizeof g_order);
    goo_go(body, NULL);
    while (atomic_load(&g_ran) < (int)strlen(want)) goo_platform_sleep_ns(SHORT_WAIT_NS);
    char result[96];
    (void)snprintf(result, sizeof result, "the order is %s, and %s is correct", g_order, want);
    goo_check(strcmp(g_order, want) == 0, result);
}

int main(void) {
    goo_check_expect(3);
    setenv("GOMAXPROCS", "1", 1);
    goo_scheduler_init(goo_default_thread_count());
    row(0, "a goroutine whose call ended runs before the others, and one that gives way runs last", calls_first, "abcXYZ");
    row(1, "a new goroutine does not divide the ones whose call ended", calls_in_a_queue_of_calls, "abcX");
    row(2, "after 8 of them another goroutine runs, and then the count starts again", many_calls, "abcdefghXkYij");
    return goo_check_done("ready_order_test");
}
