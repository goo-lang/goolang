// Checks the calls that the language defines: the conversions, and builtins such
// as new, make, append, copy, delete, min, max and error.
#include "types.h"
#include "qir_ownership.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "src/types/untyped_const.h"
#include "src/types/expression_checker_internal.h"
#include <stdlib.h>
#include <string.h>

static bool is_nil_literal(const ASTNode* e) {
    return e && (e->type == AST_LITERAL) && (((const LiteralNode*)e)->literal_type == TOKEN_NIL);
}

// `[]byte(s)` and `[]T(nil)`. Each other `[]T(x)` is refused here, because codegen has
// no lowering for it.
Type* type_check_slice_conversion(TypeChecker* checker, ASTNode* expr) {
    SliceConvNode* conv = (SliceConvNode*)expr;
    // conv->slice_type is a type node, not a value expression, so it goes
    // through type_from_ast: type_check_expression has no AST_SLICE_TYPE case.
    Type* target = type_from_ast(checker, conv->slice_type);
    Type* src = type_check_expression(checker, conv->operand);
    if (!target || !src) {
        return NULL;
    }
    if (target->kind == TYPE_SLICE && is_nil_literal(conv->operand)) {
        expr->node_type = target;
        conv->operand->node_type = target;
        return target;
    }
    if (target->kind != TYPE_SLICE ||
        target->data.slice.element_type->kind != TYPE_UINT8) {
        type_error(checker, expr->pos,
            "[]T(x) conversion is only supported for []byte(string) in v1");
        return NULL;
    }
    if (src->kind != TYPE_STRING) {
        type_error(checker, expr->pos,
            "[]byte(x) requires a string operand, got %s", type_to_string(src));
        return NULL;
    }
    expr->node_type = target;
    return target;
}

Type* type_check_make_chan_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!checker || !call || !call->args) {
        type_error(checker, expr->pos, "make_chan requires type and capacity arguments");
        return NULL;
    }

    // First argument should be a type
    ASTNode* type_arg = call->args;
    Type* element_type = type_from_ast(checker, type_arg);
    if (!element_type) {
        type_error(checker, type_arg->pos, "Invalid type in make_chan");
        return NULL;
    }

    // Second argument is the channel capacity, and is optional as of M8:
    // make_chan(T) and make_chan(T, 0) both produce an unbuffered (rendezvous)
    // channel where send blocks until a receiver takes the value. A positive
    // capacity produces a buffered channel.
    if (type_arg->next) {
        Type* capacity_type = type_check_expression(checker, type_arg->next);
        if (!capacity_type || !type_is_integer(capacity_type)) {
            type_error(checker, type_arg->next->pos, "Channel capacity must be an integer");
            return NULL;
        }
    }

    // Create and return channel type
    Type* chan_type = type_channel(element_type, CHAN_PATTERN_BASIC);
    expr->node_type = chan_type;
    return chan_type;
}

// Builtin numeric/char type-conversion target (F2). Returns the named
// builtin Type for a conversion `T(x)`, or NULL if `name` is not a
// *supported* conversion type. Mirrors the type-name table in
// type_from_ast() but scoped to the numeric kinds a value conversion can
// produce. `string`/`bool` are deliberately NOT here — string conversions
// need byte/rune lowering (deferred) and bool has no numeric conversion in
// Go — but they ARE recognized as conversion *names* (see
// name_is_builtin_conv_name) so the call gate can reject them with a clean
// conversion-specific diagnostic instead of letting them fall through to
// ordinary identifier resolution (a misleading "Undefined variable 'string'"
// plus a follow-on cascade).
static Type* builtin_conversion_target(const TypeChecker* checker, const char* name) {
    if (!name) return NULL;
    if (strcmp(name, "int") == 0)     return type_checker_get_builtin(checker, TYPE_INT64);
    if (strcmp(name, "int8") == 0)    return type_checker_get_builtin(checker, TYPE_INT8);
    if (strcmp(name, "int16") == 0)   return type_checker_get_builtin(checker, TYPE_INT16);
    if (strcmp(name, "int32") == 0)   return type_checker_get_builtin(checker, TYPE_INT32);
    if (strcmp(name, "rune") == 0)    return type_checker_get_builtin(checker, TYPE_INT32); // Go: rune = int32
    if (strcmp(name, "int64") == 0)   return type_checker_get_builtin(checker, TYPE_INT64);
    if (strcmp(name, "uint") == 0)    return type_checker_get_builtin(checker, TYPE_UINT64);
    if (strcmp(name, "uint8") == 0)   return type_checker_get_builtin(checker, TYPE_UINT8);
    if (strcmp(name, "uint16") == 0)  return type_checker_get_builtin(checker, TYPE_UINT16);
    if (strcmp(name, "uint32") == 0)  return type_checker_get_builtin(checker, TYPE_UINT32);
    if (strcmp(name, "uint64") == 0)  return type_checker_get_builtin(checker, TYPE_UINT64);
    if (strcmp(name, "byte") == 0)    return type_checker_get_builtin(checker, TYPE_UINT8);
    if (strcmp(name, "float32") == 0) return type_checker_get_builtin(checker, TYPE_FLOAT32);
    if (strcmp(name, "float64") == 0) return type_checker_get_builtin(checker, TYPE_FLOAT64);
    return NULL;
}

// Is `name` a builtin type-conversion name `T(x)` recognizes (F2)? This is the
// FULL recognized set the plan (F2 Step 3) lists — the numeric kinds plus
// `string`/`bool`. It is a superset of builtin_conversion_target(): numeric
// names produce a value conversion; `string`/`bool` are recognized only so the
// call gate rejects them cleanly (unsupported in v1) rather than mis-resolving
// them as undefined variables. Used solely to route a call onto the conversion
// gate; the gate then asks builtin_conversion_target() what to actually do.
static int name_is_builtin_conv_name(const char* name) {
    if (!name) return 0;
    static const char* names[] = {
        "int", "int8", "int16", "int32", "int64",
        "uint", "uint8", "uint16", "uint32", "uint64",
        "byte", "rune", "float32", "float64", "string", "bool",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(name, names[i]) == 0) return 1;
    }
    return 0;
}

// Shared accept rule for append(dst, s...) and copy(dst, src): src_t is
// assignable into dst_t (a SLICE type, verified by the caller) when it's a
// slice with an identical (not merely compatible) element type, or — when
// dst's element is byte — a string.
static int slice_or_string_assignable(Type* src_t, Type* dst_t) {
    int byte_dst = dst_t->data.slice.element_type->kind == TYPE_UINT8; // byte kind (Task 2)
    return (src_t->kind == TYPE_SLICE &&
            type_equals(src_t->data.slice.element_type,
                        dst_t->data.slice.element_type))
           || (byte_dst && src_t->kind == TYPE_STRING);
}

// min(a, b, ...) / max(a, b, ...) -> the smallest/largest argument (Go
// 1.21). At least one argument required; every argument must be of an
// "ordered" type — Go restricts min/max to types supporting `<` (v1 has no
// user-defined ordered types beyond the three basic kinds, so: integer,
// float, or string). The result type follows the SAME untyped-constant
// rules as a chain of binary comparisons (type_check_binary_expr, above):
// an untyped-constant-rooted argument (bare literal, unary -/+/^ through
// to one, or a {+,-,*} subtree of those — untyped_const_is_int_rooted /
// untyped_const_is_float_rooted) adapts to the single concrete (non-rooted) type
// present among the OTHER arguments; two different concrete types is a
// hard reject ("mismatched types"), the same rule `int8var + int16var`
// gets. Reuses type_check_binary_expr's own adapters rather than inventing
// a separate constraint system, per the task design.
//
// Two passes, not a left-to-right fold: a fold only re-adapts the MOST
// RECENTLY visited node against a newly discovered concrete type, leaving
// earlier already-folded literal nodes stamped at a stale width — e.g.
// `min(1, 2, int32var)` would leave `1` stamped int64 while `2` and
// int32var end up int32, an LLVM width mismatch codegen cannot recover
// from. Pass 1 determines the target type without mutating any node; pass
// 2 adapts (or rejects) every node against that now-known-correct target.
//
// Documented deviation from full Go constant semantics (see the task
// report): Go treats an all-constant min/max call as itself a constant,
// usable anywhere a constant expression is required, with EXACT
// (arbitrary-precision) arithmetic. Goo folds the INTEGER case (see
// goo_fold_const_int/goo_fold_const_int_ctx's AST_CALL_EXPR arm in
// const_fold.c) so `[min(2,3)]int` and `var x int8 = min(1, 2)`
// both work like a genuine constant, including overflow rejection — this
// is the case the task's representability gates cover and must not
// silently diverge on. FLOAT and STRING constant-folding are NOT
// implemented (no goo_fold_const_float/string equivalent exists in this
// checker); an all-constant `min("a", "b")` or `min(1.0, 2.0)` still
// type-checks and runs correctly, just as an ordinary RUNTIME comparison
// chain rather than a compile-time constant — it cannot be used where Go
// requires a genuine constant (an array length, a case label, etc.).
static Type* type_check_minmax_call(TypeChecker* checker, ASTNode* expr,
                                     CallExprNode* call, const char* name) {
    if (!call->args) {
        type_error(checker, expr->pos, "%s expects at least one argument", name);
        return NULL;
    }

    size_t n = 0;
    for (ASTNode* a = call->args; a; a = a->next) n++;
    ASTNode** nodes = malloc(n * sizeof(ASTNode*));
    Type** types = malloc(n * sizeof(Type*));
    if (!nodes || !types) {
        free(nodes); free(types);
        type_error(checker, expr->pos, "out of memory checking %s call", name);
        return NULL;
    }

    size_t i = 0;
    for (ASTNode* a = call->args; a && i < n; a = a->next, i++) {
        Type* t = type_check_expression(checker, a);
        if (!t) { free(nodes); free(types); return NULL; }
        if (type_is_poison(t)) {
            // P2.8 cascade suppression, matching close()'s identical guard.
            free(nodes); free(types);
            expr->node_type = t;
            return t;
        }
        nodes[i] = a;
        types[i] = t;
    }
    // The check of an argument does not change the list, so each slot has a value.
    GOO_ASSERT(i == n);

    // Pass 1: classify every argument and settle on the target type,
    // WITHOUT mutating any node yet (see the fold-order bug this avoids,
    // in the doc comment above).
    int any_string = 0, any_numeric = 0, any_rooted_float = 0;
    Type* concrete_float = NULL; // the single non-rooted float type seen, if any
    Type* concrete_int = NULL;   // the single non-rooted integer type seen, if any
    for (i = 0; i < n; i++) {
        Type* t = types[i];
        if (t->kind == TYPE_STRING) { any_string = 1; continue; }
        if (type_is_float(t)) {
            any_numeric = 1;
            if (untyped_const_is_float_rooted(nodes[i])) {
                any_rooted_float = 1;
            } else if (concrete_float && concrete_float->kind != t->kind) {
                type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                           name, type_to_string(concrete_float), type_to_string(t));
                free(nodes); free(types);
                return NULL;
            } else if (!concrete_float) {
                concrete_float = t;
            }
            continue;
        }
        if (type_is_integer(t)) {
            any_numeric = 1;
            if (!untyped_const_is_int(checker, nodes[i])) {
                if (concrete_int && concrete_int->kind != t->kind) {
                    type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                               name, type_to_string(concrete_int), type_to_string(t));
                    free(nodes); free(types);
                    return NULL;
                }
                if (!concrete_int) concrete_int = t;
            }
            continue;
        }
        type_error(checker, expr->pos,
                   "%s: argument of type %s is not ordered (integer, float, or string required)",
                   name, type_to_string(t));
        free(nodes); free(types);
        return NULL;
    }

    if (any_string && any_numeric) {
        type_error(checker, expr->pos, "%s: cannot mix string and numeric arguments", name);
        free(nodes); free(types);
        return NULL;
    }

    Type* target;
    if (any_string) {
        target = checker->builtin_types[TYPE_STRING];
    } else if (concrete_float) {
        // A concrete (non-rooted) INT argument can never adapt to a float
        // target — no implicit int->float conversion for a typed value,
        // same rule type_check_binary_expr's cross-kind block enforces.
        // Caught explicitly here rather than left to pass 2, whose
        // per-node adapt only knows how to reject a ROOTED mismatch.
        if (concrete_int) {
            type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                       name, type_to_string(concrete_int), type_to_string(concrete_float));
            free(nodes); free(types);
            return NULL;
        }
        target = concrete_float;
    } else if (concrete_int) {
        target = concrete_int;
    } else {
        // Every numeric argument is untyped-constant-rooted (e.g. `min(1,
        // 2)`, `max(1.0, 2.0)`, or a mix like `min(1, 2.5)`) — Go's default
        // type for an untyped constant: float64 if ANY argument is
        // float-family (kind promotion, matching untyped_const_is_float_rooted's
        // own binop leg), else rune if any argument is a rune, else int.
        target = any_rooted_float ? checker->builtin_types[TYPE_FLOAT64]
                                   : untyped_const_common_int(checker, nodes, n);
    }

    // Pass 2: adapt every rooted node to `target` (or reject a genuine,
    // non-adaptable mismatch pass 1's classification didn't already catch
    // — e.g. a shift-rooted int meeting a float target, which is rooted
    // under untyped_const_is_int_rooted(_, 0) but NOT under the stricter
    // for_float_context=1 shape type_check_binary_expr's own cross-kind
    // block requires).
    for (i = 0; i < n; i++) {
        Type* t = types[i];
        ASTNode* node = nodes[i];
        if (t->kind == TYPE_STRING || t->kind == target->kind) continue;

        if (type_is_float(target)) {
            if (type_is_float(t) && untyped_const_is_float_rooted(node)) {
                if (!untyped_const_adapt_float(checker, node, target, 0)) {
                    free(nodes); free(types);
                    return NULL;
                }
                continue;
            }
            if (type_is_integer(t) && untyped_const_is_int(checker, node)) {
                const Type* taken = untyped_const_to_float(checker, node, t, target);
                if (!taken) { free(nodes); free(types); return NULL; }
                if (type_is_float(taken)) { continue; }
            }
        } else {
            const int taken = untyped_const_take_int(checker, node, target);
            if (taken < 0) { free(nodes); free(types); return NULL; }
            if (taken > 0) { continue; }
        }
        type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                   name, type_to_string(t), type_to_string(target));
        free(nodes); free(types);
        return NULL;
    }

    free(nodes);
    free(types);
    expr->node_type = target;
    return target;
}

// The operand check of string(x). Returns the result type, or NULL after a message.
static Type* check_string_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos,
                   "conversion string() expects exactly one argument");
        return NULL;
    }
    Type* src = type_check_expression(checker, call->args);
    if (!src) {
        return NULL;
    }
    // Task 2: string(b) where b is []byte — Go copies on
    // conversion (see goo_cstr_from_bytes's doc comment in
    // runtime.h); the result never aliases the source slice.
    // A []byte source is checked FIRST, ahead of the integer/TYPE_CHAR
    // check, since a slice is neither.
    bool is_byte_slice = src->kind == TYPE_SLICE &&
                         src->data.slice.element_type->kind == TYPE_UINT8;
    // Only integer-kind sources convert (Go: rune/byte/int.../uint...
    // and the char/rune literal kind TYPE_CHAR). Floats, bool,
    // string, and non-byte-slice aggregate sources are NOT
    // integer-to-string conversions in Go and are rejected here
    // rather than reaching codegen with no lowering.
    if (!is_byte_slice && !type_is_integer(src) && src->kind != TYPE_CHAR) {
        type_error(checker, expr->pos,
                   "cannot convert %s to string (only integer-kind "
                   "conversions — rune/byte/int-family — or a "
                   "[]byte operand are supported)",
                   type_to_string(src));
        return NULL;
    }
    Type* str_type = type_checker_get_builtin(checker, TYPE_STRING);
    expr->node_type = str_type;
    return str_type;
}

// string(x) where x is ANY integer kind (Task 2, port unblocker):
// Go-conformant rune/byte->string conversion — the result is x's
// value interpreted as a Unicode code point and UTF-8-encoded (see
// goo_string_from_rune's doc comment in runtime.h for the
// invalid-code-point rule), and (Task 2, stdlib unblocker) string([]byte).
// Placed AHEAD of check_basic_conversion, which still recognizes
// "string" as a conversion NAME (so the shadowing/name-recognition
// logic doesn't need duplicating) but only ever produces NULL for it
// (builtin_conversion_target has no "string" case) and rejects with
// "cannot convert to string ... only numeric conversions". This function
// intercepts "string" first so that generic rejection never fires.
static bool check_string_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                    const char* name, Type** result) {
    if (strcmp(name, "string") != 0 || name_is_user_shadowed(checker, name)) {
        return false;
    }
    *result = check_string_operand(checker, call, expr);
    return true;
}

// The check of `T(x)` for a builtin conversion name `name`. Returns the target
// type, or NULL after a message.
static Type* check_basic_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                 const char* name) {
    Type* conv_target = builtin_conversion_target(checker, name);
    // Recognized-but-unsupported conversion target (`string`/`bool`):
    // reject cleanly here with a conversion-specific diagnostic. The
    // name is no longer left to fall through to identifier resolution,
    // which emitted a misleading "Undefined variable '<name>'" plus a
    // follow-on cascade. v1 supports numeric conversions only.
    if (!conv_target) {
        type_error(checker, expr->pos,
                   "cannot convert to %s (only numeric conversions "
                   "are supported in v1)",
                   name);
        return NULL;
    }
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos,
                   "conversion %s() expects exactly one argument",
                   name);
        return NULL;
    }
    Type* src = type_check_expression(checker, call->args);
    if (!src) {
        return NULL;
    }
    // Only numeric/char sources are convertible in v1. char (rune)
    // is an integer value, so it converts like one. string/bool
    // and aggregate sources are rejected cleanly here rather than
    // miscompiling at the LLVM verifier.
    if (!type_is_numeric(src) && src->kind != TYPE_CHAR) {
        type_error(checker, expr->pos,
                   "cannot convert %s to %s (only numeric conversions "
                   "are supported in v1)",
                   type_to_string(src), name);
        return NULL;
    }
    // Task 3b: reject an out-of-range CONSTANT conversion
    // (`int8(300)`, `byte(300)`, `float32(1e40)`) — Go-conformant
    // — while a runtime-value conversion (`int8(x)`) stays legal
    // truncation. This was the task-3 report's recorded deferral;
    // wiring it required first migrating examples/conv_probe.goo's
    // two deliberately-truncating constant-conversion lines
    // (`int8(200)`, `byte(300)`) to runtime-variable form, which
    // preserves their SExt/ZExt/Trunc codegen coverage (same
    // instructions, same output) without tripping this check.
    // See const_range_check_conversion's doc comment for the
    // exact checked shapes and the `^`/binop exclusions.
    if (!const_range_check_conversion(checker, call->args, conv_target, false)
        || untyped_const_adapt_shift(checker, call->args, conv_target) < 0) {
        return NULL; // error already emitted
    }
    expr->node_type = conv_target;
    return conv_target;
}

// Builtin type conversion `T(x)` (F2): a call whose callee names a
// builtin conversion type is a conversion, not a function call. Gate on
// the name NOT being shadowed by a user variable OR function (Go
// permits shadowing predeclared identifiers), so a user `func int` /
// `var int` still calls/references through. Type names are not
// registered in scope, so an unshadowed name takes the conversion path,
// where numeric targets convert and `string`/`bool` are rejected cleanly.
static bool check_basic_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                   const char* name, Type** result) {
    if (!name_is_builtin_conv_name(name) || name_is_user_shadowed(checker, name)) {
        return false;
    }
    *result = check_basic_operand(checker, call, expr, name);
    return true;
}

// The check of `T(x)` for the named type `named`, spelled `name`. Returns
// `named`, or NULL after a message.
static Type* check_named_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                 const char* name, Type* named) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos,
                   "conversion %s() expects exactly one argument",
                   name);
        return NULL;
    }
    if ((named->kind == TYPE_SLICE || named->kind == TYPE_MAP) && is_nil_literal(call->args)) {
        call->converts_nil = true;
        expr->node_type = named;
        call->args->node_type = named;
        return named;
    }
    Type* src = type_check_expression(checker, call->args);
    if (!src) {
        return NULL;
    }

    // Go's rule, narrowed to what v1 needs: identical underlying
    // types convert, and numeric kinds convert among themselves.
    // type_equals compares slices/maps STRUCTURALLY and ignores
    // the stamped name, which is exactly the "identical underlying
    // type" test — so `IntSlice([]int)` passes and
    // `IntSlice([]string)` does not.
    int ok = type_equals(named, src) ||
             (named->kind == TYPE_STRUCT && src->kind == TYPE_STRUCT && type_struct_fields_equal(named, src)) ||
             (type_is_numeric(named) &&
              (type_is_numeric(src) || src->kind == TYPE_CHAR));
    if (!ok) {
        type_error(checker, expr->pos,
                   "cannot convert %s to %s",
                   type_to_string(src), name);
        return NULL;
    }
    // A constant operand meeting a narrower numeric named type
    // gets the same range gate a builtin conversion gets, so
    // `MyInt8(300)` cannot slip through where `int8(300)` is
    // rejected.
    if (type_is_numeric(named) &&
        (!const_range_check_conversion(checker, call->args, named, false)
         || untyped_const_adapt_shift(checker, call->args, named) < 0)) {
        return NULL; // error already emitted
    }
    call->is_conversion = true;
    expr->node_type = named;
    return named;
}

// Does a conversion to the declared type `named` have a check and a lowering?
//
// Deliberately NOT here: a named INTERFACE. `I(x)` is an assignment
// to an interface, and admitting it here would bypass satisfaction
// checking.
static bool converts_to(const Type* named) {
    return named->kind == TYPE_SLICE || named->kind == TYPE_MAP || named->kind == TYPE_STRING ||
           named->kind == TYPE_BOOL || named->kind == TYPE_STRUCT || type_is_numeric(named);
}

// Conversion to a NAMED type: `IntSlice(xs)`, `MyInt(n)`, `Spot(point)`.
//
// type_check_type_decl registers a type name as a Variable whose
// `type` IS the named Type and whose is_builtin flag marks it "not a
// real variable" (see its own comment). That flag is the whole
// discriminator here: it is what separates `IntSlice(xs)` from
// `x(3)` on an ordinary int variable, which must still be the
// "Cannot call non-function type" error.
//
// Builtin FUNCTIONS (len/append/...) also carry is_builtin, but their
// Variable's type is TYPE_FUNCTION, which is not a convertible kind.
static bool check_named_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                   const char* name, Type** result) {
    if (name_is_user_shadowed(checker, name)) {
        return false;
    }
    const Variable* tv = type_checker_lookup_variable(checker, name);
    Type* named = (tv && tv->is_builtin && tv->type) ? tv->type : NULL;
    if (!named || !converts_to(named)) {
        return false;
    }
    *result = check_named_operand(checker, call, expr, name, named);
    return true;
}

// new(T) -> *T. The sole argument is a type name (e.g. `new(int)`),
// resolved as a type rather than typechecked as a value expression.
static Type* check_new_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "new expects exactly one type argument");
        return NULL;
    }
    Type* elem = type_from_ast(checker, call->args);
    if (!elem) {
        return NULL; // type_from_ast reports the error
    }
    Type* ptr = type_pointer(elem);
    expr->node_type = ptr;
    return ptr;
}

static Type* check_make_map(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                            Type* made) {
    // type_from_ast() already rejects a non-comparable or
    // not-yet-supported map key type with its own clean error
    // before returning here (the AST_MAP_TYPE gate), so `made`
    // never carries a rejected key type at this point.
    size_t hint_count = 0;
    for (const ASTNode* a = call->args->next; a; a = a->next) {
        hint_count++;
    }
    if (hint_count > 1) {
        type_error(checker, expr->pos,
                   "make(map[K]V, ...) takes at most one size hint argument");
        return NULL;
    }
    if (call->args->next) {
        // Size hint: type-checked and required to be an integer,
        // but otherwise ignored — the map runtime
        // has no notion of pre-sizing.
        Type* hint_t = type_check_expression(checker, call->args->next);
        if (!hint_t) {
            return NULL;
        }
        if (!type_is_integer(hint_t)) {
            type_error(checker, call->args->next->pos,
                       "make: size hint must be an integer, got %s",
                       type_to_string(hint_t));
            return NULL;
        }
    }
    expr->node_type = made;
    return made;
}

static void record_make_length(TypeChecker* checker, CallExprNode* call, ASTNode* len_arg,
                               const Type* len_t) {
    // A comptime parameter has only a placeholder value here, and a
    // negative length panics at run time. The fold does not wrap at
    // the width of a narrow type, so it can be wrong for one.
    uint64_t len = 0;
    if (len_t->kind == TYPE_INT64
        && !goo_expr_references_comptime_param(checker, len_arg)
        && goo_fold_const_int_ctx(checker, len_arg, &len)
        && len <= (uint64_t)INT64_MAX) {
        call->make_len_known = true;
        call->make_len = len;
    }
}

static Type* check_make_slice(TypeChecker* checker, CallExprNode* call, ASTNode* expr, Type* made) {
    // make([]T, n[, cap]): length required, capacity optional,
    // both integers. No compile-time len<=cap relation is
    // enforced (Go checks it at runtime; a runtime check here
    // is a noted follow-up — no panic-with-format infra yet).
    ASTNode* len_arg = call->args->next;
    if (!len_arg) {
        type_error(checker, expr->pos,
                   "make([]T) requires a length argument");
        return NULL;
    }
    ASTNode* cap_arg = len_arg->next;
    if (cap_arg && cap_arg->next) {
        type_error(checker, expr->pos,
                   "make([]T, len, cap) takes at most three arguments");
        return NULL;
    }
    Type* len_t = type_check_expression(checker, len_arg);
    if (!len_t) {
        return NULL;
    }
    if (!type_is_integer(len_t)) {
        type_error(checker, len_arg->pos,
                   "make: length must be an integer, got %s",
                   type_to_string(len_t));
        return NULL;
    }
    record_make_length(checker, call, len_arg, len_t);
    if (cap_arg) {
        Type* cap_t = type_check_expression(checker, cap_arg);
        if (!cap_t) {
            return NULL;
        }
        if (!type_is_integer(cap_t)) {
            type_error(checker, cap_arg->pos,
                       "make: capacity must be an integer, got %s",
                       type_to_string(cap_t));
            return NULL;
        }
    }
    expr->node_type = made;
    return made;
}

static Type* check_make_channel(TypeChecker* checker, const CallExprNode* call, ASTNode* expr,
                                Type* made) {
    // make(chan T[, capacity]): capacity optional, integer,
    // defaults to unbuffered (0) — same shape as make_chan(T[,
    // capacity])'s (type_check_make_chan_call) except
    // `made` here is already the resolved channel type (the
    // grammar's chan_type alternative on call->args produced it
    // directly via type_from_ast), so it is NOT re-wrapped in
    // another type_channel() call the way make_chan's bare
    // element-type argument is.
    ASTNode* cap_arg = call->args->next;
    if (cap_arg && cap_arg->next) {
        type_error(checker, expr->pos,
                   "make(chan T, capacity) takes at most two arguments");
        return NULL;
    }
    if (cap_arg) {
        Type* cap_t = type_check_expression(checker, cap_arg);
        if (!cap_t) {
            return NULL;
        }
        if (!type_is_integer(cap_t)) {
            type_error(checker, cap_arg->pos,
                       "make: capacity must be an integer, got %s",
                       type_to_string(cap_t));
            return NULL;
        }
    }
    expr->node_type = made;
    return made;
}

// make(map[K]V[, hint]) -> map value; make([]T, n[, cap]) -> slice
// value. arg1 is a type — either the map_type/slice_type grammar
// alternative for `make`, or an identifier naming a type — resolved via
// type_from_ast rather than typechecked as a value expression, same
// as `new`.
static Type* check_make_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args) {
        type_error(checker, expr->pos, "make() requires a map or slice type");
        return NULL;
    }
    Type* made = type_from_ast(checker, call->args);
    if (!made) {
        return NULL; // type_from_ast reports the error
    }
    if (made->kind == TYPE_MAP) {
        return check_make_map(checker, call, expr, made);
    }
    if (made->kind == TYPE_SLICE) {
        return check_make_slice(checker, call, expr, made);
    }
    if (made->kind == TYPE_CHANNEL) {
        return check_make_channel(checker, call, expr, made);
    }
    type_error(checker, expr->pos, "make() requires a map, slice, or channel type");
    return NULL;
}

// append(dst, s...) (Task 4): the second arg is a whole []E
// (identical elem, not merely compatible) or, when dst's
// element is byte, a string — instead of a bare element.
// `has_spread` (the caller's test) is set by the grammar for ANY trailing `expr...`
// call argument (Task 3); append has its own dedicated path,
// so it must read the flag itself rather than
// relying on the generic variadic-pack path Task 3 modified.
static Type* check_append_spread(TypeChecker* checker, CallExprNode* call,
                                 ASTNode* expr, Type* slice_t) {
    Type* src_t = type_check_expression(checker, call->args->next);
    if (!src_t) {
        return NULL;
    }
    int ok = slice_or_string_assignable(src_t, slice_t);
    if (!ok) {
        type_error(checker, expr->pos,
                   "append: cannot spread %s into %s",
                   type_to_string(src_t), type_to_string(slice_t));
        return NULL;
    }
    expr->node_type = slice_t;
    return slice_t;
}

// One element of append(slice, e1, e2, ...). Returns false when the element has an
// error, which this function or the check of the expression reports.
static bool check_append_element(TypeChecker* checker, const ASTNode* expr, ASTNode* elem,
                                 Type* slice_t) {
    Type* elem_t = type_check_expression(checker, elem);
    if (!elem_t) {
        return false;
    }
    // Fix 2 (comptime-param functions are not first-class values):
    // append is special-cased apart from check_call_arguments (it
    // returns early), so the per-argument gate there never sees its
    // elements — `append(s, fill)` stored fill into a slice with zero
    // diagnostics. The slice argument (arg 1) and a spread source
    // (`append(s, s2...)`) need no gate: both must be TYPE_SLICE
    // (rejected otherwise), and a slice ELEMENT type is built
    // by type_from_ast from a type annotation, which never carries
    // has_comptime_params — only a named function's own declared
    // signature Type does, and every way of getting one INTO a slice
    // is gated (composite literal, this element path, index-assign
    // via the assignment gate).
    if (!reject_comptime_function_value(checker, elem, elem_t, elem->pos,
                                        "passed as an argument")) {
        return false;
    }
    // The element must be assignable to the slice's element type:
    // codegen sizes the copy from the slice element type, so a
    // mismatch (e.g. append([]int, "s")) would otherwise miscompile.
    const int assignable = value_assignable(checker, elem, elem_t,
                                            slice_t->data.slice.element_type);
    if (assignable == 0) {
        type_error(checker, expr->pos,
                   "append: cannot use %s as element of %s",
                   type_to_string(elem_t), type_to_string(slice_t));
    }
    return assignable > 0;
}

// append(slice, elements...) -> slice, with any number of elements, as in Go. The
// result type is the first arg's slice type (dynamic), so it can't ride the generic
// builtin path; codegen lowers it to goo_slice_append (in-place amortized grow).
static Type* check_append_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args) {
        type_error(checker, expr->pos, "append expects a slice, then its elements");
        return NULL;
    }
    Type* slice_t = type_check_expression(checker, call->args);
    if (!slice_t) {
        return NULL;
    }
    if (slice_t->kind != TYPE_SLICE) {
        type_error(checker, expr->pos,
                   "append: first argument must be a slice, got %s", type_to_string(slice_t));
        return NULL;
    }
    if (call->has_spread) {
        // Go has no `append(s, x, more...)`: a spread is the only element.
        if (!call->args->next || call->args->next->next) {
            type_error(checker, expr->pos,
                       "append with a spread takes one slice and the spread argument");
            return NULL;
        }
        return check_append_spread(checker, call, expr, slice_t);
    }
    // Check every element, so one call reports each wrong element.
    bool ok = true;
    for (ASTNode* elem = call->args->next; elem; elem = elem->next) {
        ok = check_append_element(checker, expr, elem, slice_t) && ok;
    }
    if (!ok) {
        return NULL;
    }
    expr->node_type = slice_t;
    return slice_t;
}

// copy(dst, src) -> int (Go-exact: min(len(dst), len(src)) count).
// dst must be a slice; src is a slice with an identical element type,
// or (when dst's element is byte) a string — same acceptance rule
// as append(dst, s...) above. Result type is always int, unlike
// append, so this rides a fixed node_type rather than the first
// arg's dynamic type.
static Type* check_copy_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || !call->args->next || call->args->next->next) {
        type_error(checker, expr->pos, "copy expects exactly two arguments (dst, src)");
        return NULL;
    }
    Type* dst_t = type_check_expression(checker, call->args);
    if (!dst_t) {
        return NULL;
    }
    if (dst_t->kind != TYPE_SLICE) {
        type_error(checker, expr->pos,
                   "copy: destination must be a slice, got %s", type_to_string(dst_t));
        return NULL;
    }
    Type* src_t = type_check_expression(checker, call->args->next);
    if (!src_t) {
        return NULL;
    }
    int ok = slice_or_string_assignable(src_t, dst_t);
    if (!ok) {
        type_error(checker, expr->pos,
                   "copy: cannot copy %s into %s", type_to_string(src_t), type_to_string(dst_t));
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_INT64]; // Go: copy -> int (64-bit)
    return expr->node_type;
}

// len(slice|string|map) -> int. Codegen dispatches on the arg's
// TypeKind (map routes through goo_map_len_sv; slice/string extract
// the header's length field) — gate the accepted kinds here so an
// unsupported argument (e.g. an array) is a clean error instead of
// reaching codegen's ExtractValue path, which assumes an aggregate
// and segfaults on anything else.
static Type* check_len_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "len expects exactly one argument");
        return NULL;
    }
    Type* arg_t = type_check_expression(checker, call->args);
    if (!arg_t) {
        return NULL;
    }
    if (arg_t->kind != TYPE_SLICE && arg_t->kind != TYPE_STRING &&
        arg_t->kind != TYPE_MAP && arg_t->kind != TYPE_ARRAY) {
        type_error(checker, expr->pos,
                   "len() requires an array, slice, string, or map argument");
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_INT64]; // Go: len -> int (64-bit)
    return checker->builtin_types[TYPE_INT64];
}

// cap(slice) -> int. The slice's capacity (header field 2). TYPE_MAP
// falls into the `!= TYPE_SLICE` branch below, which already rejects
// it cleanly — maps lower to an opaque i8* with no capacity field,
// so codegen's ExtractValue would segfault if this let one through.
static Type* check_cap_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "cap expects exactly one argument");
        return NULL;
    }
    Type* slice_t = type_check_expression(checker, call->args);
    if (!slice_t) {
        return NULL;
    }
    if (slice_t->kind == TYPE_MAP) {
        type_error(checker, expr->pos, "cap() is not defined for maps");
        return NULL;
    }
    if (slice_t->kind != TYPE_SLICE && slice_t->kind != TYPE_ARRAY) {
        type_error(checker, expr->pos,
                   "cap: argument must be a slice or array, got %s", type_to_string(slice_t));
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_INT64]; // Go: cap -> int (64-bit)
    return checker->builtin_types[TYPE_INT64];
}

// close(ch) -> void (P3.1). Statement-only builtin (no result value,
// like delete/panic); codegen lowers it to goo_chan_close.
// Exactly one argument, which must be a channel — anything else
// would hand codegen a non-pointer value to pass to goo_chan_close,
// which unconditionally dereferences it.
static Type* check_close_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "close expects exactly one argument (channel)");
        return NULL;
    }
    Type* chan_t = type_check_expression(checker, call->args);
    if (!chan_t) {
        return NULL;
    }
    // P2.8 cascade suppression: a poisoned argument already carries
    // its diagnostic; don't stringify it into a second one here.
    if (type_is_poison(chan_t)) {
        return chan_t;
    }
    if (chan_t->kind != TYPE_CHANNEL) {
        type_error(checker, expr->pos,
                   "close: argument must be a channel, got %s", type_to_string(chan_t));
        return NULL;
    }
    if (!type_check_can_send(checker, chan_t, "close", expr->pos)) {
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_VOID];
    return checker->builtin_types[TYPE_VOID];
}

// recover() — rejected in v1 (P3.5, user decision 2026-07-10:
// minimum scope). The builtin is registered in scope purely so the
// call reaches THIS message instead of "Undefined variable
// 'recover'". Returning NULL routes `r := recover()` through the
// failed-declaration path, which poisons r (P2.8) — no cascade.
static Type* check_recover_call(TypeChecker* checker, const ASTNode* expr) {
    type_error(checker, expr->pos,
               "recover() is not supported in v1; panics terminate the program "
               "(use !T error unions for recoverable errors)");
    return NULL;
}

// Interface-typed key (Task 2): accept any concrete implementer,
// mirroring type_check_index_expr's TYPE_MAP arm.
static bool check_delete_key(TypeChecker* checker, CallExprNode* call, const ASTNode* expr,
                             Type* map_t) {
    Type* key_t = type_check_expression(checker, call->args->next);
    if (!key_t) {
        return false;
    }
    if (map_t->data.map.key_type->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, key_t, map_t->data.map.key_type, expr->pos);
    }
    // Arc 9 (i): constant keys gate against the declared key
    // width, same as the index-key choke point — an ungated
    // `delete(m, 300)` on map[int8]int passed the raw folded
    // i64 to the runtime and silently no-opped forever.
    Type* want_key = map_t->data.map.key_type;
    if (type_is_integer(want_key)) {
        if (untyped_const_is_int_rooted(checker, call->args->next, 0)) {
            if (!untyped_const_adapt_int(checker, call->args->next,
                                         want_key, 0, 1)) {
                return false;
            }
            key_t = want_key;
        } else if (untyped_const_check_int_fits(checker, call->args->next, want_key) < 0) {
            return false;
        }
    }
    const int assignable = value_assignable(checker, call->args->next, key_t, want_key);
    if (assignable == 0) {
        type_error(checker, expr->pos,
                   "delete: cannot use %s as key of %s",
                   type_to_string(key_t), type_to_string(map_t));
    }
    return assignable > 0;
}

// delete(m, k) -> void. Removes key k from map m (no-op if absent).
// Exactly two args: the first must be a map, the second assignable
// to its key type (any admitted key kind — see the AST_MAP_TYPE
// comparability gate). Codegen lowers to goo_map_delete_sv, passing
// the key packed into its i64 slot like every other map-op site.
static Type* check_delete_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || !call->args->next || call->args->next->next) {
        type_error(checker, expr->pos, "delete expects exactly two arguments (map, key)");
        return NULL;
    }
    Type* map_t = type_check_expression(checker, call->args);
    if (!map_t) {
        return NULL;
    }
    if (map_t->kind != TYPE_MAP) {
        type_error(checker, expr->pos,
                   "delete() requires a map as its first argument");
        return NULL;
    }
    if (!check_delete_key(checker, call, expr, map_t)) {
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_VOID];
    return checker->builtin_types[TYPE_VOID];
}

// clear(m) / clear(s) -> void (Go 1.21). Map: removes every entry
// (equivalent to deleting every key, but codegen lowers it to one
// dedicated goo_map_clear_sv pass instead of an entry-by-entry
// delete loop). Slice: zeroes every element up to len — len and
// cap are UNCHANGED (this is not a truncation; codegen memsets the
// backing store, it never touches the header). Exactly one
// argument, which must be a map or slice — anything else would
// hand codegen a value with neither a GooMapSV* nor a {ptr,len,cap}
// header to clear.
static Type* check_clear_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "clear expects exactly one argument (map or slice)");
        return NULL;
    }
    Type* arg_t = type_check_expression(checker, call->args);
    if (!arg_t) {
        return NULL;
    }
    // P2.8 cascade suppression, matching close()'s identical guard.
    if (type_is_poison(arg_t)) {
        return arg_t;
    }
    if (arg_t->kind != TYPE_MAP && arg_t->kind != TYPE_SLICE) {
        type_error(checker, expr->pos,
                   "clear: argument must be a map or slice, got %s", type_to_string(arg_t));
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_VOID];
    return checker->builtin_types[TYPE_VOID];
}

// min(a, b, ...) / max(a, b, ...) -> the smallest/largest argument
// (Go 1.21). Real checking (arity, ordered-type gate, untyped-
// constant adaptation) lives in the shared type_check_minmax_call
// helper (name-parameterized — the two builtins differ only
// in which comparison codegen emits, never in their TYPE rule).
static Type* check_min_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    return type_check_minmax_call(checker, expr, call, "min");
}

static Type* check_max_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    return type_check_minmax_call(checker, expr, call, "max");
}

// One builtin that is called by its name. `can_be_shadowed`: a declaration of the
// user with that name takes the call in place of the builtin.
typedef struct {
    const char* name;
    bool can_be_shadowed;
    Type* (*check)(TypeChecker* checker, CallExprNode* call, ASTNode* expr);
} BuiltinCall;

static const BuiltinCall builtin_calls[] = {
    {"new", false, check_new_call},
    {"make", false, check_make_call},
    {"append", true, check_append_call},
    {"copy", true, check_copy_call},
    {"len", true, check_len_call},
    {"cap", true, check_cap_call},
    {"close", true, check_close_call},
    {"delete", true, check_delete_call},
    {"clear", true, check_clear_call},
    {"min", true, check_min_call},
    {"max", true, check_max_call},
};

// The checks of a call of the builtin `error`. Returns the result type, or NULL
// after a message.
static Type* check_error_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "error expects exactly one string argument");
        return NULL;
    }
    Type* arg_t = type_check_expression(checker, call->args);
    if (!arg_t) {
        return NULL;
    }
    if (arg_t->kind != TYPE_STRING) {
        type_error(checker, expr->pos,
                   "error: argument must be a string, got %s",
                   type_to_string(arg_t));
        return NULL;
    }
    Type* ret = checker->current_return_type;
    if (!ret || !type_is_error_union(ret)) {
        type_error(checker, expr->pos,
                   "error() can only be used inside a function returning !T");
        return NULL;
    }
    expr->node_type = ret;
    return ret;
}

// error(msg) -> !T. Constructs the error case of the enclosing function's
// return type. The argument must be a string; the call is only valid inside
// a function whose return type is an error union (!T).
//
// Gate on the predeclared `error` builtin actually resolving in scope (it
// is registered in type_checker.c alongside len/cap/append). This makes the
// registration load-bearing and keeps `error` Go-faithfully shadowable: a
// user-declared local `error` (is_builtin == 0, or absent from scope) falls
// through to ordinary identifier resolution instead of being hijacked here.
static bool check_error_constructor(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                    const char* name, Type** result) {
    const Variable* error_builtin = scope_lookup_variable(checker->current_scope, "error");
    if (strcmp(name, "error") != 0 || !error_builtin || !error_builtin->is_builtin) {
        return false;
    }
    *result = check_error_operand(checker, call, expr);
    return true;
}

// The type `pkg.T` that the selector names, or NULL.
static Type* imported_type_of(TypeChecker* checker, SelectorExprNode* selector) {
    const Package* package = type_checker_selector_package(checker, selector);
    const Variable* named = package ? scope_lookup_variable(package->exports, selector->selector) : NULL;
    if (!named || !variable_names_type(named)) {
        return NULL;
    }
    if (!checker->in_codegen) {   // the scope of the file has the imports
        const IdentifierNode* base = (const IdentifierNode*)selector->expr;
        selector->expr->node_type = type_checker_lookup_variable(checker, base->name)->type;
    }
    return named->type;
}

// The type that an expression names, or NULL when it names no type. The nodes of a type
// name get their types here, because no other check visits them.
static Type* named_type_of(TypeChecker* checker, ASTNode* e) {
    Type* type = NULL;
    if (e->type == AST_IDENTIFIER) {
        const char* name = ((const IdentifierNode*)e)->name;
        const Variable* named = type_checker_lookup_variable(checker, name);
        if (!named) {
            type = builtin_conversion_target(checker, name);
        } else if (variable_names_type(named)) {
            type = named->type;
        } else {
            // A variable or a function has the name.
        }
    } else if (e->type == AST_SELECTOR_EXPR) {
        type = imported_type_of(checker, (SelectorExprNode*)e);
    } else {
        // No other expression names a type.
    }
    if (type) {
        e->node_type = type;
    }
    return type;
}

// A field that only its package can name. Go does not take it for the field of the same
// name in a struct of another package.
static bool has_private_field(const Type* type) {
    for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
        if (!name_is_exported(type->data.struct_type.fields[i].name)) {
            return true;
        }
    }
    return false;
}

// Conversion to a type of an imported package: `time.Duration(n)`.
static bool check_imported_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                      Type** result) {
    const SelectorExprNode* callee = (const SelectorExprNode*)call->function;
    Type* named = named_type_of(checker, call->function);
    // The ownership check of qubits does not follow a conversion, so `qir.Qubit(q)` would
    // give one qubit two owners.
    if (!named || !converts_to(named) || type_is_qir_qubit(named)) {
        return false;
    }
    char name[256];
    (void)snprintf(name, sizeof(name), "%s.%s", ((const IdentifierNode*)callee->expr)->name,
                   callee->selector);
    *result = check_named_operand(checker, call, expr, name, named);
    const Type* from = *result ? call->args->node_type : NULL;
    if (from && (named->kind == TYPE_STRUCT) && has_private_field(named) &&
        (from->owner_package != named->owner_package)) {
        type_error(checker, expr->pos, "cannot convert %s to %s", type_to_string(from), name);
        *result = NULL;
    }
    return true;
}

// A call whose callee names a conversion or a builtin.
// The order of the forms is fixed.
bool check_builtin_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                               Type** result) {
    if (call->function && call->function->type == AST_SELECTOR_EXPR) {
        return check_imported_conversion(checker, call, expr, result);
    }
    if (!call->function || call->function->type != AST_IDENTIFIER) {
        return false;
    }
    const char* name = ((const IdentifierNode*)call->function)->name;
    // Special handling for make_chan
    if (strcmp(name, "make_chan") == 0) {
        *result = type_check_make_chan_call(checker, call, expr);
        return true;
    }
    if (check_string_conversion(checker, call, expr, name, result) ||
        check_basic_conversion(checker, call, expr, name, result) ||
        check_named_conversion(checker, call, expr, name, result)) {
        return true;
    }
    // Not in the table: every form of the call is rejected, so it reads neither
    // the call nor writes the node.
    if (strcmp(name, "recover") == 0) {
        *result = check_recover_call(checker, expr);
        return true;
    }
    for (size_t i = 0; i < sizeof(builtin_calls) / sizeof(builtin_calls[0]); i++) {
        const BuiltinCall* builtin = &builtin_calls[i];
        if (strcmp(name, builtin->name) != 0) {
            continue;
        }
        if (builtin->can_be_shadowed && name_is_user_shadowed(checker, name)) {
            break;
        }
        *result = builtin->check(checker, call, expr);
        return true;
    }
    return check_error_constructor(checker, call, expr, name, result);
}

// `(*T)(nil)`. False when the call has another form, for example a call through a
// pointer to a function.
bool check_nil_pointer_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    ASTNode* callee = call->function;
    if (callee->type != AST_UNARY_EXPR || !is_nil_literal(call->args) || call->args->next) {
        return false;
    }
    const UnaryExprNode* star = (const UnaryExprNode*)callee;
    if (star->operator != TOKEN_MULTIPLY) {
        return false;
    }
    ASTNode* type_name = star->operand;
    Type* pointee = named_type_of(checker, type_name);
    if (!pointee) {
        return false;
    }
    call->converts_nil = true;
    expr->node_type = type_pointer(pointee);
    callee->node_type = expr->node_type;
    call->args->node_type = expr->node_type;
    return true;
}
