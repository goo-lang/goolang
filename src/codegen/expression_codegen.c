// Lowers the expressions: the dispatch on the kind of node, and the kinds with no file of their own.
#include "codegen.h"
#include "object_layout.h"   // GOO_MAPKEY_*
#include "release_decision.h"   // release_plan_key_is_owned, for map key ownership
#include "src/codegen/arc_locals.h"
#include "src/codegen/coerce.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/evaluation_order.h"
#include "src/codegen/function_values.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/map_key.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nullable.h"
#include "src/codegen/release_calls.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <stdio.h>
#include "src/codegen/expression_codegen_internal.h"

#if LLVM_AVAILABLE

// Expression code generation

// Which map setter does this write use — the borrowing one or the owning one?
// It depends on what the key slot points at (codegen_map_key_to_slot):
//
//   STRING  the string of the program. The entry copies the bytes, and the owning
//           setter then frees the original. That is right only when
//           release_decision proves that the KEY EXPRESSION is a fresh temporary,
//           which no name holds. A name keeps its string: the program can read it
//           after the store (issue #602).
//   STRUCT  a box that codegen made for this one store. Nothing else ever sees
//           it, so the map owns it, whatever the key expression is.
//   INLINE  the bits of the key and no pointer, so there is nothing to own.
//   IFACE   a box too. Whether releasing it is right is a separate question that
//           nobody has costed, so it stays with the borrowing setter: a leak.
const char* codegen_map_setter_name(CodeGenerator* codegen, ASTNode* key_expr,
                                    Type* key_type) {
    if (!codegen || !codegen->release_plan || !key_expr) return "goo_map_set_sv";
    FunctionInfo* fi = codegen->current_function_info;
    if (!fi || !fi->name) return "goo_map_set_sv";

    int kind = codegen_map_key_kind(key_type);
    bool owned = kind == GOO_MAPKEY_STRUCT
        || (kind == GOO_MAPKEY_STRING
            && release_plan_key_is_owned(codegen_function_plan(codegen), key_expr));
    if (!owned) {
        return "goo_map_set_sv";
    }
    // The owning setter releases the key, so an excluded release is the borrowing one.
    const ReleaseNote note = { .kind = RELEASE_MAP_KEY, .pos = &key_expr->pos };
    if (!codegen_number_release(codegen, note)) {
        return "goo_map_set_sv";
    }
    if (getenv("GOO_ARC_DEBUG")) {
        fprintf(stderr, "[arc] %s: map takes ownership of a key (kind=%d)\n",
                fi->name, kind);
    }
    return "goo_map_set_sv_owning";
}
// Release a concat operand that is ITSELF a string `+`.
//
// `goo_string_concat` (src/runtime/runtime.c) ALWAYS returns fresh goo_alloc
// memory and COPIES both operands, so the value a nested concat produced is
// unreachable the instant the enclosing concat returns: the result aliases none
// of it, and no name was ever bound to it. Measured on bench/daemon/daemon.goo,
// whose return line is a chain of four concats — the three intermediate results
// are 126,000 bytes per 2,000 requests.
//
// TWO REASONS AN OPERAND QUALIFIES, and they need different evidence:
//
//   NESTED CONCAT   the operand node is itself a `+`. That needs no analysis at
//                   all: goo_string_concat always allocates, and no name was
//                   ever bound to a nested node's result. 126,000 bytes.
//   OWNED TEMPORARY release_decision proves the expression is a fresh temporary
//                   by condition 2's table — a shim call whose row says it
//                   copies, or a Goo call whose summary says its result derives
//                   from no argument. 144,000 bytes, and this is the half that
//                   can be wrong, which is why it defers to that module.
//
// EVERY OTHER SHAPE IS REFUSED, and that is the whole safety argument.
// `x := a + b; y := x + c` reaches here with an AST_IDENTIFIER operand, and the
// local `x` releases that same buffer at function exit — releasing it here as
// well is a double free, not a leak. A view (`s[1:]`) and a borrowed call
// result alias a buffer this code never owned; condition 2's table refuses both.
//
// The kill switch is the plan pointer: GOO_ARC_RELEASE=0 leaves it NULL
// (codegen.c) and every release in this arc must then emit nothing.
void codegen_release_temp_concat_operand(CodeGenerator* codegen,
                                         ASTNode* operand,
                                         LLVMValueRef operand_val) {
    if (!codegen || !codegen->release_plan || !operand || !operand_val) return;

    bool nested_concat = operand->type == AST_BINARY_EXPR &&
                         ((BinaryExprNode*)operand)->operator == TOKEN_PLUS;
    if (!nested_concat) {
        if (!release_plan_concat_operand_is_owned(codegen_function_plan(codegen), operand)) { return; }
    }

    LLVMBasicBlockRef here = LLVMGetInsertBlock(codegen->builder);
    if (!here || LLVMGetBasicBlockTerminator(here)) return;

    // A goo_string_t is {data, length}; the releasable object is field 0.
    // goo_release is a no-op on NULL, on goo_zerobase and on an immortal
    // header, so the empty-operand result needs no guard here.
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, operand_val, 0,
                                              "arc.concat.tmp");
    (void)codegen_call_release(codegen, data, NULL,
                               (ReleaseNote){ .kind = RELEASE_STRING_OPERAND, .pos = &operand->pos });

    if (getenv("GOO_ARC_DEBUG")) {
        FunctionInfo* fi = codegen->current_function_info;
        fprintf(stderr, "[arc] %s: released a nested concat operand\n",
                (fi && fi->name) ? fi->name : "?");
    }
}

// `old + 1` for `++` and `old - 1` for `--`, in the numeric type of the operand.
static LLVMValueRef codegen_step(CodeGenerator* codegen, const Type* type, LLVMValueRef old,
                                 TokenType postfix_op) {
    LLVMTypeRef llvm_type = LLVMTypeOf(old);
    const bool up = postfix_op == TOKEN_INCREMENT;
    if (type_is_float(type)) {
        LLVMValueRef one = LLVMConstReal(llvm_type, 1.0);
        return up ? LLVMBuildFAdd(codegen->builder, old, one, "postfix_inc")
                  : LLVMBuildFSub(codegen->builder, old, one, "postfix_dec");
    }
    LLVMValueRef one = LLVMConstInt(llvm_type, 1, 0);
    return up ? LLVMBuildAdd(codegen->builder, old, one, "postfix_inc")
              : LLVMBuildSub(codegen->builder, old, one, "postfix_dec");
}

// Read-modify-write for a map-index target `m[k]`: read the old value via
// goo_map_get_sv, compute the new one, and write it back via goo_map_set_sv.
// `stmt` is the statement that does it: a PostfixExprNode (`m[k]++`), or a
// BinaryExprNode with a compound operator (`m[k] += e`). Returns an rvalue, or
// NULL on error (a source-located error has already been emitted).
//
// Mirrors the `m[k] = v` fast path (check_map_assign, assignment_codegen.c)
// for the map/key/value plumbing, and the plain read fast path
// (composite_codegen.c's codegen_generate_index_expr TYPE_MAP arm) for the
// get+slot_to_value half. Map values are never addressable (see
// codegen_emit_lvalue_address's AST_INDEX_EXPR arm, which still rejects
// `&m[k]` / `m[k].F = v` unconditionally; only whole-value RMW is here).
//
// The result matches the path for an addressable target: `m[k]++` gives the
// value BEFORE the step, `m[k] += e` the value AFTER the operation.
ValueInfo* codegen_map_index_rmw(CodeGenerator* codegen, TypeChecker* checker,
                                 ASTNode* index_node, ASTNode* stmt) {
    IndexExprNode* idx = (IndexExprNode*)index_node;
    Type* base_t = type_check_expression(checker, idx->expr);
    if (!base_t || base_t->kind != TYPE_MAP) return NULL;
    Type* key_type = base_t->data.map.key_type;
    Type* val_type = base_t->data.map.value_type;

    LLVMValueRef get_fn = LLVMGetNamedFunction(codegen->module, "goo_map_get_sv");
    LLVMValueRef set_fn = LLVMGetNamedFunction(codegen->module, "goo_map_set_sv");
    if (!get_fn || !set_fn) {
        codegen_error(codegen, index_node->pos, "map get/set runtime symbols missing");
        return NULL;
    }

    ValueInfo* mv = codegen_generate_expression(codegen, checker, idx->expr);
    ValueInfo* kv = codegen_generate_expression(codegen, checker, idx->index);
    if (!mv || !kv) { value_info_free(mv); value_info_free(kv); return NULL; }
    // Box a concrete key into an interface-typed map key BEFORE slot-packing
    // (Task 2) — no-op for every non-interface-keyed map.
    if (!codegen_box_map_key_if_needed(codegen, checker, kv, key_type, index_node->pos)) {
        value_info_free(mv);
        value_info_free(kv);
        return NULL;
    }
    LLVMValueRef kslot = codegen_map_key_to_slot(codegen, checker, kv, key_type);

    // old = slot_to_value(goo_map_get_sv(m, kslot)) — a missing key returns a
    // zero slot from the runtime, so old_val is V's zero value, matching the
    // plain `m[k]` read fast-path's missing-key behavior.
    LLVMValueRef gargs[2] = { codegen_map_handle(codegen, mv), kslot };
    LLVMValueRef old_slot = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(get_fn),
                                           get_fn, gargs, 2, "rmw_get");
    LLVMValueRef old_val = codegen_map_slot_to_value(codegen, old_slot, val_type);

    LLVMValueRef newv;
    LLVMValueRef resultv;
    if (stmt->type == AST_POSTFIX_EXPR) {
        newv = codegen_step(codegen, val_type, old_val, ((const PostfixExprNode*)stmt)->operator);
        resultv = old_val;
    } else {
        ValueInfo* computed = codegen_binary_op_on(
            codegen, checker, stmt, token_compound_base(((const BinaryExprNode*)stmt)->operator),
            value_info_new(NULL, old_val, val_type));
        if (!computed) { value_info_free(mv); value_info_free(kv); return NULL; }
        newv = codegen_coerce_to_type(codegen, computed->llvm_value,
                                      type_is_signed(computed->goo_type), LLVMTypeOf(old_val));
        resultv = newv;
        value_info_free(computed);
    }

    // goo_map_set_sv(m, kslot, value_to_slot(new))
    LLVMValueRef nslot = codegen_map_value_to_slot(codegen, newv, val_type);
    LLVMValueRef sargs[3] = { codegen_map_handle(codegen, mv), kslot, nslot };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(set_fn), set_fn, sargs, 3, "");

    value_info_free(mv);
    value_info_free(kv);
    return value_info_new(NULL, resultv, val_type);
}
#endif

// M3: the type checker refuses nesting past this depth before codegen runs, so
// reaching it here means a checker bug. Fail loudly instead of overflowing the
// C stack. Keep in sync with GOO_MAX_EXPR_DEPTH in expression_checker.c.
#define GOO_MAX_EXPR_DEPTH 500
static thread_local int g_expr_gen_depth = 0;

static ValueInfo* codegen_generate_expression_inner(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);

// A Go constant is an exact number, so it has no negative zero. LLVM computes `-0.0` and
// `0 * -1.0` as IEEE 754 does. Each expression passes here, so the correction reaches a
// constant in every context. A later step can still make a zero of a small constant in a
// float32: see codegen_coerce_to_type.
//
// The value of a variable, a call or a composite literal comes from an instruction, so it
// is no LLVM constant, and `-x` and `-P{0.0}.X` keep their sign as in Go. The fixture
// negative_zero_const_probe fails if codegen starts to fold one of them.
ValueInfo* codegen_generate_expression(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    if (!codegen || !checker || !expr) return NULL;
    if (codegen->held) {
        ValueInfo* held = codegen_held_value(codegen, expr);
        if (held) {
            return held;
        }
    }
    if (g_expr_gen_depth >= GOO_MAX_EXPR_DEPTH) {
        codegen_error(codegen, expr->pos, "expression nesting exceeds %d levels",
                      GOO_MAX_EXPR_DEPTH);
        return NULL;
    }
    g_expr_gen_depth++;
    ASTNode** constant = ast_constant_slot(expr);
    ASTNode* node = (constant && *constant) ? *constant : expr;
    // Go runs the calls in the operands before it reads the operands (held_calls.c).
    const struct HeldValue* outer = codegen->held;
    const bool outer_calls_held = codegen->calls_held;
    bool held = true;
    if (!codegen->calls_held || codegen_runs_in_order(checker, node)) {
        codegen->calls_held = true;
        held = codegen_hold_operands(codegen, checker, node);
    }
    ValueInfo* result = held ? codegen_generate_expression_inner(codegen, checker, node) : NULL;
    codegen->calls_held = outer_calls_held;
    codegen_drop_held(codegen, outer);
    g_expr_gen_depth--;
    if (result) { result->llvm_value = codegen_drop_zero_sign(result->llvm_value); }
    return result;
}

static ValueInfo* codegen_generate_bytes_conversion(CodeGenerator* codegen, TypeChecker* checker,
                                                    ASTNode* expr) {
    // []byte(s) (Task 2, stdlib unblocker). The checker has already
    // validated conv->operand as TYPE_STRING and stamped the []byte
    // Type on expr->node_type. Go copies on conversion:
    // goo_bytes_from_string allocates a fresh buffer and memcpy's,
    // so mutating the result slice never aliases the source string
    // (see the bytesconv_probe golden's mutation-independence
    // lines).
    SliceConvNode* conv = (SliceConvNode*)expr;
    if ((conv->operand->type == AST_LITERAL) &&
        (((const LiteralNode*)conv->operand)->literal_type == TOKEN_NIL)) {
        return codegen_generate_null_literal(codegen, checker, expr->node_type);
    }
    ValueInfo* src = codegen_generate_expression(codegen, checker, conv->operand);
    if (!src) {
        return NULL;
    }
    LLVMValueRef sval = src->llvm_value;
    if (src->is_lvalue && src->goo_type) {
        LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
        if (st) {
            sval = LLVMBuildLoad2(codegen->builder, st, sval, "conv_load");
        }
    }
    // String rep is {i8* ptr, i64 len} — field 0/1.
    LLVMValueRef str_ptr = LLVMBuildExtractValue(codegen->builder, sval, 0, "bytesconv_str_ptr");
    LLVMValueRef str_len = LLVMBuildExtractValue(codegen->builder, sval, 1, "bytesconv_str_len");
    value_info_free(src);

    // goo_bytes_from_string is not registered by runtime_functions.def
    // (out of this task's file allowlist) — declare it lazily here on
    // first use, the same lazy-fallback pattern call_codegen.c's
    // string(x) arm uses for goo_string_from_rune.
    LLVMValueRef from_str_fn = LLVMGetNamedFunction(codegen->module, "goo_bytes_from_string");
    if (!from_str_fn) {
        LLVMTypeRef i8_ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        LLVMTypeRef i64_l = LLVMInt64TypeInContext(codegen->context);
        LLVMTypeRef params[] = { i8_ptr, i64_l };
        LLVMTypeRef fn_type = LLVMFunctionType(i8_ptr, params, 2, 0);
        from_str_fn = LLVMAddFunction(codegen->module, "goo_bytes_from_string", fn_type);
    }
    LLVMValueRef args[] = { str_ptr, str_len };
    LLVMValueRef data_ptr = LLVMBuildCall2(codegen->builder,
        LLVMGlobalGetValueType(from_str_fn), from_str_fn, args, 2, "bytesconv_data");

    Type* slice_type = expr->node_type;
    LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, slice_type);
    if (!slice_llvm) {
        codegen_error(codegen, expr->pos, "[]byte(s): cannot lower slice type");
        return NULL;
    }
    // Build the {ptr, len, cap=len} slice aggregate. data_ptr's LLVM
    // type is already i8* (goo_bytes_from_string's declared return),
    // matching field 0's element-pointer type for []byte exactly.
    LLVMValueRef result = LLVMGetUndef(slice_llvm);
    result = LLVMBuildInsertValue(codegen->builder, result, data_ptr, 0, "bytesconv_sl_data");
    result = LLVMBuildInsertValue(codegen->builder, result, str_len, 1, "bytesconv_sl_len");
    result = LLVMBuildInsertValue(codegen->builder, result, str_len, 2, "bytesconv_sl_cap");
    return value_info_new(NULL, result, slice_type);
}

// The operand of `x.(T)`: its interface type and its {vtable, data} value. The
// type is read before the operand is emitted, because the emission can check a
// call again and write its node_type.
typedef struct {
    Type* type;
    LLVMValueRef value;
} AssertOperand;

// Fills the value of the operand. False when it gave no code.
static bool codegen_type_assert_operand(CodeGenerator* codegen, TypeChecker* checker, ASTNode* node,
                                        AssertOperand* operand) {
    ValueInfo* iv = codegen_generate_expression(codegen, checker, node);
    if (!iv) {
        return false;
    }
    LLVMValueRef iface_val = iv->llvm_value;
    // A selector/index operand (e.g. `s.field.(T)`) is an lvalue
    // (an address) — load the {vtable, data} struct before
    // extracting, mirroring codegen_interface_dispatch's call site
    // (call_codegen.c ~1094). An identifier operand is already a
    // loaded rvalue.
    if (iv->is_lvalue) {
        LLVMTypeRef ity = codegen_type_to_llvm(codegen, operand->type);
        if (ity) {
            iface_val = LLVMBuildLoad2(codegen->builder, ity, iface_val, "ta.operand");
        }
    }
    value_info_free(iv);
    operand->value = iface_val;
    return true;
}

// Interface-target RTTI, Task 1: `x.(I)` where I is itself an
// INTERFACE routes through the conversion table
// (codegen_interface_target_match) instead of the
// concrete-target vtable-pointer compare of
// codegen_assert_to_concrete. On a match the
// primitive's OWN built (T,I) interface value IS the result —
// there is no separate unbox step (I's thunks read the data
// word exactly as the concrete boxing site produced it).
static ValueInfo* codegen_assert_to_interface(CodeGenerator* codegen, const ASTNode* expr,
                                              LLVMValueRef iface_val, Type* target) {
    LLVMValueRef built = NULL;
    LLVMValueRef itm_match = codegen_interface_target_match(codegen, iface_val, target, &built);
    if (!itm_match || !built) {
        codegen_error(codegen, expr->pos,
                      "internal: cannot build interface-target type assertion");
        return NULL;
    }

    LLVMValueRef notimpl_fn = LLVMGetNamedFunction(codegen->module,
                                                   "goo_panic_iface_notimpl");
    if (!notimpl_fn) {
        codegen_error(codegen, expr->pos, "goo_panic_iface_notimpl not found in module");
        return NULL;
    }

    LLVMBasicBlockRef tai_match_bb = codegen_create_block(codegen, "tai.ok");
    LLVMBasicBlockRef tai_miss_bb  = codegen_create_block(codegen, "tai.panic");
    LLVMBuildCondBr(codegen->builder, itm_match, tai_match_bb, tai_miss_bb);

    // Miss: panic naming the DYNAMIC type held, Go's "is not"
    // wording for an interface target (goo_panic_iface_notimpl,
    // runtime.c) — distinct from the concrete-target message
    // (goo_panic_iface_conversion's "is X, not Y").
    codegen_set_insert_point(codegen, tai_miss_bb);
    const char* tai_iname = target->data.interface.name
                                 ? target->data.interface.name : "interface";
    LLVMValueRef tai_iname_g = LLVMBuildGlobalStringPtr(codegen->builder, tai_iname,
                                                        "tai_panic_iname");
    LLVMValueRef tai_vt = LLVMBuildExtractValue(codegen->builder, iface_val, 0,
                                                "tai_panic_vt");
    LLVMValueRef tai_panic_args[2] = { tai_vt, tai_iname_g };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(notimpl_fn), notimpl_fn,
                   tai_panic_args, 2, "");
    LLVMBuildUnreachable(codegen->builder);

    // Match: the built target-interface value IS the result.
    codegen_set_insert_point(codegen, tai_match_bb);
    return value_info_new(NULL, built, target);
}

static ValueInfo* codegen_assert_to_concrete(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                             const AssertOperand* operand, Type* target) {
    Type* iface_type = operand->type;
    LLVMValueRef iface_val = operand->value;
    LLVMValueRef data = NULL;
    LLVMValueRef match = codegen_interface_assert_match(codegen, checker, iface_val,
                                                        iface_type, target, &data,
                                                        expr->pos);
    if (!match) {
        codegen_error(codegen, expr->pos,
                      "internal: cannot build type assertion vtable compare");
        return NULL;
    }

    LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, "goo_panic_iface_conversion");
    if (!panic_fn) {
        codegen_error(codegen, expr->pos, "goo_panic_iface_conversion not found in module");
        return NULL;
    }

    LLVMBasicBlockRef match_bb = codegen_create_block(codegen, "ta.ok");
    LLVMBasicBlockRef miss_bb  = codegen_create_block(codegen, "ta.panic");
    LLVMBuildCondBr(codegen->builder, match, match_bb, miss_bb);

    // Miss: panic naming the DYNAMIC (actually held) type, not just
    // the static ones (Task 4 of the interface-type-descriptor plan).
    // The static interface/target names are still baked in here as
    // globals — codegen only ever sees TYPES, never the runtime
    // value's identity — but the dynamic name lives behind the
    // interface value's vtable (slot 0 -> descriptor field 1), which
    // is only resolvable at runtime, so the message itself must be
    // built at runtime too (goo_panic_iface_conversion, runtime.c).
    codegen_set_insert_point(codegen, miss_bb);
    const char* iname = iface_type->data.interface.name
                             ? iface_type->data.interface.name : "interface";
    const char* tname = type_receiver_name(target);
    LLVMValueRef iname_g = LLVMBuildGlobalStringPtr(codegen->builder, iname, "ta_panic_iname");
    LLVMValueRef tname_g = LLVMBuildGlobalStringPtr(codegen->builder,
                               tname ? tname : type_to_string(target), "ta_panic_tname");
    LLVMValueRef vtable_val = LLVMBuildExtractValue(codegen->builder, iface_val, 0,
                                                    "ta_panic_vt");
    LLVMValueRef panic_args[3] = { iname_g, vtable_val, tname_g };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn), panic_fn,
                   panic_args, 3, "");
    LLVMBuildUnreachable(codegen->builder);

    // Match: recover the concrete value and continue here.
    codegen_set_insert_point(codegen, match_bb);
    LLVMValueRef loaded = codegen_interface_assert_unbox(codegen, target, data);
    if (!loaded) {
        codegen_error(codegen, expr->pos,
                      "internal: cannot lower type assertion target type");
        return NULL;
    }
    return value_info_new(NULL, loaded, target);
}

// Task 2 of type assertions: single-return `d2 := a.(Dog)` /
// `_ = a.(T)` / any other single-value use of x.(T). The checker
// already rejected a non-interface operand, an interface target, and
// an impossible assertion — codegen only emits the runtime
// vtable-pointer compare (codegen_interface_assert_match, shared
// with the comma-ok arm in function_codegen.c and Task 3's type
// switch) and picks load-on-match vs panic-on-miss. Unlike the
// comma-ok form there is no phi/join: the panic block is
// unreachable, so the match block IS the continuation and
// codegen_assert_to_concrete can just return its loaded value directly.
static ValueInfo* codegen_generate_type_assert(CodeGenerator* codegen, TypeChecker* checker,
                                               ASTNode* expr) {
    TypeAssertNode* ta = (TypeAssertNode*)expr;
    AssertOperand operand = {.type = ta->expr->node_type, .value = NULL};
    Type* target = codegen_instance_type(codegen, expr->node_type);
    if (!operand.type || !target) {
        codegen_error(codegen, expr->pos,
                      "internal: type assertion missing resolved types");
        return NULL;
    }

    if (!codegen_type_assert_operand(codegen, checker, ta->expr, &operand)) {
        return NULL;
    }
    if (target->kind == TYPE_INTERFACE) {
        return codegen_assert_to_interface(codegen, expr, operand.value, target);
    }
    return codegen_assert_to_concrete(codegen, checker, expr, &operand, target);
}

static ValueInfo* codegen_generate_postfix(CodeGenerator* codegen, TypeChecker* checker,
                                           ASTNode* expr) {
    // `j++` / `j--` / `c.n++` / `a[i]++`: load operand, compute
    // load ± 1, store back, return the LOADED (pre-modification)
    // value. Postfix semantics. The operand's storage ADDRESS is
    // resolved via codegen_emit_lvalue_address — the SAME helper
    // `x = v` / `s.field = v` / `a[i] = v` assignment uses
    // (expression_codegen.c's codegen_generate_assign) — so identifier,
    // selector, and index operands are all handled uniformly here
    // and `a[i]++` inherits whatever GEP/bounds behavior `a[i] = x`
    // already has (same code path, not a re-walk).
    PostfixExprNode* p = (PostfixExprNode*)expr;
    ValueInfo* target;
    LLVMTypeRef elem_llvm;
    LLVMValueRef loaded;

    // `m[k]++` / `m[k]--`: map values are never addressable (see
    // codegen_emit_lvalue_address's AST_INDEX_EXPR arm), so
    // route to the read-modify-write helper BEFORE resolving an
    // lvalue address — mirrors the `m[k] = v` fast path's map
    // detection (type_check_expression + TYPE_MAP) in the
    // check_map_assign.
    if (p->operand->type == AST_INDEX_EXPR) {
        IndexExprNode* pidx = (IndexExprNode*)p->operand;
        const Type* pbase_t = type_check_expression(checker, pidx->expr);
        if (pbase_t && pbase_t->kind == TYPE_MAP) {
            return codegen_map_index_rmw(codegen, checker, p->operand, expr);
        }
    }

    target = codegen_emit_lvalue_address(codegen, checker, p->operand);
    if (!target || !target->is_lvalue) {
        codegen_error(codegen, expr->pos,
                      "postfix ++/-- operand must be an addressable lvalue "
                      "(identifier, field, or index)");
        return NULL;
    }
    elem_llvm = target->goo_type
        ? codegen_type_to_llvm(codegen, target->goo_type)
        : LLVMInt32TypeInContext(codegen->context);
    loaded = LLVMBuildLoad2(codegen->builder, elem_llvm, target->llvm_value, "postfix_load");
    LLVMBuildStore(codegen->builder,
                   codegen_step(codegen, target->goo_type, loaded, p->operator),
                   target->llvm_value);
    return value_info_new(NULL, loaded, target->goo_type);
}

// What each entry of one map literal is stored into.
typedef struct {
    ASTNode* expr;       // the literal
    LLVMValueRef handle; // the new map
    LLVMValueRef setter; // goo_map_set_sv
    Type* key_type;
    Type* val_type;
} MapLiteral;

// False after a diagnostic, or when a part of the entry gave no code.
static bool codegen_store_map_literal_entry(CodeGenerator* codegen, TypeChecker* checker,
                                            const MapLiteral* map, ASTNode* k, ASTNode* v) {
    const ASTNode* expr = map->expr;
    Type* key_type = map->key_type;
    // Go stores each entry before it runs the calls of the next one.
    const struct HeldValue* outer = codegen->held;
    if (!codegen_hold_key(codegen, checker, k, expr->node_type) ||
        !codegen_hold_calls(codegen, checker, v)) {
        return false;
    }
    ValueInfo* kv = codegen_generate_expression(codegen, checker, k);
    ValueInfo* vv = codegen_generate_expression(codegen, checker, v);
    codegen_drop_held(codegen, outer);
    if (!kv || !vv) {
        return false;
    }
    // Box a concrete key into the map's interface-typed key slot
    // BEFORE slot-packing (Task 2) — mirrors the value-boxing
    // step just below for the value half. No-op for every
    // non-interface-keyed map (codegen_box_map_key_if_needed).
    if (!codegen_box_map_key_if_needed(codegen, checker, kv, key_type, expr->pos)) {
        value_info_free(kv);
        value_info_free(vv);
        return false;
    }
    LLVMValueRef kp = codegen_map_key_to_slot(codegen, checker, kv, key_type);
    // A field or an element comes as its address.
    if (vv->is_lvalue && vv->goo_type) {
        vv->llvm_value = LLVMBuildLoad2(codegen->builder,
                                        codegen_type_to_llvm(codegen, vv->goo_type),
                                        vv->llvm_value, "mapval");
        vv->is_lvalue = 0;
    }
    const MapElement element = {.handle = map->handle, .key = kp, .value_type = map->val_type,
                                .setter = map->setter};
    if (!codegen_map_element_store(codegen, checker, &element, vv->llvm_value,
                                   vv->goo_type, expr->pos)) {
        value_info_free(kv);
        value_info_free(vv);
        return false;
    }
    value_info_free(kv);
    value_info_free(vv);
    return true;
}

// MapLitNode — `map[K]V{ … }`. Lowers to:
//   m = codegen_emit_map_new(K)
//   for each (k,v): goo_map_set_sv(m, key_slot(k), slot(v))
// where slot(v)/key_slot(k) pack the declared V/K into the
// 8-byte i64 slot (codegen_map_value_to_slot /
// codegen_map_key_to_slot — the latter never boxes strings).
// Returns the GooMapSV* as a raw ptr-typed value.
static ValueInfo* codegen_generate_map_lit(CodeGenerator* codegen, TypeChecker* checker,
                                           ASTNode* expr) {
    MapLitNode* lit = (MapLitNode*)expr;
    Type* key_type = (expr->node_type && expr->node_type->kind == TYPE_MAP)
        ? expr->node_type->data.map.key_type : NULL;
    Type* val_type = (expr->node_type && expr->node_type->kind == TYPE_MAP)
        ? codegen_instance_type(codegen, expr->node_type->data.map.value_type) : NULL;
    if (!val_type) {
        codegen_error(codegen, expr->pos, "map literal missing resolved value type");
        return NULL;
    }
    LLVMValueRef set_fn = LLVMGetNamedFunction(codegen->module, "goo_map_set_sv");
    if (!set_fn) {
        codegen_error(codegen, expr->pos, "map runtime symbols missing");
        return NULL;
    }
    LLVMValueRef m = codegen_emit_map_new(codegen, checker, key_type, expr->pos);
    if (!m) {
        return NULL;
    }
    const MapLiteral map = {.expr = expr, .handle = m, .setter = set_fn, .key_type = key_type,
                            .val_type = val_type};
    ASTNode* k = lit->keys;
    ASTNode* v = lit->values;
    while (k && v) {
        if (!codegen_store_map_literal_entry(codegen, checker, &map, k, v)) {
            return NULL;
        }
        k = k->next;
        v = v->next;
    }
    return value_info_new(NULL, m, expr->node_type);
}

static ValueInfo* codegen_generate_expression_inner(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    
    switch (expr->type) {
        case AST_IDENTIFIER:
            return codegen_generate_identifier(codegen, checker, expr);
        case AST_LITERAL:
            return codegen_generate_literal(codegen, checker, expr);
        case AST_BINARY_EXPR:
            return codegen_generate_binary_expr(codegen, checker, expr);
        case AST_UNARY_EXPR:
            return codegen_generate_unary_expr(codegen, checker, expr);
        case AST_CALL_EXPR:
            return codegen_generate_call_expr(codegen, checker, expr);
        case AST_INDEX_EXPR:
            return codegen_generate_index_expr(codegen, checker, expr);
        case AST_SLICE_INDEX_EXPR:
            return codegen_generate_slice_index_expr(codegen, checker, expr);
        case AST_SELECTOR_EXPR:
            return codegen_generate_selector_expr(codegen, checker, expr);
        case AST_TRY_EXPR:
            return codegen_generate_try_expr(codegen, checker, expr);
        case AST_CATCH_EXPR:
            return codegen_generate_catch_expr(codegen, checker, expr);
        case AST_PTR_ARITHMETIC:
            return codegen_generate_ptr_arithmetic(codegen, checker, expr);
        case AST_PTR_DEREF:
            return codegen_generate_ptr_deref(codegen, checker, expr);
        case AST_ADDR_OF:
            return codegen_generate_addr_of(codegen, checker, expr);
        case AST_PORT_IO:
            return codegen_generate_port_io(codegen, checker, expr);
        case AST_MMIO_ACCESS:
            return codegen_generate_mmio_access(codegen, checker, expr);
        case AST_SLICE_EXPR:
            return codegen_generate_slice_lit(codegen, checker, expr);
        case AST_ARRAY_LITERAL:
            return codegen_generate_array_lit(codegen, checker, expr);
        case AST_STRUCT_LITERAL:
            return codegen_generate_struct_lit(codegen, checker, expr);
        case AST_MATCH_EXPR:
            return codegen_generate_match(codegen, checker, expr);
        case AST_FUNC_LIT:
            return codegen_generate_func_lit(codegen, checker, expr);
        case AST_SLICE_CONVERSION:
            return codegen_generate_bytes_conversion(codegen, checker, expr);
        case AST_TYPE_ASSERT:
            return codegen_generate_type_assert(codegen, checker, expr);
        case AST_POSTFIX_EXPR:
            return codegen_generate_postfix(codegen, checker, expr);
        case AST_PAREN_EXPR:
            // MapLitNode — `map[K]V{ … }`.
            return codegen_generate_map_lit(codegen, checker, expr);
        default:
            codegen_error(codegen, expr->pos, "Unknown expression type for code generation");
            return NULL;
    }
}

ValueInfo* codegen_generate_identifier(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_IDENTIFIER) return NULL;

    IdentifierNode* ident = (IdentifierNode*)expr;

    // Look up the identifier in the symbol table
    ValueInfo* value_info = codegen_lookup_value(codegen, ident->name);
    if (!value_info) {
        // Fall back to module-level functions. User-defined functions
        // (`func add(...)`) are registered via LLVMAddFunction during
        // codegen_generate_function_decl but never make it into the
        // codegen value table, so any `add(2,3)` call would fail here.
        LLVMValueRef func_val = codegen_lookup_global_function(codegen, checker, ident->name);
        if (func_val) {
            Variable* func_var = type_checker_lookup_variable(checker, ident->name);
            Type* func_type = func_var ? func_var->type : NULL;

            // A bare named-function reference reached HERE is always a VALUE
            // use, never a direct-call callee: codegen_generate_call_expr's
            // generic call path and codegen_generate_go_stmt's callee
            // resolution both call codegen_resolve_callee FIRST
            // (call_codegen.c) and bypass this identifier arm entirely for
            // an unshadowed bare-identifier callee — see that function's
            // comment for why. Every function-typed VALUE is the universal
            // fat pointer `{ fn_ptr, env_ptr }` (env FIRST — a change-
            // together contract Branch B's closures build on unseen; see
            // docs/superpowers/specs/2026-07-03-closures-design.md
            // "Representation"). A named function captures nothing, so
            // get-or-create its thunk (mirrors PR #30's goroutine thunk
            // conventions: per-symbol, get-or-create, cached by name) and
            // wrap it as `{ thunk, NULL }`.
            if (func_type && func_type->kind == TYPE_FUNCTION) {
                LLVMValueRef thunk = codegen_get_func_thunk(codegen, checker, func_type,
                                                            func_val, ident->name);
                if (!thunk) {
                    codegen_error(codegen, expr->pos,
                                  "internal: failed to build value-thunk for '%s'",
                                  ident->name);
                    return NULL;
                }
                LLVMTypeRef pair_ty = codegen_get_funcval_pair_type(codegen);
                LLVMValueRef pair = LLVMConstNull(pair_ty);
                pair = LLVMBuildInsertValue(codegen->builder, pair, thunk, 0, "funcval");
                return value_info_new(ident->name, pair, func_type);
            }
            return value_info_new(ident->name, func_val, func_type);
        }
        codegen_error(codegen, expr->pos, "Undefined identifier '%s'", ident->name);
        return NULL;
    }
    
    // If it's an lvalue (variable), load the value. With LLVM 22 opaque
    // pointers, LLVMTypeOf(alloca) returns just `ptr`, not `ptr i32` —
    // we have to supply the load type from goo_type. Previously every
    // var read produced `load ptr, ptr %x` which fed `ptr` values into
    // `icmp sgt`/`add`, failing module verification.
    // A global const (codegen_const_decl creates one via LLVMAddGlobal) lives
    // in the value table as is_lvalue=0 but its LLVM value is the address, not
    // the contents. Reading it as an expression must load through that address
    // — otherwise `os.Exit(X)` passes `ptr @X` to a function expecting `i32`
    // and module verification rejects it (M9-const-ref-load).
    // A reference to a CONSTANT global (a folded const like `const two32 =
    // 1<<32`) resolves to its constant initializer, not a runtime load. This
    // keeps const-folding transitive: `const mask32 = two32 - 1` then lowers to
    // `sub <const>, 1`, which LLVM folds, so it passes the compile-time-constant
    // check for a subsequent const. (Loads are never constant expressions.)
    if (!value_info->is_lvalue && LLVMIsAGlobalVariable(value_info->llvm_value)
        && LLVMIsGlobalConstant(value_info->llvm_value)) {
        LLVMValueRef init = LLVMGetInitializer(value_info->llvm_value);
        if (init && LLVMIsConstant(init)) {
            return value_info_new(ident->name, init, value_info->goo_type);
        }
    }

    bool needs_load = value_info->is_lvalue
        || (LLVMIsAGlobalVariable(value_info->llvm_value) && value_info->goo_type);
    if (needs_load) {
        LLVMTypeRef load_type = value_info->goo_type
            ? codegen_type_to_llvm(codegen, value_info->goo_type)
            : LLVMTypeOf(value_info->llvm_value);
        // A package constant cannot read a variable (issue #514). The checker
        // refuses the forms it sees (type_check_const_decl), and this refuses
        // each other form.
        if (codegen->in_package_constant) {
            codegen_error(codegen, expr->pos,
                          "Cannot read variable '%s' in a constant expression", ident->name);
            return NULL;
        }
        LLVMValueRef loaded_value = LLVMBuildLoad2(codegen->builder, load_type, value_info->llvm_value, ident->name);
        return value_info_new(ident->name, loaded_value, value_info->goo_type);
    } else {
        // Direct value (function pointer, inlined literal, etc.)
        return value_info_new(ident->name, value_info->llvm_value, value_info->goo_type);
    }
#endif
}


ValueInfo* codegen_generate_literal(CodeGenerator* codegen, const TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_LITERAL) return NULL;
    
    LiteralNode* literal = (LiteralNode*)expr;
    LLVMValueRef llvm_value = NULL;
    Type* goo_type = NULL;
    
    switch (literal->literal_type) {
        case TOKEN_INT: {
            // strtoull with base 0 auto-detects the prefix (0x hex, 0o octal,
            // 0b binary, else decimal) and parses the FULL unsigned 64-bit range
            // — atoll couldn't do either (hex parsed as 0, and a value above
            // INT64_MAX clamped). Integer literals are non-negative (a leading
            // `-` is a separate unary op), so unsigned parsing is exact.
            unsigned long long value = strtoull(literal->value, NULL, 0);
            Type* nt = expr->node_type;
            // Cross-kind float adaptation (expression_checker.c's cross-kind
            // block in type_check_binary_expr): the `1` in `1 < g` (g
            // float32) is an untyped-int-literal-rooted operand that met a
            // float-kind operand, so the checker stamped this literal's
            // node_type FLOAT32/FLOAT64 instead of leaving it INT64. Emit a
            // float constant directly here (mirrors the TOKEN_FLOAT arm
            // below) rather than an int constant that codegen_generate_
            // binary_expr would later feed into an `fcmp`/`fadd` alongside a
            // real float value — that width/kind mismatch is exactly what
            // made the LLVM verifier abort with "Both operands to ICmp
            // instruction are not of the same type! icmp slt i64, float"
            // before this stamping existed.
            // `value` is parsed by strtoull as unsigned, so it is always
            // non-negative here — a negative literal like `-1` never reaches
            // this arm as a negative number; it arrives as a unary MINUS
            // node wrapping this literal (see untyped_const_is_int_rooted's
            // AST_UNARY_EXPR case), with the sign applied by the unary op's
            // own codegen above this literal. So casting the raw unsigned
            // `value` straight to double is exact for the full range of a
            // representable integer literal.
            if (nt && type_is_float(nt)) {
                LLVMTypeRef lt = codegen_type_to_llvm(codegen, nt);
                if (lt) {
                    llvm_value = LLVMConstReal(lt, (double)value);
                    goo_type = nt;
                    break;
                }
            }
            // Narrow integer-literal adaptation: when type-checking retyped this
            // literal to a specific integer type OTHER than the default int32
            // (e.g. a uint64 parameter/operand/return context), emit the
            // constant at THAT width and signedness so it matches with no later
            // coercion. int32-typed literals keep the magnitude-based path below
            // (which auto-promotes to i64 past INT32_MAX — an unadapted untyped
            // constant must preserve its full magnitude, e.g. 9000000000).
            if (nt && type_is_integer(nt) && nt->kind != TYPE_INT64) {
                LLVMTypeRef lt = codegen_type_to_llvm(codegen, nt);
                if (lt) {
                    llvm_value = LLVMConstInt(lt, value, type_is_signed(nt));
                    goo_type = nt;
                    break;
                }
            }
            // Default: an untyped integer constant is `int` (int64 here), which
            // holds the full magnitude of any literal.
            llvm_value = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                     value, 1);
            goo_type = type_checker_get_builtin(checker, TYPE_INT64);
            break;
        }
        
        case TOKEN_FLOAT: {
            // Parse float value from string
            double value = atof(literal->value);
            Type* nt = expr->node_type;
            // Arc 14 (f): an INTEGRAL float literal used as a switch case
            // against an integer tag (`case 2.0:` on an int tag) is stamped
            // to the tag's INTEGER type by untyped_const_adapt_float_case
            // (untyped_const.c) via untyped_const_stamp_int — the
            // exact mirror image of the TOKEN_INT arm's `nt && type_is_
            // float(nt)` case above (an int-literal case on a float tag).
            // const_range_check_conversion has already confirmed the
            // value is both in-range for `nt` and integral (a non-integral
            // literal like `2.5` is rejected — "truncated to integer" —
            // before codegen ever runs), so the truncating cast below is
            // exact, never lossy.
            if (nt && type_is_integer(nt)) {
                LLVMTypeRef lt = codegen_type_to_llvm(codegen, nt);
                if (lt) {
                    llvm_value = LLVMConstInt(lt, (unsigned long long)(long long)value,
                                              type_is_signed(nt));
                    goo_type = nt;
                    break;
                }
            }
            // Narrow float-literal adaptation (mirrors the TOKEN_INT arm
            // above): when type-checking retyped this literal to float32
            // (e.g. `g * 2.0` with g float32 — see
            // untyped_const_is_float_rooted/untyped_const_adapt_float in
            // untyped_const.c), emit the constant at THAT width so
            // codegen's computed type matches what the checker stamped.
            // Unadapted literals default to float64 (Go's untyped-float
            // default type), the path below.
            if (nt && nt->kind == TYPE_FLOAT32) {
                llvm_value = LLVMConstReal(LLVMFloatTypeInContext(codegen->context), value);
                goo_type = nt;
                break;
            }
            llvm_value = LLVMConstReal(LLVMDoubleTypeInContext(codegen->context), value);
            goo_type = type_checker_get_builtin(checker, TYPE_FLOAT64);
            break;
        }
        
        case TOKEN_STRING: {
            // Builder-free constant { i8* data, i64 len } (see
            // codegen_const_string_value). Works at global scope — the old
            // LLVMBuildGlobalStringPtr path dereferenced a NULL insert point
            // there and crashed. literal->length preserves embedded NULs.
            llvm_value = codegen_const_string_value(codegen, literal->value, literal->length);
            goo_type = type_checker_get_builtin(checker, TYPE_STRING);
            break;
        }
        
        case TOKEN_TRUE:
        case TOKEN_FALSE: {
            int bool_val = (literal->literal_type == TOKEN_TRUE) ? 1 : 0;
            llvm_value = LLVMConstInt(LLVMInt1TypeInContext(codegen->context), bool_val, 0);
            goo_type = type_checker_get_builtin(checker, TYPE_BOOL);
            break;
        }
        
        case TOKEN_CHAR: {
            // Parse character value (for now, just take first character)
            char char_val = literal->value[0];
            llvm_value = LLVMConstInt(LLVMInt8TypeInContext(codegen->context), char_val, 0);
            goo_type = type_checker_get_builtin(checker, TYPE_CHAR);
            break;
        }

        case TOKEN_NIL:
            // nil literal: the var-decl initialiser path intercepts this before
            // reaching here when the declared type is ?T (see function_codegen.c).
            // For any other context fall back to a generic null i8* so the module
            // stays well-formed.
            return codegen_generate_null_literal(codegen, checker, NULL);

        default:
            codegen_error(codegen, expr->pos, "Unknown literal type");
            return NULL;
    }
    
    if (!llvm_value || !goo_type) {
        codegen_error(codegen, expr->pos, "Failed to generate literal");
        return NULL;
    }
    
    return value_info_new(NULL, llvm_value, goo_type);
#endif
}

// Goo extension expressions

// Forward declarations for error union functions
ValueInfo* codegen_generate_try_expr_impl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
ValueInfo* codegen_generate_catch_expr_impl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);

ValueInfo* codegen_generate_try_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    return codegen_generate_try_expr_impl(codegen, checker, expr);
}

ValueInfo* codegen_generate_catch_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    return codegen_generate_catch_expr_impl(codegen, checker, expr);
}
