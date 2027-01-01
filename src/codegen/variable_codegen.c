// Lowers the declaration of variables.
#include "codegen.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "shim_signatures.h"
#include "src/codegen/coerce.h"
#include "src/codegen/element_access.h"
#include "src/codegen/error_unions.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/nullable.h"
#include "src/codegen/release_calls.h"
#include "src/codegen/static_data.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include "src/codegen/comma_ok_codegen.h"

#if LLVM_AVAILABLE

// Shared local-scope initializer pipeline (DRY: previously inlined four
// times — once per transform — at the bottom of codegen_generate_var_decl's
// per-name loop; #101's reviews flagged the duplication risk of copying it
// again for the start code). Used by BOTH an ordinary function-body `var`
// declaration and each deferred global initializer evaluated inside the
// start code of the unit (start_codegen.c).
// Applies, in order: lvalue auto-load, nullable auto-wrap, interface box,
// width-coerce. Pure code-motion extraction — behavior (including the
// module-scope constant-rebuild arms of steps 2 and 4, reachable only via a
// STALE positioned builder left by an earlier function, since a fresh
// module-scope caller is now filtered out by codegen_value_is_static_data
// before ever reaching this helper) is unchanged from the pre-extraction
// inline code. On failure, init_value is freed and 0 is returned — callers
// must not free it again. On success, returns 1 with init_value mutated in
// place, ready to store.
int codegen_apply_local_init_pipeline(CodeGenerator* codegen, TypeChecker* checker,
                                      Type* var_type, LLVMTypeRef llvm_type,
                                      ValueInfo* init_value, Position pos) {
    // 1. Auto-load an lvalue initializer to its rvalue. An index/selector
    // initializer (e.g. `tmp := s[i]`, `x := p.field`) returns the element
    // ADDRESS with is_lvalue=1; the store later — and the nullable/
    // interface/sext transforms before it — all expect a VALUE.
    if (init_value->is_lvalue && init_value->goo_type) {
        LLVMTypeRef load_ty = codegen_type_to_llvm(codegen, init_value->goo_type);
        if (load_ty) {
            init_value->llvm_value = LLVMBuildLoad2(codegen->builder, load_ty,
                                                    init_value->llvm_value, "init_load");
            init_value->is_lvalue = 0;
        }
    }

    // 2. Auto-wrap a plain value into a nullable struct when the declared
    // type is TYPE_NULLABLE.
    if (var_type && var_type->kind == TYPE_NULLABLE &&
        init_value->goo_type && init_value->goo_type->kind != TYPE_NULLABLE) {
        if (codegen->current_function) {
            // Positioned builder: route through the shared nullable-wrap
            // helper, which coerces the value to the slot's element type
            // first (fixes e.g. a typed int value into a float nullable
            // slot).
            init_value->llvm_value = codegen_create_nullable_with_value(
                codegen, var_type, init_value->llvm_value, init_value->goo_type);
        } else {
            // No positioned builder (reachable only via a stale block left
            // by an earlier function — see this function's header comment):
            // keep the original inline InsertValue pair, which does not
            // coerce the value's width/kind first.
            LLVMValueRef agg = LLVMGetUndef(llvm_type);
            LLVMValueRef tag = codegen_nullable_flag_const(codegen, 0);
            agg = LLVMBuildInsertValue(codegen->builder, agg, tag, 0, "null_tag");
            agg = LLVMBuildInsertValue(codegen->builder, agg, init_value->llvm_value, 1, "null_val");
            init_value->llvm_value = agg;
        }
        init_value->goo_type = var_type;
    }

    // 3. Box a concrete value into an interface value (P4-5) when the
    // declared type is an interface.
    if (codegen_needs_interface_box(codegen, var_type, init_value->goo_type)) {
        LLVMValueRef boxed = codegen_interface_box(codegen, checker, var_type,
                                                   init_value->goo_type,
                                                   init_value->llvm_value, pos);
        if (!boxed) { value_info_free(init_value); return 0; }
        init_value->llvm_value = boxed;
        init_value->goo_type = var_type;
    }

    // 4. Match the initializer's width to the declared type (narrowing,
    // widening, and float-width coercion — see the pre-extraction comment
    // this replaced for the full narrowing/widening/float rationale).
    {
        LLVMTypeRef init_ty = LLVMTypeOf(init_value->llvm_value);
        if (init_ty != llvm_type) {
            int use_sext = init_value->goo_type
                         ? type_is_signed(init_value->goo_type) : 1;
            if (codegen->current_function) {
                init_value->llvm_value = codegen_coerce_to_type(
                    codegen, init_value->llvm_value, use_sext, llvm_type);
            } else if (LLVMIsConstant(init_value->llvm_value)) {
                // No positioned builder (see step 2's comment): rebuild the
                // constant at the target width directly instead of calling
                // the builder-requiring coercion helper.
                LLVMTypeKind fk = LLVMGetTypeKind(init_ty);
                LLVMTypeKind tk = LLVMGetTypeKind(llvm_type);
                if (fk == LLVMIntegerTypeKind && tk == LLVMIntegerTypeKind) {
                    unsigned long long raw = use_sext
                        ? (unsigned long long)LLVMConstIntGetSExtValue(init_value->llvm_value)
                        : LLVMConstIntGetZExtValue(init_value->llvm_value);
                    init_value->llvm_value = LLVMConstInt(llvm_type, raw, use_sext);
                } else if ((fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind) &&
                           (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
                    LLVMBool loses_info;
                    double d = LLVMConstRealGetDouble(init_value->llvm_value, &loses_info);
                    init_value->llvm_value = LLVMConstReal(llvm_type, d);
                } else if (fk == LLVMIntegerTypeKind &&
                           (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
                    double d = use_sext
                        ? (double)LLVMConstIntGetSExtValue(init_value->llvm_value)
                        : (double)(unsigned long long)LLVMConstIntGetZExtValue(init_value->llvm_value);
                    init_value->llvm_value = LLVMConstReal(llvm_type, d);
                }
            }
        }
    }
    return 1;
}

// Is `value` a call whose !T error arm is a fresh message that nothing else
// holds? The destructure below boxes that arm with goo_error_from_string,
// which COPIES it, so a fresh arm is garbage once boxed and an unfreed one
// leaks on every failed call.
//
// Only os.ReadFile qualifies today. Each of goo_os_read_file's error paths
// builds its message with goo_os_io_error, a goo_alloc block (src/runtime/
// io.c). The other !T shims do not: ReadLine's EOF message is a static C
// string with no ARC header. A user !T function may return a string it
// shares, so a Goo callee never qualifies.
//
static bool error_arm_is_fresh_message(const ASTNode* value) {
    if (!value || value->type != AST_CALL_EXPR) {
        return false;
    }
    const CallExprNode* call = (const CallExprNode*)value;
    if (!call->function || call->function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const SelectorExprNode* sel = (const SelectorExprNode*)call->function;
    return sel->package_path && strcmp(sel->package_path, "os") == 0 &&
           strcmp(sel->selector, "ReadFile") == 0;
}

// Returns the declared type that type_node has in this comptime instance, or
// NULL after a message.
static Type* annotated_instance_type(CodeGenerator* codegen, TypeChecker* checker,
                                     const ASTNode* decl, ASTNode* type_node) {
    Type* fresh = type_from_ast(checker, type_node);
    // Fix round 3 (minor 3): a failed re-derivation is a HARD
    // codegen failure, not a fall-back to the placeholder type.
    // type_from_ast already emitted the real, positioned diagnostic
    // (e.g. "array length must be non-negative" for a negative
    // comptime instance value) — but on the CHECKER's error counter,
    // which codegen success doesn't consult; continuing with the
    // placeholder previously emitted a placeholder-sized binary
    // with exit 0 despite the printed error.
    if (!fresh) {
        codegen_error(codegen, decl->pos,
            "cannot instantiate declared type for this comptime instance");
        return NULL;
    }
    return fresh;
}

// Returns the type that an inferred declaration has in this comptime instance,
// or NULL after a message.
//
// Fix round 5 (C-r4): an INFERRED declaration (`c := a`) has no
// AST type node anywhere — neither an annotation nor an
// array-literal RHS — so without this step
// `c`'s alloca silently kept the template-cached PLACEHOLDER
// type while `a` (already re-derived) carried the real length:
// compiled clean, bounds-panicked at runtime on the first
// c[1] access. Resolve the RHS expression's type against the
// mirror scope instead: an identifier RHS resolves to the
// mirror Variable's already-re-derived type, and a general
// expression re-checks against the same instance-bound scope
// (the established codegen re-invocation pattern). Chained
// inference (`d := c`) works because each fixed decl registers
// its mirror Variable and ValueInfo with the re-derived type.
// Scoped to single-name decls (multi-name destructures
// never bind a whole comptime-length array to one name — their
// node_type is a struct/error-union, which the contains-array
// gate of the caller already filters out; the guard is belt and
// braces). Same hard-fail contract as the annotation branch:
// never fall back to the placeholder.
static Type* inferred_instance_type(CodeGenerator* codegen, TypeChecker* checker,
                                      ASTNode* decl) {
    VarDeclNode* var_decl = (VarDeclNode*)decl;
    Type* fresh = type_check_expression(checker, var_decl->values);
    if (!fresh || !goo_type_contains_array(fresh)) {
        codegen_error(codegen, decl->pos,
            "cannot resolve inferred type for this comptime instance");
        return NULL;
    }
    return fresh;
}

// Returns the type of the declaration in the function that codegen emits now:
// var_type itself, or a new one in a comptime instance. NULL means that a
// message was given.
//
// Comptime value params Task 3 (generalized in fix round 2): `decl->
// node_type` was resolved ONCE during the template body-check pass
// (type_check_function_decl), with any comptime parameter bound to
// Step 3's PLACEHOLDER value — so an array length depending on it
// (`var buf [n]int`, `var m [2][n]int`, `buf := [n]int{}`) is baked
// into this cached Type with the placeholder, shared by every
// monomorphized instance of this function since they all codegen from
// the SAME template AST node (this exact VarDeclNode). Whenever a
// comptime instance is active (active_comptime_value_n > 0 — set by
// codegen_generate_comptime_function_instance, monomorphize.c, which
// rebinds each comptime param's mirror Variable to THIS instance's
// concrete value in push_mirror_scope, before
// the body is walked), re-derive the FULL declared type fresh from its
// AST type node via type_from_ast against the checker's CURRENT scope:
// its AST_ARRAY_TYPE case folds every length (at every nesting depth)
// with goo_fold_const_int_ctx, which now resolves the comptime param to
// this instance's literal. This is the array-length analogue of
// codegen_type_to_llvm's TYPE_PARAM substitution (type_mapping.c),
// which re-resolves a generic template's types per instance for the
// exact same "one shared cached Type, many instances" reason. Round 1's
// narrower version rebuilt only the OUTERMOST length of an explicit
// `[expr]elem` annotation — `var m [2][n]int` kept its placeholder
// INNER length and `buf := [n]int{}` (no annotation; the type rides on
// the literal, handled in codegen_generate_array_lit) got nothing, both
// compiling clean and then bounds-panicking at runtime. Gated (fix
// round 6, C-r5) on the cached type containing a comptime_length-FLAGGED
// array (goo_type_contains_comptime_array) — NOT just any array: an
// unflagged array's template resolution was never placeholder-tainted
// (its length doesn't reference the comptime param), and re-deriving it
// here against the MIRROR scope split-brained under a block-local
// `const n = 3` shadowing the param — the checker had resolved the
// shadow, the mirror-scope re-derivation resolved the PARAM (the mirror
// pre-registers params before any body statement, so at re-derivation
// time the shadow may not even exist yet in the mirror chain). A
// flagged array's length references the param by construction, so its
// mirror-scope resolution is exactly right. The new type goes only to
// the caller's local, never to decl->node_type: the template node is shared
// across instances.
static Type* comptime_instance_var_type(CodeGenerator* codegen, TypeChecker* checker,
                                        ASTNode* decl, Type* var_type) {
    if (codegen->active_comptime_value_n == 0 || !goo_type_contains_comptime_array(var_type)) {
        return var_type;
    }
    VarDeclNode* var_decl = (VarDeclNode*)decl;
    ASTNode* type_node = var_decl->type;
    // Short decl with the type riding on an array literal
    // (`buf := [n]int{}`): re-derive from the literal's own type node.
    if (!type_node && var_decl->values &&
        var_decl->values->type == AST_ARRAY_LITERAL) {
        type_node = ((ArrayLitNode*)var_decl->values)->array_type;
    }
    if (type_node) {
        return annotated_instance_type(codegen, checker, decl, type_node);
    }
    if (var_decl->values && var_decl->name_count == 1) {
        return inferred_instance_type(codegen, checker, decl);
    }
    return var_type;
}

// name0 of `n, err := <!T>` = unwrapped value arm (mirrors catch/try:
// ExtractValue 1 then 0).
static void bind_error_union_value(CodeGenerator* codegen, TypeChecker* checker,
                                   const VarDeclSite* site, ValueInfo* rhs,
                                   LLVMValueRef is_error) {
    VarDeclNode* var_decl = site->node;
    Type* value_type = site->type->data.error_union.value_type;
    const char* nm0 = var_decl->names[0];
    LLVMValueRef value = codegen_error_union_get_value(codegen, rhs->llvm_value);
    LLVMTypeRef value_llvm = codegen_type_to_llvm(codegen, value_type);
    // Go semantics: name0 is the zero value when the union holds an error.
    // The error arm leaves the value slot undef (the error constructor only
    // writes the error slot), so `n, err := Atoi("bad")` must read 0 for n,
    // not poison. select(is_error, zero(T), value) — mirrors the err_ptr
    // select of name1 and the spec's preferred form for the value arm.
    value = LLVMBuildSelect(codegen->builder, is_error,
        LLVMConstNull(value_llvm), value, "val_zero_on_err");
    // Closures Task 2: is_captured is a single flag on the shared
    // VarDeclNode covering both destructured names — if EITHER n or err
    // is captured, promote both (safe over-promotion via the same
    // uniformity trick; see codegen_alloc_local_promoted).
    LLVMValueRef val_alloca = codegen_alloc_local_promoted(codegen, value_llvm, nm0, var_decl->is_captured);
    LLVMBuildStore(codegen->builder, value, val_alloca);
    ValueInfo* vi0 = value_info_new(nm0, val_alloca, value_type);
    vi0->is_lvalue = 1;
    vi0->is_initialized = 1;
    vscope_add(codegen, vi0);
    Variable* tv0 = variable_new(nm0, value_type, site->decl->pos);
    if (tv0) {
        tv0->is_initialized = 1;
        tv0->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv0);
    }
}

// The error now holds a copy of the message, so release a fresh one. A NULL
// release plan is the GOO_ARC_RELEASE=0 kill switch, which emits no release
// at all.
static void release_boxed_message(CodeGenerator* codegen, const VarDeclSite* site,
                                  LLVMValueRef arm) {
    if (!codegen->release_plan || !error_arm_is_fresh_message(site->node->values)) {
        return;
    }
    // Field 0 is the data pointer only of the {data, length} string
    // shape that default_arm promised; anything else is a bug here.
    GOO_ASSERT(LLVMGetTypeKind(LLVMTypeOf(arm)) == LLVMStructTypeKind);
    LLVMValueRef msg_data = LLVMBuildExtractValue(codegen->builder, arm, 0, "err.msg.data");
    (void)codegen_call_release(codegen, msg_data, NULL,
                               (ReleaseNote){ .kind = RELEASE_ERROR_MESSAGE, .pos = &site->decl->pos });
}

// Returns the i8* handle of the error arm of the union, or NULL after a
// message. Codegen is in the block that runs only for an error.
//
// Box the arm only when it is string-shaped (goo_string_t {i8*, i64}).
// That's true both when error_type == NULL (falls back to the default
// TYPE_STRING, per codegen_get_error_union_type/type_mapping.c:272-277)
// AND when error_type is explicitly the builtin TYPE_STRING — which is
// what strconv.Atoi's `!int` return actually carries (expression_checker.c
// ~1243: `type_error_union(int_t, err_t)` with err_t = builtin TYPE_STRING,
// not NULL). Checking only `== NULL` misclassifies that real case as
// "non-default" and segfaults destructure_error_msg_probe (the marker
// path replaces the boxed message, so .Error() dereferences inttoptr(1)
// as if it were a goo_error). A genuinely non-string explicit error arm
// (e.g. a custom !T error type — not constructible in current v1 syntax)
// isn't a goo_string, so codegen_error_union_get_error/goo_error_from_string
// would build invalid IR for it; keep a non-null marker instead (spec
// Task 5's promised degradation): `err != nil` still holds, .Error()
// yields "" (no message).
static LLVMValueRef box_error_arm(CodeGenerator* codegen, const VarDeclSite* site,
                                  ValueInfo* rhs) {
    Type* err_arm_type = site->type->data.error_union.error_type;
    int default_arm = (err_arm_type == NULL) || (err_arm_type->kind == TYPE_STRING);
    if (!default_arm) {
        // Explicit non-string error arm: not goo_string, can't box a message in v1.
        // Keep a non-null marker so `err != nil` holds; .Error() yields "" (no message).
        LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        return LLVMBuildIntToPtr(codegen->builder,
            LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 1, 0), i8pt, "err_marker");
    }
    LLVMValueRef arm = codegen_error_union_get_error(codegen, rhs->llvm_value);
    LLVMValueRef from_str = LLVMGetNamedFunction(codegen->module, "goo_error_from_string");
    if (!from_str) {
        codegen_error(codegen, site->decl->pos, "goo_error_from_string not found in module");
        return NULL;
    }
    LLVMValueRef fargs[] = { arm };
    LLVMValueRef boxed = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(from_str),
                                        from_str, fargs, 1, "err.boxed");
    release_boxed_message(codegen, site, arm);
    return boxed;
}

// Returns the pointer that `err` holds: null, or the boxed message when
// is_error. NULL means that a message was given.
static LLVMValueRef build_error_pointer(CodeGenerator* codegen, const VarDeclSite* site,
                                        ValueInfo* rhs, LLVMValueRef is_error) {
    LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);

    // Branch: box the union's goo_string error arm only when is_error (keeps the
    // common success path allocation-free). PHI the resulting i8* handle.
    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMBasicBlockRef box_bb   = LLVMAppendBasicBlockInContext(codegen->context, fn, "err.box");
    LLVMBasicBlockRef merge_bb = LLVMAppendBasicBlockInContext(codegen->context, fn, "err.box.merge");
    LLVMBasicBlockRef entry_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildCondBr(codegen->builder, is_error, box_bb, merge_bb);

    codegen_set_insert_point(codegen, box_bb);
    LLVMValueRef boxed = box_error_arm(codegen, site, rhs);
    if (!boxed) {
        return NULL;
    }
    LLVMBuildBr(codegen->builder, merge_bb);
    LLVMBasicBlockRef box_exit = LLVMGetInsertBlock(codegen->builder);

    // merge_bb: PHI null (success) vs boxed (error).
    codegen_set_insert_point(codegen, merge_bb);
    LLVMValueRef err_ptr = LLVMBuildPhi(codegen->builder, i8pt, "err_ptr");
    LLVMValueRef null_ptr = LLVMConstNull(i8pt);
    LLVMAddIncoming(err_ptr, &null_ptr, &entry_bb, 1);
    LLVMAddIncoming(err_ptr, &boxed, &box_exit, 1);
    return err_ptr;
}

// name1 of `n, err := <!T>` = ?error {i1 has_value, i8*}. nil ⟺ !is_error, so
// the has_value flag IS is_error, and `err != nil` (which lowers to
// has_value) is true exactly when is_error is true. Returns 0 after a message.
static int bind_error_union_error(CodeGenerator* codegen, TypeChecker* checker,
                                  const VarDeclSite* site, ValueInfo* rhs,
                                  LLVMValueRef is_error) {
    VarDeclNode* var_decl = site->node;
    const char* nm1 = var_decl->names[1];
    Type* err_type = type_checker_error_type(checker);
    LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
    LLVMValueRef err_ptr = build_error_pointer(codegen, site, rhs, is_error);
    if (!err_ptr) {
        return 0;
    }

    LLVMValueRef err_val = LLVMGetUndef(err_llvm);
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, is_error, 0, "err.has_value");
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, err_ptr, 1, "err.ptr");
    LLVMValueRef err_alloca = codegen_alloc_local_promoted(codegen, err_llvm, nm1, var_decl->is_captured);
    LLVMBuildStore(codegen->builder, err_val, err_alloca);
    ValueInfo* vi1 = value_info_new(nm1, err_alloca, err_type);
    vi1->is_lvalue = 1;
    vi1->is_initialized = 1;
    vscope_add(codegen, vi1);
    Variable* tv1 = variable_new(nm1, err_type, site->decl->pos);
    if (tv1) {
        tv1->is_initialized = 1;
        tv1->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv1);
    }
    return 1;
}

// Go-style error-union destructure `n, err := <!T>` — evaluate the !T
// once, then bind name0 to the unwrapped value arm and name1 to a `?error`
// ({i1 has_value, i8*}) that is nil exactly when the union holds no error.
// Must run before the generic struct-destructure: a !T is a 2-field
// {i1 is_error, union} aggregate, and ExtractValue'ing its raw fields would
// hand the is_error flag to name0 and the union payload to name1.
static bool check_error_union_destructure(CodeGenerator* codegen, TypeChecker* checker,
                                          const VarDeclSite* site, int* result) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        site->type->kind != TYPE_ERROR_UNION || !var_decl->values) {
        return false;
    }
    ValueInfo* rhs = codegen_generate_expression(codegen, checker, var_decl->values);
    if (!rhs) {
        codegen_error(codegen, site->decl->pos, "Failed to generate !T destructure RHS");
        *result = 0;
        return true;
    }

    // is_error flag (struct index 0) drives both the value arm and the
    // ?error nil polarity.
    LLVMValueRef is_error = codegen_error_union_is_error(codegen, rhs->llvm_value);
    bind_error_union_value(codegen, checker, site, rhs, is_error);
    *result = bind_error_union_error(codegen, checker, site, rhs, is_error);
    value_info_free(rhs);
    return true;
}

// Returns the struct value on the right side of `a, b := x`, or NULL after a
// message.
static ValueInfo* generate_struct_source(CodeGenerator* codegen, TypeChecker* checker,
                                         const VarDeclSite* site) {
    ValueInfo* rhs = NULL;
    if (!codegen_generate_comma_ok_map(codegen, checker, site, &rhs)) {
        return NULL;
    }
    if (!codegen_generate_comma_ok_assert(codegen, checker, site, &rhs)) {
        return NULL;
    }
    if (!codegen_generate_comma_ok_receive(codegen, checker, site, &rhs)) {
        return NULL;
    }
    // No comma-ok form: generic struct-return destructure (e.g. `a, b := f()`).
    if (!rhs) {
        rhs = codegen_generate_expression(codegen, checker, site->node->values);
    }
    if (!rhs) {
        codegen_error(codegen, site->decl->pos, "Failed to generate multi-LHS RHS");
    }
    return rhs;
}

// Binds name i of a struct destructure to field i of the value.
static void bind_struct_field(CodeGenerator* codegen, TypeChecker* checker,
                              const VarDeclSite* site, ValueInfo* rhs, size_t i) {
    VarDeclNode* var_decl = site->node;
    const char* nm = var_decl->names[i];
    Type* field_type = site->type->data.struct_type.fields[i].type;
    LLVMTypeRef field_llvm = codegen_type_to_llvm(codegen, field_type);
    LLVMValueRef field_val = LLVMBuildExtractValue(codegen->builder, rhs->llvm_value, (unsigned)i, nm);
    // Closures Task 2: see the error-union destructure —
    // one is_captured flag covers every destructured name.
    LLVMValueRef field_alloca = codegen_alloc_local_promoted(codegen, field_llvm, nm, var_decl->is_captured);
    LLVMBuildStore(codegen->builder, field_val, field_alloca);
    ValueInfo* vi = value_info_new(nm, field_alloca, field_type);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add(codegen, vi);
    Variable* tv = variable_new(nm, field_type, site->decl->pos);
    if (tv) {
        tv->is_initialized = 1;
        tv->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv);
    }
}

// Multi-LHS short var decl `a, b := f()` — evaluate RHS once,
// destructure via ExtractValue. Per-name types come from the
// struct's fields.
static bool check_struct_destructure(CodeGenerator* codegen, TypeChecker* checker,
                                     const VarDeclSite* site, int* result) {
    const VarDeclNode* var_decl = site->node;
    if (var_decl->name_count <= 1 || site->type->kind != TYPE_STRUCT ||
        !var_decl->values || site->type->data.struct_type.field_count < var_decl->name_count) {
        return false;
    }
    ValueInfo* rhs = generate_struct_source(codegen, checker, site);
    if (!rhs) {
        *result = 0;
        return true;
    }
    for (size_t i = 0; i < var_decl->name_count; i++) {
        bind_struct_field(codegen, checker, site, rhs, i);
    }
    value_info_free(rhs);
    *result = 1;
    return true;
}

// The storage of one name of a declaration: its LLVM type and its alloca, or
// its global for a package variable.
typedef struct {
    const char* name;
    LLVMTypeRef llvm_type;
    LLVMValueRef slot;
} VarStorage;

// Zero-initialize on alloca so `var p Point`
// (no explicit initializer) behaves like Go's zero value
// semantics. Without this, struct fields read as garbage
// from the stack.
static void store_local_zero(CodeGenerator* codegen, Type* var_type,
                             LLVMTypeRef llvm_type, LLVMValueRef slot) {
    if (!var_type || var_type->kind != TYPE_NULLABLE) {
        codegen_build_store(codegen, LLVMConstNull(llvm_type), slot);
        return;
    }
    // For a `?T` local with no initializer, the Go-style zero value
    // must be nil ({has_value=0, zero}). That is all zero bits, the
    // same as LLVMConstNull, but route to the shared null-nullable
    // builder so the encoding stays in one place. Falls back to
    // ConstNull if it cannot be built (defensive; should not
    // happen for valid ?T).
    LLVMValueRef null_init = codegen_create_nullable_null(
        codegen, llvm_type, var_type->data.nullable.base_type);
    if (null_init) {
        LLVMBuildStore(codegen->builder, null_init, slot);
    } else {
        LLVMBuildStore(codegen->builder, LLVMConstNull(llvm_type), slot);
    }
}

// Returns the alloca of a local variable, with its zero value when the
// declaration has no initializer.
static LLVMValueRef create_local_var(CodeGenerator* codegen, const VarDeclSite* site,
                                     LLVMTypeRef llvm_type, const char* var_name) {
    // Closures Task 2: promote to the heap if a nested func literal
    // captures this declaration (checker-stamped is_captured) — its
    // slot must outlive this frame.
    LLVMValueRef slot = codegen_alloc_local_promoted(codegen, llvm_type, var_name,
                                                     site->node->is_captured);
    if (slot && !site->node->values) {
        store_local_zero(codegen, site->type, llvm_type, slot);
    }
    return slot;
}

// Returns the global of a package variable, with its zero initializer.
static LLVMValueRef create_global_var(CodeGenerator* codegen, TypeChecker* checker,
                                      const VarDeclSite* site, LLVMTypeRef llvm_type,
                                      const char* var_name) {
    // The symbol of a package variable is its name, and C can read it (--target).
    // A constant that LLVM named first ("str") gives way.
    LLVMValueRef holder = LLVMGetNamedGlobal(codegen->module, var_name);
    if (holder && (LLVMGetLinkage(holder) != LLVMExternalLinkage)) {
        LLVMSetValueName2(holder, "", 0);
    }
    // The variables of an imported package get its prefix, as its functions do.
    // Two packages can have the same name, and C must read the one of main.
    char* symbol = codegen_symbol_name(codegen, checker, var_name);
    LLVMValueRef global = LLVMAddGlobal(codegen->module, llvm_type, symbol ? symbol : var_name);
    free(symbol);
    Type* var_type = site->type;
    if (!var_type || var_type->kind != TYPE_NULLABLE) {
        LLVMSetInitializer(global, LLVMConstNull(llvm_type));
        return global;
    }
    // Same nil-default rule as locals, but globals need a *constant*
    // initializer, so build {has_value=0, zero_of_base} directly.
    Type* base_type = var_type->data.nullable.base_type;
    LLVMTypeRef base_llvm = base_type ? codegen_type_to_llvm(codegen, base_type) : NULL;
    LLVMValueRef fields[2];
    fields[0] = codegen_nullable_flag_const(codegen, 1);
    fields[1] = base_llvm ? LLVMConstNull(base_llvm)
                          : LLVMConstNull(LLVMInt32TypeInContext(codegen->context));
    LLVMSetInitializer(global,
                       LLVMConstStructInContext(codegen->context, fields, 2, 0));
    return global;
}

// Queues a module-scope initializer for the start code of the unit. Returns 0 after
// a message.
static int queue_global_initializer(CodeGenerator* codegen, const TypeChecker* checker,
                                    const VarDeclSite* site, const VarStorage* storage) {
    if (codegen->freestanding) {
        // Nothing would call the start code, and the variable would stay zero
        // with no message.
        codegen_error(codegen, site->decl->pos,
            "the initialiser of '%s' needs code at start, and a freestanding "
            "object has no start code", storage->name);
        return 0;
    }
    codegen_defer_global_init(codegen, checker, storage->slot, site->node->values,
                              site->type, site->decl->pos);
    return 1;
}

// Returns the value of the initializer, or NULL.
//
// `var b ?T = nil` — intercept here so codegen_generate_null_literal
// receives the declared ?T type and emits {has_value=0, zero_value}.
// Without this intercept the generic nil fallback (a void* null pointer)
// lands in the auto-wrap of the local pipeline and causes an LLVM type
// mismatch.
// P2.2 option A: same intercept, widened to a bare (non-?T)
// pointer/slice/map/channel/function declared type — e.g.
// `var p *Node = nil` — for the same reason (a slice/func's
// aggregate representation mismatches the untyped fallback).
static ValueInfo* generate_initial_value(CodeGenerator* codegen, TypeChecker* checker,
                                         const VarDeclSite* site) {
    Type* var_type = site->type;
    ASTNode* values = site->node->values;
    if (var_type &&
        (var_type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(var_type)) &&
        values->type == AST_LITERAL &&
        ((LiteralNode*)values)->literal_type == TOKEN_NIL) {
        return codegen_generate_null_literal(codegen, checker, var_type);
    }
    return codegen_generate_expression(codegen, checker, values);
}

// Fix round 6 (M-r5b): instance-time enforcement of the
// array-length compatibility the checker DEFERRED for a
// comptime-length array initializer (`var b [4]int = a` —
// is_comptime_length_deferred). Both types
// here are instance-real; a genuine mismatch is a clean,
// instance-named compile failure instead of an invalid-IR
// store. Mirrors the assignment arm (expression_codegen.c)
// and the call-argument arm (call_codegen.c) exactly.
// Returns false after a message.
static bool comptime_array_lengths_agree(CodeGenerator* codegen, const VarDeclSite* site,
                                         const ValueInfo* init_value) {
    const Type* var_type = site->type;
    const Type* init_type = init_value->goo_type;
    if (!var_type || !init_type ||
        var_type->kind != TYPE_ARRAY || init_type->kind != TYPE_ARRAY ||
        (!var_type->data.array.comptime_length && !init_type->data.array.comptime_length) ||
        var_type->data.array.length == init_type->data.array.length) {
        return true;
    }
    codegen_error(codegen, site->decl->pos,
        "cannot initialize [%zu]-length array from [%zu]-length array in comptime instance '%s'",
        var_type->data.array.length,
        init_type->data.array.length,
        codegen->symbol_override ? codegen->symbol_override : "?");
    return false;
}

// Stores the initial value in a local, or makes it the initializer of a
// global. Returns 0 after a message.
static int store_initial_value(CodeGenerator* codegen, const VarDeclSite* site,
                               const VarStorage* storage, const ValueInfo* init_value) {
    if (codegen->current_function) {
        codegen_build_store(codegen, init_value->llvm_value, storage->slot);
        return 1;
    }
    if (!LLVMIsConstant(init_value->llvm_value)) {
        codegen_error(codegen, site->decl->pos,
                      "Global variable '%s' requires constant initializer", storage->name);
        return 0;
    }
    LLVMSetInitializer(storage->slot, init_value->llvm_value);
    return 1;
}

// The error that a package variable holds from the start with no work at run time: an
// error of the runtime, or errors.New of a constant text. NULL for each other value.
static ValueInfo* package_error_constant(CodeGenerator* codegen, TypeChecker* checker,
                                         const VarDeclSite* site, const char* name) {
    // The runtime returns io.EOF from C. The variable `EOF` of the package io gets that
    // object and not a second one, or `err == io.EOF` would be false for a file.
    const char* fixed = checker->current_package
        ? shim_error_value_symbol(checker->current_package->import_path, name) : NULL;
    if (fixed) { return codegen_fixed_error_value(codegen, fixed, site->type); }

    const ASTNode* value = site->node->values;
    if (!type_is_error(site->type) || !value || value->type != AST_CALL_EXPR) { return NULL; }
    const CallExprNode* call = (const CallExprNode*)value;
    if (!call->function || call->function->type != AST_SELECTOR_EXPR) { return NULL; }
    const SelectorExprNode* callee = (const SelectorExprNode*)call->function;
    if (!callee->package_path || strcmp(callee->package_path, "errors") != 0 ||
        strcmp(callee->selector, "New") != 0) {
        return NULL;
    }
    char* text = NULL;
    size_t length = 0;
    if (!goo_fold_const_string_ctx(checker, call->args, &text, &length)) { return NULL; }
    ValueInfo* error = codegen_constant_error_value(codegen, text, length, site->type);
    free(text);
    return error;
}

// Emits the initializer of one name now, or queues it for the start code.
// Returns 0 after a message.
static int generate_var_initializer(CodeGenerator* codegen, TypeChecker* checker,
                                    const VarDeclSite* site, const VarStorage* storage) {
    // `var _ I = T{}` and `var _ I = (*T)(nil)` ask the type checker a question. Nothing
    // reads the variable, and a freestanding object can have this declaration.
    if (!codegen->current_function && (strcmp(storage->name, "_") == 0) &&
        codegen_value_calls_nothing(site->node->values)) {
        return 1;
    }

    ValueInfo* error = codegen->current_function ? NULL
        : package_error_constant(codegen, checker, site, storage->name);
    if (error) {
        LLVMSetInitializer(storage->slot, error->llvm_value);
        value_info_free(error);
        return 1;
    }

    // A value that is not data goes to the start code of the unit (start_codegen.c), which
    // runs before main. The order of checker->value_decl_order becomes the order of
    // evaluation, and init_order.c made it the order of Go.
    if (!codegen->current_function &&
        !codegen_value_is_static_data(codegen, checker, site->node->values, site->type)) {
        return queue_global_initializer(codegen, checker, site, storage);
    }

    ValueInfo* init_value = generate_initial_value(codegen, checker, site);
    if (!init_value) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to generate initializer for variable '%s'", storage->name);
        return 0;
    }
    if (!comptime_array_lengths_agree(codegen, site, init_value)) {
        value_info_free(init_value);
        return 0;
    }
    // Shared local-scope pipeline (lvalue auto-load, nullable
    // auto-wrap, interface box, width-coerce) — see
    // codegen_apply_local_init_pipeline. On failure it has already
    // freed init_value.
    if (!codegen_apply_local_init_pipeline(codegen, checker, site->type, storage->llvm_type,
                                           init_value, site->decl->pos)) {
        return 0;
    }
    int stored = store_initial_value(codegen, site, storage, init_value);
    value_info_free(init_value);
    return stored;
}

// Adds the name to the scope of codegen and to the scope of the type checker.
// Returns 0 after a message.
static int declare_var_name(CodeGenerator* codegen, TypeChecker* checker,
                            const VarDeclSite* site, const VarStorage* storage) {
    VarDeclNode* var_decl = site->node;
    ValueInfo* value_info = value_info_new(storage->name, storage->slot, site->type);
    if (!value_info) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to create value info for variable '%s'", storage->name);
        return 0;
    }

    value_info->is_lvalue = 1;
    // Mirror the type-checker rule: a var with an explicit declared
    // type is zero-initialized at codegen alloca time, so it counts
    // as initialized even without an explicit `= …` initializer.
    value_info->is_initialized = (var_decl->values != NULL) || (var_decl->type != NULL);

    if (!vscope_add(codegen, value_info)) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to add variable '%s' to symbol table", storage->name);
        value_info_free(value_info);
        return 0;
    }

    // Mirror to the type-checker scope so later expressions inside
    // the function body that re-invoke type_check_* (e.g. via
    // codegen_generate_binary_expr → type_check_binary_expr) can
    // resolve this identifier. See function_codegen.c::function_decl
    // for the broader story on why codegen and type-checker scopes
    // need to stay in sync.
    Variable* tv = variable_new(storage->name, site->type, site->decl->pos);
    if (tv) {
        tv->is_initialized = value_info->is_initialized;
        tv->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv);
    }
    return 1;
}

// See Variable.emitted_value.
static void publish_variable(const Package* package, const char* name, LLVMValueRef global) {
    Variable* exported = scope_lookup_variable(package->exports, name);
    if (exported) {   // NULL for a name that is not exported
        exported->emitted_value = global;
    }
}

// Emits one name of a normal declaration: its storage, its initial value and
// its entries in the scopes. Returns 0 after a message.
static int generate_named_var(CodeGenerator* codegen, TypeChecker* checker,
                              const VarDeclSite* site, const char* var_name) {
    VarStorage storage = { var_name, codegen_type_to_llvm(codegen, site->type), NULL };
    if (!storage.llvm_type) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to convert type for variable '%s'", var_name);
        return 0;
    }
    storage.slot = codegen->current_function
        ? create_local_var(codegen, site, storage.llvm_type, var_name)
        : create_global_var(codegen, checker, site, storage.llvm_type, var_name);
    if (!storage.slot) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to create storage for variable '%s'", var_name);
        return 0;
    }
    if (!codegen->current_function && checker->current_package) {
        publish_variable(checker->current_package, var_name, storage.slot);
    }
    if (site->node->values && !generate_var_initializer(codegen, checker, site, &storage)) {
        return 0;
    }
    return declare_var_name(codegen, checker, site, &storage);
}
#endif

int codegen_generate_var_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, decl->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !decl || decl->type != AST_VAR_DECL) return 0;
    
    VarDeclNode* var_decl = (VarDeclNode*)decl;

    // Get type from AST node (set during type checking)
    Type* var_type = decl->node_type;
    if (!var_type) {
        codegen_error(codegen, decl->pos, "Variable declaration has no type information");
        return 0;
    }

    var_type = comptime_instance_var_type(codegen, checker, decl, var_type);
    if (!var_type) {
        return 0;
    }

    VarDeclSite site = { decl, var_decl, var_type };
    int result = 0;
    if (check_error_union_destructure(codegen, checker, &site, &result)) {
        return result;
    }

    if (check_struct_destructure(codegen, checker, &site, &result)) {
        return result;
    }

    for (size_t i = 0; i < var_decl->name_count; i++) {
        if (!generate_named_var(codegen, checker, &site, var_decl->names[i])) {
            return 0;
        }
    }

    return 1;
#endif
}
