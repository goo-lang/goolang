// The facts and functions that the files of the release decision share. It is private to them.
#ifndef GOO_RELEASE_DECISION_INTERNAL_H
#define GOO_RELEASE_DECISION_INTERNAL_H

#include "param_escape.h"
#include "local_escape.h"
#include "types.h"

// ---------------------------------------------------------------------------
// Per-function collection
// ---------------------------------------------------------------------------

typedef struct {
    char*     name;          // owned
    ASTNode*  bound_value;   // the declaration's initial value; may be NULL
    int       binding_count; // declarations plus assignments
    // BREAK-SCOPE nesting at the DECLARATION, and it MUST equal
    // codegen->cfctx.loop_depth at the same point in the same program.
    //
    // NOT "for-loop nesting", which is what it counted until 2026-08-01 and
    // what its old name said. cfctx raises this for a `switch`, a type switch
    // and a `select` as well as a `for` (cfctx_push_break_scope), because each
    // is a target a `break` can leave. Counting only `for` here made a
    // switch-case local and a loop-body local read as the SAME depth, so
    // condition 6 did not mark a store between them -- while codegen filed the
    // case local one level deeper and released it at the switch's `break`,
    // leaving the loop-body local pointing at freed memory.
    //
    // Measured, not reasoned: examples/arc_loop_carried_probe.goo's
    // switchBreak() reported 3 invalid reads through ToUpper, exit 0, plausible
    // output. If cfctx gains or loses a scope kind, this walk must follow.
    int       block_depth;
    int       arena_depth;   // the deepest arena nesting of all DECLARATIONS of the name
    bool      declared;      // a declaration was seen (not only an assignment)

    // CONDITION 6. A local declared at a SHALLOWER depth may hold this local's
    // value, so the value outlives one iteration of this local's declaring
    // loop. Set by mark_block_escapes after the walk, from local_escape's
    // taint. Only consulted when max_decl_depth > 0 -- at function scope the
    // release is at function exit, and another function-scope local holding
    // the value changes nothing about when that exit happens.
    bool      block_escapes;

    // The index of this name in the local_escape summary of the function, or
    // ESCAPE_NO_SLOT. The tests below ask about pairs of locals, and a search by
    // name for each pair made the plan slow (#694).
    size_t    taint_slot;

    // Something other than a direct store into this local can write into its
    // array. Set by mark_shared_elems after the walk.
    bool      elems_shared;

    // For mark_shared_elems only: an element site stores into this local's
    // slots, or writes through a path that names it.
    bool      stored_into;
    bool      written_through_path;

    // Declared by the loop HEADER -- the `i` of `for i := 0; ...`, or a range
    // clause's key/value name -- rather than by the body.
    //
    // ITS LIFETIME IS THE LOOP, NOT THE ITERATION. `for p := new(int); *p < n;`
    // reads `p` in the condition of every following iteration, so an
    // iteration-end release frees it under the test that is about to run. The
    // body's locals have no such reader, which is the whole distinction
    // condition 6 relaxes condition 4 for. This keeps the header out of it.
    //
    // NOT left to condition 2 to catch. A range key/value is refused there as a
    // view (a NULL binding), and `i` is an integer codegen records no slot for,
    // so both are safe today for reasons that are NOT this one -- which is
    // exactly the "safe by accident" shape the measurement that motivated
    // condition 6 recorded as finding 2.
    bool      loop_header;

    // THE DEPTHS OF EVERY DECLARATION OF THIS NAME, folded. One record holds
    // every local of one name, and block_depth and loop_header above describe
    // the FIRST declaration only. Condition 6 cannot tell which declaration is
    // in scope at a given store, so it takes the answer that refuses more:
    //
    //   min_decl_depth    the SHALLOWEST declaration, which lives longest.
    //                     Used for the HOLDER role.
    //   max_decl_depth    the DEEPEST declaration, which dies first. Used for
    //                     the SOURCE role, and it decides whether condition 6
    //                     is asked at all.
    //   min_header_depth  the shallowest LOOP-HEADER declaration, or INT_MAX.
    //                     A header lives across every iteration of the depth
    //                     it is recorded at.
    //
    // Measured: a holder declared first inside an earlier loop and again at
    // function scope kept the depth of the first, so the view it held was
    // released under it (tests/arc_uaf/loop_view_shadowed_holder.goo).
    int       min_decl_depth;
    int       max_decl_depth;
    int       min_header_depth;

    // EVERY value ever bound to this name, in source order, borrowed AST nodes.
    //
    // A NULL ENTRY IS REFUSED, NOT TRUSTED. note_declaration takes NULL for a
    // select or type-switch bind (`v := <-ch`), where the slot holds a real value
    // that this walk did not describe.
    //
    // `var xs []T` has no value either, and there the slot is zero: a release of
    // it does nothing. That declaration records ITSELF, its AST_VAR_DECL node, so
    // the two cases stay apart. Only a slice does this. `var s string` and the
    // other types still record NULL and wait for rows of their own.
    //
    // `bound_value` above is the FIRST of these and stays, because conditions 2
    // and owns_elems ask about the declaration specifically. This list is what
    // the REBOUND path needs instead: the release site is the store, and at run
    // time that store cannot tell which value the slot happens to hold, so
    // every value has to be safe to release or none of them is.
    ASTNode** values;
    size_t    value_count;
    size_t    value_cap;

    // A value reached this slot that `values` cannot describe -- today only a
    // COMPOUND assignment, whose stored result is `lhs op rhs` and has no AST
    // node of its own. Poisons the rebound path on its own, because a list that
    // silently omits a value would let that value be freed unexamined.
    bool      has_unsafe_value;

    // `L = append(L, ...)` was seen for this name. A self-append is not a
    // binding, so binding_count does not move, but codegen frees the array the
    // append replaced when the local reads RELEASE_OK
    // (codegen_arc_release_replaced_buffer). That free happens in the MIDDLE
    // of the function, so condition 7 must hold for this local exactly as it
    // must for a rebound one. See decide().
    bool      self_appended;
} LocalRecord;

// A `for key, value := range expr` loop. Its body has the entries begin to end of store_log.
// A variable that the loop does not have is NULL. The names and the expression are borrowed.
typedef struct {
    ASTNode*    expr;
    const char* key_name;
    const char* value_name;
    size_t      begin;
    size_t      end;
    // The search of has_alias or of range_part_is_held was here. Two loops can hold values of
    // each other, and a second visit of each inner loop doubles the time for each level.
    bool        visited;
} RangeSite;

typedef struct {
    LocalRecord* items;
    size_t       count;
    size_t       cap;
    bool         unreadable;   // an unrecognised statement kind was met

    // Every INDEX-expression assignment target's key expression, in source
    // order. `m[k] = v` contributes k. Collected during the walk and CLASSIFIED
    // afterwards, because binding_is_owned needs the callee summaries and those
    // arrive after the walk has finished.
    //
    // This module is pure AST and holds no types, so it cannot tell `m[k] = v`
    // from `arr[i] = v`. It does not try. It answers only "is this expression a
    // fresh temporary", and codegen — which does have the type — decides
    // whether the container is a map. Same two-layer split that lets the
    // integer `+` arm stay approximate.
    ASTNode**    key_sites;
    size_t       key_count;
    size_t       key_cap;

    // Every OPERAND of a `+` expression anywhere this walk reaches. A string
    // concat COPIES both operands into fresh memory, so an operand that is a
    // fresh temporary is unreachable the instant the concat returns and nothing
    // but this concat can ever free it.
    //
    // Classified after the walk, for the same reason the key sites are:
    // binding_is_owned needs the callee summaries.
    //
    // AN INTEGER `+` LANDS HERE TOO, exactly as it does in condition 2's table.
    // This module holds no types and cannot tell the two apart. Recording both
    // costs nothing, because codegen asks only at a string-concat site and it
    // is codegen that has the type. Same two-layer split as everywhere else.
    //
    // FAIL CLOSED: an expression this scanner cannot reach is simply not
    // recorded, so the operand stays borrowed and the program keeps the
    // behaviour it had before this existed.
    ASTNode**    concat_sites;
    size_t       concat_count;
    size_t       concat_cap;

    // Every expression STORED INTO a slice local, paired with that local's
    // name. `p = append(p, X)` contributes (p, X), and a slice literal
    // contributes one entry per element.
    //
    // Same question as a map key, one container along: an element is owned when
    // the expression that produced it is a fresh temporary. Classified after
    // the walk, for the same reason -- binding_is_owned needs the callee
    // summaries.
    //
    // A local with NO entry here owns no elements, which is the safe answer and
    // the behaviour every program had before this existed.
    // Two kinds of site. A DIRECT site (path == NULL) is a value stored into
    // `target`'s own array: a literal element, an append argument, `L[i] = e`.
    // A NULL expr there is a value this module cannot name (a compound
    // `L[i] += x`, a multiple assignment with no paired value); it reads as
    // never owned, through binding_is_owned(NULL).
    //
    // An INDIRECT site (path != NULL, target == NULL) is a write into an array
    // reached through `path`, which is not a bare local or a slice of one:
    // `q[0][0] = e` (path `q[0]`), `b.f[0] = e` (path `b.f`). Whose array that
    // is cannot be read off the syntax, so every local the path names is
    // suspect.
    //
    // A HOLDERS-ONLY indirect site is a slice passed to a callee through a
    // path (`fill(b.f, v)`, `fill(q[0], v)`). The callee can write the array the
    // path reaches, but a path through an element of `source` itself
    // (`strings.TrimSpace(fields[i])`) hands over the element, never source's
    // own slots, so only the OTHER locals the path names are suspect.
    struct { const char* target; ASTNode* expr; ASTNode* path; bool holders_only; } *elem_sites;
    size_t       elem_count;
    size_t       elem_cap;
    // The `append(L, ...)` calls the walk recorded as self-appends. They are
    // direct sites already; every OTHER append call is found by the complete
    // scan in returns_fresh and recorded after the walk.
    ASTNode**    self_append_calls;
    size_t       self_append_count;
    size_t       self_append_cap;
    // An element site that could not be recorded. A dropped site would let a
    // borrowed element go unseen, so this refuses element ownership to every
    // local of the function.
    bool         elem_sites_lost;

    // The function being walked. A bare call `f()` whose name is one of its
    // parameters or named results calls that variable, not a top-level f.
    const FuncDeclNode* decl;

    // CONDITION 7's OTHER TWO SOURCES. has_alias reads every record's values,
    // which is every expression a named local was bound to. Two kinds of
    // holder have no entry there.
    //
    // held_exprs: an expression that reached a local whose recorded value is
    // NULL -- the right-hand side of a count-mismatched `a, b := f(x)`, a type
    // switch's subject, an if-let's nullable. The local is a view of it, and
    // NULL cannot say of what. Borrowed AST nodes.
    ASTNode**    held_exprs;
    size_t       held_count;
    size_t       held_cap;

    // store_log: the NAME of every binding and self-append, in walk order.
    // Borrowed from the records, whose names never move. range_sites: each
    // `for ... range X` with the log span its BODY covers. The range
    // temporary is the one unnamed holder that outlives a statement: it keeps
    // X's header for the whole loop. A store into a local that X names, inside
    // that span, frees the value the loop still iterates.
    const char** store_log;
    size_t       store_count;
    size_t       store_cap;
    RangeSite*   range_sites;
    size_t       range_count;
    size_t       range_cap;

    // CONDITION 8's input: every name whose address `&name` is taken (or that
    // a closure captures), from returns_fresh_addr_taken -- the walk the
    // freshness proof already trusts, not a second copy of it. addr_unknown
    // means that walk met a node it does not model, so ANY name may be one.
    const char** addr_names;
    size_t       addr_count;
    bool         addr_unknown;
    // The struct values with a field address `&s.f`, from
    // returns_fresh_field_addr_taken. Only decide() reads it, for s itself.
    const char** field_addr_names;
    size_t       field_addr_count;
} Collected;

typedef struct {
    Collected* out;
    int        block_depth;
    int        arena_depth;
    // Walking a loop's init/post/range clause rather than its body. See
    // LocalRecord.loop_header.
    bool       in_loop_header;
} WalkCtx;

// release_bindings.c

// The record of the local `name`, or NULL. The walk can move the records, so a
// pointer from before the end of the walk is not valid after it.
LocalRecord* find_record(Collected* c, const char* name);

// Does `call` call the builtin `want`, or, if `pkg` is not NULL, `want` of the package with
// that path? False if the program declares the name of the builtin. Ask it after the walk.
bool call_is_named(Collected* c, const CallExprNode* call, const char* pkg,
                   const char* want);

bool type_has_no_pointer(const Type* t);

// Records the arrays that each call of `decl` can write. Call it after walk_stmts:
// it reads the locals and the self-appends that the walk found.
void note_calls(Collected* c, FuncDeclNode* decl);

// Records the declarations, the stores and the sites of each statement in the list `stmt`.
// An unknown statement kind sets `unreadable`, which refuses each local of the function.
void walk_stmts(WalkCtx* ctx, ASTNode* stmt);

// Is `name` a parameter, the receiver or a named result of `decl`? True if `decl` is
// NULL, because the caller cannot exclude the name.
bool release_decl_binds_name(const FuncDeclNode* decl, const char* name);

// Frees the records and the lists. The AST nodes in them are borrowed and stay.
void collected_free(Collected* c);

// release_ownership.c

bool release_is_addr_of_composite(const ASTNode* expr);

// Did the only binding of `name` give it a slice from a shim that allocates each
// element?
bool binding_returns_owned_elems(Collected* c, const char* name);

// Is `expr` a method value (`g := t.get`), and not the read of a function field? It is
// new memory that holds its receiver.
bool is_method_value(const ASTNode* expr);

// Condition 2: is `value` new memory that nobody else owns? False for NULL and for each
// form that the table does not list. `pe` must have the facts of returns_fresh_compute.
bool binding_is_owned(Collected* c, const ParamEscapeResult* pe, ASTNode* value);

// Does each value that `name` got bring only elements that the local owns?
bool bound_elems_are_owned(Collected* c, const ParamEscapeResult* pe,
                           const char* name);

// Condition 2': may a store into the slot of `r` free each value that the slot can hold?
// False if a value is not known.
bool all_values_release_safe(Collected* c, const ParamEscapeResult* pe,
                             const LocalRecord* r);

// Is `v` a struct, slice, array or map literal, or the address of a struct literal? It
// is new memory that holds its elements.
bool is_composite_value(const ASTNode* v);

// release_holders.c

// Condition 6: sets `block_escapes` of each loop local whose value a local that lives
// longer may hold. Each record must have its `taint_slot`.
void mark_block_escapes(Collected* c, const LocalEscapeSummary* les);

// Sets `elems_shared` of each local whose array something else can write. Each record
// must have its `taint_slot`. Call it after note_calls and the two address scans.
void mark_shared_elems(Collected* c, const ParamEscapeResult* pe,
                       const LocalEscapeSummary* les);

// Condition 7: may another local, or the header of a range loop, still hold the value
// of `name`? True if an expression is not readable.
bool has_alias(Collected* c, const ParamEscapeResult* pe, const char* name);

// Does another local hold a part of the value of `name` that a range loop gave it?
bool range_part_is_held(Collected* c, const ParamEscapeResult* pe, const char* name);

// Does the function take `&name`, or does a closure capture it? True for each name if
// the scan was not complete.
bool address_taken(const Collected* c, const char* name);

#endif
