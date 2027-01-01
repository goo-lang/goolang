// Lowers the declarations that take a value and a truth value: map, assertion and receive.
#include "codegen.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/values.h"
#include "src/codegen/comma_ok_codegen.h"

#if LLVM_AVAILABLE

// Calls goo_map_get_sv_ok for `v, ok := m[k]` and returns the {V, i1}
// aggregate of the answer. NULL means that a message was given.
static LLVMValueRef build_comma_ok_map_lookup(CodeGenerator* codegen, TypeChecker* checker,
                                              const VarDeclSite* site, ValueInfo* map_val,
                                              ValueInfo* key_val) {
    IndexExprNode* idx_expr = (IndexExprNode*)site->node->values;
    Type* key_type = idx_expr->expr->node_type->data.map.key_type;
    Type* val_type = idx_expr->expr->node_type->data.map.value_type;

    // Obtain goo_map_get_sv_ok; it is pre-declared by runtime_functions.def.
    LLVMValueRef ok_fn = LLVMGetNamedFunction(codegen->module, "goo_map_get_sv_ok");
    if (!ok_fn) {
        codegen_error(codegen, site->decl->pos, "goo_map_get_sv_ok missing from module");
        return NULL;
    }

    // Alloca output slots in the entry block (mem2reg-friendly).
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef i32t = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef out_slot   = codegen_create_entry_alloca(codegen, i64t, "commaok_out");
    LLVMValueRef found_slot = codegen_create_entry_alloca(codegen, i32t, "commaok_found");

    // Box a concrete key into an interface-typed map key BEFORE
    // slot-packing (Task 2) — no-op for every non-interface-keyed
    // map.
    if (!codegen_box_map_key_if_needed(codegen, checker, key_val, key_type, site->decl->pos)) {
        return NULL;
    }
    // Pack the key into its i64 slot (string keys: char* ptrtoint,
    // never the value-boxing path — codegen_map_key_to_slot).
    LLVMValueRef kp = codegen_map_key_to_slot(codegen, checker, key_val, key_type);

    // Call goo_map_get_sv_ok(map, key, &out, &found).
    LLVMValueRef call_args[4] = { codegen_map_handle(codegen, map_val), kp, out_slot, found_slot };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(ok_fn),
                   ok_fn, call_args, 4, "");

    // Load the raw i64 slot and convert to V (handles sign/zero-ext).
    LLVMValueRef raw_slot = LLVMBuildLoad2(codegen->builder, i64t, out_slot, "commaok_slot");
    LLVMValueRef val = codegen_map_slot_to_value(codegen, raw_slot, val_type);

    // Load found (i32) and truncate to i1 for the bool field.
    LLVMValueRef found_i32 = LLVMBuildLoad2(codegen->builder, i32t, found_slot, "commaok_fi");
    LLVMTypeRef  i1t       = LLVMInt1TypeInContext(codegen->context);
    LLVMValueRef ok_bit    = LLVMBuildTrunc(codegen->builder, found_i32, i1t, "commaok_ok");

    // Pack into {V, i1} struct; the ExtractValue of each name unpacks it.
    LLVMTypeRef val_llvm = codegen_type_to_llvm(codegen, val_type);
    LLVMTypeRef agg_fields[2] = { val_llvm, i1t };
    LLVMTypeRef agg_type = LLVMStructTypeInContext(codegen->context, agg_fields, 2, 0);
    LLVMValueRef agg = LLVMGetUndef(agg_type);
    agg = LLVMBuildInsertValue(codegen->builder, agg, val,    0, "commaok_v");
    agg = LLVMBuildInsertValue(codegen->builder, agg, ok_bit, 1, "commaok_agg");
    return agg;
}

// comma-ok map read: `v, ok := m[k]` — call goo_map_get_sv_ok to get both the
// value slot and a found flag, then pack them into a {V, i1} aggregate so the
// generic ExtractValue of each name can bind name0→V and name1→ok without any
// special per-name logic. Sets *rhs only for this form. Returns false after a
// failure.
bool codegen_generate_comma_ok_map(CodeGenerator* codegen, TypeChecker* checker,
                                   const VarDeclSite* site, ValueInfo** rhs) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        var_decl->values->type != AST_INDEX_EXPR) {
        return true;
    }
    IndexExprNode* idx_expr = (IndexExprNode*)var_decl->values;
    if (!idx_expr->expr || !idx_expr->expr->node_type ||
        idx_expr->expr->node_type->kind != TYPE_MAP) {
        return true;
    }

    // Evaluate the map pointer and the key expression, after their calls.
    const struct HeldValue* outer = codegen->held;
    if (!codegen_hold_operands(codegen, checker, var_decl->values)) {
        return false;
    }
    ValueInfo* map_val = codegen_generate_expression(codegen, checker, idx_expr->expr);
    ValueInfo* key_val = codegen_generate_expression(codegen, checker, idx_expr->index);
    codegen_drop_held(codegen, outer);
    if (!map_val || !key_val) {
        codegen_error(codegen, site->decl->pos, "Failed to evaluate comma-ok map operands");
        value_info_free(map_val);
        value_info_free(key_val);
        return false;
    }

    LLVMValueRef agg = build_comma_ok_map_lookup(codegen, checker, site, map_val, key_val);
    value_info_free(map_val);
    value_info_free(key_val);
    if (!agg) {
        return false;
    }
    *rhs = value_info_new(NULL, agg, site->type);
    return true;
}

// Returns the interface value that `x.(T)` reads, or NULL after a message.
static LLVMValueRef load_assert_operand(CodeGenerator* codegen, TypeChecker* checker,
                                        const VarDeclSite* site, const Type* iface_type) {
    TypeAssertNode* ta = (TypeAssertNode*)site->node->values;
    ValueInfo* iv = codegen_generate_expression(codegen, checker, ta->expr);
    if (!iv) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to evaluate comma-ok type assertion operand");
        return NULL;
    }
    LLVMValueRef iface_val = iv->llvm_value;
    if (iv->is_lvalue) {
        LLVMTypeRef ity = codegen_type_to_llvm(codegen, iface_type);
        if (ity) {
            iface_val = LLVMBuildLoad2(codegen->builder, ity, iface_val, "ta.operand");
        }
    }
    value_info_free(iv);
    return iface_val;
}

// The operand and the target of one comma-ok type assertion. match is the i1
// that the builder of the value sets.
typedef struct {
    LLVMValueRef operand;
    Type* iface_type;
    Type* target;
    LLVMTypeRef target_llvm;
    LLVMValueRef match;
} CommaOkAssert;

// Interface-target RTTI, Task 2: `v, ok := x.(I)` where I is
// an interface reuses codegen_interface_target_match — its
// `built` output is ALREADY the zero target-interface value
// on a miss (the primitive's own nil-guard + per-candidate
// select phi, interface_codegen.c), so {v, ok} is just
// {built, match} directly. No ta.load/ta.done block dance
// (the unbox+zero-phi shape is for a CONCRETE target
// only — unboxing a concrete value out of `data` makes no
// sense when the target itself is an interface).
// Returns v, or NULL after a message.
static LLVMValueRef build_interface_assert(CodeGenerator* codegen, const VarDeclSite* site,
                                           CommaOkAssert* assert_op) {
    LLVMValueRef built = NULL;
    assert_op->match = codegen_interface_target_match(codegen, assert_op->operand,
                                                      assert_op->target, &built);
    if (!assert_op->match || !built) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to build comma-ok interface-target assertion");
        return NULL;
    }
    return built;
}

// The concrete target: branch/phi between the unboxed value (match) and T's
// zero value (miss — no panic, unlike single-return), mirroring
// codegen_map_slot_to_value's zero-guard shape (codegen.c ~574-601).
// Returns v, or NULL after a message.
static LLVMValueRef build_concrete_assert(CodeGenerator* codegen, TypeChecker* checker,
                                          const VarDeclSite* site, CommaOkAssert* assert_op) {
    LLVMValueRef ta_data = NULL;
    assert_op->match = codegen_interface_assert_match(codegen, checker, assert_op->operand,
                                                      assert_op->iface_type, assert_op->target,
                                                      &ta_data, site->decl->pos);
    if (!assert_op->match) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to build comma-ok type assertion compare");
        return NULL;
    }

    // Branch/phi: on miss go straight to ta_done (V = zero,
    // no unbox attempted); on match, unbox in ta_load, then
    // join.
    LLVMBasicBlockRef ta_entry_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef ta_fn = LLVMGetBasicBlockParent(ta_entry_bb);
    LLVMBasicBlockRef ta_load_bb = LLVMAppendBasicBlockInContext(codegen->context, ta_fn, "ta.load");
    LLVMBasicBlockRef ta_done_bb = LLVMAppendBasicBlockInContext(codegen->context, ta_fn, "ta.done");
    LLVMBuildCondBr(codegen->builder, assert_op->match, ta_load_bb, ta_done_bb);

    codegen_set_insert_point(codegen, ta_load_bb);
    LLVMValueRef ta_loaded = codegen_interface_assert_unbox(codegen, assert_op->target, ta_data);
    if (!ta_loaded) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to unbox comma-ok type assertion value");
        return NULL;
    }
    LLVMBuildBr(codegen->builder, ta_done_bb);
    LLVMBasicBlockRef ta_load_exit_bb = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, ta_done_bb);
    LLVMValueRef ta_phi = LLVMBuildPhi(codegen->builder, assert_op->target_llvm, "ta.v");
    LLVMValueRef ta_zero = LLVMConstNull(assert_op->target_llvm);
    LLVMValueRef ta_inc_vals[2] = { ta_zero, ta_loaded };
    LLVMBasicBlockRef ta_inc_bbs[2] = { ta_entry_bb, ta_load_exit_bb };
    LLVMAddIncoming(ta_phi, ta_inc_vals, ta_inc_bbs, 2);
    return ta_phi;
}

// comma-ok type assertion: `v, ok := x.(T)` — sibling of the
// comma-ok map read (Task 2 of type assertions). Compute the
// vtable-pointer match via codegen_interface_assert_match (shared
// with the single-return arm in expression_codegen.c and Task 3's
// type switch). Pack {v, ok} into the same {V, i1} aggregate
// the generic ExtractValue of each name binds name0→v, name1→ok.
// Sets *rhs only for this form. Returns false after a failure.
bool codegen_generate_comma_ok_assert(CodeGenerator* codegen, TypeChecker* checker,
                                      const VarDeclSite* site, ValueInfo** rhs) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        var_decl->values->type != AST_TYPE_ASSERT) {
        return true;
    }
    TypeAssertNode* ta = (TypeAssertNode*)var_decl->values;
    CommaOkAssert assert_op = { NULL, ta->expr->node_type, NULL, NULL, NULL };
    assert_op.target = codegen_instance_type(codegen, var_decl->values->node_type);
    if (!assert_op.iface_type || !assert_op.target) {
        return true;
    }
    assert_op.operand = load_assert_operand(codegen, checker, site, assert_op.iface_type);
    if (!assert_op.operand) {
        return false;
    }

    assert_op.target_llvm = codegen_type_to_llvm(codegen, assert_op.target);
    if (!assert_op.target_llvm) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to lower comma-ok type assertion target type");
        return false;
    }

    LLVMValueRef ta_v = assert_op.target->kind == TYPE_INTERFACE
        ? build_interface_assert(codegen, site, &assert_op)
        : build_concrete_assert(codegen, checker, site, &assert_op);
    if (!ta_v) {
        return false;
    }

    LLVMTypeRef ta_i1t = LLVMInt1TypeInContext(codegen->context);
    LLVMTypeRef ta_agg_fields[2] = { assert_op.target_llvm, ta_i1t };
    LLVMTypeRef ta_agg_type = LLVMStructTypeInContext(codegen->context, ta_agg_fields, 2, 0);
    LLVMValueRef ta_agg = LLVMGetUndef(ta_agg_type);
    ta_agg = LLVMBuildInsertValue(codegen->builder, ta_agg, ta_v, 0, "ta_commaok_v");
    ta_agg = LLVMBuildInsertValue(codegen->builder, ta_agg, assert_op.match, 1, "ta_commaok_agg");

    *rhs = value_info_new(NULL, ta_agg, site->type);
    return true;
}

// Task #9: auto-load an lvalue channel operand — a struct-field
// or index selector (`v, ok := <-b.ch`) returns the channel's
// storage ADDRESS, not the pointer value goo_chan_recv expects.
// Same guard as codegen_generate_channel_recv/send
// (lowlevel_codegen.c) and the close() builtin (call_codegen.c).
static void load_receive_channel(CodeGenerator* codegen, ValueInfo* channel_val) {
    if (!channel_val->is_lvalue || !channel_val->goo_type) {
        return;
    }
    LLVMTypeRef ct = codegen_type_to_llvm(codegen, channel_val->goo_type);
    if (ct) {
        channel_val->llvm_value = LLVMBuildLoad2(codegen->builder, ct,
                                                 channel_val->llvm_value, "commaok_chan_load");
        channel_val->is_lvalue = 0;
    }
}

// Emits the one and only goo_chan_recv call of the statement. Returns the
// received value and sets *status.
static LLVMValueRef build_receive_call(CodeGenerator* codegen, ValueInfo* channel_val,
                                       LLVMTypeRef element_type, LLVMValueRef* status) {
    LLVMValueRef result_alloca = codegen_create_entry_alloca(codegen, element_type, "recv_result");
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef result_ptr = LLVMBuildBitCast(codegen->builder, result_alloca, void_ptr_type, "result_as_void_ptr");

    LLVMTypeRef param_types_recv[] = { void_ptr_type, void_ptr_type };
    LLVMTypeRef recv_func_type = LLVMFunctionType(LLVMInt32TypeInContext(codegen->context), param_types_recv, 2, 0);
    LLVMValueRef recv_func = LLVMGetNamedFunction(codegen->module, "goo_chan_recv");
    if (!recv_func) {
        recv_func = LLVMAddFunction(codegen->module, "goo_chan_recv", recv_func_type);
    }

    LLVMValueRef recv_args[] = { channel_val->llvm_value, result_ptr };
    *status = LLVMBuildCall2(codegen->builder, recv_func_type, recv_func,
                             recv_args, 2, "commaok_recv_status");
    return LLVMBuildLoad2(codegen->builder, element_type, result_alloca, "commaok_received_value");
}

// comma-ok channel receive: `v, ok := <-ch` (Task 5) — sibling of the
// comma-ok map and type-assert forms. Calls goo_chan_recv EXACTLY
// ONCE (the pre-fix behavior fell through to the generic single-LHS
// loop, which evaluates var_decl->values once per name — for
// name_count==2 that is TWICE — so the second call blocked on the
// now-drained channel and the runtime aborted with a spurious
// deadlock). Its i32 status return feeds `ok` (truncated to i1) and
// its void* out-param feeds `v`, packed into the same {V, i1}
// aggregate the generic ExtractValue of each name unpacks.
//
// Deliberately NOT routed through codegen_generate_channel_recv
// (lowlevel_codegen.c) — that helper discards the status and is the
// single-value receive's only caller (expression_codegen.c); reusing
// it here would need either a second call (the bug) or an ABI change
// that risks perturbing the single-value receive's IR, which must
// stay byte-identical (FROZEN, Task 5 brief). Duplicating the small
// alloca/call/load sequence at this destructuring site keeps that
// path untouched — the same trade-off the map/type-assert forms
// already made. Sets *rhs only for this form. Returns false after a failure.
bool codegen_generate_comma_ok_receive(CodeGenerator* codegen, TypeChecker* checker,
                                       const VarDeclSite* site, ValueInfo** rhs) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        var_decl->values->type != AST_UNARY_EXPR ||
        ((UnaryExprNode*)var_decl->values)->operator != TOKEN_ARROW) {
        return true;
    }
    UnaryExprNode* unary = (UnaryExprNode*)var_decl->values;

    ValueInfo* channel_val = codegen_generate_expression(codegen, checker, unary->operand);
    if (!channel_val) {
        codegen_error(codegen, site->decl->pos, "Failed to evaluate comma-ok channel receive operand");
        return false;
    }
    load_receive_channel(codegen, channel_val);

    Type* chan_goo = channel_val->goo_type;
    Type* elem_goo = (chan_goo && chan_goo->kind == TYPE_CHANNEL)
                     ? chan_goo->data.channel.element_type : NULL;
    LLVMTypeRef element_type = elem_goo
        ? codegen_type_to_llvm(codegen, elem_goo)
        : LLVMInt32TypeInContext(codegen->context);  // fallback, mirrors codegen_generate_channel_recv

    LLVMValueRef status = NULL;
    LLVMValueRef received_value = build_receive_call(codegen, channel_val, element_type, &status);
    value_info_free(channel_val);

    // goo_chan_recv returns 1 on success, 0 on failure (runtime.c:
    // closed channel with no data parked). No `close()` builtin
    // reaches user code in v1 yet, so on every currently-reachable
    // path this receive either delivers a value (status=1, ok=true)
    // or blocks forever — status=0/ok=false is wired correctly for
    // when close() ships but is not exercised by any v1 program.
    LLVMTypeRef i1t = LLVMInt1TypeInContext(codegen->context);
    LLVMValueRef ok_bit = LLVMBuildTrunc(codegen->builder, status, i1t, "commaok_recv_ok");

    LLVMTypeRef agg_fields[2] = { element_type, i1t };
    LLVMTypeRef agg_type = LLVMStructTypeInContext(codegen->context, agg_fields, 2, 0);
    LLVMValueRef agg = LLVMGetUndef(agg_type);
    agg = LLVMBuildInsertValue(codegen->builder, agg, received_value, 0, "commaok_recv_v");
    agg = LLVMBuildInsertValue(codegen->builder, agg, ok_bit,         1, "commaok_recv_agg");

    *rhs = value_info_new(NULL, agg, site->type);
    return true;
}
#endif
