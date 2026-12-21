// The runtime defer chain: enter/run linking, LIFO order, the inline entries,
// the env ownership flag, and the unwind that goo_panic starts.
//
// WHY THE ORDER IS THE POINT. goo_defer_run unwinds last-pushed-first, which
// is what makes `defer` mean what Go says it means. An implementation that ran
// them forwards would pass any test that only counted calls, so every order
// row below records the SEQUENCE and compares it, never the count alone.
//
// THE HEAP FREE IS ASSERTED BY VALGRIND, NOT BY A CHECK. Nothing in this
// process can observe that goo_free ran without an allocation-interception
// harness this repo does not have. A heap env here comes from goo_alloc, so a
// run that stopped freeing shows up under --config=valgrind as a leak. The
// INLINE env row is the opposite check: the env is a stack object, and a
// goo_free on it would corrupt memory or abort in this process.

#include "runtime.h"
#include "../goo_check.h"
#include <string.h>

#define MAX_SEEN 32

static int seen[MAX_SEEN];
static int seen_n;

static void record(void* env) {
    if (seen_n < MAX_SEEN) {
        seen[seen_n++] = env ? *(int*)env : -1;
    }
}

static int seq_is(const int* want, int n) {
    if (seen_n != n) return 0;
    for (int i = 0; i < n; i++) {
        if (seen[i] != want[i]) return 0;
    }
    return 1;
}

// Push one entry whose env is a goo_alloc'd int (the loop-defer shape).
static void push_heap(goo_defer_frame_t* f, int value) {
    int* env = goo_alloc(sizeof(int));
    *env = value;
    goo_defer_push(f, record, env, 1);
}

static goo_defer_frame_t* g_reentrant_frame;
static int g_reentrant_calls;

// A deferred call that runs its own frame again. The entry that is running
// is already out of the frame, so the nested run sees only the later ones.
static void reenter_run(void* env) {
    (void)env;
    g_reentrant_calls++;
    seen[seen_n++] = 100;
    goo_defer_run(g_reentrant_frame);
}

int main(void) {
    goo_check_expect(10);
    goo_defer_frame_t f;
    goo_defer_frame_t outer;

    // ---------------------------------------------------------------------
    goo_check_row(0, "NULL is tolerated by every entry point");
    goo_defer_enter(NULL);
    goo_defer_push(NULL, record, NULL, 0);
    goo_defer_run(NULL);
    goo_check(goo_defer_head() == NULL, "the chain is still empty");

    // ---------------------------------------------------------------------
    // Codegen emits the run on every exit path. A frame that never reached
    // goo_defer_enter must run as a no-op and must not touch the chain.
    goo_check_row(1, "a zeroed frame runs safely and leaves the chain alone");
    memset(&f, 0, sizeof f);
    seen_n = 0;
    goo_defer_run(&f);
    goo_check(seen_n == 0, "no deferred function ran");
    goo_check(goo_defer_head() == NULL, "the chain head is unchanged");

    // ---------------------------------------------------------------------
    goo_check_row(2, "enter links the frame at the head and run unlinks it");
    memset(&outer, 0, sizeof outer);
    memset(&f, 0, sizeof f);
    goo_defer_enter(&outer);
    goo_check(goo_defer_head() == &outer, "outer is the head after enter");
    goo_defer_enter(&f);
    goo_check(goo_defer_head() == &f && f.prev == &outer, "the inner frame links to the outer one");
    goo_defer_run(&f);
    goo_check(goo_defer_head() == &outer, "run restores the outer frame as head");
    goo_defer_run(&outer);
    goo_check(goo_defer_head() == NULL, "the chain is empty again");

    // ---------------------------------------------------------------------
    // THE LOAD-BEARING ROW.
    goo_check_row(3, "entries unwind last-pushed-first");
    memset(&f, 0, sizeof f);
    seen_n = 0;
    goo_defer_enter(&f);
    for (int i = 1; i <= 3; i++) {
        push_heap(&f, i);
    }
    goo_defer_run(&f);
    {
        const int want[] = {3, 2, 1};
        goo_check(seq_is(want, 3), "ran 3, 2, 1 -- not 1, 2, 3");
    }

    // ---------------------------------------------------------------------
    goo_check_row(4, "four entries need no allocation and the fifth grows the array");
    memset(&f, 0, sizeof f);
    seen_n = 0;
    goo_defer_enter(&f);
    for (int i = 1; i <= 4; i++) {
        goo_defer_push(&f, record, NULL, 0);
    }
    goo_check(f.entries == f.inline_entries, "four entries still live in the frame");
    goo_check(f.cap == 4, "the inline capacity is four");
    goo_defer_run(&f);
    goo_check(f.entries == NULL, "run leaves no array behind");

    memset(&f, 0, sizeof f);
    seen_n = 0;
    goo_defer_enter(&f);
    for (int i = 1; i <= 9; i++) {
        push_heap(&f, i);
    }
    goo_check(f.entries != f.inline_entries && f.cap >= 9, "nine entries moved to a grown array");
    goo_defer_run(&f);
    {
        const int want[] = {9, 8, 7, 6, 5, 4, 3, 2, 1};
        goo_check(seq_is(want, 9), "order survives the growth that moves the array");
    }

    // ---------------------------------------------------------------------
    goo_check_row(5, "an inline env is never freed and a heap env is");
    {
        int inline_env = 77;                 // a stack object, like codegen's alloca
        memset(&f, 0, sizeof f);
        seen_n = 0;
        goo_defer_enter(&f);
        goo_defer_push(&f, record, &inline_env, 0);
        push_heap(&f, 5);
        goo_defer_run(&f);                   // goo_free on &inline_env would abort or corrupt
        const int want[] = {5, 77};
        goo_check(seq_is(want, 2), "both entries ran and the process survived");
    }

    // ---------------------------------------------------------------------
    goo_check_row(6, "an entry leaves the frame before it is called");
    memset(&f, 0, sizeof f);
    seen_n = 0;
    g_reentrant_calls = 0;
    g_reentrant_frame = &f;
    goo_defer_enter(&f);
    goo_defer_push(&f, record, NULL, 0);          // runs last, once
    goo_defer_push(&f, reenter_run, NULL, 0);     // runs first and re-runs the frame
    goo_defer_run(&f);
    {
        const int want[] = {100, -1};
        goo_check(seq_is(want, 2), "the re-entrant call ran once and the other entry ran once");
    }
    goo_check(g_reentrant_calls == 1, "the entry was not called a second time");
    goo_check(goo_defer_head() == NULL, "the frame was unlinked exactly once");

    // ---------------------------------------------------------------------
    goo_check_row(7, "nested frames unwind innermost first");
    {
        goo_defer_frame_t a, b;
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        seen_n = 0;
        goo_defer_enter(&a);
        push_heap(&a, 1);
        push_heap(&a, 2);
        goo_defer_enter(&b);
        push_heap(&b, 3);
        push_heap(&b, 4);
        goo_defer_unwind_all();                 // what goo_panic calls after it prints
        const int want[] = {4, 3, 2, 1};
        goo_check(seq_is(want, 4), "ran 4, 3 of the inner frame, then 2, 1 of the outer");
        goo_check(goo_defer_head() == NULL, "the chain is empty after the unwind");
    }

    // ---------------------------------------------------------------------
    // The flag is what turns a panic inside a deferred call into an exit at
    // once. Row 7 started an unwind and the flag never clears (a panic ends
    // the process), so a further unwind must run nothing.
    goo_check_row(8, "a second unwind during an unwind runs no entry");
    {
        goo_defer_frame_t a;
        memset(&a, 0, sizeof a);
        seen_n = 0;
        goo_check(goo_defer_unwinding() == 1, "the unwinding flag is set");
        goo_defer_enter(&a);
        push_heap(&a, 2);
        goo_defer_unwind_all();
        goo_check(seen_n == 0, "the second unwind ran nothing");
        goo_defer_run(&a);   // the owner of the frame still releases it
        goo_check(seen_n == 1, "a normal run of the frame still works");
    }

    // ---------------------------------------------------------------------
    // What goo_testing_failnow calls before its longjmp. The frames below
    // `saved` belong to the caller and must survive untouched.
    goo_check_row(9, "unwind_to runs the frames above the saved head and keeps the rest");
    {
        goo_defer_frame_t base, a, b;
        memset(&base, 0, sizeof base);
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        seen_n = 0;
        goo_defer_enter(&base);
        push_heap(&base, 9);
        goo_defer_frame_t* saved = goo_defer_head();
        goo_defer_enter(&a);
        push_heap(&a, 1);
        goo_defer_enter(&b);
        push_heap(&b, 2);
        push_heap(&b, 3);
        goo_defer_unwind_to(saved);
        const int want[] = {3, 2, 1};
        goo_check(seq_is(want, 3), "ran 3, 2 of the inner frame, then 1 of the outer, and not 9");
        goo_check(goo_defer_head() == &base, "the saved frame is the head again");
        goo_defer_unwind_to(saved);   // already there: nothing to run
        goo_check(seen_n == 3, "a second call at the saved head ran nothing");
        goo_defer_run(&base);
        goo_check(seen_n == 4 && seen[3] == 9, "the saved frame still runs its own entry");
        goo_check(goo_defer_head() == NULL, "the chain is empty at the end");
    }

    return goo_check_done("defer");
}
