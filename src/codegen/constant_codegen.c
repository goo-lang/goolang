// Lowers the declaration of constants.
#include "codegen.h"
#include "comptime.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include "src/types/untyped_const.h"
#include <stdlib.h>
#include <string.h>

#if LLVM_AVAILABLE

// The checker Variable of the const that is declared HERE, or NULL.
//
// At package level that is the Variable the type checker made, found through
// the scope chain. In a function body the checker's own scopes are gone by
// codegen time, and codegen registers each local const again in the scope it
// pushed for the enclosing block. There only that scope counts: a lookup
// through the chain finds a package const (or a const of an outer block) of
// the same name, and the local then took its type, and a later
// `const m = N * 2` folded the outer value.
static Variable* const_decl_own_variable(const CodeGenerator* codegen, TypeChecker* checker,
                                         const char* name) {
    if (!codegen->current_function) {
        return type_checker_lookup_variable(checker, name);
    }
    GOO_ASSERT(checker->current_scope != NULL);
    for (Variable* v = checker->current_scope->variables; v != NULL; v = v->next) {
        if (strcmp(v->name, name) == 0) {
            return v;
        }
    }
    return NULL;
}

// The value of a constant, or NULL after an error.
static ValueInfo* constant_value(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl) {
    ValueInfo* value = codegen_generate_expression(codegen, checker, decl->values);
    if (!value) {
        codegen_error(codegen, decl->base.pos, "Failed to generate constant value");
        return NULL;
    }
    // The address of a package variable is a constant for LLVM, but the value at
    // the address is not.
    if (!value->is_lvalue && LLVMIsConstant(value->llvm_value)) {
        return value;
    }
    if (decl->comptime_refusal) {
        codegen_error(codegen, decl->comptime_refusal_pos, "Constant '%s' has no compile-time value: %s",
                      decl->names[0], decl->comptime_refusal);
    } else {
        codegen_error(codegen, decl->base.pos, "Constant value must be compile-time constant");
    }
    value_info_free(value);
    return NULL;
}

// A value that is not constant needs instructions, and LLVM crashes on an instruction
// with no block. So a temporary function holds them until the check refuses the value.
static ValueInfo* package_constant_value(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl) {
    LLVMTypeRef type = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), NULL, 0, 0);
    LLVMValueRef holder = LLVMAddFunction(codegen->module, "goo.constant_value", type);
    FunctionInfo* info = function_info_new("goo.constant_value", holder, NULL);
    info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, holder, "entry");
    codegen_enter_function(codegen, info);
    LLVMPositionBuilderAtEnd(codegen->builder, info->entry_block);
    codegen->in_package_constant = true;
    ValueInfo* value = constant_value(codegen, checker, decl);
    codegen->in_package_constant = false;
    LLVMClearInsertionPosition(codegen->builder);
    codegen_exit_function(codegen);
    function_info_free(info);
    LLVMDeleteFunction(holder);
    return value;
}

static LLVMValueRef add_constant_global(CodeGenerator* codegen, TypeChecker* checker, LLVMTypeRef type,
                                        const char* name, LLVMValueRef value) {
    char* symbol = codegen_symbol_name(codegen, checker, name);
    LLVMValueRef global = LLVMAddGlobal(codegen->module, type, symbol ? symbol : name);
    free(symbol);
    LLVMSetInitializer(global, value);
    LLVMSetGlobalConstant(global, 1);
    return global;
}

// One name of a constant declaration, and the type of its global.
typedef struct {
    const char* name;
    Position pos;
    Type* type;
    LLVMTypeRef llvm_type;
    bool is_untyped_int;
} NamedConst;

// The type of one name of a folded integer constant.
static Type* folded_int_const_type(TypeChecker* checker, ConstDeclNode* decl, const Variable* known) {
    Type* ct = known ? known->type : NULL;
    // Arc 11 (q): honor the DECLARED type before falling back
    // to the untyped default — a LOCAL typed const's checker
    // Variable is torn down by codegen time (known == NULL), so
    // `const k int8 = 5` would be mirrored into the checker scope
    // as int64 and every codegen-phase re-check (call args,
    // returns) saw the wrong kind. Package consts never hit this
    // (their Variable survives, ct != NULL).
    if (!ct && decl->type) {
        ct = type_from_ast(checker, decl->type);
    }
    if (!ct) {
        // Untyped int const default type is `int` (int64 here) or `rune`;
        // a value past int64's signed range takes uint64.
        // Mirrors type_check_const_decl.
        ct = untyped_const_common_int(checker, &decl->values, 1);
    }
    return ct;
}

// The LLVM constant of a folded integer in the type of `named`, or NULL after an
// error.
static LLVMValueRef folded_int_constant(CodeGenerator* codegen, const NamedConst* named,
                                        const GooConstInt* folded) {
    // The checker-aware fold may resolve a const identifier, so
    // the folded type must always be a lowered, non-null type.
    GOO_ASSERT(named->type != NULL && named->llvm_type != NULL);
    if (!type_is_float(named->type)) {
        return LLVMConstInt(named->llvm_type, (unsigned long long)folded->bits,
                            type_is_signed(named->type));
    }
    // A float-typed const folds through the INTEGER folder when its
    // RHS is a pure integer expression (`const n float64 = 3 / 2`:
    // Go divides as untyped ints, then converts, so n is 1.0).
    // LLVMConstInt on a float type builds an invalid `i0` value,
    // so convert the folded integer to a real constant instead.
    // The folded sign says how to read the bits. An UNKNOWN sign
    // means the value left [-2^63, 2^64): refuse it loudly, never
    // convert a wrapped pattern.
    GOO_ASSERT(LLVMGetTypeKind(named->llvm_type) == LLVMFloatTypeKind ||
               LLVMGetTypeKind(named->llvm_type) == LLVMDoubleTypeKind);
    if (folded->sign == GOO_CONST_SIGN_UNKNOWN) {
        codegen_error(codegen, named->pos,
                      "float constant '%s' is outside the supported "
                      "integer constant range", named->name);
        return NULL;
    }
    double rv = folded->sign == GOO_CONST_NEG
                    ? (double)(int64_t)folded->bits : (double)folded->bits;
    return LLVMConstReal(named->llvm_type, rv);
}

// The global of a folded integer constant and its entry in the codegen scope.
static bool add_folded_int_value(CodeGenerator* codegen, TypeChecker* checker, const NamedConst* named,
                                 LLVMValueRef value) {
    LLVMValueRef g = add_constant_global(codegen, checker, named->llvm_type, named->name, value);
    ValueInfo* vi = value_info_new(named->name, g, named->type);
    if (!vi) {
        codegen_error(codegen, named->pos, "value info alloc failed");
        return false;
    }
    vi->is_lvalue = 0;
    vi->is_initialized = 1;
    if (!vscope_add(codegen, vi)) {
        codegen_error(codegen, named->pos,
                      "Failed to add constant '%s' to symbol table", named->name);
        value_info_free(vi);
        return false;
    }
    return true;
}

// Registers a folded integer constant in the scope of the checker.
static void mirror_folded_int_const(TypeChecker* checker, const NamedConst* named,
                                    const GooConstInt* folded) {
    Variable* tcv = variable_new(named->name, named->type, named->pos);
    if (!tcv) {
        return;
    }
    tcv->is_initialized = 1;
    // Arc 11 (q): cache the folded value on the
    // re-registered Variable, exactly as
    // type_check_const_decl does on the original — the
    // codegen-phase re-checks' const gates (call args,
    // returns, multi-assign) resolve identifiers through
    // this Variable via goo_fold_const_int_ctx, and an
    // uncached one made every such fold fail (fit == 0,
    // false-rejecting a representable local const).
    tcv->has_const_int_value = 1;
    tcv->is_untyped_int = named->is_untyped_int;
    tcv->const_int_value = folded->bits;
    tcv->const_int_sign = folded->sign;
    scope_add_variable(checker->current_scope, tcv);
}

static bool emit_folded_int_name(CodeGenerator* codegen, TypeChecker* checker, ConstDeclNode* decl,
                                 const char* name, const GooConstInt* folded) {
    const Variable* known = const_decl_own_variable(codegen, checker, name);
    NamedConst named = { .name = name, .pos = decl->base.pos };
    named.is_untyped_int = decl->is_untyped_int;
    named.type = folded_int_const_type(checker, decl, known);
    named.llvm_type = codegen_type_to_llvm(codegen, named.type);
    if (!named.llvm_type) {
        codegen_error(codegen, named.pos,
                      "Failed to convert type for constant '%s'", name);
        return false;
    }
    LLVMValueRef value = folded_int_constant(codegen, &named, folded);
    if (!value || !add_folded_int_value(codegen, checker, &named, value)) {
        return false;
    }
    if (!known) {
        mirror_folded_int_const(checker, &named, folded);
    }
    return true;
}

// Compile-time integer constant folding (128-bit): a mask like `1<<32 - 1`
// must evaluate to its true value (4294967295), but codegen_generate_
// expression would emit a width-truncated `shl i32 1, 32` and get it
// wrong. Fold pure integer constant expressions here and emit the value
// directly. Works for both package and local consts (no type-checker
// Variable required — a local const's is already torn down by codegen time).
static bool check_folded_int_const(CodeGenerator* codegen, TypeChecker* checker, ConstDeclNode* decl,
                                   int* result) {
    GooConstInt folded;
    if (!goo_fold_const_int_signed(checker, decl->values, &folded)) {
        return false;
    }
    *result = 0;
    for (size_t i = 0; i < decl->name_count; i++) {
        if (!emit_folded_int_name(codegen, checker, decl, decl->names[i], &folded)) {
            return true;
        }
    }
    *result = 1;
    return true;
}

// The global of a folded string constant and its entry in the codegen scope.
static bool add_string_const_value(CodeGenerator* codegen, TypeChecker* checker, const NamedConst* named,
                                   LLVMValueRef value) {
    LLVMValueRef g = add_constant_global(codegen, checker, named->llvm_type, named->name, value);
    ValueInfo* vi = value_info_new(named->name, g, named->type);
    if (!vi) {
        codegen_error(codegen, named->pos, "value info alloc failed");
        return false;
    }
    vi->is_lvalue = 0;
    vi->is_initialized = 1;
    if (!vscope_add(codegen, vi)) {
        codegen_error(codegen, named->pos,
                      "Failed to add constant '%s' to symbol table", named->name);
        value_info_free(vi);
        return false;
    }
    return true;
}

// Registers a folded string constant in the scope of the checker.
static bool mirror_string_const(CodeGenerator* codegen, TypeChecker* checker, const NamedConst* named,
                                const char* bytes, size_t len) {
    Variable* tcv = variable_new(named->name, named->type, named->pos);
    // The cache is what lets a later const name this one. A
    // Variable with no cache would shadow the outer const and
    // then refuse the fold, so register both or neither.
    if (tcv && !variable_set_const_string(tcv, bytes, len)) {
        variable_free(tcv);
        tcv = NULL;
    }
    if (!tcv) {
        codegen_error(codegen, named->pos,
                      "out of memory recording string constant '%s'", named->name);
        return false;
    }
    tcv->is_initialized = 1;
    scope_add_variable(checker->current_scope, tcv);
    return true;
}

// Emits each name of a constant declaration with the folded string `bytes`.
static bool emit_string_const(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl,
                              const char* bytes, size_t len) {
    LLVMValueRef value = codegen_const_string_value(codegen, bytes, len);
    Type* st = type_checker_get_builtin(checker, TYPE_STRING);
    LLVMTypeRef lt = codegen_type_to_llvm(codegen, st);
    for (size_t i = 0; i < decl->name_count; i++) {
        const NamedConst named = { .name = decl->names[i], .pos = decl->base.pos,
                                   .type = st, .llvm_type = lt };
        if (!add_string_const_value(codegen, checker, &named, value)) {
            return false;
        }
        if (!const_decl_own_variable(codegen, checker, named.name) &&
            !mirror_string_const(codegen, checker, &named, bytes, len)) {
            return false;
        }
    }
    return true;
}

// Compile-time string constant folding: a const initialised by string-
// literal concatenation ("" + "\x00..." + ...) — the math/bits table shape.
// Fold it to one byte buffer and emit a constant goo_string global, so the
// const is compile-time. The `+` otherwise lowers to a runtime
// goo_string_concat call, which is not an LLVM constant (constant_value
// rejects it with "must be compile-time constant"). Works at both
// package and local scope.
static bool check_folded_string_const(CodeGenerator* codegen, TypeChecker* checker,
                                      ConstDeclNode* decl, int* result) {
    char* sbuf = NULL;
    size_t slen = 0;
    // A const NAME as an operand resolves through the checker's scope
    // chain. In a function body that chain is the one codegen rebuilt.
    // The paths for a folded integer, a folded string and a value each
    // register their local const in it, so a local that shadows a package
    // const is found first.
    if (!goo_fold_const_string_ctx(checker, decl->values, &sbuf, &slen)) {
        return false;
    }
    *result = emit_string_const(codegen, checker, decl, sbuf, slen) ? 1 : 0;
    free(sbuf);
    return true;
}

// Emits one name of a comptime integer constant from the value on `var`.
static bool emit_comptime_int_name(CodeGenerator* codegen, TypeChecker* checker, Position pos,
                                   const char* name, Variable* var) {
    LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, var->type);
    if (!llvm_type) {
        codegen_error(codegen, pos,
                      "Failed to convert type for comptime constant '%s'",
                      name);
        return false;
    }
    LLVMValueRef llvm_const = LLVMConstInt(
        llvm_type,
        (unsigned long long)var->comptime_value->int_value,
        1 /* sign-extend */);
    LLVMValueRef global_const = add_constant_global(codegen, checker, llvm_type, name, llvm_const);

    ValueInfo* value_info = value_info_new(name, global_const, var->type);
    if (!value_info) {
        codegen_error(codegen, pos,
                      "Failed to create value info for comptime constant '%s'",
                      name);
        return false;
    }
    value_info->is_lvalue = 0;
    value_info->is_initialized = 1;
    if (!vscope_add(codegen, value_info)) {
        codegen_error(codegen, pos,
                      "Failed to add comptime constant '%s' to symbol table",
                      name);
        value_info_free(value_info);
        return false;
    }
    return true;
}

// M11-codegen-const: comptime fast path. If type_check_const_decl
// attached a comptime-evaluated value to the Variable (see
// include/types.h Variable.comptime_value + lesson-1778812208-594aea),
// emit it directly as an LLVM constant. Bypasses
// codegen_generate_expression entirely — important because that
// path would refuse any RHS LLVM can't fold itself (call
// expressions, etc.) at the LLVMIsConstant check in constant_value.
//
// Only int-typed comptime values are handled here for the MVP.
// Float/bool/string fall through to the next path. Comptime
// consts whose RHS the engine couldn't evaluate
// (var->comptime_value == NULL) also fall through, to the error
// in constant_value rather than to a silent miscompile.
static bool check_comptime_int_const(CodeGenerator* codegen, TypeChecker* checker,
                                     const ConstDeclNode* decl, int* result) {
    if (!decl->is_comptime || decl->name_count == 0) {
        return false;
    }
    const Variable* probe = type_checker_lookup_variable(checker, decl->names[0]);
    if (!probe || !probe->comptime_value || probe->comptime_value->type != COMPTIME_VALUE_INT) {
        return false;
    }
    for (size_t i = 0; i < decl->name_count; i++) {
        const char* const_name = decl->names[i];
        Variable* var = type_checker_lookup_variable(checker, const_name);
        if (!var || !var->comptime_value || var->comptime_value->type != COMPTIME_VALUE_INT) {
            // Defensive: multi-name comptime const where some
            // names lack an attached value. Shouldn't happen
            // given type_check_const_decl's copy-per-name
            // pattern, but bail to the next path rather than
            // crash.
            return false;
        }
        if (!emit_comptime_int_name(codegen, checker, decl->base.pos, const_name, var)) {
            *result = 0;
            return true;
        }
    }
    *result = 1;
    return true;
}

// Mirrors a constant into the type-checker scope so codegen-time
// re-type-checks of later expressions that reference it resolve the
// name. Codegen re-invokes type_check_* for e.g. a binary operand
// (`n - 1`), and only params are mirrored into the type-checker scope on
// function entry — a LOCAL const would otherwise read as "Undefined
// variable". A package-level const's Variable already persists from the
// type-check pass, so the caller registers only when the name is not
// already in scope (avoids a duplicate). "In scope" is the const's OWN
// scope: a local that shadows an outer const must be registered too, or a
// later const that names it folds the outer value.
static void mirror_constant(TypeChecker* checker, const char* name, Type* type, const ConstDeclNode* decl) {
    Variable* tcv = variable_new(name, type, decl->base.pos);
    if (tcv) {
        tcv->is_initialized = 1;
        goo_cache_typed_const_int(checker, tcv, decl->values);
        scope_add_variable(checker->current_scope, tcv);
    }
}

// Emits one name of a constant declaration from the value of its initializer.
static bool emit_value_name(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl,
                            const char* name, ValueInfo* const_value) {
    const Position pos = decl->base.pos;
    // Get the constant's type. A package-level const has a persisted
    // type-checker Variable; a LOCAL const (inside a function body) does not
    // — its type-check scope was torn down after that function was checked —
    // so fall back to the type inferred for the initializer during codegen.
    const Variable* var = const_decl_own_variable(codegen, checker, name);
    Type* const_type = var ? var->type : const_value->goo_type;
    if (!const_type) {
        codegen_error(codegen, pos, "Cannot determine type for constant '%s'", name);
        return false;
    }

    // Convert type to LLVM type
    LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, const_type);
    if (!llvm_type) {
        codegen_error(codegen, pos, "Failed to convert type for constant '%s'", name);
        return false;
    }

    // Create global constant
    LLVMValueRef global_const =
        add_constant_global(codegen, checker, llvm_type, name, const_value->llvm_value);

    // Add to symbol table
    ValueInfo* value_info = value_info_new(name, global_const, const_type);
    if (!value_info) {
        codegen_error(codegen, pos, "Failed to create value info for constant '%s'", name);
        return false;
    }

    value_info->is_lvalue = 0;  // Constants are not lvalues
    value_info->is_initialized = 1;

    if (!vscope_add(codegen, value_info)) {
        codegen_error(codegen, pos, "Failed to add constant '%s' to symbol table", name);
        value_info_free(value_info);
        return false;
    }

    if (!var) {
        mirror_constant(checker, name, const_type, decl);
    }
    return true;
}

// The constants whose value the code generator makes from the initializer.
static bool emit_value_const(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl) {
    ValueInfo* const_value = LLVMGetInsertBlock(codegen->builder)
        ? constant_value(codegen, checker, decl)
        : package_constant_value(codegen, checker, decl);
    if (!const_value) {
        return false;
    }

    bool emitted = true;
    for (size_t i = 0; emitted && i < decl->name_count; i++) {
        emitted = emit_value_name(codegen, checker, decl, decl->names[i], const_value);
    }

    value_info_free(const_value);
    return emitted;
}

static int generate_const_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
    if (!codegen || !checker || !decl || decl->type != AST_CONST_DECL) {
        return 0;
    }

    ConstDeclNode* const_decl = (ConstDeclNode*)decl;

    // Constants must have initializers
    if (!const_decl->values) {
        codegen_error(codegen, decl->pos, "Constant declaration must have initializer");
        return 0;
    }

    int result = 0;
    if (check_folded_int_const(codegen, checker, const_decl, &result)) {
        return result;
    }

    // This check comes after the integer fold, so int constants (which never
    // fold as strings) keep their own path.
    if (check_folded_string_const(codegen, checker, const_decl, &result)) {
        return result;
    }

    if (check_comptime_int_const(codegen, checker, const_decl, &result)) {
        return result;
    }

    return emit_value_const(codegen, checker, const_decl) ? 1 : 0;
}

// See Variable.emitted_value.
static void publish_constants(CodeGenerator* codegen, const Package* package, const ConstDeclNode* decl) {
    for (size_t i = 0; i < decl->name_count; i++) {
        Variable* exported = scope_lookup_variable(package->exports, decl->names[i]);
        if (!exported) { continue; }  // the name is not exported
        const ValueInfo* constant = codegen_lookup_value(codegen, decl->names[i]);
        GOO_ASSERT(constant != NULL && LLVMIsAGlobalVariable(constant->llvm_value));
        exported->emitted_value = LLVMGetInitializer(constant->llvm_value);
    }
}
#endif

int codegen_generate_const_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, decl->pos, "LLVM support not available");
    return 0;
#else
    if (!generate_const_decl(codegen, checker, decl)) { return 0; }
    const bool is_package_level = codegen->current_function == NULL;
    if (is_package_level && checker->current_package) {
        publish_constants(codegen, checker->current_package, (const ConstDeclNode*)decl);
    }
    return 1;
#endif
}
