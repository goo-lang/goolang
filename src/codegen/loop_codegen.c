// Lowers the for statement, with each form of range.
#include "codegen.h"
#include "types.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/arc_locals.h"
#include "src/codegen/escape_prepass.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/values.h"
#include "src/codegen/statement_codegen_internal.h"

#if LLVM_AVAILABLE

// Makes a slot at the end of `preheader`, the block in front of a loop, and puts
// the builder back where it was.
static LLVMValueRef alloc_in_preheader(CodeGenerator* codegen, const char* name,
                                       LLVMTypeRef llvm_type, LLVMBasicBlockRef preheader) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef end = LLVMGetBasicBlockTerminator(preheader);
    GOO_ASSERT(end != NULL);
    LLVMPositionBuilderBefore(codegen->builder, end);
    LLVMValueRef slot = codegen_alloc_local(codegen, llvm_type, name);
    codegen_set_insert_point(codegen, here);
    return slot;
}

// Makes the slot of a range variable, and binds the name. Returns NULL when the
// clause has no such variable. Go 1.22 gives each iteration its own variable, so
// call this where the iteration starts: a slot on the heap comes from an
// allocation at this point. When no address outlives an iteration, one slot
// serves all of them, and it is made in the preheader. A stack slot goes to the
// entry block in both cases.
static LLVMValueRef bind_range_var(CodeGenerator* codegen, const char* name, Type* type,
                                   LLVMTypeRef llvm_type, LLVMBasicBlockRef preheader) {
    if (!name) { return NULL; }
    LLVMValueRef slot = codegen_loop_var_needs_new_slot(codegen, name)
        ? codegen_alloc_local(codegen, llvm_type, name)
        : alloc_in_preheader(codegen, name, llvm_type, preheader);
    ValueInfo* var = value_info_new(name, slot, type);
    var->is_lvalue = 1;
    var->is_initialized = 1;
    vscope_add(codegen, var);
    return slot;
}

// ---- The header variables of `for i := 0; i < n; i++` ----
//
// Each iteration has its own variables (Go 1.22). They start with the values that
// the variables of the iteration before had in front of the post statement, and
// the post statement works on the new ones. A stack slot can serve every
// iteration, because codegen_alloc_local uses one only when no address outlives
// an iteration. A slot on the heap must be new each time, unless it is there
// only because the function has a `go` statement:
//
//   cond:  slot = phi [first slot, init] [next slot, post]
//   post:  next slot = allocate; *next slot = *slot; <post statement>
//
// The variables are the entries [first, end) of the value table.
static bool needs_new_slot(const CodeGenerator* codegen, const ValueInfo* var) {
    return var->is_lvalue && !LLVMIsAAllocaInst(var->llvm_value) &&
           codegen_loop_var_needs_new_slot(codegen, var->name);
}

static void loop_slots_enter_iteration(CodeGenerator* codegen, size_t first, size_t end,
                                       LLVMBasicBlockRef init_end) {
    for (size_t i = first; i < end; i++) {
        ValueInfo* var = codegen->value_table[i];
        if (!needs_new_slot(codegen, var)) { continue; }
        LLVMValueRef phi = LLVMBuildPhi(codegen->builder, LLVMTypeOf(var->llvm_value), var->name);
        LLVMAddIncoming(phi, &var->llvm_value, &init_end, 1);
        var->llvm_value = phi;
    }
}

static void loop_slots_copy_for_next(CodeGenerator* codegen, size_t first, size_t end) {
    for (size_t i = first; i < end; i++) {
        ValueInfo* var = codegen->value_table[i];
        if (!needs_new_slot(codegen, var)) { continue; }
        LLVMTypeRef type = codegen_type_to_llvm(codegen, var->goo_type);
        LLVMValueRef value = LLVMBuildLoad2(codegen->builder, type, var->llvm_value, var->name);
        var->llvm_value = codegen_emit_alloc(codegen, LLVMSizeOf(type), ALLOC_KIND_DEFAULT, NULL);
        LLVMBuildStore(codegen->builder, value, var->llvm_value);
    }
}

// The phis are the first instructions of `cond`, in the order of the table.
static void loop_slots_close_iteration(CodeGenerator* codegen, size_t first, size_t end,
                                       LLVMBasicBlockRef cond) {
    LLVMBasicBlockRef post_end = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef phi = LLVMGetFirstInstruction(cond);
    for (size_t i = first; i < end; i++) {
        ValueInfo* var = codegen->value_table[i];
        if (!needs_new_slot(codegen, var)) { continue; }
        GOO_ASSERT(phi != NULL && LLVMIsAPHINode(phi) != NULL);
        LLVMAddIncoming(phi, &var->llvm_value, &post_end, 1);
        phi = LLVMGetNextInstruction(phi);
    }
}
#endif

// Range-over-map codegen: cursor-based walk of the runtime's linked-list
// map via goo_map_iter_next_sv (include/runtime.h). Mirrors the
// slice/array/string range skeleton in codegen_generate_for_stmt below
// (cond/body/post/exit blocks, break/continue wiring, mirrored
// type-checker scope) but cannot share its body: that skeleton indexes a
// {ptr,len} aggregate (extractvalue + GEP), while a map is a bare
// GooMapSV* pointer (see type_mapping.c's TYPE_MAP case) whose entries are
// visited by calling the iterator, not by indexing.
//
// `map_ptr` is the already-evaluated (and auto-loaded, if the range
// expression was an lvalue) GooMapSV* value; `map_type` is its Goo Type
// (TYPE_MAP), carrying key_type/value_type. Returns 0 and leaves an error
// on codegen->diagnostics via codegen_error on failure (matching the
// slice/array/string arm's convention), else the body's success flag.
static int codegen_generate_map_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                            ForStmtNode* for_stmt, ASTNode* stmt,
                                            LLVMValueRef map_ptr, Type* map_type) {
    Type* key_type = map_type->data.map.key_type;
    Type* value_type = map_type->data.map.value_type;
    if (!value_type) {
        codegen_error(codegen, stmt->pos, "range over map: missing value type");
        return 0;
    }
    if (!key_type) {
        codegen_error(codegen, stmt->pos, "range over map: missing key type");
        return 0;
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);

    // Declare the runtime externs this loop calls, if not already present
    // in the module — same fallback-declare pattern codegen_emit_alloc
    // uses for goo_alloc (alloc.c): avoids adding these to
    // runtime_functions.def's central table, which is out of scope for
    // this change.
    LLVMValueRef init_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_init_sv");
    if (!init_fn) {
        LLVMTypeRef init_params[] = { ptr_type };
        LLVMTypeRef init_fn_type = LLVMFunctionType(ptr_type, init_params, 1, 0);
        init_fn = LLVMAddFunction(codegen->module, "goo_map_iter_init_sv", init_fn_type);
    }
    // int goo_map_iter_next_sv(GooMapEntrySV** cursor, int64_t* key_out,
    // int64_t* val_out) — both out-params are now i64 slots (Task 1's ABI
    // change); the key slot is unpacked to the declared key type via
    // codegen_map_slot_to_key below, same as the value slot always was.
    LLVMValueRef iter_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_next_sv");
    if (!iter_fn) {
        LLVMTypeRef pp_type = LLVMPointerType(ptr_type, 0);
        LLVMTypeRef i64p = LLVMPointerType(i64, 0);
        LLVMTypeRef iter_params[] = { pp_type, i64p, i64p };
        LLVMTypeRef iter_fn_type = LLVMFunctionType(i32, iter_params, 3, 0);
        iter_fn = LLVMAddFunction(codegen->module, "goo_map_iter_next_sv", iter_fn_type);
    }

    // Cursor slot: GooMapEntrySV* (opaque — entry layout stays private to
    // runtime.c). Initialized via goo_map_iter_init_sv rather than a
    // GEP+load of GooMapSV's head field: the runtime call is NULL-safe, so
    // ranging over a nil map (`var m map[string]int`, Go's zero value)
    // yields a NULL cursor ⇒ zero iterations instead of faulting on the
    // head load — and codegen carries no mirror of GooMapSV's layout.
    LLVMValueRef init_args[1] = { map_ptr };
    LLVMValueRef head_val = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(init_fn),
                                           init_fn, init_args, 1, "map_head");

    LLVMValueRef cursor_alloca = codegen_alloc_local(codegen, ptr_type, "range_mcursor");
    LLVMBuildStore(codegen->builder, head_val, cursor_alloca);

    // Out-param scratch for the iterator call, reused every iteration. Both
    // are raw i64 slots now — key_slot_alloca held a char* pre-Task-2 when
    // only string keys existed; codegen_map_slot_to_key unpacks it to K.
    LLVMValueRef key_slot_alloca = codegen_alloc_local(codegen, i64, "range_mkey_slot");
    LLVMValueRef val_slot_alloca = codegen_alloc_local(codegen, i64, "range_mval_slot");

    LLVMTypeRef val_llvm = codegen_type_to_llvm(codegen, value_type);
    LLVMTypeRef key_llvm = codegen_type_to_llvm(codegen, key_type);
    if (!val_llvm || !key_llvm) {
        codegen_error(codegen, stmt->pos, "range over map: unresolvable key/value type");
        return 0;
    }

    // Mirror loop vars to type-checker scope (parallels the slice/array/
    // string arm below).
    scope_push(checker);
    if (for_stmt->key_name) {
        Variable* kvar = variable_new(for_stmt->key_name, key_type, stmt->pos);
        if (kvar) { kvar->is_initialized = 1; scope_add_variable(checker->current_scope, kvar); }
    }
    if (for_stmt->value_name) {
        Variable* vvar = variable_new(for_stmt->value_name, value_type, stmt->pos);
        if (vvar) { vvar->is_initialized = 1; scope_add_variable(checker->current_scope, vvar); }
    }

    LLVMBasicBlockRef rcond = codegen_create_block(codegen, "maprange.cond");
    LLVMBasicBlockRef rbody = codegen_create_block(codegen, "maprange.body");
    LLVMBasicBlockRef rpost = codegen_create_block(codegen, "maprange.post");
    LLVMBasicBlockRef rexit = codegen_create_block(codegen, "maprange.exit");
    // Exhaustion ends the iterator here. break/return/goto end it themselves
    // before they branch (codegen_emit_map_iter_ends), and break lands on
    // rexit, so ending in rexit would end the iterator twice.
    LLVMBasicBlockRef rend = codegen_create_block(codegen, "maprange.end");

    LLVMBasicBlockRef preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, rcond);

    // cond: goo_map_iter_next_sv(&cursor, &key_slot, &val_slot) != 0. The
    // call itself advances the cursor and fills the out-slots — there is no
    // separate "advance" step in the post block (see below).
    codegen_set_insert_point(codegen, rcond);
    LLVMValueRef iter_args[3] = { cursor_alloca, key_slot_alloca, val_slot_alloca };
    LLVMValueRef has_next = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(iter_fn),
                                           iter_fn, iter_args, 3, "map_has_next");
    LLVMValueRef cond_v = LLVMBuildICmp(codegen->builder, LLVMIntNE, has_next,
                                        LLVMConstInt(i32, 0, 0), "maprange_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, rbody, rend);

    // body: bind key (unpack the i64 slot to the declared key type via
    // codegen_map_slot_to_key — string keys rebuild the goo string aggregate
    // via goo_string_new, same copy-semantics as before this change; inline
    // keys just cast back) and value (cast the int64 slot to the declared V,
    // same convention as m[k] reads), then run the loop body.
    codegen_set_insert_point(codegen, rbody);
    LLVMValueRef key_alloca = bind_range_var(codegen, for_stmt->key_name, key_type, key_llvm, preheader);
    LLVMValueRef val_alloca = bind_range_var(codegen, for_stmt->value_name, value_type, val_llvm, preheader);
    if (key_alloca) {
        LLVMValueRef kslot = LLVMBuildLoad2(codegen->builder, i64, key_slot_alloca, "map_kslot");
        LLVMValueRef kval = codegen_map_slot_to_key(codegen, kslot, key_type);
        LLVMBuildStore(codegen->builder, kval, key_alloca);
    }
    if (val_alloca) {
        LLVMValueRef slot = LLVMBuildLoad2(codegen->builder, i64, val_slot_alloca, "map_vslot");
        LLVMValueRef v = codegen_map_slot_to_value(codegen, slot, value_type);
        LLVMBuildStore(codegen->builder, v, val_alloca);
    }

    if (!cfctx_push_loop(&codegen->cfctx, rexit, rpost)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        scope_pop(checker);
        return 0;
    }
    codegen->cfctx.loop_map_ptr[codegen->cfctx.loop_depth - 1] = map_ptr;
    codegen->cfctx.loop_map_body[codegen->cfctx.loop_depth - 1] = for_stmt->body;
    int body_ok = 1;
    if (for_stmt->body) {
        body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    cfctx_pop(&codegen->cfctx);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder)))
        LLVMBuildBr(codegen->builder, rpost);

    // post: nothing to advance — goo_map_iter_next_sv already advanced the
    // cursor in place during the cond call. Just loop back.
    codegen_set_insert_point(codegen, rpost);
    LLVMBuildBr(codegen->builder, rcond);

    codegen_set_insert_point(codegen, rend);
    {
        LLVMTypeRef end_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_type, 1, 0);
        LLVMValueRef end_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_end_sv");
        if (!end_fn) { end_fn = LLVMAddFunction(codegen->module, "goo_map_iter_end_sv", end_ty); }
        LLVMBuildCall2(codegen->builder, end_ty, end_fn, &map_ptr, 1, "");
        LLVMBuildBr(codegen->builder, rexit);
    }

    codegen_set_insert_point(codegen, rexit);
    scope_pop(checker);
    return body_ok;
}

// Range-over-channel codegen (P3.2): repeatedly calls goo_chan_recv; a 0
// status (closed+drained — P3.1's zero-value contract memsets the
// out-buffer on that terminal call, so the loop never sees stack garbage)
// is the loop-exit condition, mirroring how Go's compiler lowers `for v :=
// range ch`. Diverges from the slice/array/string skeleton for the same
// reason maps do (see codegen_generate_map_range_loop just above): a
// channel lowers to a bare opaque pointer (type_mapping.c TYPE_CHANNEL),
// not a {ptr,len} aggregate, and there is no length to index against —
// trying a receive and checking its status IS the only way to know the
// loop is done.
//
// Grammar quirk: the single-var form `for v := range ch` parses `v` into
// ForStmtNode.key_name (the slice/array/string index slot — the grammar
// predates channel range and has no dedicated production for it). There is
// no index for a channel, so key_name is reinterpreted here as the
// received element. The two-variable form is rejected in the type checker
// before codegen ever runs (type_check_for_stmt's TYPE_CHANNEL arm), so
// value_name is always NULL by the time this function is reached.
//
// `chan_ptr` is the already-evaluated (and auto-loaded, if the range
// expression was an lvalue) channel pointer; `chan_type` is its Goo Type
// (TYPE_CHANNEL), carrying element_type. Returns 0 and leaves an error on
// codegen->diagnostics via codegen_error on failure, else the body's
// success flag — same convention as the map/slice/array/string arms.
static int codegen_generate_channel_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                                ForStmtNode* for_stmt, const ASTNode* stmt,
                                                LLVMValueRef chan_ptr, Type* chan_type) {
    Type* elem_type = chan_type->data.channel.element_type;
    if (!elem_type) {
        codegen_error(codegen, stmt->pos, "range over channel: missing element type");
        return 0;
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef elem_llvm = codegen_type_to_llvm(codegen, elem_type);
    if (!elem_llvm) {
        codegen_error(codegen, stmt->pos, "range over channel: unresolvable element type");
        return 0;
    }

    // Declare-if-needed, matching function_codegen.c's comma-ok receive
    // (~:2000-2005) — the pattern this brief points at. Each of the three
    // goo_chan_recv call sites (single-value receive in lowlevel_codegen.c,
    // comma-ok in function_codegen.c, this loop) declares independently
    // rather than sharing a central table, same trade-off
    // codegen_generate_map_range_loop makes for goo_map_iter_next_sv above.
    LLVMTypeRef recv_param_types[] = { void_ptr_type, void_ptr_type };
    LLVMTypeRef recv_func_type = LLVMFunctionType(i32, recv_param_types, 2, 0);
    LLVMValueRef recv_func = LLVMGetNamedFunction(codegen->module, "goo_chan_recv");
    if (!recv_func) {
        recv_func = LLVMAddFunction(codegen->module, "goo_chan_recv", recv_func_type);
    }

    // Mirror the loop var to type-checker scope (parallels the map/slice/
    // array/string arms).
    scope_push(checker);
    if (for_stmt->key_name) {
        Variable* vvar = variable_new(for_stmt->key_name, elem_type, stmt->pos);
        if (vvar) { vvar->is_initialized = 1; scope_add_variable(checker->current_scope, vvar); }
    }

    LLVMBasicBlockRef rcond = codegen_create_block(codegen, "chanrange.cond");
    LLVMBasicBlockRef rbody = codegen_create_block(codegen, "chanrange.body");
    LLVMBasicBlockRef rpost = codegen_create_block(codegen, "chanrange.post");
    LLVMBasicBlockRef rexit = codegen_create_block(codegen, "chanrange.exit");

    LLVMBasicBlockRef preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, rcond);

    // cond: goo_chan_recv(ch, &elem_slot) — blocks while the channel is open
    // and empty (correct Go semantics; the deadlock detector handles a
    // producer that never sends/closes), returns 1 with the received value
    // in elem_slot, or 0 (closed+drained, elem_slot zeroed by the runtime's
    // P3.1 contract) which is the loop-exit condition.
    codegen_set_insert_point(codegen, rcond);
    // goo_chan_recv writes the element into its slot, so the slot exists before
    // the receive. A slot on the heap is thus made one time more than the body runs.
    LLVMValueRef elem_alloca =
        for_stmt->key_name ? bind_range_var(codegen, for_stmt->key_name, elem_type, elem_llvm, preheader)
                           : codegen_alloc_local(codegen, elem_llvm, "range_cv");
    LLVMValueRef elem_ptr = LLVMBuildBitCast(codegen->builder, elem_alloca, void_ptr_type, "chanrange_elem_ptr");
    LLVMValueRef recv_args[2] = { chan_ptr, elem_ptr };
    LLVMValueRef status = LLVMBuildCall2(codegen->builder, recv_func_type, recv_func,
                                         recv_args, 2, "chanrange_status");
    LLVMValueRef cond_v = LLVMBuildICmp(codegen->builder, LLVMIntNE, status,
                                        LLVMConstInt(i32, 0, 0), "chanrange_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, rbody, rexit);

    // body: elem_alloca already holds the received value (loaded by
    // goo_chan_recv itself, out-parameter style) — just run the loop body.
    codegen_set_insert_point(codegen, rbody);
    if (!cfctx_push_loop(&codegen->cfctx, rexit, rpost)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        scope_pop(checker);
        return 0;
    }
    int body_ok = 1;
    if (for_stmt->body) {
        body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    cfctx_pop(&codegen->cfctx);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder)))
        LLVMBuildBr(codegen->builder, rpost);

    // post: nothing to advance — the next cond-block recv call does the
    // work (parallels the map arm's cursor-advances-in-the-cond-call note).
    codegen_set_insert_point(codegen, rpost);
    LLVMBuildBr(codegen->builder, rcond);

    codegen_set_insert_point(codegen, rexit);
    scope_pop(checker);
    return body_ok;
}

static int codegen_generate_for_stmt_impl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt);

// A for statement opens its own scope in Go: the init clause, the range
// key/value and the loop variables are visible only inside the loop. The
// value table is a flat stack, so without this mark/truncate the loop's
// binding stayed on the table after the loop and a later read of an outer
// variable of the same name found the loop's slot (`i := 5; for i := range s
// {}; print(i)` read the loop index).
int codegen_generate_for_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    return codegen_generate_for_stmt_impl(codegen, checker, stmt);
#else
    size_t pre_for_vt_size = vscope_enter(codegen);
    // The checker scope needs the same boundary. A three-clause init
    // (`for f := 0; ...`) lands in checker->current_scope through the
    // ordinary declaration path, so without this scope the header variable
    // outlived the loop: a later `f :=` in the enclosing block was refused,
    // and a re-checked call `f()` resolved to the header variable. The pop
    // sits after the impl call, so every exit path of the impl, the error
    // path included, passes through it.
    const Scope* for_parent_scope = checker->current_scope;
    scope_push(checker);
    int ok = codegen_generate_for_stmt_impl(codegen, checker, stmt);
    scope_pop(checker);
    GOO_ASSERT(checker->current_scope == for_parent_scope);
    // The loop only adds bindings, so the table never ends below the mark.
    GOO_ASSERT(codegen->value_table_size >= pre_for_vt_size);
    vscope_exit(codegen, pre_for_vt_size);
    return ok;
#endif
}

// Range over an integer (Go 1.22): `for i := range n`, `for range n`.
// `n_val` is the already-evaluated (and auto-loaded) count; its type is the
// key's type, so a `uint8` count gives a `uint8` key and an untyped constant
// gives `int`. The count is evaluated once, before the loop, and a count
// <= 0 runs zero times (signed compare for a signed type, unsigned for an
// unsigned one). A hidden counter drives the loop and the key variable is
// refreshed from it on each iteration, so a write to `i` in the body cannot
// change the number of iterations (Go 1.22 per-iteration variable).
static int codegen_generate_int_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                           ForStmtNode* for_stmt, const ASTNode* stmt,
                                           LLVMValueRef n_val, Type* int_type) {
    GOO_ASSERT(int_type != NULL && type_is_integer(int_type));
    LLVMTypeRef it = codegen_type_to_llvm(codegen, int_type);
    if (!it) {
        codegen_error(codegen, stmt->pos, "range over integer: unresolvable type");
        return 0;
    }
    int is_signed = type_is_signed(int_type);

    LLVMValueRef counter = codegen_alloc_local(codegen, it, "range_n");
    LLVMBuildStore(codegen->builder, LLVMConstInt(it, 0, 0), counter);

    scope_push(checker);
    if (for_stmt->key_name) {
        Variable* kv = variable_new(for_stmt->key_name, int_type, stmt->pos);
        if (kv) {
            kv->is_initialized = 1;
            scope_add_variable(checker->current_scope, kv);
        }
    }

    LLVMBasicBlockRef rcond = codegen_create_block(codegen, "intrange.cond");
    LLVMBasicBlockRef rbody = codegen_create_block(codegen, "intrange.body");
    LLVMBasicBlockRef rpost = codegen_create_block(codegen, "intrange.post");
    LLVMBasicBlockRef rexit = codegen_create_block(codegen, "intrange.exit");

    LLVMBasicBlockRef preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, rcond);
    codegen_set_insert_point(codegen, rcond);
    LLVMValueRef i_cur = LLVMBuildLoad2(codegen->builder, it, counter, "i");
    LLVMValueRef cond_v = LLVMBuildICmp(codegen->builder, is_signed ? LLVMIntSLT : LLVMIntULT,
                                        i_cur, n_val, "intrange_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, rbody, rexit);

    codegen_set_insert_point(codegen, rbody);
    LLVMValueRef key_slot = bind_range_var(codegen, for_stmt->key_name, int_type, it, preheader);
    if (key_slot) {
        LLVMBuildStore(codegen->builder, i_cur, key_slot);
    }
    if (!cfctx_push_loop(&codegen->cfctx, rexit, rpost)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        scope_pop(checker);
        return 0;
    }
    int body_ok = 1;
    if (for_stmt->body) {
        body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    // Fall-through iteration end, before cfctx_pop (see the slice range).
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    cfctx_pop(&codegen->cfctx);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, rpost);
    }

    codegen_set_insert_point(codegen, rpost);
    LLVMValueRef i_now = LLVMBuildLoad2(codegen->builder, it, counter, "i_inc");
    LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_now, LLVMConstInt(it, 1, 0), "i_next");
    LLVMBuildStore(codegen->builder, i_next, counter);
    LLVMBuildBr(codegen->builder, rcond);

    codegen_set_insert_point(codegen, rexit);
    scope_pop(checker);
    return body_ok;
}
#if LLVM_AVAILABLE

// ---- `for k[, v] := range seq` over a slice, an array or a string ----

// What the loop reads.
typedef struct {
    LLVMValueRef data;     // the address of element 0 (of the array, or of its copy)
    LLVMValueRef len;      // i64
    Type* elem_type;       // NULL when the range type gives none
    LLVMTypeRef llvm_elem; // NULL when elem_type has no LLVM type
    bool is_string;
} RangeSeq;

// The slots and blocks of the loop.
typedef struct {
    LLVMValueRef counter; // hidden i64 index; for a string, the byte offset
    LLVMValueRef width;   // string only: the byte width of the current rune
    LLVMValueRef rune;    // string only: the decoded rune
    LLVMBasicBlockRef preheader;
    LLVMBasicBlockRef cond;
    LLVMBasicBlockRef body;
    LLVMBasicBlockRef post;
    LLVMBasicBlockRef exit;
} RangeLoop;

// Pointer to array: `raw` is the (auto-loaded) pointer. It is used
// as the array's own address, so nothing is copied and a write in
// the body is visible to later iterations. The loop then runs
// as the array case. Returns the array type, or NULL for another range type.
static Type* range_through_pointer(CodeGenerator* codegen, const ForStmtNode* for_stmt,
                                   const Type* range_type, LLVMValueRef raw) {
    if (!range_type || range_type->kind != TYPE_POINTER ||
        !range_type->data.pointer.pointee_type ||
        range_type->data.pointer.pointee_type->kind != TYPE_ARRAY) {
        return NULL;
    }
    Type* ptr_arr = range_type->data.pointer.pointee_type;
    // A nil pointer ranges len times with the key only, but reading
    // a value through it panics (Go). An empty array reads nothing.
    if (for_stmt->value_name && ptr_arr->data.array.length > 0U) {
        codegen_emit_nil_check(codegen, raw, for_stmt->range_expr);
    }
    return ptr_arr;
}

// Arrays are a raw [N x T] aggregate — the iteration count is
// the STATIC length (never read from the value), and the "data
// pointer" is the array's own address, not an extracted field.
// `ptr_arr` is the array type when `raw` is a pointer to an array, else NULL.
static void array_range_seq(CodeGenerator* codegen, const ForStmtNode* for_stmt,
                            const ValueInfo* range_val, Type* ptr_arr, LLVMValueRef raw,
                            RangeSeq* seq) {
    Type* arr_type = ptr_arr ? ptr_arr : range_val->goo_type;
    seq->elem_type = arr_type->data.array.element_type;
    seq->llvm_elem = seq->elem_type ? codegen_type_to_llvm(codegen, seq->elem_type) : NULL;
    seq->len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                            (unsigned long long)arr_type->data.array.length, 0);
    if (ptr_arr || (range_val->is_lvalue && !for_stmt->value_name)) {
        // `raw` is the address of the array. With no value variable
        // the loop reads no element, so it needs no copy.
        seq->data = raw;
        return;
    }
    // The loop reads from its own array. Go ranges over a copy, so
    // a store in the body does not change the values that it reads.
    // An rvalue (`[3]int{...}`) has no address until it is here.
    LLVMTypeRef arr_llvm = codegen_type_to_llvm(codegen, arr_type);
    seq->data = codegen_create_entry_alloca(codegen, arr_llvm, "range_arr_tmp");
    if (range_val->is_lvalue) {
        LLVMBuildMemCpy(codegen->builder, seq->data, 1, raw, 1, LLVMSizeOf(arr_llvm));
    } else {
        LLVMBuildStore(codegen->builder, raw, seq->data);
    }
}

// Extract data pointer (field 0) and length (field 1) — both
// slices and strings share this layout.
static void slice_range_seq(CodeGenerator* codegen, const TypeChecker* checker,
                            const Type* range_type, LLVMValueRef raw, RangeSeq* seq) {
    seq->data = LLVMBuildExtractValue(codegen->builder, raw, 0, "range_data");
    seq->len = LLVMBuildExtractValue(codegen->builder, raw, 1, "range_len");

    if (range_type && range_type->kind == TYPE_SLICE) {
        seq->elem_type = range_type->data.slice.element_type;
        seq->llvm_elem = seq->elem_type ? codegen_type_to_llvm(codegen, seq->elem_type) : NULL;
    } else if (seq->is_string) {
        seq->elem_type = type_checker_get_builtin(checker, TYPE_INT32);
        seq->llvm_elem = LLVMInt32TypeInContext(codegen->context);
    }
}

// The counter of the loop, and for a string the two slots of the decoder.
static void alloc_range_slots(CodeGenerator* codegen, const TypeChecker* checker, bool is_string,
                              RangeLoop* loop) {
    // The key is Go's `int` (64-bit): i64, matching TYPE_INT64 in the
    // checker. The rune value and its width stay i32.
    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    // Invariant: the i64 key slot must match the checker's `int`.
    GOO_ASSERT(type_checker_get_builtin(checker, TYPE_INT64) != NULL);
    // A hidden counter drives the loop. The key variable is a separate
    // slot, refreshed from the counter at each iteration start, so a
    // write to the key in the body cannot change the iteration count
    // (Go 1.22 per-iteration variable). For a string, the counter is the
    // byte offset and the key is the offset of the current rune.
    loop->counter = codegen_alloc_local(codegen, i64t, "range_i");
    LLVMBuildStore(codegen->builder, LLVMConstInt(i64t, 0, 0), loop->counter);

    // Rune-aware string range (Go semantics): each iteration decodes the
    // UTF-8 rune at the current byte index and advances by its byte width,
    // NOT by 1. `width` carries the width from the body to the post
    // (increment) block; `rune` receives the decoded rune. Both are
    // needed even when the value var is unused (`for i := range s`) because
    // the byte-index advance still depends on the rune width.
    if (is_string) {
        loop->width = codegen_alloc_local(codegen, i32, "range_w");
        loop->rune = codegen_alloc_local(codegen, i32, "range_rune");
    }
}

// Mirror loop vars to type-checker scope.
static void declare_range_vars(TypeChecker* checker, const ForStmtNode* for_stmt,
                               Type* elem_type, Position pos) {
    if (for_stmt->key_name) {
        Variable* kv = variable_new(for_stmt->key_name,
                                    type_checker_get_builtin(checker, TYPE_INT64), pos);
        if (kv) {
            kv->is_initialized = 1;
            scope_add_variable(checker->current_scope, kv);
        }
    }
    if (for_stmt->value_name && elem_type) {
        Variable* vv = variable_new(for_stmt->value_name, elem_type, pos);
        if (vv) {
            vv->is_initialized = 1;
            scope_add_variable(checker->current_scope, vv);
        }
    }
}

// Makes the blocks, enters the condition block and emits `i < len`.
// Returns the loaded index and leaves the builder in the body block.
static LLVMValueRef open_range_loop(CodeGenerator* codegen, LLVMValueRef len64, RangeLoop* loop) {
    loop->cond = codegen_create_block(codegen, "range.cond");
    loop->body = codegen_create_block(codegen, "range.body");
    // Dedicated increment block so `continue` re-runs the index bump before
    // re-testing the condition (branching straight to cond would skip the
    // increment and loop forever).
    loop->post = codegen_create_block(codegen, "range.post");
    loop->exit = codegen_create_block(codegen, "range.exit");

    loop->preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, loop->cond);
    // cond: i < len  (compare in i64 to match len)
    codegen_set_insert_point(codegen, loop->cond);
    LLVMValueRef i_loaded = LLVMBuildLoad2(
        codegen->builder, LLVMInt64TypeInContext(codegen->context), loop->counter, "i");
    LLVMValueRef cond_v =
        LLVMBuildICmp(codegen->builder, LLVMIntSLT, i_loaded, len64, "range_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, loop->body, loop->exit);
    codegen_set_insert_point(codegen, loop->body);
    return i_loaded;
}

// Rune-aware (Go): decode the UTF-8 rune at data[i]. Always run
// (even with no value var) because the post block advances i by the
// returned byte width. width -> loop->width; rune -> value var.
static bool decode_range_rune(CodeGenerator* codegen, const RangeSeq* seq, const RangeLoop* loop,
                              LLVMValueRef i, LLVMValueRef val_alloca, Position pos) {
    LLVMValueRef dec = LLVMGetNamedFunction(codegen->module, "goo_utf8_decode");
    if (!dec) {
        codegen_error(codegen, pos, "goo_utf8_decode missing");
        return false;
    }
    LLVMValueRef args[4] = { seq->data, seq->len, i, loop->rune };
    LLVMValueRef width = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(dec), dec, args,
                                        4, "rune_w");
    LLVMBuildStore(codegen->builder, width, loop->width);
    if (val_alloca) {
        LLVMValueRef r = LLVMBuildLoad2(
            codegen->builder, LLVMInt32TypeInContext(codegen->context), loop->rune, "rune");
        LLVMBuildStore(codegen->builder, r, val_alloca);
    }
    return true;
}

// The start of an iteration: makes the key and value variables and fills them.
static bool bind_range_iteration(CodeGenerator* codegen, const TypeChecker* checker,
                                 const ASTNode* stmt, const RangeSeq* seq, const RangeLoop* loop,
                                 LLVMValueRef i_loaded) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    LLVMValueRef key_slot = bind_range_var(
        codegen, for_stmt->key_name, type_checker_get_builtin(checker, TYPE_INT64),
        LLVMInt64TypeInContext(codegen->context), loop->preheader);
    GOO_ASSERT(loop->counter != NULL &&
               (for_stmt->key_name == NULL || key_slot != loop->counter));
    LLVMValueRef val_alloca = NULL;
    if (seq->llvm_elem && seq->elem_type) {
        val_alloca = bind_range_var(codegen, for_stmt->value_name, seq->elem_type, seq->llvm_elem,
                                    loop->preheader);
    }
    if (seq->is_string) {
        if (!decode_range_rune(codegen, seq, loop, i_loaded, val_alloca, stmt->pos)) {
            return false;
        }
    } else if (val_alloca && seq->llvm_elem) {
        // Slice/array: load the element directly.
        LLVMValueRef indices[] = { i_loaded };
        LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder, seq->llvm_elem, seq->data,
                                              indices, 1, "elem_ptr");
        LLVMValueRef elem_val =
            LLVMBuildLoad2(codegen->builder, seq->llvm_elem, elem_ptr, "elem");
        LLVMBuildStore(codegen->builder, elem_val, val_alloca);
    }
    if (key_slot) {
        LLVMBuildStore(codegen->builder, i_loaded, key_slot);
    }
    return true;
}

// The body in its loop context. Returns false when the context cannot be
// pushed; `body_ok` is the success of the body.
static bool range_loop_body(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                            const RangeLoop* loop, int* body_ok) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    // break exits to loop->exit; continue jumps to loop->post (the increment block).
    if (!cfctx_push_loop(&codegen->cfctx, loop->exit, loop->post)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        return false;
    }
    if (for_stmt->body) {
        *body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    // THE FALL-THROUGH ITERATION END, and the path that does nearly all the
    // reclaiming: break/continue are the exceptions, this is the rule.
    // BEFORE cfctx_pop, because cfctx.loop_depth is what names this loop.
    // Skipped on a terminated block, which a `return`-last body leaves.
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    cfctx_pop(&codegen->cfctx);
    // Only branch to the post block if the body didn't already terminate
    // (e.g. a bare `return` as the loop body's last statement) — otherwise
    // we'd emit a second terminator and produce invalid IR.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, loop->post);
    }
    return true;
}

// post: advance the byte index. A string range advances by the decoded
// rune's byte WIDTH (Go semantics); slices/arrays advance by 1.
static void advance_range_loop(CodeGenerator* codegen, bool is_string, const RangeLoop* loop) {
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    codegen_set_insert_point(codegen, loop->post);
    LLVMValueRef i_now = LLVMBuildLoad2(codegen->builder, i64t, loop->counter, "i_inc");
    LLVMValueRef step = LLVMConstInt(i64t, 1, 0);
    if (is_string) {
        LLVMValueRef w32 = LLVMBuildLoad2(
            codegen->builder, LLVMInt32TypeInContext(codegen->context), loop->width, "range_step");
        step = LLVMBuildSExt(codegen->builder, w32, i64t, "range_step64");
    }
    LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_now, step, "i_next");
    LLVMBuildStore(codegen->builder, i_next, loop->counter);
    LLVMBuildBr(codegen->builder, loop->cond);
}

// The indexed loop over `seq`, with its own type-checker scope.
static int codegen_generate_indexed_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                               const ASTNode* stmt, const RangeSeq* seq) {
    RangeLoop loop = {0};
    alloc_range_slots(codegen, checker, seq->is_string, &loop);

    scope_push(checker);
    declare_range_vars(checker, (const ForStmtNode*)stmt, seq->elem_type, stmt->pos);

    LLVMValueRef i_loaded = open_range_loop(codegen, seq->len, &loop);
    if (!bind_range_iteration(codegen, checker, stmt, seq, &loop, i_loaded)) {
        scope_pop(checker);
        return 0;
    }
    int body_ok = 1;
    if (!range_loop_body(codegen, checker, stmt, &loop, &body_ok)) {
        scope_pop(checker);
        return 0;
    }
    advance_range_loop(codegen, seq->is_string, &loop);

    codegen_set_insert_point(codegen, loop.exit);
    scope_pop(checker);
    return body_ok;
}

// The value of the range expression.
static LLVMValueRef load_range_operand(CodeGenerator* codegen, const ValueInfo* range_val) {
    // Auto-load if lvalue — EXCEPT for TYPE_ARRAY. An array lowers to a
    // raw LLVM [N x T] value, not a {ptr,len} struct like slices/strings,
    // so loading it here would discard the address we need for the GEP
    // and load the (possibly large) aggregate for nothing; the
    // TYPE_ARRAY branch reads range_val->llvm_value directly instead.
    LLVMValueRef raw = range_val->llvm_value;
    if (range_val->is_lvalue && range_val->goo_type && range_val->goo_type->kind != TYPE_ARRAY) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, range_val->goo_type);
        if (lt) {
            raw = LLVMBuildLoad2(codegen->builder, lt, raw, "range_load");
        }
    }
    return raw;
}

// Selects the loop for the type of the range expression.
static int range_over_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt,
                            const ValueInfo* range_val, LLVMValueRef raw) {
    ForStmtNode* for_stmt = (ForStmtNode*)stmt;
    const Type* range_type = range_val->goo_type;

    // Map range diverges immediately: `raw` here is a bare GooMapSV*
    // pointer (see type_mapping.c TYPE_MAP), not the {ptr,len}
    // aggregate the extractvalue calls of slice_range_seq assume, so it
    // gets its own loop skeleton rather than falling through.
    if (range_type && range_type->kind == TYPE_MAP) {
        return codegen_generate_map_range_loop(codegen, checker, for_stmt, stmt, raw,
                                               range_val->goo_type);
    }
    // Channel range diverges immediately too — `raw` here is the
    // channel's opaque pointer (already auto-loaded, same as the
    // map case), not a {ptr,len} aggregate.
    if (range_type && range_type->kind == TYPE_CHANNEL) {
        return codegen_generate_channel_range_loop(codegen, checker, for_stmt, stmt, raw,
                                                   range_val->goo_type);
    }
    // Integer range diverges too: no data pointer or length to extract.
    if (range_type && type_is_integer(range_type)) {
        return codegen_generate_int_range_loop(codegen, checker, for_stmt, stmt, raw,
                                               range_val->goo_type);
    }

    Type* ptr_arr = range_through_pointer(codegen, for_stmt, range_type, raw);
    // A range over a string reads its bytes and decodes one rune for each
    // iteration (decode_range_rune). Slices/arrays use their element type.
    RangeSeq seq = {0};
    seq.is_string = range_type && range_type->kind == TYPE_STRING;
    if (ptr_arr != NULL || (range_type && range_type->kind == TYPE_ARRAY)) {
        array_range_seq(codegen, for_stmt, range_val, ptr_arr, raw, &seq);
    } else {
        slice_range_seq(codegen, checker, range_type, raw, &seq);
    }
    return codegen_generate_indexed_range_loop(codegen, checker, stmt, &seq);
}

// For-range: desugar `for k[, v] := range expr { ... }` to an
// indexed loop. Evaluate the range expression once, get its
// length, then loop k from 0..len. If value_name is set, load
// the element via the slice's underlying pointer + GEP.
static int codegen_generate_range_stmt(CodeGenerator* codegen, TypeChecker* checker,
                                       ASTNode* stmt) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    // Evaluate range expression once. An array stays in place here; only a
    // loop with a value variable copies it (array_range_seq).
    ValueInfo* range_val =
        codegen_generate_operand_in_place(codegen, checker, for_stmt->range_expr);
    if (!range_val) {
        return 0;
    }
    LLVMValueRef raw = load_range_operand(codegen, range_val);
    int ok = range_over_value(codegen, checker, stmt, range_val, raw);
    value_info_free(range_val);
    return ok;
}

// ---- The three-clause loop, `for init; cond; post` ----

// Ends the condition block.
static bool branch_on_loop_condition(CodeGenerator* codegen, TypeChecker* checker,
                                     ASTNode* condition_expr, LLVMBasicBlockRef body_block,
                                     LLVMBasicBlockRef exit_block) {
    if (!condition_expr) {
        // Infinite loop
        LLVMBuildBr(codegen->builder, body_block);
        return true;
    }
    ValueInfo* condition = codegen_generate_expression(codegen, checker, condition_expr);
    if (!condition) {
        return false;
    }
    // Auto-load lvalue conditions (bare field selectors) — same as the if path.
    LLVMValueRef cond_val = condition->llvm_value;
    if (condition->is_lvalue && condition->goo_type) {
        LLVMTypeRef ct = codegen_type_to_llvm(codegen, condition->goo_type);
        if (ct) {
            cond_val = LLVMBuildLoad2(codegen->builder, ct, cond_val, "cond_load");
        }
    }
    LLVMBuildCondBr(codegen->builder, cond_val, body_block, exit_block);
    value_info_free(condition);
    return true;
}

// Push the loop context so break/continue inside the body resolve to this
// loop's exit (break) and post/increment (continue) blocks. continue targets
// post_block so the increment runs before the condition is re-tested.
static bool three_clause_body(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                              LLVMBasicBlockRef exit_block, LLVMBasicBlockRef post_block) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    if (!cfctx_push_loop(&codegen->cfctx, exit_block, post_block)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        return false;
    }
    if (for_stmt->body) {
        if (!codegen_generate_statement(codegen, checker, for_stmt->body)) {
            cfctx_pop(&codegen->cfctx);
            return false;
        }
    }
    // The fall-through iteration end. See range_loop_body for why this
    // precedes cfctx_pop.
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    cfctx_pop(&codegen->cfctx);
    // Skip the post-block branch if the body already terminated (e.g. a bare
    // `return` last statement) to avoid a second terminator / invalid IR.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, post_block);
    }
    return true;
}

static int codegen_generate_three_clause_loop(CodeGenerator* codegen, TypeChecker* checker,
                                              const ASTNode* stmt) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    // Create basic blocks
    LLVMBasicBlockRef init_block = codegen_create_block(codegen, "for.init");
    LLVMBasicBlockRef cond_block = codegen_create_block(codegen, "for.cond");
    LLVMBasicBlockRef body_block = codegen_create_block(codegen, "for.body");
    LLVMBasicBlockRef post_block = codegen_create_block(codegen, "for.post");
    LLVMBasicBlockRef exit_block = codegen_create_block(codegen, "for.exit");

    // Jump to init block
    LLVMBuildBr(codegen->builder, init_block);

    // Generate init block
    codegen_set_insert_point(codegen, init_block);
    const size_t first_header_var = codegen->value_table_size;
    if (for_stmt->init) {
        if (!codegen_generate_statement(codegen, checker, for_stmt->init)) {
            return 0;
        }
    }
    const size_t header_var_end = codegen->value_table_size;
    LLVMBasicBlockRef init_end = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, cond_block);

    // Generate condition block
    codegen_set_insert_point(codegen, cond_block);
    loop_slots_enter_iteration(codegen, first_header_var, header_var_end, init_end);
    if (!branch_on_loop_condition(codegen, checker, for_stmt->condition, body_block,
                                  exit_block)) {
        return 0;
    }

    // Generate body block
    codegen_set_insert_point(codegen, body_block);
    if (!three_clause_body(codegen, checker, stmt, exit_block, post_block)) {
        return 0;
    }

    // Generate post block
    codegen_set_insert_point(codegen, post_block);
    loop_slots_copy_for_next(codegen, first_header_var, header_var_end);
    if (for_stmt->post) {
        if (!codegen_generate_statement(codegen, checker, for_stmt->post)) {
            return 0;
        }
    }
    loop_slots_close_iteration(codegen, first_header_var, header_var_end, cond_block);
    LLVMBuildBr(codegen->builder, cond_block);

    // Continue with exit block
    codegen_set_insert_point(codegen, exit_block);

    return 1;
}
#endif

static int codegen_generate_for_stmt_impl(CodeGenerator* codegen, TypeChecker* checker,
                                          ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_FOR_STMT) {
        return 0;
    }

    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    if (for_stmt->range_expr) {
        return codegen_generate_range_stmt(codegen, checker, stmt);
    }
    return codegen_generate_three_clause_loop(codegen, checker, stmt);
#endif
}
