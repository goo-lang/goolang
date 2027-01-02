#include "src/types/const_fold.h"
#include "src/types/const_int.h"
#include "src/types/const_range.h"
#include "types.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The value of a constant expression (const_fold.h). The fold is below the checker, so it
// reaches a declaration that is not checked yet through TypeChecker.resolve_pending_decl.

// How the fold reads an expression. CI_UNTYPED calculates with no types and knows no
// conversion. CI_TYPED keeps each value in the range of the type of its node.
typedef enum { CI_UNTYPED, CI_TYPED } CiMode;

static bool ci_fold(TypeChecker* checker, ASTNode* expr, CiMode mode, GooConstInt* out);

// The value of a shift count. The count gives no type to the result, so `32 << uint(1)` has
// no type. The typed fold goes first: the count `^z >> 63` is 1 for a `const z uint = 0`, and
// a fold with no types gives -1. A node with no type yet fails there and takes the other fold.
static bool ci_fold_count(TypeChecker* checker, ASTNode* count, CiMode mode, GooConstInt* out) {
    return ci_fold(checker, count, CI_TYPED, out) || (mode == CI_UNTYPED && ci_fold(checker, count, mode, out));
}

static bool ci_fold_binary(TypeChecker* checker, BinaryExprNode* b, CiMode mode, GooConstInt* out) {
    GooConstInt l;
    GooConstInt r;
    if (!ci_fold(checker, b->left, mode, &l)) {
        return false;
    }
    const bool is_shift = b->operator == TOKEN_LSHIFT || b->operator == TOKEN_RSHIFT;
    const bool has_right = is_shift ? ci_fold_count(checker, b->right, mode, &r) : ci_fold(checker, b->right, mode, &r);
    return has_right && const_int_binary(b->operator, l, r, out);
}

static bool ci_in_range(const GooConstInt* v, const Type* type) {
    const bool is_negative = v->sign == GOO_CONST_NEG;
    return type && type_is_integer(type) && const_int_known(*v) &&
           (const_range_int_fits(v->bits, type, is_negative ? 1 : 0, is_negative ? 0 : 1) != 0);
}

// `^v`: an unsigned type has no negative values, so only the bits of its width change.
static bool ci_typed_complement(const Type* type, GooConstInt v, GooConstInt* out) {
    uint64_t mask;
    switch (type ? type->kind : TYPE_UNKNOWN) {
        case TYPE_UINT8:
            mask = UINT8_MAX;
            break;
        case TYPE_UINT16:
            mask = UINT16_MAX;
            break;
        case TYPE_UINT32:
            mask = UINT32_MAX;
            break;
        case TYPE_UINT64:
            mask = UINT64_MAX;
            break;
        default:
            return const_int_unary(TOKEN_BIT_XOR, v, out);
    }
    *out = const_int_make(~v.bits & mask, GOO_CONST_NONNEG);
    return const_int_known(v);
}

static bool ci_fold_unary(TypeChecker* checker, const UnaryExprNode* u, CiMode mode, GooConstInt* out) {
    GooConstInt v;
    ASTNode* operand = u->operand;
    if (!ci_fold(checker, operand, mode, &v)) {
        return false;
    }
    return (mode == CI_TYPED && u->operator == TOKEN_BIT_XOR) ? ci_typed_complement(u->base.node_type, v, out)
                                                              : const_int_unary(u->operator, v, out);
}

// Does the callee name an integer type? The caller tests the type of the result, so
// a name that is no function and no variable is enough here.
static bool names_a_type(TypeChecker* checker, const char* name) {
    static const char* const builtin[] = { "int", "int8", "int16", "int32", "int64", "rune",
                                           "uint", "uint8", "uint16", "uint32", "uint64", "byte" };
    const Variable* var = type_checker_lookup_variable(checker, name);
    if (var) {
        return variable_names_type(var);
    }
    for (size_t i = 0; i < sizeof(builtin) / sizeof(builtin[0]); i++) {
        if (strcmp(name, builtin[i]) == 0) {
            return true;
        }
    }
    return false;
}

// `uint(5)`, `time.Duration(5)` and `len("abc")`.
static bool ci_fold_typed_call(TypeChecker* checker, const CallExprNode* call, GooConstInt* out) {
    ASTNode* arg = call->args;
    if (!checker || !call->function || !arg || arg->next) {
        return false;
    }
    if (call->function->type == AST_SELECTOR_EXPR) {
        ASTNode* callee = call->function;
        const Variable* member = goo_lookup_pkg_const(checker, callee);
        return member && variable_names_type(member) && ci_fold(checker, arg, CI_TYPED, out);
    }
    if (call->function->type != AST_IDENTIFIER) {
        return false;
    }
    const char* name = ((const IdentifierNode*)call->function)->name;
    if (strcmp(name, "len") == 0 && !name_is_user_shadowed(checker, name)) {
        char* text = NULL;
        size_t length = 0;
        if (!goo_fold_const_string_ctx(checker, arg, &text, &length)) {
            return false;
        }
        free(text);
        *out = const_int_make(length, GOO_CONST_NONNEG);
        return true;
    }
    return names_a_type(checker, name) && ci_fold(checker, arg, CI_TYPED, out);
}

// Never a user function of the same name. With no checker there is nothing to
// consult for shadowing, so the context-free fold takes the call at face value.
ASTNode* goo_minmax_args(TypeChecker* checker, const ASTNode* n) {
    if (n->type != AST_CALL_EXPR) { return NULL; }
    const CallExprNode* call = (const CallExprNode*)n;
    if (!call->function || call->function->type != AST_IDENTIFIER) { return NULL; }
    const char* name = ((const IdentifierNode*)call->function)->name;
    if (strcmp(name, "min") != 0 && strcmp(name, "max") != 0) { return NULL; }
    return name_is_user_shadowed(checker, name) ? NULL : call->args;
}

// min(a, b, ...) / max(a, b, ...) (Go 1.21). A checker-aware caller resolves
// identifier and selector arguments too. The comparison is exact when every sign is known and reads the raw
// bits as signed int64 otherwise (the old behaviour).
static bool ci_fold_minmax(TypeChecker* checker, CallExprNode* call, CiMode mode, GooConstInt* out) {
    if (!goo_minmax_args(checker, (const ASTNode*)call)) {
        return false;
    }
    const bool is_min = strcmp(((const IdentifierNode*)call->function)->name, "min") == 0;
    GooConstInt acc;
    if (!ci_fold(checker, call->args, mode, &acc)) {
        return false;
    }
    for (ASTNode* a = call->args->next; a; a = a->next) {
        GooConstInt v;
        if (!ci_fold(checker, a, mode, &v)) {
            return false;
        }
        bool take = is_min ? const_int_less(v, acc) : const_int_less(acc, v);
        bool known = const_int_known(acc) && const_int_known(v);
        if (take) {
            acc = v;
        }
        if (!known) {
            acc.sign = GOO_CONST_SIGN_UNKNOWN;
        }
    }
    *out = acc;
    return true;
}

// The binding of a name. The signature pass checks the types before the constants, so
// the length of an array type can name a constant that is not checked yet. It is
// checked at once then, as in type_check_identifier.
static const Variable* declared_value(TypeChecker* checker, const IdentifierNode* ident) {
    const Variable* var = type_checker_lookup_variable(checker, ident->name);
    if (!var && checker->resolve_pending_decl &&
        (checker->resolve_pending_decl(checker, ident->name, ident->base.pos) > 0)) {
        var = type_checker_lookup_variable(checker, ident->name);
    }
    return var;
}

// Fold with an optional checker. A NULL checker resolves no identifiers or
// selectors, which is the context-free folder.
static bool ci_fold(TypeChecker* checker, ASTNode* expr, CiMode mode, GooConstInt* out) {
    if (!expr || !out) {
        return false;
    }
    switch (expr->type) {
        case AST_LITERAL: {
            const LiteralNode* lit = (const LiteralNode*)expr;
            if (lit->literal_type != TOKEN_INT) {
                return false;
            }
            // A literal past 2^64 saturates to MaxUint64, as before.
            errno = 0;
            uint64_t bits = strtoull(lit->value, NULL, 0);
            if (errno == ERANGE) {
                bits = UINT64_MAX;
            }
            *out = const_int_make(bits, GOO_CONST_NONNEG);
            return true;
        }
        case AST_IDENTIFIER: {
            const Variable* var = checker
                ? declared_value(checker, (const IdentifierNode*)expr)
                : NULL;
            if (var && mode == CI_TYPED && var->has_typed_const_value) {
                *out = const_int_make(var->typed_const_value, var->typed_const_sign);
                return true;
            }
            if (!var || !var->has_const_int_value) {
                return false;
            }
            // A float-typed const caches its integer-valued initializer
            // (`const x float64 = 5`), but `x / 2` is float division
            // (2.5), never the integer division this folder performs.
            if (var->type && type_is_float(var->type)) {
                return false;
            }
            *out = const_int_make(var->const_int_value, var->const_int_sign);
            return true;
        }
        case AST_SELECTOR_EXPR: {
            const Variable* exp = checker ? goo_lookup_pkg_const(checker, expr) : NULL;
            if (exp && mode == CI_TYPED && exp->has_typed_const_value) {
                *out = const_int_make(exp->typed_const_value, exp->typed_const_sign);
                return true;
            }
            if (!exp || !exp->has_const_int_value) {
                return false;
            }
            *out = const_int_make(exp->const_int_value, exp->const_int_sign);
            return true;
        }
        case AST_UNARY_EXPR:
            return ci_fold_unary(checker, (const UnaryExprNode*)expr, mode, out) &&
                   (mode == CI_UNTYPED || ci_in_range(out, expr->node_type));
        case AST_BINARY_EXPR:
            return ci_fold_binary(checker, (BinaryExprNode*)expr, mode, out) &&
                   (mode == CI_UNTYPED || ci_in_range(out, expr->node_type));
        case AST_CALL_EXPR:
            if (ci_fold_minmax(checker, (CallExprNode*)expr, mode, out)) {
                return true;
            }
            return mode == CI_TYPED && ci_fold_typed_call(checker, (const CallExprNode*)expr, out) &&
                   ci_in_range(out, expr->node_type);
        default:
            return false;
    }
}

int goo_fold_const_int_signed(TypeChecker* checker, ASTNode* expr, GooConstInt* out) {
    return ci_fold(checker, expr, CI_UNTYPED, out) ? 1 : 0;
}

bool goo_fold_typed_const_int(TypeChecker* checker, ASTNode* expr, GooConstInt* out) {
    return ci_fold(checker, expr, CI_TYPED, out);
}

void goo_cache_typed_const_int(TypeChecker* checker, Variable* var, ASTNode* value) {
    GooConstInt typed = { 0, GOO_CONST_SIGN_UNKNOWN };
    if (!type_is_integer(var->type) || !goo_fold_typed_const_int(checker, value, &typed)) {
        return;
    }
    var->has_typed_const_value = true;
    var->typed_const_value = typed.bits;
    var->typed_const_sign = typed.sign;
}

// Fold an integer constant expression to its 64-bit pattern and report
// success (the signed core above, minus the sign). Returns 0 for anything
// that is not a compile-time integer constant (identifiers, calls, floats)
// so callers fall back to ordinary codegen. Pure-literal only: const
// identifiers are not resolved here (see goo_fold_const_int_ctx).
int goo_fold_const_int(ASTNode* expr, uint64_t* out) {
    GooConstInt c;
    if (!out || !ci_fold(NULL, expr, CI_UNTYPED, &c)) {
        return 0;
    }
    *out = c.bits;
    return 1;
}

int goo_const_int_needs_uint64(const GooConstInt* c, ASTNode* expr) {
    if (c->sign == GOO_CONST_NEG || c->bits <= (uint64_t)INT64_MAX) {
        return 0;
    }
    // An unknown sign is the old ambiguity: only a negative-rooted shape
    // keeps the signed default.
    if (c->sign == GOO_CONST_SIGN_UNKNOWN && const_range_is_negated(expr)) {
        return 0;
    }
    return 1;
}

// Comptime value params (fix round 4): see the header doc comment. Promoted
// from expression_checker.c's file-local helper (fix round 2's I2 guard)
// when type_from_ast (type_checker.c) became its third consumer — the
// comptime_length stamping on array types.
int goo_expr_references_comptime_param(TypeChecker* checker, ASTNode* expr) {
    if (!expr) { return 0; }
    switch (expr->type) {
        case AST_IDENTIFIER: {
            Variable* v = type_checker_lookup_variable(checker,
                ((IdentifierNode*)expr)->name);
            return v && v->decl_node && v->decl_node->type == AST_VAR_DECL &&
                   ((VarDeclNode*)v->decl_node)->is_comptime_param;
        }
        case AST_UNARY_EXPR:
            return goo_expr_references_comptime_param(checker,
                ((UnaryExprNode*)expr)->operand);
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            return goo_expr_references_comptime_param(checker, b->left) ||
                   goo_expr_references_comptime_param(checker, b->right);
        }
        default:
            return 0;
    }
}

// Arc 12 (p): the single `pkg.K` resolution point (see header). Shape:
// AST_SELECTOR_EXPR whose base is a bare identifier naming an imported
// package's marker Variable (Variable->package != NULL, stamped by the
// import seeding in type_checker.c); the selector then resolves against
// that package's exports scope. Anything else — including a struct-field
// selector whose base variable coincidentally exists — returns NULL
// because a struct-typed base Variable never carries ->package.
Variable* goo_lookup_pkg_const(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SELECTOR_EXPR) { return NULL; }
    SelectorExprNode* sel = (SelectorExprNode*)expr;
    Package* package = type_checker_selector_package(checker, sel);
    return package ? scope_lookup_variable(package->exports, sel->selector) : NULL;
}

// Checker-aware sibling of goo_fold_const_int (see header): additionally
// resolves AST_IDENTIFIER against checker's scope chain, using the constant's
// cached integer value and sign (Variable->const_int_value and
// const_int_sign, set by type_check_const_decl when its RHS folds), and
// recurses through unary/binary operators WITH the same checker context so a
// const-expression built on a const-identifier (`[N+1]int`) folds too.
// Arc 12 (p): a `pkg.K` selector resolves through goo_lookup_pkg_const the
// same way (the export copy carries the const cache, see
// package_export_filter).
int goo_fold_const_int_ctx(TypeChecker* checker, ASTNode* expr, uint64_t* out) {
    GooConstInt c;
    if (!out || !ci_fold(checker, expr, CI_UNTYPED, &c)) {
        return 0;
    }
    *out = c.bits;
    return 1;
}

// Float sibling of goo_fold_const_int_ctx (see const_fold.h). An integer-valued
// const resolves through its cached integer, read as signed, so `const n = 2`
// works as an angle. Every arm returns 0 rather than a guess: --emit-qasm3
// refuses an angle that does not fold, and a wrong constant is worse than a
// refusal.
static int fold_float_literal(LiteralNode* lit, double* out) {
    GOO_ASSERT(lit != NULL);
    GOO_ASSERT(out != NULL);
    if (lit->value == NULL) {
        return 0;
    }
    if (lit->literal_type == TOKEN_INT) {
        uint64_t u = 0;
        if (!goo_fold_const_int(&lit->base, &u)) {
            return 0;
        }
        *out = (double)(int64_t)u;
        return 1;
    }
    if (lit->literal_type != TOKEN_FLOAT) {
        return 0;
    }
    // Go allows `1_000.5`: strtod stops at the underscore, so copy without it.
    // A literal too long for the buffer is refused, never cut short.
    char clean[64];
    size_t k = 0;
    for (size_t i = 0; lit->value[i] != '\0'; i++) {
        if (lit->value[i] == '_') {
            continue;
        }
        if (k + 1U >= sizeof(clean)) {
            return 0;
        }
        clean[k++] = lit->value[i];
    }
    clean[k] = '\0';
    if (k == 0U) {
        return 0;
    }
    char* end = NULL;
    errno = 0;
    double v = strtod(clean, &end);
    if (errno != 0 || end == NULL || *end != '\0') {
        return 0;
    }
    *out = v;
    return 1;
}

// The float constants of Go's math package, as float64. One table serves the
// type checker, codegen and the fold, so the three cannot disagree on a name.
int goo_math_const(const char* name, double* out) {
    static const struct { const char* name; double value; } k[] = {
        { "Pi",    3.14159265358979323846264338327950288419716939937510582097494459 },
        { "E",     2.71828182845904523536028747135266249775724709369995957496696763 },
        { "Sqrt2", 1.41421356237309504880168872420969807856967187537694807317667974 },
        { "Phi",   1.61803398874989484820458683436563811772030917980576286213544862 },
        { "Ln2",   0.693147180559945309417232121458176568075500134360255254120680009 },
    };
    GOO_ASSERT(out != NULL);
    if (name == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (strcmp(k[i].name, name) == 0) {
            *out = k[i].value;
            return 1;
        }
    }
    return 0;
}

static int fold_float_var(const Variable* var, double* out) {
    GOO_ASSERT(out != NULL);
    if (var == NULL) {
        return 0;
    }
    if (var->has_const_float_value) {
        *out = var->const_float_value;
        return 1;
    }
    if (var->has_const_int_value) {
        *out = (double)(int64_t)var->const_int_value;
        return 1;
    }
    return 0;
}

// `math.Pi`. The math shim exports no Variable, so its constants come from the table.
static int fold_math_selector(TypeChecker* checker, SelectorExprNode* sel, double* out) {
    const Package* package = checker ? type_checker_selector_package(checker, sel) : NULL;
    return package != NULL && strcmp(package->import_path, "math") == 0 && goo_math_const(sel->selector, out);
}

// The fold uses float64 arithmetic, not Go's exact (arbitrary precision)
// constant arithmetic. `0.1+0.2` folds to 0.30000000000000004 here where Go
// gives exactly 0.3. A caller that prints the result (--emit-qasm3) prints the
// float64 value, which can differ from Go's in the last digits.
int goo_fold_const_float_ctx(TypeChecker* checker, ASTNode* expr, double* out) {
    if (expr == NULL || out == NULL) {
        return 0;
    }
    switch (expr->type) {
        case AST_LITERAL:
            return fold_float_literal((LiteralNode*)expr, out);
        case AST_IDENTIFIER: {
            const IdentifierNode* id = (const IdentifierNode*)expr;
            const Variable* var = (checker != NULL) ? type_checker_lookup_variable(checker, id->name) : NULL;
            return fold_float_var(var, out);
        }
        case AST_SELECTOR_EXPR: {
            return fold_math_selector(checker, (SelectorExprNode*)expr, out)
                   || fold_float_var(goo_lookup_pkg_const(checker, expr), out);
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* u = (UnaryExprNode*)expr;
            double v = 0.0;
            if (!goo_fold_const_float_ctx(checker, u->operand, &v)) {
                return 0;
            }
            if (u->operator == TOKEN_MINUS) {
                *out = -v;
                return 1;
            }
            if (u->operator == TOKEN_PLUS) {
                *out = v;
                return 1;
            }
            return 0;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            double l = 0.0;
            double r = 0.0;
            double v = 0.0;
            if (!goo_fold_const_float_ctx(checker, b->left, &l) ||
                !goo_fold_const_float_ctx(checker, b->right, &r)) {
                return 0;
            }
            switch (b->operator) {
                case TOKEN_PLUS:     v = l + r; break;
                case TOKEN_MINUS:    v = l - r; break;
                case TOKEN_MULTIPLY: v = l * r; break;
                case TOKEN_DIVIDE:
                    if (r == 0.0) {
                        return 0;
                    }
                    v = l / r;
                    break;
                default:
                    return 0;
            }
            // NaN and infinity both fail the finite test: v - v is not 0.
            if (v - v != 0.0) {
                return 0;
            }
            GOO_ASSERT(v - v == 0.0);
            *out = v;
            return 1;
        }
        default:
            return 0;
    }
}

// The value of an untyped constant: `integer` for GOO_UNTYPED_INT, `real` for GOO_UNTYPED_FLOAT.
typedef struct {
    GooUntypedKind kind;
    GooConstInt integer;
    double real;
} UntypedConst;

static const UntypedConst UNTYPED_NOTHING = { GOO_UNTYPED_NONE, { 0, GOO_CONST_SIGN_UNKNOWN }, 0.0 };

static UntypedConst untyped_of_int(bool folded, GooConstInt value) {
    UntypedConst c = UNTYPED_NOTHING;
    if (folded && value.sign != GOO_CONST_SIGN_UNKNOWN) {
        c.kind = GOO_UNTYPED_INT;
        c.integer = value;
    }
    return c;
}

static UntypedConst untyped_of_float(double value) {
    UntypedConst c = UNTYPED_NOTHING;
    // NaN and infinity both fail the finite test: v - v is not 0.
    if (value - value == 0.0) {
        c.kind = GOO_UNTYPED_FLOAT;
        // A constant has no negative zero: `-(0 / 2.5)` is 0.
        c.real = (value == 0.0) ? 0.0 : value;
    }
    return c;
}

static double untyped_as_float(UntypedConst c) {
    if (c.kind == GOO_UNTYPED_FLOAT) { return c.real; }
    return (c.integer.sign == GOO_CONST_NEG) ? (double)(int64_t)c.integer.bits : (double)c.integer.bits;
}

static UntypedConst untyped_literal(LiteralNode* lit) {
    double real = 0.0;
    if (lit->literal_type == TOKEN_FLOAT) {
        return fold_float_literal(lit, &real) ? untyped_of_float(real) : UNTYPED_NOTHING;
    }
    GooConstInt value = UNTYPED_NOTHING.integer;
    const bool folded = goo_fold_const_int_signed(NULL, (ASTNode*)lit, &value) != 0;
    return untyped_of_int(folded, value);
}

static UntypedConst untyped_variable(const Variable* var) {
    if (var == NULL || !var->is_untyped_const) { return UNTYPED_NOTHING; }
    if (var->has_const_int_value) {
        const GooConstInt value = { var->const_int_value, var->const_int_sign };
        return untyped_of_int(true, value);
    }
    return var->has_const_float_value ? untyped_of_float(var->const_float_value) : UNTYPED_NOTHING;
}

static UntypedConst untyped_unary(int op, UntypedConst v) {
    if (v.kind == GOO_UNTYPED_FLOAT) {
        switch (op) {
            case TOKEN_MINUS: return untyped_of_float(-v.real);
            case TOKEN_PLUS:  return v;
            default:          return UNTYPED_NOTHING;
        }
    }
    GooConstInt value = UNTYPED_NOTHING.integer;
    const bool folded = v.kind == GOO_UNTYPED_INT && const_int_unary(op, v.integer, &value);
    return untyped_of_int(folded, value);
}

static UntypedConst untyped_binary(int op, UntypedConst l, UntypedConst r) {
    if (l.kind == GOO_UNTYPED_INT && r.kind == GOO_UNTYPED_INT) {
        GooConstInt value = UNTYPED_NOTHING.integer;
        const bool folded = const_int_binary(op, l.integer, r.integer, &value);
        return untyped_of_int(folded, value);
    }
    const double a = untyped_as_float(l);
    const double b = untyped_as_float(r);
    switch (op) {
        case TOKEN_PLUS:     return untyped_of_float(a + b);
        case TOKEN_MINUS:    return untyped_of_float(a - b);
        case TOKEN_MULTIPLY: return untyped_of_float(a * b);
        case TOKEN_DIVIDE:   return (b != 0.0) ? untyped_of_float(a / b) : UNTYPED_NOTHING;
        default:             return UNTYPED_NOTHING;
    }
}

static UntypedConst untyped_fold(TypeChecker* checker, ASTNode* expr);

// The right side first: a long chain is deep on the left, and a variable on the
// right ends the fold there.
static UntypedConst untyped_fold_binary(TypeChecker* checker, BinaryExprNode* b) {
    const UntypedConst r = untyped_fold(checker, b->right);
    if (r.kind == GOO_UNTYPED_NONE) { return UNTYPED_NOTHING; }
    const UntypedConst l = untyped_fold(checker, b->left);
    return (l.kind == GOO_UNTYPED_NONE) ? UNTYPED_NOTHING : untyped_binary(b->operator, l, r);
}

static UntypedConst untyped_fold(TypeChecker* checker, ASTNode* expr) {
    if (expr == NULL) { return UNTYPED_NOTHING; }
    double real = 0.0;
    switch (expr->type) {
        case AST_LITERAL:
            return untyped_literal((LiteralNode*)expr);
        case AST_IDENTIFIER:
            return untyped_variable(checker ? type_checker_lookup_variable(checker, ((IdentifierNode*)expr)->name) : NULL);
        case AST_SELECTOR_EXPR:
            return fold_math_selector(checker, (SelectorExprNode*)expr, &real)
                       ? untyped_of_float(real) : untyped_variable(goo_lookup_pkg_const(checker, expr));
        case AST_UNARY_EXPR:
            return untyped_unary(((UnaryExprNode*)expr)->operator, untyped_fold(checker, ((UnaryExprNode*)expr)->operand));
        case AST_BINARY_EXPR:
            return untyped_fold_binary(checker, (BinaryExprNode*)expr);
        default:
            return UNTYPED_NOTHING;
    }
}

GooUntypedKind goo_fold_untyped_const(TypeChecker* checker, ASTNode* expr, double* out) {
    const UntypedConst c = untyped_fold(checker, expr);
    if (out != NULL && c.kind != GOO_UNTYPED_NONE) { *out = untyped_as_float(c); }
    return c.kind;
}

ASTNode* goo_float_literal_of(double value, Position pos) {
    char text[32];
    (void)snprintf(text, sizeof(text), "%.15g", value);
    LiteralNode* literal = ast_literal_new(TOKEN_FLOAT, text, pos);
    double parsed = 0.0;
    if (literal != NULL && fold_float_literal(literal, &parsed) && parsed == value) {
        return (ASTNode*)literal;
    }
    ast_node_free((ASTNode*)literal);
    (void)snprintf(text, sizeof(text), "%.17g", value);
    return (ASTNode*)ast_literal_new(TOKEN_FLOAT, text, pos);
}

ASTNode* goo_int_literal_of(const GooConstInt* value, Type* type, Position pos) {
    const bool is_negative = value->sign == GOO_CONST_NEG;
    const uint64_t magnitude = is_negative ? (UINT64_C(0) - value->bits) : value->bits;
    char text[32];
    (void)snprintf(text, sizeof(text), "%llu", (unsigned long long)magnitude);
    ASTNode* literal = (ASTNode*)ast_literal_new(TOKEN_INT, text, pos);
    literal->node_type = type;
    if (!is_negative) {
        return literal;
    }
    UnaryExprNode* negation = ast_unary_expr_new(TOKEN_MINUS, literal, pos);
    negation->base.node_type = type;
    negation->takes_context_type = true;
    return (ASTNode*)negation;
}

// A malloc'd copy of `len` bytes with a NUL after them, or NULL.
static char* const_string_dup(const char* bytes, size_t len) {
    char* buf = (char*)malloc(len + (size_t)1);
    if (!buf) {
        return NULL;
    }
    if (len > (size_t)0) {
        memcpy(buf, bytes, len);
    }
    buf[len] = '\0';
    return buf;
}

int goo_fold_const_string_ctx(TypeChecker* checker, ASTNode* expr, char** out, size_t* out_len) {
    if (!expr || !out || !out_len) { return 0; }
    switch (expr->type) {
        case AST_IDENTIFIER:
        case AST_SELECTOR_EXPR: {
            if (!checker) {
                return 0;
            }
            const Variable* var = expr->type == AST_IDENTIFIER
                ? type_checker_lookup_variable(checker, ((IdentifierNode*)expr)->name)
                : goo_lookup_pkg_const(checker, expr);
            if (!var || !var->has_const_string_value) {
                return 0;
            }
            // The flag and the buffer are set together
            // (variable_set_const_string), and the copy below reads the buffer.
            GOO_ASSERT(var->const_string_value != NULL);
            char* buf = const_string_dup(var->const_string_value, var->const_string_len);
            if (!buf) {
                return 0;
            }
            *out = buf;
            *out_len = var->const_string_len;
            return 1;
        }
        case AST_LITERAL: {
            const LiteralNode* lit = (const LiteralNode*)expr;
            if (lit->literal_type != TOKEN_STRING) { return 0; }
            char* buf = (char*)malloc(lit->length + 1U);
            if (!buf) { return 0; }
            if (lit->length > 0U) { memcpy(buf, lit->value, lit->length); }
            buf[lit->length] = '\0';
            *out = buf;
            *out_len = lit->length;
            return 1;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            if (b->operator != TOKEN_PLUS) { return 0; }  // only concatenation folds
            char *lbuf = NULL, *rbuf = NULL;
            size_t llen = 0, rlen = 0;
            if (!goo_fold_const_string_ctx(checker, b->left, &lbuf, &llen)) { return 0; }
            if (!goo_fold_const_string_ctx(checker, b->right, &rbuf, &rlen)) { free(lbuf); return 0; }
            char* buf = (char*)malloc(llen + rlen + 1U);
            if (!buf) { free(lbuf); free(rbuf); return 0; }
            if (llen > 0U) { memcpy(buf, lbuf, llen); }
            if (rlen > 0U) { memcpy(buf + llen, rbuf, rlen); }
            buf[llen + rlen] = '\0';
            free(lbuf);
            free(rbuf);
            *out = buf;
            *out_len = llen + rlen;
            return 1;
        }
        default:
            return 0;
    }
}

// The typed fold is first: with `const B uint8 = 200`, the other one reads `^B` as -201 and not
// as 55, and `(^B >> 1) + 101` is then a wrong value in the range of the type. The other fold
// has the constants with a part above their type, `100000 * 100000 / 100000` as an int32.
static ASTNode* constant_int_literal(TypeChecker* checker, ASTNode* expr, Type* type) {
    GooConstInt value;
    const bool folded = goo_fold_typed_const_int(checker, expr, &value) ||
                        goo_fold_const_int_signed(checker, expr, &value);
    return (folded && ci_in_range(&value, type)) ? goo_int_literal_of(&value, type, expr->pos) : NULL;
}

static ASTNode* constant_float_literal(TypeChecker* checker, ASTNode* expr) {
    double value = 0.0;
    return (goo_fold_untyped_const(checker, expr, &value) != GOO_UNTYPED_NONE)
               ? goo_float_literal_of(value, expr->pos) : NULL;
}

static ASTNode* constant_string_literal(TypeChecker* checker, ASTNode* expr) {
    char* bytes = NULL;
    size_t length = 0;
    if (!goo_fold_const_string_ctx(checker, expr, &bytes, &length)) {
        return NULL;
    }
    ASTNode* literal = (ASTNode*)ast_string_literal_new(bytes, length, expr->pos);
    free(bytes);
    return literal;
}

ASTNode* goo_constant_literal_of(TypeChecker* checker, ASTNode* expr, Type* type) {
    if (!type) {
        return NULL;
    }
    ASTNode* literal = type_is_integer(type)        ? constant_int_literal(checker, expr, type)
                       : type_is_float(type)        ? constant_float_literal(checker, expr)
                       : (type->kind == TYPE_STRING) ? constant_string_literal(checker, expr)
                                                    : NULL;
    if (literal) {
        literal->node_type = type;
    }
    return literal;
}
