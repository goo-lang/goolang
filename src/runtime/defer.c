// Runtime defer chain (#528) -- see the doc comment above goo_defer_frame in
// include/runtime.h. This file is part of the //src/runtime:core target and
// not a library of its own: goo_panic (runtime.c) calls goo_defer_unwind_all,
// and this file calls goo_free, goo_realloc and goo_os_tls, so a separate
// target would be a build cycle.
#include "runtime.h"
#include "goo_os.h"

// The layout codegen builds in function_codegen.c (codegen_get_defer_frame_type):
// 5 header words, then 4 entries of 24 bytes. Codegen allocates the frame, so a
// drift would corrupt the stack of every function that has a defer.
_Static_assert(GOO_DEFER_INLINE_ENTRIES == 4, "codegen assumes 4 inline entries");
_Static_assert(sizeof(goo_defer_entry_t) == 24, "codegen assumes a 24-byte entry");
_Static_assert(sizeof(goo_defer_frame_t) == 136, "codegen assumes a 136-byte frame");

// A goroutine owns its chain, and code that runs on no goroutine (the main
// thread) uses the thread's own. The lookup repeats at every enter because a
// goroutine can move to another worker thread between two calls.
// always_inline: the runtime is built without optimisation in some modes, and
// a call here costs a measurable share of the budget of a deferred call.
__attribute__((always_inline))
static inline goo_defer_state_t* current_state(void) {
    goo_worker_tls_t* tls = goo_os_tls();
    return tls->current ? &tls->current->defer : &tls->defer;
}

goo_defer_state_t* goo_defer_current_state(void) {
    return current_state();
}

goo_defer_frame_t* goo_defer_head(void) {
    return current_state()->head;
}

int goo_defer_unwinding(void) {
    return current_state()->unwinding;
}

void goo_defer_enter(goo_defer_frame_t* f) {
    if (!f) {
        return;
    }

    goo_defer_state_t* st = current_state();
    f->prev = st->head;
    f->state = st;
    f->entries = f->inline_entries;
    f->len = 0U;
    f->cap = GOO_DEFER_INLINE_ENTRIES;
    st->head = f;
}

void goo_defer_push(goo_defer_frame_t* f, void (*fn)(void* env), void* env, int env_heap) {
    if (!f) {
        return;
    }
    GOO_ASSERT(env_heap == 0 || env_heap == 1);
    GOO_ASSERT(f->state != NULL);   // push on a frame that goo_defer_enter never linked

    GOO_ASSERT(f->entries != NULL);
    if (f->len >= f->cap) {
        size_t newcap = f->cap * 2U;
        goo_defer_entry_t* grown;
        if (f->entries == f->inline_entries) {
            // goo_realloc cannot adopt the inline array, so copy it over.
            // goo_realloc panics on failure itself, so a return means success.
            grown = goo_realloc(NULL, newcap * sizeof(goo_defer_entry_t));
            for (size_t i = 0U; i < f->len; i++) {
                grown[i] = f->entries[i];
            }
        } else {
            grown = goo_realloc(f->entries, newcap * sizeof(goo_defer_entry_t));
        }
        f->entries = grown;
        f->cap = newcap;
    }

    f->entries[f->len].fn = fn;
    f->entries[f->len].env = env;
    f->entries[f->len].env_heap = env_heap;
    f->len += 1U;
    GOO_ASSERT(f->len <= f->cap);
}

void goo_defer_run(goo_defer_frame_t* f) {
    if (!f || !f->state) {
        return;   // a frame that was never entered, or already run
    }

    goo_defer_state_t* st = f->state;
    // Frames nest like calls, so the one that runs is the innermost one.
    GOO_ASSERT(st->head == f);

    // Take each entry out of the frame BEFORE the call. A deferred call that
    // panics, or that reaches this frame again, then cannot run it twice.
    while (f->len > 0U) {
        // Read the fields one by one. Copying the whole entry loads 8 bytes
        // where push stored a 4-byte env_heap, a store-forwarding stall that
        // measured at about a third of this function's time.
        goo_defer_entry_t* e = &f->entries[f->len - 1U];
        void (*fn)(void*) = e->fn;
        void* env = e->env;
        const int env_heap = e->env_heap;
        f->len -= 1U;   // out of the frame before the call
        if (fn) {
            fn(env);
        }
        if (env_heap) {
            goo_free(env);   // an inline env is stack memory: never freed
        }
    }

    // A deferred call that re-entered goo_defer_run on this frame has already
    // unlinked it, and freed what it held.
    if (f->state == NULL) {
        return;
    }

    if (f->entries != f->inline_entries) {
        goo_free(f->entries);   // no-op for NULL
    }
    f->entries = NULL;
    f->cap = 0U;
    st->head = f->prev;
    f->prev = NULL;
    f->state = NULL;
}

void goo_defer_unwind_all(void) {
    goo_defer_state_t* st = current_state();
    // A panic inside a deferred call, during a panic: the message is already
    // printed, and the caller exits. The rest of the chain does not run.
    if (st->unwinding) {
        return;
    }
    st->unwinding = 1;

    // goo_defer_run unlinks each frame, so the head moves outward.
    while (st->head) {
        goo_defer_frame_t* f = st->head;
        goo_defer_run(f);
        GOO_ASSERT(st->head != f);   // run always unlinks, or this loop would spin
    }
}

void goo_defer_unwind_to(const goo_defer_frame_t* saved) {
    goo_defer_state_t* st = current_state();
    while (st->head != saved) {
        // A NULL head before `saved` means `saved` is not in this chain, which
        // would make the loop free frames of another goroutine's stack.
        GOO_ASSERT(st->head != NULL);
        goo_defer_frame_t* f = st->head;
        goo_defer_run(f);
        GOO_ASSERT(st->head != f);   // run always unlinks, or this loop would spin
    }
}
