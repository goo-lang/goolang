#include "src/types/const_range.h"
#include "src/types/const_int.h"
#include "types.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Helper functions for expression type checking

static bool ci_fold(TypeChecker* checker, ASTNode* expr, GooConstInt* out);

static bool ci_fold_binary(TypeChecker* checker, BinaryExprNode* b, GooConstInt* out) {
    GooConstInt l;
    GooConstInt r;
    return ci_fold(checker, b->left, &l) && ci_fold(checker, b->right, &r) && const_int_binary(b->operator, l, r, out);
}

// min(a, b, ...) / max(a, b, ...) (Go 1.21): a call to the builtin, never a
// user function of the same name. With no checker there is nothing to
// consult for shadowing, so the context-free fold takes the call at face
// value. A checker-aware caller resolves identifier and selector arguments
// too. The comparison is exact when every sign is known and reads the raw
// bits as signed int64 otherwise (the old behaviour).
static bool ci_fold_minmax(TypeChecker* checker, CallExprNode* call, GooConstInt* out) {
    if (!call->function || call->function->type != AST_IDENTIFIER) {
        return false;
    }
    const char* fname = ((IdentifierNode*)call->function)->name;
    bool is_min = strcmp(fname, "min") == 0;
    if (!is_min && strcmp(fname, "max") != 0) {
        return false;
    }
    if (!call->args || name_is_user_shadowed(checker, fname)) {
        return false;
    }
    GooConstInt acc;
    if (!ci_fold(checker, call->args, &acc)) {
        return false;
    }
    for (ASTNode* a = call->args->next; a; a = a->next) {
        GooConstInt v;
        if (!ci_fold(checker, a, &v)) {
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
    if (!var && (type_checker_resolve_pending_decl(checker, ident->name, ident->base.pos) > 0)) {
        var = type_checker_lookup_variable(checker, ident->name);
    }
    return var;
}

// Fold with an optional checker. A NULL checker resolves no identifiers or
// selectors, which is the context-free folder.
static bool ci_fold(TypeChecker* checker, ASTNode* expr, GooConstInt* out) {
    if (!expr || !out) {
        return false;
    }
    switch (expr->type) {
        case AST_LITERAL: {
            LiteralNode* lit = (LiteralNode*)expr;
            if (lit->literal_type != TOKEN_INT) {
                return false;
            }
            // A literal past 2^64 saturates to MaxUint64, as before.
            *out = const_int_make(strtoull(lit->value, NULL, 0), GOO_CONST_NONNEG);
            return true;
        }
        case AST_IDENTIFIER: {
            const Variable* var = checker
                ? declared_value(checker, (const IdentifierNode*)expr)
                : NULL;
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
            if (!exp || !exp->has_const_int_value) {
                return false;
            }
            *out = const_int_make(exp->const_int_value, exp->const_int_sign);
            return true;
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* u = (UnaryExprNode*)expr;
            GooConstInt v;
            return ci_fold(checker, u->operand, &v) && const_int_unary(u->operator, v, out);
        }
        case AST_BINARY_EXPR:
            return ci_fold_binary(checker, (BinaryExprNode*)expr, out);
        case AST_CALL_EXPR:
            return ci_fold_minmax(checker, (CallExprNode*)expr, out);
        default:
            return false;
    }
}

int goo_fold_const_int_signed(TypeChecker* checker, ASTNode* expr, GooConstInt* out) {
    return ci_fold(checker, expr, out) ? 1 : 0;
}

// Fold an integer constant expression to its 64-bit pattern and report
// success (the signed core above, minus the sign). Returns 0 for anything
// that is not a compile-time integer constant (identifiers, calls, floats)
// so callers fall back to ordinary codegen. Pure-literal only: const
// identifiers are not resolved here (see goo_fold_const_int_ctx).
int goo_fold_const_int(ASTNode* expr, uint64_t* out) {
    GooConstInt c;
    if (!out || !ci_fold(NULL, expr, &c)) {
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

// Comptime value params Task 3 (fix round 2): see the header doc comment.
// Recurses through the wrapper kinds whose inner type a local declaration
// can nest an array under; every other kind is a no-array leaf. (Function
// types are deliberately not recursed: a comptime param cannot appear in a
// function TYPE's array lengths — declare_function_signature resolves
// signatures before any param binding exists, so such a length was already
// rejected at declaration.)
int goo_type_contains_array(const Type* t) {
    while (t) {
        switch (t->kind) {
            case TYPE_ARRAY:
                return 1;
            case TYPE_SLICE:
                t = t->data.slice.element_type;
                break;
            case TYPE_POINTER:
                t = t->data.pointer.pointee_type;
                break;
            case TYPE_NULLABLE:
                t = t->data.nullable.base_type;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

// Comptime value params (fix round 6, C-r5): see the header doc comment.
// Unlike goo_type_contains_array above, this walk must descend into array
// ELEMENTS — `[2][n]int` carries the flag only on the INNER array type.
int goo_type_contains_comptime_array(const Type* t) {
    while (t) {
        switch (t->kind) {
            case TYPE_ARRAY:
                if (t->data.array.comptime_length) return 1;
                t = t->data.array.element_type;
                break;
            case TYPE_SLICE:
                t = t->data.slice.element_type;
                break;
            case TYPE_POINTER:
                t = t->data.pointer.pointee_type;
                break;
            case TYPE_NULLABLE:
                t = t->data.nullable.base_type;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

// Comptime value params (fix round 4): see the header doc comment. Promoted
// from expression_checker.c's file-local helper (fix round 2's I2 guard)
// when type_from_ast (type_checker.c) became its third consumer — the
// comptime_length stamping on array types.
int goo_expr_references_comptime_param(TypeChecker* checker, ASTNode* expr) {
    if (!expr) return 0;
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
Variable* goo_lookup_pkg_const(TypeChecker* checker, const ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SELECTOR_EXPR) return NULL;
    const SelectorExprNode* sel = (const SelectorExprNode*)expr;
    if (!sel->expr || sel->expr->type != AST_IDENTIFIER || !sel->selector) return NULL;
    Variable* marker = type_checker_lookup_variable(
        checker, ((const IdentifierNode*)sel->expr)->name);
    if (!marker || !marker->package) return NULL;
    return scope_lookup_variable(marker->package->exports, sel->selector);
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
    if (!out || !ci_fold(checker, expr, &c)) {
        return 0;
    }
    *out = c.bits;
    return 1;
}

// Float sibling of goo_fold_const_int_ctx (see types.h). An integer-valued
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
static int fold_math_selector(TypeChecker* checker, const SelectorExprNode* sel, double* out) {
    if (checker == NULL || sel->expr == NULL || sel->expr->type != AST_IDENTIFIER) {
        return 0;
    }
    const Variable* marker = type_checker_lookup_variable(checker, ((const IdentifierNode*)sel->expr)->name);
    return marker != NULL && marker->package != NULL && marker->package->import_path != NULL &&
           strcmp(marker->package->import_path, "math") == 0 && goo_math_const(sel->selector, out);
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
            return fold_math_selector(checker, (const SelectorExprNode*)expr, out)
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
            return fold_math_selector(checker, (const SelectorExprNode*)expr, &real)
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
    ASTNode* negation = (ASTNode*)ast_unary_expr_new(TOKEN_MINUS, literal, pos);
    negation->node_type = type;
    return negation;
}

// Fold a compile-time string constant — string literals joined by `+` — into a
// freshly malloc'd byte buffer (see header). Recurses over `+` binary nodes and
// concatenates the decoded bytes, preserving embedded NULs via each literal's
// stored length. Returns 0 (and allocates nothing kept) for any non-string-
// literal-concatenation node, so callers fall back to ordinary codegen.
int goo_fold_const_string(ASTNode* expr, char** out, size_t* out_len) {
    return goo_fold_const_string_ctx(NULL, expr, out, out_len);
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
    if (!expr || !out || !out_len) return 0;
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
            LiteralNode* lit = (LiteralNode*)expr;
            if (lit->literal_type != TOKEN_STRING) return 0;
            char* buf = (char*)malloc(lit->length + 1);
            if (!buf) return 0;
            if (lit->length > 0) memcpy(buf, lit->value, lit->length);
            buf[lit->length] = '\0';
            *out = buf;
            *out_len = lit->length;
            return 1;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            if (b->operator != TOKEN_PLUS) return 0; // only concatenation folds
            char *lbuf = NULL, *rbuf = NULL;
            size_t llen = 0, rlen = 0;
            if (!goo_fold_const_string_ctx(checker, b->left, &lbuf, &llen)) return 0;
            if (!goo_fold_const_string_ctx(checker, b->right, &rbuf, &rlen)) { free(lbuf); return 0; }
            char* buf = (char*)malloc(llen + rlen + 1);
            if (!buf) { free(lbuf); free(rbuf); return 0; }
            if (llen > 0) memcpy(buf, lbuf, llen);
            if (rlen > 0) memcpy(buf + llen, rbuf, rlen);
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

Type* type_check_assignment_op(TypeChecker* checker, ASTNode* target, Type* target_type, Type* value_type, ASTNode* value_expr, Position pos) {
    if (!checker || !target || !target_type || !value_type) return NULL;

    if (value_type->kind == TYPE_VOID) {
        type_error(checker, value_expr ? value_expr->pos : pos, "used as value");
        return NULL;
    }

    // Fix 2 (comptime-param functions are not first-class values): `f = fill`
    // (f a func-typed variable) would rebind f to a Variable with no
    // func_decl_node — the SAME silent bypass adapt_var_decl_initializer's
    // sibling check guards against for `var f ... = fill`. Checked before the
    // ordinary compatibility logic below since a function type is never
    // numeric/interface and would otherwise just fall through the
    // type_compatible check unremarked.
    if (!reject_comptime_function_value(checker, value_expr, value_type, pos,
                                        "used as a value")) {
        return NULL;
    }

    // The grammar accepts any expression as an assignment LHS; enforce
    // addressability here. Lvalues are identifiers, index, selector, and deref
    // (`*p`, parsed as AST_UNARY_EXPR with TOKEN_MULTIPLY).
    if (target->type != AST_IDENTIFIER && target->type != AST_INDEX_EXPR &&
        target->type != AST_SELECTOR_EXPR &&
        !(target->type == AST_UNARY_EXPR &&
          ((UnaryExprNode*)target)->operator == TOKEN_MULTIPLY)) {
        type_error(checker, pos, "cannot assign to a non-addressable expression");
        return NULL;
    }

    // An interface-typed target accepts a concrete implementer and an interface
    // that has its methods (check_interface_assign emits its own diagnostic).
    // Mirrors the var-decl init path so `s = Sq{}` / `t = s` behave like
    // `var s Shape = …`.
    if (target_type->kind == TYPE_INTERFACE) {
        if (!check_interface_assign(checker, value_type, target_type, pos)) {
            return NULL;
        }
        return target_type;
    }

    // Check that value is compatible with target
    if (!type_compatible(value_type, target_type)) {
        // Fix round 5 (M-r4): whole-array assignment where EITHER side is a
        // comptime-length array (`b = a` with a: [n]int, or a2 = b) — the
        // template-time length here is the placeholder, so the length
        // comparison is meaningless until instance time; `[1]int64 vs
        // [4]int64` falsely rejected a valid program. Defer exactly the
        // LENGTH: element types must still match now (type_equals — Go's
        // array-assignment rule), and codegen's assignment path enforces
        // the real per-instance lengths (instance-named rejection on a
        // genuine mismatch — see codegen_generate_assignment's array arm).
        // Ordinary array assignments (no comptime_length on either side)
        // reject here exactly as before.
        int comptime_len_deferred =
            value_type && target_type &&
            value_type->kind == TYPE_ARRAY && target_type->kind == TYPE_ARRAY &&
            (value_type->data.array.comptime_length ||
             target_type->data.array.comptime_length) &&
            type_equals(value_type->data.array.element_type,
                        target_type->data.array.element_type);
        if (!comptime_len_deferred) {
            type_error(checker, pos, "Cannot assign %s to %s",
                      type_to_string(value_type), type_to_string(target_type));
            return NULL;
        }
    }
    
    // TODO: Check that target is assignable (lvalue)
    
    return target_type;
}
