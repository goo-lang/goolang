// Finds what else can reach the value of a local (conditions 6, 7 and 8).

#include "param_escape.h"
#include "local_escape.h"
#include "types.h"
#include <string.h>
#include "src/types/release_decision_internal.h"

// May `holder` hold the value of `source`? Two array reads: the slots replace a
// search by name, which made the time of the plan grow too fast (#694).
static bool record_may_hold(const LocalEscapeSummary* les, const LocalRecord* holder,
                            const LocalRecord* source) {
    return local_escape_may_hold_at(les, holder->taint_slot, source->taint_slot);
}

// ---------------------------------------------------------------------------
// Condition 6 — the loop-carried store, read from local_escape's taint
// ---------------------------------------------------------------------------

// Mark every loop-declared local whose value a SHALLOWER local may hold. That
// holder outlives one iteration of the local's declaring loop, so a release at
// iteration end frees memory the holder still reaches.
//
// A FLOW, NOT A MENTION, and that is finding C4. The old test marked a local
// only when its NAME appeared in the right-hand side of a store into a
// shallower target. `y := x[1:]; outer = y` names only `y` in the store, so `x`
// was released while `outer` still pointed into its buffer. local_escape's
// taint follows the value through `y`, through `parts[i]`, through a field and
// through any chain of locals, so condition 6 asks it instead of the names.
//
// A NAME DECLARED MORE THAN ONCE is one record, and this function cannot tell
// which declaration is in scope at a store. So a holder is compared by its
// SHALLOWEST declaration and a source by its DEEPEST, which is the pairing
// that refuses more. See LocalRecord.min_decl_depth.
//
// A LOOP-HEADER HOLDER OUTLIVES THE ITERATION AT THE SAME DEPTH. The `p` of
// `for p := ""; p != s; n++` is recorded at the loop's own depth, the depth of
// the body's locals, but it lives across every iteration and the next
// condition reads it. So `p = x` in the body frees `x` under `p` unless the
// header counts as longer-lived. Measured: tests/arc_uaf/loop_view_header_var
// read freed memory in goo_string_eq.
//
// WHY AN UNDECLARED HOLDER IS SKIPPED. A record that was only ever assigned is
// a parameter, a named result or a global. None of them is a local of
// local_escape's LocalEnv, so a store into one is a GLOBAL_STORE sink: every
// value it receives already escapes, and condition 1 refuses its source.
//
// FAILS CLOSED otherwise. local_escape_may_hold answers true for any name it
// does not know, and for every pair when the function has no summary.
void mark_block_escapes(Collected* c, const LocalEscapeSummary* les) {
    for (size_t i = 0; i < c->count; i++) {
        LocalRecord* r = &c->items[i];
        if (!r->declared || r->max_decl_depth == 0) {
            continue;
        }
        // The record itself is a candidate holder too. Two locals of one name
        // share one record and one taint row, so the shallower one may hold
        // the deeper one's value; the depth test below answers false for a
        // name declared at one depth only.
        for (size_t j = 0; j < c->count && !r->block_escapes; j++) {
            const LocalRecord* holder = &c->items[j];
            bool outlives = holder->declared
                            && (holder->min_decl_depth < r->max_decl_depth
                                || holder->min_header_depth <= r->max_decl_depth);
            if (outlives && record_may_hold(les, holder, r)) {
                r->block_escapes = true;
            }
        }
    }
}

static bool expr_names_local(ASTNode* e, const char* target, bool* unknown);

// Record how the element sites reach each local. A path that the scanner cannot
// read counts as naming every local.
static void note_elem_writes(Collected* c, const LocalEscapeSummary* les) {
    for (size_t j = 0; j < c->elem_count; j++) {
        ASTNode* path = c->elem_sites[j].path;
        if (!path) {
            LocalRecord* target = find_record(c, c->elem_sites[j].target);
            if (target) {
                target->stored_into = true;
            }
            continue;
        }
        for (size_t i = 0; i < c->count; i++) {
            LocalRecord* t = &c->items[i];
            bool unknown = false;
            if (!expr_names_local(path, t->name, &unknown) && !unknown) {
                continue;
            }
            t->written_through_path = true;
            // A holders-only site hands over an element of t, see
            // Collected.elem_sites. It is still a write into the array of t when
            // t may hold itself, and local_escape says so for a declared local.
            if (!c->elem_sites[j].holders_only || (t->declared && record_may_hold(les, t, t))) {
                t->elems_shared = true;
            }
        }
    }
}

// Mark each local whose array something other than a store into that local can
// write. Such an array can take an element that no element site of the local
// records, so a release of its elements could free memory that others own.
//
// EACH HOLDER GETS ONE VISIT, whatever the number of element sites. The plan
// once asked about each holder again for each site and each source, and a
// function with 400 locals compiled for more than a minute (#694).
//
// WHY AN UNDECLARED HOLDER IS SKIPPED, as in mark_block_escapes: a parameter,
// named result or global holding source's array makes source escape, and
// condition 1 already refuses it.
//
// A declared holder writes into the arrays that it may hold in three ways:
//
// 1. ITS ADDRESS IS TAKEN. `q := p[:]; r := &q[0]; *r = v` writes p's slot 0
//    through r, a store no element site records: condition 8 refuses q, but p
//    reads as unaliased. So the address of any holder of p counts against p's
//    elements, exactly as the address of p itself does (where condition 8
//    refuses p outright).
//
// 2. A WRITE THROUGH A PATH THAT NAMES IT (`q[0]`, `b.f`). No fresh-holder
//    exemption here: b being a fresh struct literal says nothing about the array
//    in its field b.f.
//
// 3. A STORE INTO ITS SLOTS (`q := nm`, `q := nm[:1]`). It lands in source's
//    array only if the holder may share that array, and local_escape's taint is
//    the sound answer to "may holder hold source". It is also a coarse one: it
//    cannot tell holding the ARRAY from holding a value BUILT FROM an element,
//    so a new slice filled with `strings.ToUpper(w)` for each w of source reads
//    as a holder. The test of the holder's values removes exactly that case: a
//    holder whose every binding is a fresh allocation only ever writes an array
//    of its own, because its appends grow that array and nothing rebinds it to
//    another.
void mark_shared_elems(Collected* c, const ParamEscapeResult* pe,
                       const LocalEscapeSummary* les) {
    note_elem_writes(c, les);
    for (size_t i = 0; i < c->count; i++) {
        const LocalRecord* holder = &c->items[i];
        const bool writes = holder->written_through_path || address_taken(c, holder->name)
                            || (holder->stored_into && !all_values_release_safe(c, pe, holder));
        if (!holder->declared || !writes) {
            continue;
        }
        for (size_t k = 0; k < c->count; k++) {
            LocalRecord* source = &c->items[k];
            if (source != holder && record_may_hold(les, holder, source)) {
                source->elems_shared = true;
            }
        }
    }
}

// Does any expression under `e` name `target`?
//
// Sets *unknown on a node kind it cannot descend, which the caller reads as
// "assume an alias", and for a good reason: an alias this scanner cannot see is
// a use-after-free, not lost precision.
static bool expr_names_local(ASTNode* e, const char* target, bool* unknown) {
    if (!e) return false;

    switch (e->type) {
        case AST_IDENTIFIER: {
            const char* n = ((IdentifierNode*)e)->name;
            return n && strcmp(n, target) == 0;
        }
        case AST_LITERAL:
            return false;
        case AST_BINARY_EXPR:
            return expr_names_local(((BinaryExprNode*)e)->left, target, unknown)
                || expr_names_local(((BinaryExprNode*)e)->right, target, unknown);
        case AST_UNARY_EXPR:
            return expr_names_local(((UnaryExprNode*)e)->operand, target, unknown);
        case AST_POSTFIX_EXPR:
            return expr_names_local(((PostfixExprNode*)e)->operand, target, unknown);
        case AST_CALL_EXPR: {
            CallExprNode* call = (CallExprNode*)e;
            if (expr_names_local(call->function, target, unknown)) return true;
            for (ASTNode* a = call->args; a; a = a->next) {
                if (expr_names_local(a, target, unknown)) return true;
            }
            return false;
        }
        case AST_INDEX_EXPR:
            return expr_names_local(((IndexExprNode*)e)->expr, target, unknown)
                || expr_names_local(((IndexExprNode*)e)->index, target, unknown);
        case AST_SELECTOR_EXPR:
            return expr_names_local(((SelectorExprNode*)e)->expr, target, unknown);
        case AST_SLICE_INDEX_EXPR: {
            SliceIndexExprNode* s = (SliceIndexExprNode*)e;
            return expr_names_local(s->expr, target, unknown)
                || expr_names_local(s->low, target, unknown)
                || expr_names_local(s->high, target, unknown);
        }
        case AST_SLICE_EXPR:
            for (ASTNode* x = ((SliceLitNode*)e)->elements; x; x = x->next) {
                if (expr_names_local(x, target, unknown)) return true;
            }
            return false;
        case AST_ARRAY_LITERAL:
            for (ASTNode* x = ((ArrayLitNode*)e)->elements; x; x = x->next) {
                if (expr_names_local(x, target, unknown)) return true;
            }
            return false;
        // A MAP LITERAL IS TAGGED AST_PAREN_EXPR (include/ast.h): that enum
        // slot was reserved for parenthesized expressions, which Goo parses
        // inline as identity, so the slot was free.
        case AST_PAREN_EXPR: {
            MapLitNode* m = (MapLitNode*)e;
            for (ASTNode* k = m->keys; k; k = k->next) {
                if (expr_names_local(k, target, unknown)) return true;
            }
            for (ASTNode* v = m->values; v; v = v->next) {
                if (expr_names_local(v, target, unknown)) return true;
            }
            return false;
        }
        case AST_STRUCT_LITERAL:
            for (ASTNode* f = ((StructLiteralNode*)e)->field_values; f; f = f->next) {
                if (expr_names_local(f, target, unknown)) return true;
            }
            return false;
        default:
            *unknown = true;
            return false;
    }
}

// Does a `for ... range X` loop store into `name` while X may hold its value?
//
// THE RANGE TEMPORARY. `for _, v := range xs` evaluates xs ONCE and iterates
// that header to the end of the loop. It has no name, so no record holds it and
// has_alias cannot see it. A store into xs inside the body frees what the slot
// held -- the old value at a rebind, the replaced array at a self-append -- and
// the loop then reads freed memory. Measured on both paths before this rule:
// tests/arc_uaf/append_alias_range.goo (self-append) and
// tests/arc_uaf/range_rebind_string.goo (rebind, invalid read in
// goo_utf8_decode).
//
// ONLY THE BODY'S STORES. A store before the loop happens before the range
// expression is evaluated, and one after it happens when the temporary is dead.
// An enclosing loop that re-runs the range re-evaluates it, so that is the same
// two cases again.
//
// A range expression this scanner cannot read counts as naming `name`.
static bool range_rebinds_source(Collected* c, const char* name) {
    for (size_t i = 0; i < c->range_count; i++) {
        // A span past the log would read names that were never written, and
        // a NULL name is not a mismatch strcmp can answer.
        GOO_ASSERT(c->range_sites[i].begin <= c->range_sites[i].end
                   && c->range_sites[i].end <= c->store_count);
        bool stores = false;
        for (size_t j = c->range_sites[i].begin; j < c->range_sites[i].end && !stores; j++) {
            stores = strcmp(c->store_log[j], name) == 0;
        }
        if (!stores) {
            continue;
        }
        bool unknown = false;
        bool named = expr_names_local(c->range_sites[i].expr, name, &unknown);
        if (named || unknown) {   // unknown: fail closed
            return true;
        }
    }
    return false;
}

static bool value_holds_local(Collected* c, const ParamEscapeResult* pe, ASTNode* v, const char* name);
static bool range_gives_value(Collected* c, const ParamEscapeResult* pe, const char* name);

static bool list_holds_local(Collected* c, const ParamEscapeResult* pe, ASTNode* list, const char* name) {
    for (ASTNode* v = list; v; v = v->next) {
        if (value_holds_local(c, pe, v, name)) {
            return true;
        }
    }
    return false;
}

// Can the value of `v` point into the memory that the local `name` holds?
//
// More exact than expr_names_local, which answers for each mention: the literal
// `&Node{val: head.val, next: nil}` mentions head and keeps nothing of it. A part whose
// type has no pointer keeps nothing, and neither does a part that is fresh memory. A
// part without a type, or one that the scanner cannot read, counts as a pointer.
static bool value_holds_local(Collected* c, const ParamEscapeResult* pe, ASTNode* v, const char* name) {
    if (!v || type_has_no_pointer(v->node_type)) {
        return false;
    }
    switch (v->type) {
        case AST_STRUCT_LITERAL:
            return list_holds_local(c, pe, ((StructLiteralNode*)v)->field_values, name);
        case AST_SLICE_EXPR:      // a slice literal (SliceLitNode)
            return list_holds_local(c, pe, ((SliceLitNode*)v)->elements, name);
        case AST_ARRAY_LITERAL:
            return list_holds_local(c, pe, ((ArrayLitNode*)v)->elements, name);
        case AST_PAREN_EXPR:      // a map literal (MapLitNode)
            return list_holds_local(c, pe, ((MapLitNode*)v)->keys, name)
                || list_holds_local(c, pe, ((MapLitNode*)v)->values, name);
        default:
            break;
    }
    if (release_is_addr_of_composite(v)) {
        return value_holds_local(c, pe, ((UnaryExprNode*)v)->operand, name);
    }
    // A method value is fresh memory that holds its receiver, see has_alias.
    if (binding_is_owned(c, pe, v) && !is_method_value(v)) {
        return false;
    }
    bool unknown = false;
    return expr_names_local(v, name, &unknown) || unknown;
}

// Does another local hold a second pointer to what this one holds?
//
// THIS IS THE CONDITION NOTHING ELSE PROVIDES. `p := last` keeps a pointer to
// last's buffer WITHOUT making it outlive the function, so local_escape reports
// nothing and condition 1 passes. Releasing at last's next store then leaves `p`
// dangling inside the same function -- an invalid read, not a leak.
//
// COMPLETE BY CONSTRUCTION. Every binding in the function flows through
// note_declaration or note_assignment, so every value another local could have
// taken is in some record's `values` -- or, where that value is NULL, in
// `held_exprs`, which holds what the NULL-valued local is a view of. A
// statement kind the walk cannot read sets `unreadable` and refuses the whole
// function before this is ever consulted.
//
// A HOLDER THAT IS NOT A LOCAL is condition 1's, not this function's. A store
// through a field, an index or a pointer is CONTAINER_STORE, an appended
// element is CALL_OPAQUE, and a return, a global, a channel, a closure, a `go`
// or a `defer` argument each have a reason of their own (escape_core.c). Any
// of them marks the local, and decide() refuses it before this runs.
//
// WIDER THAN A BARE IDENTIFIER, because `p := borrow(last)` aliases just as hard
// as `p := last` when the callee returns its argument. So any MENTION inside a
// value that could carry a pointer out counts.
//
// AN OWNED VALUE IS PRUNED WHOLE, and that is what makes this usable rather than
// merely safe -- with ONE exception. binding_is_owned means "this expression
// yields FRESH memory": a new/composite, a concat, an owned call result, a
// non-retaining shim. A concat copies, new(T) holds nothing, and an owned call
// result holds no argument (param_escape_call_result_is_owned requires
// !return_escapes). A COMPOSITE LITERAL is the exception: it is fresh memory
// that holds its own elements, so it is scanned like any other value.
//
// MEASURED, not reasoned. Without this prune, scanning every mention refused
// `u := strings.ToUpper(last)` -- an ordinary read into a new local, which
// COPIES -- and the daemon shape reclaimed nothing. The probe went from 32 bytes
// back to 15,890. Reading the answer out of condition 2's own table is what
// separates "names it" from "could still be holding it".
static bool name_has_alias(Collected* c, const ParamEscapeResult* pe, const char* name) {
    // Every name compared below goes to strcmp; decide() only asks for a
    // record's own name, which is never NULL.
    GOO_ASSERT(name != NULL);
    for (size_t i = 0; i < c->count; i++) {
        LocalRecord* other = &c->items[i];
        const bool own = strcmp(other->name, name) == 0;
        for (size_t j = 0; j < other->value_count; j++) {
            ASTNode* v = other->values[j];
            // Nothing bound, or a number that the program read from the object (`n := p.v`).
            if (!v || type_has_no_pointer(v->node_type)) continue;
            // Its own value is not a second holder (`s = s + "x"` copies), except
            // when it is built around the old one: after `head = &Node{next: head}`
            // the new node holds the node that this store would release.
            if (own) {
                if ((is_composite_value(v) || is_method_value(v)) && value_holds_local(c, pe, v, name)) {
                    return true;
                }
                continue;
            }
            // Fresh: cannot alias -- EXCEPT a composite literal, which is
            // fresh memory built FROM its elements. `Holder{p: x}` and
            // `[]*Box{x}` hold x, and the store release on `x = ...` freed the
            // box they still read (review C-1). Scan a composite, nested
            // literals included, like any other value.
            //
            // A METHOD VALUE is the same case: fresh memory that HOLDS its
            // receiver (a pointer, or a copy of a slice or string header that
            // shares the buffer). `g := xs.n; xs = L{...}; g()` reads the old
            // array through g's env. Condition 8 refuses xs today, because
            // returns_fresh counts any method value as an address of its root,
            // but that is a different rule and must not be the only one.
            if (binding_is_owned(c, pe, v) && !is_composite_value(v) &&
                !is_method_value(v)) continue;
            bool unknown = false;
            if (expr_names_local(v, name, &unknown)) return true;
            if (unknown) return true;   // fail closed
        }
    }
    // No prune here: the local these feed is a VIEW of the expression (a type
    // switch's `v`, an if-let's value, one of several results), so a mention
    // means the view may point into `name`'s memory.
    for (size_t i = 0; i < c->held_count; i++) {
        bool unknown = false;
        bool named = expr_names_local(c->held_exprs[i], name, &unknown);
        if (named || unknown) {   // unknown: fail closed
            return true;
        }
    }
    // The one unnamed holder that outlives a statement, and what it gives to other locals.
    return range_rebinds_source(c, name) || range_gives_value(c, pe, name);
}

// The values of `range xs` are copies of what xs holds, and so are those of `range p.list`,
// `range xs[i]` and `range xs[1:]`. They can hold a part of the local, and not its own object.
static bool range_reads_contents_of(const ASTNode* e, const char* name) {
    while (e) {
        switch (e->type) {
            case AST_IDENTIFIER: {
                const char* n = ((const IdentifierNode*)e)->name;
                return n && strcmp(n, name) == 0;
            }
            case AST_SELECTOR_EXPR:    e = ((const SelectorExprNode*)e)->expr; break;
            case AST_INDEX_EXPR:       e = ((const IndexExprNode*)e)->expr; break;
            case AST_SLICE_INDEX_EXPR: e = ((const SliceIndexExprNode*)e)->expr; break;
            default:                   return false;
        }
    }
    return false;
}

static bool name_part_is_held(Collected* c, const ParamEscapeResult* pe, const char* name);

// Does another local hold what the loop gave to its key or value variable? The records of these
// variables have a NULL value, so the values of the other records do not lead to `site->expr`.
//
// ONE VISIT OF EACH LOOP IN A SEARCH. The answer to the search is true if one holder is found
// on any way, so a loop that the search knows already adds nothing.
static bool range_variable_is_held(Collected* c, const ParamEscapeResult* pe, RangeSite* site) {
    if (site->visited) { return false; }
    site->visited = true;
    const char* const names[] = { site->key_name, site->value_name };
    bool held = false;
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !held; i++) {
        held = names[i] && (name_has_alias(c, pe, names[i]) || name_part_is_held(c, pe, names[i]));
    }
    return held;
}

// Does a range loop give the value of `name` to another local? After
// `for _, k := range []*Node{p} { s = k }` the local s holds the node of p.
static bool range_gives_value(Collected* c, const ParamEscapeResult* pe, const char* name) {
    for (size_t i = 0; i < c->range_count; i++) {
        RangeSite* site = &c->range_sites[i];
        if (!range_reads_contents_of(site->expr, name) && value_holds_local(c, pe, site->expr, name)
            && range_variable_is_held(c, pe, site)) {
            return true;
        }
    }
    return false;
}

static bool name_part_is_held(Collected* c, const ParamEscapeResult* pe, const char* name) {
    for (size_t i = 0; i < c->range_count; i++) {
        bool unknown = false;
        if ((expr_names_local(c->range_sites[i].expr, name, &unknown) || unknown)
            && range_variable_is_held(c, pe, &c->range_sites[i])) {
            return true;
        }
    }
    return false;
}

static void start_range_search(Collected* c) {
    for (size_t i = 0; i < c->range_count; i++) {
        c->range_sites[i].visited = false;
    }
}

bool has_alias(Collected* c, const ParamEscapeResult* pe, const char* name) {
    start_range_search(c);
    return name_has_alias(c, pe, name);
}

// The elements must not go with xs if another local has one of them (#887). The array itself
// can, because the loop variable is a copy of the element.
bool range_part_is_held(Collected* c, const ParamEscapeResult* pe, const char* name) {
    start_range_search(c);
    return name_part_is_held(c, pe, name);
}

// Is `&name` taken anywhere in the function? Fails closed: an unreadable walk
// answers true for every name.
bool address_taken(const Collected* c, const char* name) {
    if (c->addr_unknown) {
        return true;
    }
    // A count with no array would read through NULL below.
    GOO_ASSERT(c->addr_count == 0U || c->addr_names != NULL);
    for (size_t i = 0; i < c->addr_count; i++) {
        if (strcmp(c->addr_names[i], name) == 0) {
            return true;
        }
    }
    return false;
}
