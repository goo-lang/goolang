// T4: which locals may codegen release at function exit? See
// include/release_decision.h for the four conditions and the measurement behind
// each one.
//
// THE SOUNDNESS DIRECTION IS INVERTED relative to the three escape passes. There,
// `escapes = true` is the safe answer and the default arm marks everything. Here
// `release = false` is safe, so every path this file does not fully understand
// must refuse, and it must say WHY. A wrong refusal costs reclamation. A wrong
// approval frees live memory.

#include "release_decision.h"
#include "param_escape.h"
#include "local_escape.h"
#include "returns_fresh.h"
#include "types.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/release_decision_internal.h"

// Did only literals and nil slices ever reach the slot? A release of one does nothing, but
// the call to goo_release is in the program, and a freestanding object and a
// `//goo:noheap` function must not have one. A self-append puts an array in the slot that
// no recorded value names.
static bool holds_no_memory(const LocalRecord* r) {
    if (r->self_appended) { return false; }
    for (size_t i = 0; i < r->value_count; i++) {
        const ASTNode* value = r->values[i];
        if (!value || (value->type != AST_LITERAL && value->type != AST_VAR_DECL)) { return false; }
    }
    return true;
}

static bool field_address_taken(const Collected* c, const char* name) {
    for (size_t i = 0; i < c->field_addr_count; i++) {
        if (strcmp(c->field_addr_names[i], name) == 0) {
            return true;
        }
    }
    return false;
}

// Does the value leave the function through a door that takes no reference?
//
// Every reason is such a door except ESCAPE_REASON_GO_SHARED: codegen gives the
// goroutine its own reference (release_plan_go_call_holds), and the callee's
// summary proves that nothing else keeps the value. The WHOLE set must be that
// one reason. A second reason is a second way out, which nobody counts.
static bool escapes_uncounted(const LocalEscapeResult* le, const char* fn, const char* name) {
    return (local_escape_local_reasons(le, fn, name) & ~ESCAPE_REASON_GO_SHARED)
           != ESCAPE_REASON_NONE;
}

static bool goroutine_may_hold(const LocalEscapeResult* le, const char* fn, const char* name) {
    return (local_escape_local_reasons(le, fn, name) & ESCAPE_REASON_GO_SHARED)
           != ESCAPE_REASON_NONE;
}

static ReleaseVerdict decide(const Collected* c, const LocalRecord* r,
                            const ParamEscapeResult* pe,
                            const LocalEscapeResult* le,
                            const char* fn) {
    GOO_TESTCASE(c->unreadable);
    if (c->unreadable) return RELEASE_NO_UNKNOWN;
    GOO_TESTCASE(!r->declared);
    if (!r->declared) return RELEASE_NO_NO_BINDING;

    // NO GOO_TESTCASE ON THE FOUR CALL-BASED REFUSALS in this function
    // (escapes_uncounted, all_values_release_safe, has_alias,
    // binding_is_owned). A marker re-evaluates its expression, and none of
    // those four is PROVEN side-effect free -- marking them would trade a
    // measurement for a behaviour risk. Giving them markers means hoisting
    // each call into a local first, which is a change to this function's shape
    // rather than an observation of it. The six marked here are field
    // reads, so they cost nothing and can change nothing.
    //
    // Condition 1 first: it is the cheapest, and local_escape is conservative on
    // a miss so an unknown name refuses here.
    if (escapes_uncounted(le, fn, r->name)) return RELEASE_NO_ESCAPES;

    // Condition 3 before 4: an arena local inside a loop is refused for the
    // reason that actually makes it dangerous rather than merely wasteful.
    GOO_TESTCASE(r->arena_depth > 0);
    if (r->arena_depth > 0) return RELEASE_NO_ARENA;

    // CONDITION 4's LOOP HALF IS RELAXED, and conditions 6 and the loop-header
    // rule take its place. Codegen releases a loop-declared local at ITERATION
    // end (codegen_emit_loop_scope_releases), so "one of N" is no longer what
    // happens -- every iteration releases its own value.
    //
    // TWO REFUSALS REMAIN, and they are different questions:
    //
    //   loop_header   the local is the loop's own `i`, or a range key/value.
    //                 Bound once for the whole loop and read by the NEXT
    //                 iteration's condition, so iteration-end placement is
    //                 wrong for it. Still RELEASE_NO_LOOP_SCOPE: the cause is
    //                 unchanged, only its reach narrowed.
    //
    //   block_escapes the value is stored into something that outlives the
    //                 iteration. Measured before it was written -- see
    //                 docs/adr/0002-measurements/loop_carried_store_findings.md,
    //                 where this shape and a plain dead local were shown to be
    //                 INDISTINGUISHABLE under the old condition 4.
    // max_decl_depth, not block_depth: a name declared first at function
    // scope and again inside a loop has an iteration-scoped declaration too.
    GOO_TESTCASE(r->max_decl_depth > 0);
    if (r->max_decl_depth > 0) {
        GOO_TESTCASE(r->loop_header);
        if (r->loop_header) return RELEASE_NO_LOOP_SCOPE;
        GOO_TESTCASE(r->block_escapes);
        if (r->block_escapes) return RELEASE_NO_BLOCK_ESCAPE;
    }

    // CONDITION 5 IS RETIRED. It used to refuse any local declared in a
    // conditional block,
    // because the slot is hoisted to the entry block while the initialising store
    // stays at the declaration site -- so an unexecuted declaration left undef and
    // goo_release read, and through __atomic_fetch_sub WROTE, through garbage.
    //
    // codegen_arc_zero_slot (src/codegen/arc_locals.c) now stores NULL into
    // every release candidate's slot immediately after its alloca, and goo_release
    // is a no-op on NULL. The premise is gone, so the refusal is too, and a local
    // declared inside an `if` or a `switch` case body reclaims like any other.
    //
    // THE GUARANTEE IS FAIL-CLOSED, not assumed: codegen does not record a release
    // site at all unless that zero store was emitted. Rows 26, 27 and 29 pin the
    // release, and examples/arc_release_cond_probe.goo pins that it is valgrind-
    // clean -- removing the zero store makes that probe report 70,000 uninitialised
    // reads, which is what the refusal used to prevent.

    // CONDITION 4's RE-ASSIGNMENT HALF IS RELAXED, and conditions 2' and 7 take
    // its place. It used to refuse outright, because a second binding left the
    // first value with no release site. Releasing AT THE STORE is that missing
    // site: the assignment frees what the slot held, and scope exit frees
    // whatever it holds last.
    //
    // CONDITION 2' replaces condition 2 for a rebound local:
    // all_values_release_safe -- EVERY value that reached the slot is safe to
    // free, because the store cannot tell them apart at run time. The ordinary
    // form asks only about `bound_value`, and for `last := ""` that is a
    // literal, so it would refuse the very shape this path exists for.
    if (r->binding_count > 1) {
        if (!all_values_release_safe((Collected*)c, pe, r)) return RELEASE_NO_NOT_OWNED;
    } else if (!binding_is_owned((Collected*)c, pe, r->bound_value)) {
        // Condition 2: it is the one that needs the callee summaries.
        return RELEASE_NO_NOT_OWNED;
    } else {
        // Bound once and owned: condition 2 holds.
    }

    // CONDITION 7 -- no other holder reads what a MID-FUNCTION free releases.
    //
    // A release at scope exit needs no alias test when every value in the
    // slot came from a recorded binding: every local of the function dies at
    // the same exit, and condition 6 covers a holder that outlives a loop
    // iteration. Two codegen paths free EARLIER than that, and both free what
    // the slot held while the function can still read it elsewhere:
    //
    //   a rebound local     the store releases the old value
    //                       (codegen_arc_release_before_store)
    //   a self-appended one the append releases the array it replaced
    //                       (codegen_arc_release_replaced_buffer)
    //
    // So condition 7 runs for either, and for an address-taken local (see
    // condition 8). Until PR #376's review it ran for a rebound local only: a
    // self-append is not a binding, so `u := xs; xs = append(xs, 1)` read
    // RELEASE_OK and the release freed u's array (tests/arc_uaf/
    // append_alias_*.goo, release-decision rows 81-88).
    //
    // THE ARGUMENT. Each free releases a value that came from this local's
    // slot. Condition 8 below makes the slot's contents KNOWN: with no `&L`,
    // only a recorded binding or a self-append writes the slot, so conditions
    // 2 and 2' have seen every value it can hold. A pointer into such a value
    // can then be held in three places only:
    //   (a) beyond a local -- a field, an index, a pointer, an appended element,
    //       a return, a global, a channel, a closure, `go`, `defer`, a callee
    //       parameter that is stored. Each is a reason in local_escape, and
    //       condition 1 above refused the local. The one it permits, a `go`
    //       call to a function that keeps nothing, has its own reference, so a
    //       mid-function free takes away only this function's.
    //   (b) another named local. That local gets L's value either from one of
    //       its own bindings -- in its record, or in held_exprs when the record
    //       has NULL -- or from a write through ITS address (`set(&u, xs)`,
    //       `*p = xs`). The write passes L's value to a storing parameter or
    //       through a non-identifier lvalue, which is (a). has_alias refuses
    //       any recorded mention of L that is not a fresh copy.
    //   (c) an unnamed temporary that outlives the statement -- only a range
    //       expression does. has_alias also asks range_rebinds_source, which
    //       refuses a store in the loop's body.
    // A temporary inside the storing statement itself is read before the
    // free: the right-hand side is complete when the release runs.
    //
    // local_escape cannot see (b) or (c), so nothing else refuses them.
    // A FIELD ADDRESS `&s.f` OF A STRUCT VALUE counts here for s only. It says
    // nothing about the freshness of s or about a slice that s holds, so
    // addr_names does not contain it. No release frees the fields of a struct
    // today, and this refusal must be in place before one does. ITS COST: a
    // record is one NAME, so another variable s in another block is refused too
    // (row 149).
    bool addr_taken = address_taken(c, r->name) || field_address_taken(c, r->name);
    if (r->binding_count > 1 || r->self_appended || addr_taken) {
        if (has_alias((Collected*)c, pe, r->name)) return RELEASE_NO_ALIASED;
    }

    // CONDITION 8 -- no write that no record describes reaches L's slot.
    //
    // THE RULE: a local whose address `&L` appears anywhere in the function
    // (or that a closure captures, which is the same reference) is refused.
    // If a named local holds the address (`p := &L`), its record names L and
    // condition 7 above has already refused L as ALIASED. Every other use --
    // `&L` passed to a call, stored, returned, inside a composite -- reads
    // RELEASE_NO_ADDR_TAKEN.
    //
    // WHY BOTH ARE NEEDED. Conditions 2 and 7 read L's recorded values. A
    // write through the address puts into L's slot a value no binding of L
    // records: `set(&xs, v)` with `*p = v` hands xs the CALLER's v, and the
    // exit release then frees v. Measured: tests/arc_uaf/addr_callee_exit.goo,
    // addr_callee_string.goo (the store release of a rebound string) and
    // addr_local_exit.goo were live use-after-free bugs on main before PR #376;
    // addr_callee_append.goo is the same shape through the replaced-array
    // release. Release-decision rows 93-96.
    //
    // FAILS CLOSED: returns_fresh_addr_taken reports a walk it could not
    // finish, and then every local of the function reads as address-taken.
    if (addr_taken) {
        return RELEASE_NO_ADDR_TAKEN;
    }
    // Last, because only here are the recorded values all that the slot can hold.
    if (holds_no_memory(r)) {
        return RELEASE_NO_NOT_OWNED;
    }

    // THE INVARIANT THIS WHOLE MODULE RESTS ON, and until now it lived only in
    // condition 1's ordering. RELEASE_OK means codegen emits a free. If the
    // local escaped, that free dangles a pointer that is still reachable --
    // the exact failure PR #278 shipped and that a green verify-core, 493
    // goldens and an 8/8 teeth run all missed.
    //
    // Condition 1 returns RELEASE_NO_ESCAPES near the top of this function, so
    // reaching here already implies the local does not escape. That is the
    // point: the assert is what NOTICES if a later edit reorders the conditions
    // or adds a path that skips condition 1.
    GOO_ASSERT(!escapes_uncounted(le, fn, r->name));
    return RELEASE_OK;
}

// Keep the go calls of one function in the plan, which outlives `les`.
static void copy_go_calls(ReleasePlanFunction* pf, const LocalEscapeSummary* les) {
    if (!les || les->go_call_count == 0U || pf->count == 0U) {
        return;     // no row is a miss, and a miss answers "holds"
    }
    pf->go_calls = xcalloc(les->go_call_count, sizeof(ReleaseGoCall));
    pf->go_call_count = les->go_call_count;
    for (size_t k = 0; k < les->go_call_count; k++) {
        pf->go_calls[k].call = les->go_calls[k].call;
        pf->go_calls[k].held = xcalloc(pf->count, sizeof(bool));
    }
    for (size_t i = 0; i < pf->count; i++) {
        const size_t slot = local_escape_local_index(les, pf->decisions[i].local_name);
        for (size_t k = 0; k < les->go_call_count; k++) {
            pf->go_calls[k].held[i] = local_escape_go_call_holds(les, k, slot);
        }
    }
}

// The sites that are fresh temporaries, in a new array of the caller. The plan needs the
// answers now, because binding_is_owned reads `pe`, which the plan does not keep.
static size_t owned_sites(Collected* c, const ParamEscapeResult* pe,
                          ASTNode* const* sites, size_t count, const ASTNode*** owned) {
    if (count == 0U) { return 0; }
    *owned = calloc(count, sizeof(const ASTNode*));
    if (!*owned) { return 0; }   // no site is owned, which is the safe answer
    size_t owned_count = 0;
    for (size_t i = 0; i < count; i++) {
        if (binding_is_owned(c, pe, sites[i])) {
            (*owned)[owned_count++] = sites[i];
        }
    }
    return owned_count;
}

ReleasePlan* release_plan_analyze(ASTNode* program) {
    ParamEscapeResult* pe = param_escape_analyze(program);
    LocalEscapeResult* le = local_escape_analyze(program, pe);
    ReleasePlan* plan = release_plan_build(pe, le);
    local_escape_result_free(le);
    param_escape_result_free(pe);
    return plan;
}

ReleasePlan* release_plan_build(ParamEscapeResult* pe, const LocalEscapeResult* le) {
    ReleasePlan* plan = calloc(1, sizeof(ReleasePlan));
    if (!plan || !pe || !le || pe->count == 0U) { return plan; }
    // Condition 2 reads returns_fresh, and only this pass fills it.
    returns_fresh_compute(pe, le);

    plan->functions = calloc(pe->count, sizeof(ReleasePlanFunction));
    if (!plan->functions) {
        free(plan);
        return NULL;
    }

    for (size_t f = 0; f < pe->count; f++) {
        // NO ENTRY FOR A METHOD: its locals get no release today. A function with the
        // name of a method must not get the verdicts of the method either, as it did
        // when the plan was keyed by the name (release_decision_test row 98).
        if (pe->summaries[f].is_method) { continue; }
        FuncDeclNode* d = pe->summaries[f].decl;
        const char* name = d->name;

        Collected c = { 0 };
        c.decl = d;
        WalkCtx ctx = { .out = &c, .block_depth = 0, .arena_depth = 0,
                        .in_loop_header = false, };
        walk_stmts(&ctx, d->body);
        c.addr_unknown = !returns_fresh_addr_taken(d, &c.addr_names, &c.addr_count)
                         || !returns_fresh_field_addr_taken(d, &c.field_addr_names,
                                                            &c.field_addr_count);
        note_calls(&c, d);
        const LocalEscapeSummary* les = local_escape_of_decl(le, d);
        for (size_t i = 0; i < c.count; i++) {
            c.items[i].taint_slot = local_escape_local_index(les, c.items[i].name);
        }
        mark_block_escapes(&c, les);
        mark_shared_elems(&c, pe, les);

        // plan->count rises at most once for each summary.
        GOO_ASSERT(plan->count < pe->count);
        ReleasePlanFunction* pf = &plan->functions[plan->count];
        pf->decl = d;
        pf->count = 0;
        // The walk is complete, so no local is added below. One entry for each.
        const size_t local_count = c.count;
        pf->decisions = local_count ? calloc(local_count, sizeof(ReleaseDecision)) : NULL;
        if (local_count && !pf->decisions) {
            collected_free(&c);
            continue;   // drop this function; a missing entry refuses, which is safe
        }

        for (size_t i = 0; i < local_count; i++) {
            pf->decisions[i].local_name = xstrdup(c.items[i].name);
            if (!pf->decisions[i].local_name) continue;
            pf->decisions[i].verdict = decide(&c, &c.items[i], pe, le, name);
            // DIAGNOSTIC ONLY, captured HERE so it cannot drift. `decide` reads
            // the same `le` on the same line, so this records the reason set
            // the verdict was actually taken from rather than one recomputed
            // later from a table that may have moved on. Nothing branches on
            // it -- see the field's comment in release_decision.h.
            pf->decisions[i].diagnostic_reasons =
                local_escape_local_reasons(le, name, c.items[i].name);
            pf->count++;
        }

        // Does this local's slice own its elements? True only when EVERY value
        // that reached its slots is a fresh temporary. One borrowed element
        // poisons the local, because the release walks the whole buffer and
        // cannot skip an entry.
        //
        // Unlike a map key, ownership here is not per entry: the release site
        // is a single `for i < len` walk, so it is all of them or none.
        //
        // TWO WAYS TO OWN, and they are not symmetric:
        //   `any`         -- the program STORED into the slice, by literal or
        //                    by append, and every stored value was fresh.
        //   `from_binding`-- the slice ARRIVED populated, from a shim whose
        //                    table row proves it allocated each element.
        //
        // `all_owned` gates BOTH. A Split result that later takes a borrowed
        // element by append must read false: the elements Split made are owned,
        // the appended one is not, and one walk cannot tell them apart at
        // runtime. Refusing the whole local is the only safe answer, and elem
        // row 8 pins it.
        for (size_t i = 0; i < pf->count; i++) {
            const char* nm = pf->decisions[i].local_name;
            if (!nm) continue;
            const LocalRecord* r = find_record(&c, nm);
            bool any = false;
            bool all_owned = r && !r->elems_shared
                             && !goroutine_may_hold(le, name, nm)
                             && !range_element_is_held(&c, pe, nm)
                             && bound_elems_are_owned(&c, pe, nm);
            for (size_t j = 0; j < c.elem_count && all_owned; j++) {
                // note_elem_writes read the sites of the other locals.
                if (c.elem_sites[j].path || strcmp(c.elem_sites[j].target, nm) != 0) {
                    continue;
                }
                any = true;
                if (!binding_is_owned(&c, pe, c.elem_sites[j].expr)) {
                    all_owned = false;
                }
            }
            bool from_binding = binding_returns_owned_elems(&c, nm);
            // An unreadable walk may have missed a store, so the answer is
            // false here and not only behind codegen's RELEASE_OK gate.
            pf->decisions[i].owns_elems = !c.unreadable && !c.elem_sites_lost
                                          && all_owned && (any || from_binding);
        }

        // Only a key EXPRESSION that is a fresh temporary. A name is never handed
        // over: its own release frees it, and the program can read it after the
        // store (issue #602).
        pf->owned_key_count = owned_sites(&c, pe, c.key_sites, c.key_count, &pf->owned_keys);
        pf->owned_concat_count = owned_sites(&c, pe, c.concat_sites, c.concat_count,
                                             &pf->owned_concat_operands);

        copy_go_calls(pf, les);

        plan->count++;
        collected_free(&c);
    }
    return plan;
}

void release_plan_free(ReleasePlan* plan) {
    if (!plan) return;
    for (size_t i = 0; i < plan->count; i++) {
        ReleasePlanFunction* pf = &plan->functions[i];
        for (size_t j = 0; j < pf->count; j++) free(pf->decisions[j].local_name);
        free(pf->decisions);
        // The elements are borrowed AST nodes; only the array is ours.
        free(pf->owned_keys);
        free(pf->owned_concat_operands);
        for (size_t k = 0; k < pf->go_call_count; k++) {
            free(pf->go_calls[k].held);
        }
        free(pf->go_calls);
    }
    free(plan->functions);
    free(plan);
}

const ReleasePlanFunction* release_plan_find(const ReleasePlan* plan, const FuncDeclNode* decl) {
    for (size_t i = 0; plan && i < plan->count; i++) {
        if (plan->functions[i].decl == decl) { return &plan->functions[i]; }
    }
    return NULL;
}

static const ReleaseDecision* find_decision(const ReleasePlanFunction* fn, const char* local) {
    for (size_t i = 0; fn && local && i < fn->count; i++) {
        if (strcmp(fn->decisions[i].local_name, local) == 0) { return &fn->decisions[i]; }
    }
    return NULL;
}

static bool holds_node(const ASTNode* const* nodes, size_t count, const ASTNode* wanted) {
    for (size_t i = 0; i < count; i++) {
        if (nodes[i] == wanted) { return true; }
    }
    return false;
}

ReleaseVerdict release_plan_verdict(const ReleasePlanFunction* fn, const char* local) {
    const ReleaseDecision* decision = find_decision(fn, local);
    return decision ? decision->verdict : RELEASE_NO_NO_BINDING;
}

bool release_plan_should_release(const ReleasePlanFunction* fn, const char* local) {
    return release_plan_verdict(fn, local) == RELEASE_OK;
}

bool release_plan_slice_owns_elems(const ReleasePlanFunction* fn, const char* local) {
    const ReleaseDecision* decision = find_decision(fn, local);
    return decision && decision->owns_elems;
}

// Fails closed on every miss, exactly as local_escape_local_reasons does, so
// the two agree about what "I cannot answer" looks like.
EscapeReasons release_plan_diagnostic_reasons(const ReleasePlanFunction* fn, const char* local) {
    const ReleaseDecision* decision = find_decision(fn, local);
    return decision ? decision->diagnostic_reasons : ESCAPE_REASON_ALL;
}

bool release_plan_key_is_owned(const ReleasePlanFunction* fn, const ASTNode* key_expr) {
    return fn && key_expr && holds_node(fn->owned_keys, fn->owned_key_count, key_expr);
}

bool release_plan_concat_operand_is_owned(const ReleasePlanFunction* fn, const ASTNode* operand) {
    return fn && operand && holds_node(fn->owned_concat_operands, fn->owned_concat_count, operand);
}

bool release_plan_go_call_holds(const ReleasePlanFunction* fn, const ASTNode* call,
                                const char* local) {
    const ReleaseDecision* decision = find_decision(fn, local);
    if (!decision || !call) { return true; }
    for (size_t k = 0; k < fn->go_call_count; k++) {
        if (fn->go_calls[k].call == call) { return fn->go_calls[k].held[decision - fn->decisions]; }
    }
    return true;
}

const char* release_verdict_name(ReleaseVerdict v) {
    switch (v) {
        case RELEASE_OK:            return "RELEASE_OK";
        case RELEASE_NO_ESCAPES:    return "RELEASE_NO_ESCAPES";
        case RELEASE_NO_NOT_OWNED:  return "RELEASE_NO_NOT_OWNED";
        case RELEASE_NO_ARENA:      return "RELEASE_NO_ARENA";
        case RELEASE_NO_LOOP_SCOPE: return "RELEASE_NO_LOOP_SCOPE";
        case RELEASE_NO_REBOUND:    return "RELEASE_NO_REBOUND";
        case RELEASE_NO_ALIASED:    return "RELEASE_NO_ALIASED";
        case RELEASE_NO_BLOCK_ESCAPE: return "RELEASE_NO_BLOCK_ESCAPE";
        case RELEASE_NO_ADDR_TAKEN: return "RELEASE_NO_ADDR_TAKEN";
        case RELEASE_NO_NO_BINDING: return "RELEASE_NO_NO_BINDING";
        case RELEASE_NO_UNKNOWN:    return "RELEASE_NO_UNKNOWN";
    }
    return "RELEASE_NO_UNKNOWN";
}
