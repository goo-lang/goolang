// Checks the operators: binary, unary, postfix, shift and compound assignment, and
// the agreement of integer types between two operands.
#include "types.h"
#include "src/types/const_fold.h"
#include "src/types/operator_types.h"
#include "src/types/type_checker_internal.h"
#include "src/types/untyped_const.h"
#include "src/types/expression_checker_internal.h"
#include <string.h>

// `j++` / `j--`: the type is the operand's type, and it must be numeric.
// Codegen adds or subtracts one of that type, and it reports an operand that is
// not an lvalue.
Type* type_check_postfix_expr(TypeChecker* checker, ASTNode* expr) {
    PostfixExprNode* p = (PostfixExprNode*)expr;
    Type* t = type_check_expression(checker, p->operand);
    if (!t) {
        return NULL;
    }
    if (!type_is_poison(t) && !type_is_numeric(t)) {
        type_error(checker, expr->pos, "%s requires a numeric operand, got %s",
                   p->operator == TOKEN_INCREMENT ? "++" : "--", type_to_string(t));
        return NULL;
    }
    expr->node_type = t;
    return t;
}

// Go has no implicit conversion between two integer types, and type_compatible takes each
// pair. Without this check codegen converts the value: an int64 1000 arrives in an int8 as
// -24, and a uint8 200 in an int as -56.
int int_type_mismatch(TypeChecker* checker, ASTNode* value, const Type* type, Type* target) {
    if (!type || !target) { return 0; }
    if (target->kind == TYPE_NULLABLE) { target = target->data.nullable.base_type; }
    if (!type_is_integer(type) || !type_is_integer(target) || type->kind == target->kind) {
        return 0;
    }
    // `1 << n` and `k << n` take their type from the target (issue #582).
    int shift = untyped_const_adapt_shift(checker, value, target);
    if (shift == 0) { shift = untyped_const_adapt_named_shift(checker, value, target); }
    if (shift != 0) { return shift < 0 ? -1 : 0; }
    if (!untyped_const_is_int(checker, value)) { return 1; }
    return untyped_const_check_int_fits(checker, value, target) < 0 ? -1 : 0;
}

int value_assignable(TypeChecker* checker, ASTNode* value, const Type* type, Type* target) {
    const int mismatch = int_type_mismatch(checker, value, type, target);
    if (mismatch != 0) { return mismatch < 0 ? -1 : 0; }
    return type_compatible(type, target);
}

// The operands of `x op y` are two integers of different types, and no literal took the type
// of the other operand. Go refuses that. An untyped constant with a name or with a bitwise
// operator is a constant too: its value must fit, and it takes the type of the other operand.
// False after a message.
static bool agree_on_integer_type(TypeChecker* checker, ASTNode* left, ASTNode* right,
                                  Type** left_type, Type** right_type, Position pos) {
    const bool is_right_untyped = untyped_const_is_int(checker, right);
    const bool is_left_untyped = untyped_const_is_int(checker, left);
    if (is_left_untyped && is_right_untyped) {
        // The pair is an untyped constant too: the place that takes it judges its value.
        *left_type = untyped_const_pair_int(checker, left, right);
        *right_type = *left_type;
        return true;
    }
    if (is_right_untyped) {
        if (untyped_const_take_int(checker, right, *left_type) < 0) { return false; }
        *right_type = *left_type;
        return true;
    }
    if (is_left_untyped) {
        if (untyped_const_take_int(checker, left, *right_type) < 0) { return false; }
        *left_type = *right_type;
        return true;
    }
    type_error(checker, pos,
               "Invalid operation: mismatched types %s and %s (use an explicit conversion)",
               type_to_string(*left_type), type_to_string(*right_type));
    return false;
}

// Go rejects a CONSTANT negative shift count at compile time ("invalid
// negative shift count"); a runtime-value count panics instead (codegen's
// shneg guard). Returns 0 (and reports) iff the count folds to a constant
// that is negative when read as signed. Reading the folded uint64 as int64
// also catches counts >= 2^63 — Go rejects those too (as "shift count too
// large"); collapsing both onto this one diagnostic is deliberate v1 scope.
static int check_const_shift_count(TypeChecker* checker, ASTNode* count_expr,
                                   Position pos) {
    // `^z >> 63` for a `const z uint = 0` is 1, and the fold below reads it as -1.
    GooConstInt typed;
    if (goo_fold_typed_const_int(checker, count_expr, &typed) && typed.bits <= (uint64_t)INT64_MAX) {
        return 1;
    }
    uint64_t folded;
    if (goo_fold_const_int_ctx(checker, count_expr, &folded) &&
        (int64_t)folded < 0) {
        type_error(checker, pos, "invalid negative shift count: %lld",
                   (long long)(int64_t)folded);
        return 0;
    }
    return 1;
}

// `x op= e` also needs what `x op e` needs: an operator that the type of x has.
// `base_op` is TOKEN_UNKNOWN for a plain `=`, which has no such condition.
static bool check_compound_operator(TypeChecker* checker, TokenType base_op,
                                    Type* target_type, Type* value_type, Position pos) {
    switch (base_op) {
        case TOKEN_UNKNOWN:
            return true;
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_MULTIPLY:
        case TOKEN_DIVIDE:
        case TOKEN_MODULO:
            return type_check_arithmetic_op(checker, target_type, value_type, base_op, pos) != NULL;
        default:
            return type_check_bitwise_op(checker, target_type, value_type, pos) != NULL;
    }
}

// CHANGE-TOGETHER (task 2, checker/codegen hygiene): this function is the
// SOLE place that computes a binary expression's result type, and it is the
// SOLE place that RECORDS it, on `expr->node_type`, at each of its two
// successful returns (the `_ = rhs` short-circuit just below, and the
// switch-based exit at the bottom). That establishes the invariant codegen
// now relies on: after a successful checker pass, every AST_BINARY_EXPR
// carries its result type in `node_type` — codegen (operator_codegen.c,
// codegen_generate_binary_expr) reads that recording instead of re-invoking
// this function mid-codegen. If a new successful-return path is ever added
// here, it MUST set `expr->node_type` before returning, or codegen's
// NULL-recording check trips a loud "compiler bug" error instead of a
// silent misdispatch. A failing return (NULL) is exempt — codegen never
// reaches a node the checker rejected.
Type* type_check_binary_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_BINARY_EXPR) return NULL;

    BinaryExprNode* binary = (BinaryExprNode*)expr;

    // Blank identifier `_` as a plain-assignment target (F1): `_ = rhs`
    // discards the value. The LHS `_` is not a real variable, so type-checking
    // it as an expression would wrongly report "Undefined variable '_'".
    // Skip the LHS lookup, type-check the RHS for its side effects/validity,
    // and yield the RHS type as the assignment's result.
    if (binary->operator == TOKEN_ASSIGN &&
        binary->left && binary->left->type == AST_IDENTIFIER &&
        strcmp(((IdentifierNode*)binary->left)->name, "_") == 0) {
        Type* rhs_type = type_check_expression(checker, binary->right);
        if (!rhs_type) return NULL;
        if (rhs_type->kind == TYPE_VOID) {
            type_error(checker, binary->right ? binary->right->pos : expr->pos, "used as value");
            return NULL;
        }
        expr->node_type = rhs_type;  // records — see the invariant comment above
        return rhs_type;
    }

    Type* left_type = type_check_expression(checker, binary->left);
    Type* right_type = type_check_expression(checker, binary->right);

    if (!left_type || !right_type) return NULL;

    // P2.8 T4.2 (cascade suppression): an operand bound to a previously
    // failed declaration (see register_declared_names_after_failure) must
    // not spawn a SECOND diagnostic here — propagate the poison silently,
    // before any operator-specific check below gets a chance to reject it
    // (e.g. "Arithmetic operation requires numeric operands"). Single choke
    // point: type_check_arithmetic_op has exactly one caller, right here, so
    // guarding this entry covers every binary operator uniformly.
    if (type_is_poison(left_type) || type_is_poison(right_type)) {
        Type* poison = type_is_poison(left_type) ? left_type : right_type;
        expr->node_type = poison;
        return poison;
    }

    if (left_type->kind == TYPE_VOID) {
        type_error(checker, binary->left ? binary->left->pos : expr->pos, "used as value");
        return NULL;
    }
    if (right_type->kind == TYPE_VOID) {
        type_error(checker, binary->right ? binary->right->pos : expr->pos, "used as value");
        return NULL;
    }

    // Narrow integer-literal adaptation for binary ops: if exactly one operand
    // is an untyped integer literal and the other is a differently-sized integer,
    // retype the literal to the other operand's type. LLVM binary ops
    // require both operands to share a type, and codegen emits a retyped
    // literal at that width (see codegen_generate_literal). This is what lets
    // `x + 1`, `x & m` compute in uint64 rather than mixing widths.
    //
    // A shift is not one of these ops: the count has a type of its own, and the
    // left side takes its type from the context of the shift (issue #582).
    const bool is_shift = binary->operator == TOKEN_LSHIFT || binary->operator == TOKEN_RSHIFT
                          || binary->operator == TOKEN_LSHIFT_ASSIGN || binary->operator == TOKEN_RSHIFT_ASSIGN;
    if (!is_shift && type_is_integer(left_type) && type_is_integer(right_type) &&
        left_type->kind != right_type->kind) {
        // An operand adapts if it is untyped-integer-constant-rooted: a bare int
        // literal, a shift through to one (`1<<32`), or an arithmetic binop
        // through to two (`(1+2)<<32`). for_float_context=0: this is an
        // all-integer context, so shifts and /,% are all safe to adapt (see
        // untyped_const_is_int_rooted's doc comment). Adapt it to the other, sized
        // operand's type so both compute at the same width — this is what
        // stops `1<<32` in `x >= 1<<32` from overflowing an int32 shift to 0.
        // Two untyped constants are not one of these: agree_on_integer_type gives the pair
        // its type, and the literal in `Number + 'b'` does not take the type of the constant.
        const bool is_pair = untyped_const_is_int(checker, binary->left) &&
                             untyped_const_is_int(checker, binary->right);
        const bool left_adaptable = !is_pair && untyped_const_is_int_rooted(checker, binary->left, 0);
        const bool right_adaptable = !is_pair && untyped_const_is_int_rooted(checker, binary->right, 0);
        if (right_adaptable && !left_adaptable) {
            if (!untyped_const_adapt_int(checker, binary->right, left_type, 0, 1)) return NULL;
            right_type = left_type;
        } else if (left_adaptable && !right_adaptable) {
            if (!untyped_const_adapt_int(checker, binary->left, right_type, 0, 1)) return NULL;
            left_type = right_type;
        }
    }
    // A plain assignment has its own check, with its own message.
    if (!is_shift && (binary->operator != TOKEN_ASSIGN) &&
        type_is_integer(left_type) && type_is_integer(right_type) &&
        (left_type->kind != right_type->kind) &&
        !agree_on_integer_type(checker, binary->left, binary->right, &left_type, &right_type, expr->pos)) {
        return NULL;
    }

    // An untyped constant that meets a float takes the type of the float: `g * 2.0`
    // and `g * k` with a float32 g are float32. Two untyped constants of different
    // kinds, as in `ki + 0.5`, are a float64 together. A constant shift count has a
    // type of its own, and `%` has no float form: its own check reports the mix.
    //
    // This runs BEFORE the type of the result is computed, so that the checker and
    // codegen agree on it. An int VARIABLE that meets a float stays as it is, and
    // the check below refuses the mix.
    const bool left_float = untyped_const_float_of_context(left_type) != NULL;
    const bool right_float = untyped_const_float_of_context(right_type) != NULL;
    if (!is_shift && binary->operator != TOKEN_MODULO && (left_float || right_float)) {
        const bool left_constant = untyped_const_is_for_float(checker, binary->left, left_type, right_type);
        const bool right_constant = untyped_const_is_for_float(checker, binary->right, right_type, left_type);
        if (left_constant && right_float && (!right_constant || type_is_integer(left_type))) {
            left_type = untyped_const_to_float(checker, binary->left, left_type, right_type);
        } else if (right_constant && left_float && (!left_constant || type_is_integer(right_type))) {
            right_type = untyped_const_to_float(checker, binary->right, right_type, left_type);
        }
        if (!left_type || !right_type) { return NULL; }
    }

    // Cross-kind mix that did NOT adapt above: an int VARIABLE or an int
    // constant with a type meets a float (`x + g`, `(k / 2) * g` with
    // `const k int = 5`). Go refuses it ("mismatched types"), and codegen has no
    // instruction for it (`mul i64 0, float %g`). type_check_arithmetic_op
    // reports none, and type_check_comparison_op reports a comparison. Only
    // arithmetic operators are gated here: assignment ops keep their own
    // type_check_assignment_op/type_compatible path (int->float assignment stays
    // permitted, codegen coerces), and bitwise/shift/logical ops already reject
    // non-integer/non-bool operands in their own checks.
    if ((type_is_integer(left_type) && type_is_float(right_type)) ||
        (type_is_float(left_type) && type_is_integer(right_type))) {
        switch (binary->operator) {
            case TOKEN_PLUS:
            case TOKEN_MINUS:
            case TOKEN_MULTIPLY:
            case TOKEN_DIVIDE:
            case TOKEN_MODULO:
                type_error(checker, expr->pos,
                          "Invalid operation: mismatched types %s and %s "
                          "(no implicit int/float conversion; use an explicit conversion)",
                          type_to_string(left_type), type_to_string(right_type));
                return NULL;
            default:
                break; // other operators keep their own checks below
        }
    }

    Type* result_type = NULL;
    
    switch (binary->operator) {
        // Arithmetic operators
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_MULTIPLY:
            result_type = type_check_arithmetic_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
        case TOKEN_DIVIDE:
        case TOKEN_MODULO:
            if (untyped_const_is_zero(checker, binary->right)) {
                type_error(checker, expr->pos, "division by zero");
                return NULL;
            }
            result_type = type_check_arithmetic_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
            
        // Comparison operators
        case TOKEN_EQ:
        case TOKEN_NE:
        case TOKEN_LT:
        case TOKEN_LE:
        case TOKEN_GT:
        case TOKEN_GE:
            if (!type_check_parameter_comparison(checker, left_type, right_type, binary->operator, expr->pos)) {
                return NULL;
            }
            result_type = type_check_comparison(checker, left_type, right_type, binary->operator, expr->pos);
            break;
            
        // Logical operators
        case TOKEN_AND:
        case TOKEN_OR:
            result_type = type_check_logical_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
            
        // Bitwise operators
        case TOKEN_BIT_AND:
        case TOKEN_AND_NOT:   // &^  (bit-clear: a & ~b)
        case TOKEN_BIT_OR:
        case TOKEN_BIT_XOR:
            result_type = type_check_bitwise_op(checker, left_type, right_type, expr->pos);
            break;

        // Shift operators: same bitwise checks as above, plus a compile-time
        // reject on a constant-folded negative count (Go: "invalid negative
        // shift count") — scoped to ONLY these two cases, not the shared
        // bitwise body above, since `binary->right` means "shift count" here
        // but "ordinary RHS operand" for &/&^/|/^ (a negative-when-signed
        // fold there, e.g. an all-ones mask constant, is not a shift count
        // and must not be rejected as one).
        case TOKEN_LSHIFT:
        case TOKEN_RSHIFT:
            if (!check_const_shift_count(checker, binary->right, expr->pos)) {
                result_type = NULL;
                break;
            }
            result_type = type_check_bitwise_op(checker, left_type, right_type, expr->pos);
            break;
            
        // Assignment operators
        // Plain and compound assignment. A compound assign `x op= e` is checked
        // like `x = e` (target addressable, e compatible with the target's
        // type); codegen lowers it to `x = x op e`. The narrow literal
        // adaptation above already retyped an int literal RHS to the target.
        case TOKEN_ASSIGN:
        case TOKEN_PLUS_ASSIGN:
        case TOKEN_MINUS_ASSIGN:
        case TOKEN_MUL_ASSIGN:
        case TOKEN_DIV_ASSIGN:
        case TOKEN_MOD_ASSIGN:
        case TOKEN_AND_ASSIGN:
        case TOKEN_OR_ASSIGN:
        case TOKEN_XOR_ASSIGN:
        case TOKEN_LSHIFT_ASSIGN:
        case TOKEN_RSHIFT_ASSIGN:
        case TOKEN_AND_NOT_ASSIGN:
            if ((binary->operator == TOKEN_DIV_ASSIGN || binary->operator == TOKEN_MOD_ASSIGN) &&
                untyped_const_is_zero(checker, binary->right)) {
                type_error(checker, expr->pos, "division by zero");
                result_type = NULL;
                break;
            }
            if ((binary->operator == TOKEN_LSHIFT_ASSIGN || binary->operator == TOKEN_RSHIFT_ASSIGN) &&
                !check_const_shift_count(checker, binary->right, expr->pos)) {
                result_type = NULL;
                break;
            }
            // Arc 7 (n): const-IDENT-bearing constant RHS representability.
            // The pre-switch literal adaptation range-checks literal-rooted
            // RHS shapes (`v = 300` into int8 rejects there), but a const
            // identifier is not rooted, so `v = a` / `v = a + 100` /
            // `s.x = a` fell through to type_check_assignment_op, which took
            // each integer then, and codegen truncated the store. Judge the FOLDED
            // value against the assignment target via the shared core
            // (untyped_const_check_int_fits) — left_type is the field/element
            // type for selector/index targets, so those are covered by the
            // same call. Compound arithmetic assigns convert the constant
            // to the target's type first (Go semantics), so the same rule
            // applies; SHIFT-assigns are excluded — their RHS is a shift
            // COUNT (validated above), not a value converting to the
            // target's type. The rooted guard keeps literal shapes on the
            // pre-switch adapter's path (disjoint, bit-for-bit unchanged).
            if (binary->operator != TOKEN_LSHIFT_ASSIGN &&
                binary->operator != TOKEN_RSHIFT_ASSIGN &&
                !untyped_const_is_int_rooted(checker, binary->right, 0) &&
                untyped_const_check_int_fits(checker, binary->right, left_type) < 0) {
                result_type = NULL;
                break;
            }
            // The count of `x <<= n` has a type of its own, and it does not go into x.
            result_type = type_check_assignment_op(checker, binary->left, left_type,
                                                   (is_shift && type_is_integer(right_type)) ? left_type : right_type,
                                                   binary->right, expr->pos);
            if (result_type &&
                !check_compound_operator(checker, token_compound_base(binary->operator),
                                         left_type, right_type, expr->pos)) {
                result_type = NULL;
            }
            break;
            
        // Channel send operator
        case TOKEN_ARROW:  // ch <- value
            // Fix 2 (comptime-param functions are not first-class values):
            // `ch <- fill` transports fill's VALUE to a receiver with no
            // func_decl_node to check a later call against — the same alias
            // bypass as assignment. type_check_channel_send_op sees only
            // TYPES, so the expression-carrying gate lives here (the
            // select-statement send comm has its own sibling gate in
            // type_check_select_stmt).
            if (!reject_comptime_function_value(checker, binary->right, right_type,
                                                expr->pos, "sent on a channel")) {
                return NULL;
            }
            result_type = type_check_channel_send_op(checker, left_type, right_type, binary->right, expr->pos);
            break;
            
        default:
            type_error(checker, expr->pos, "Unknown binary operator");
            return NULL;
    }

    // Records — see the invariant comment at this function's top. This is
    // the exit every arithmetic/comparison/logical/bitwise/assignment/
    // channel-send case above falls through to (each sets `result_type` and
    // `break`s); `result_type` may legitimately be NULL here if the helper
    // it called already emitted a type_error, which correctly propagates as
    // an unset (NULL) node_type — codegen never reaches a rejected node.
    if (result_type) { result_type = untyped_const_settle_rune(checker, expr, result_type); }
    expr->node_type = result_type;
    return result_type;
}

Type* type_check_unary_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_UNARY_EXPR) return NULL;
    
    UnaryExprNode* unary = (UnaryExprNode*)expr;
    Type* operand_type = type_check_expression(checker, unary->operand);

    if (!operand_type) return NULL;

    // P2.8 FIX F1 (cascade-suppression completeness): an operand bound to a
    // previously failed declaration (see register_declared_names_after_
    // failure) must not spawn a SECOND diagnostic here — propagate the
    // poison silently, before any operator-specific check below gets a
    // chance to reject it (numeric, boolean, integer, dereference, ...).
    // Single choke point, mirroring type_check_binary_expr's guard: every
    // unary operator's operand check lives in the switch below, so guarding
    // this one entry covers all of them uniformly.
    if (type_is_poison(operand_type)) {
        expr->node_type = operand_type;
        return operand_type;
    }

    if (operand_type->kind == TYPE_VOID) {
        type_error(checker, unary->operand ? unary->operand->pos : expr->pos, "used as value");
        return NULL;
    }

    Type* result_type = NULL;

    switch (unary->operator) {
        case TOKEN_MINUS:
        case TOKEN_PLUS:
            if (!type_is_numeric(operand_type)) {
                type_error(checker, expr->pos, 
                          "Unary %s requires numeric type, got %s",
                          (unary->operator == TOKEN_MINUS) ? "-" : "+",
                          type_to_string(operand_type));
                return NULL;
            }
            result_type = operand_type;
            break;
            
        case TOKEN_NOT:
            if (operand_type->kind != TYPE_BOOL) {
                type_error(checker, expr->pos, 
                          "Logical not requires boolean type, got %s",
                          type_to_string(operand_type));
                return NULL;
            }
            result_type = operand_type;
            break;
            
        case TOKEN_BIT_NOT:   // ~x
        case TOKEN_BIT_XOR:   // ^x  (Go bitwise complement; same token as binary XOR)
            if (!type_is_integer(operand_type)) {
                type_error(checker, expr->pos,
                          "Bitwise not requires integer type, got %s",
                          type_to_string(operand_type));
                return NULL;
            }
            result_type = operand_type;
            break;
            
        case TOKEN_BIT_AND:  // & - take reference/borrow
            // Go semantics: map values are not addressable — &m[k] is illegal.
            // (The runtime slot may hold a heap box, but exposing it would
            // alias storage that overwrite replaces silently.) operand_type
            // above is the map's VALUE type (int, P, ...); re-derive the
            // INDEX EXPRESSION's base type via its already-stamped node_type
            // (type_check_expression on unary->operand, above, recursed into
            // ix->expr and stamped it) to see whether the base is a map.
            if (unary->operand->type == AST_INDEX_EXPR) {
                IndexExprNode* ix = (IndexExprNode*)unary->operand;
                if (ix->expr && ix->expr->node_type && ix->expr->node_type->kind == TYPE_MAP) {
                    type_error(checker, expr->pos,
                              "cannot take the address of a map value "
                              "(map values are not addressable)");
                    return NULL;
                }
            }
            // Go allows & on any composite literal; Goo supports only the
            // struct case (heap-allocated by codegen). Reject the other
            // literal kinds here with a specific error — without this they
            // pass typecheck (this arm makes a pointer to ANY operand) and die in
            // codegen with the unhelpful "Cannot take address of non-lvalue".
            if (unary->operand->type == AST_SLICE_EXPR ||
                unary->operand->type == AST_ARRAY_LITERAL ||
                unary->operand->type == AST_PAREN_EXPR) {
                // AST_PAREN_EXPR is the map-literal tag (grouping parens
                // parse as identity and never produce a node — ast.h:638).
                const char* kind = unary->operand->type == AST_SLICE_EXPR ? "slice"
                                 : unary->operand->type == AST_ARRAY_LITERAL ? "array"
                                 : "map";
                type_error(checker, expr->pos,
                          "cannot take the address of a %s literal (only struct literals are supported)",
                          kind);
                return NULL;
            }
            if (unary->operand->type == AST_STRUCT_LITERAL &&
                operand_type->kind != TYPE_STRUCT) {
                // A named-slice/array composite literal parses as
                // AST_STRUCT_LITERAL and resolves to its underlying kind —
                // it must not reach the struct-only codegen path.
                // type_to_string can hand back a NULL name for unnamed
                // types (e.g. an enum-variant literal) — %s on NULL is UB.
                const char* tn = type_to_string(operand_type);
                type_error(checker, expr->pos,
                          "cannot take the address of a %s composite literal (only struct literals are supported)",
                          tn ? tn : "non-struct");
                return NULL;
            }
            // Check if we can borrow this value
            if (unary->operand->type == AST_IDENTIFIER) {
                IdentifierNode* ident = (IdentifierNode*)unary->operand;
                Variable* var = type_checker_lookup_variable(checker, ident->name);
                if (var) {
                    // Check if variable is moved
                    if (var->is_moved) {
                        type_error(checker, expr->pos,
                                  "Cannot borrow moved variable '%s'", ident->name);
                        return NULL;
                    }
                    // Mark as borrowed
                    var->is_borrowed = 1;
                    var->borrow_count++;
                }
            }
            // Address-of yields a pointer. (A borrow/reference type has no LLVM
            // mapping and the codegen + deref paths reason in TYPE_POINTER, so
            // produce a pointer here to keep typecheck and codegen in agreement.)
            result_type = type_pointer(operand_type);
            break;
            
        case TOKEN_MULTIPLY:  // * - dereference
            if (operand_type->kind == TYPE_POINTER) {
                result_type = operand_type->data.pointer.pointee_type;
            } else if (operand_type->kind == TYPE_REFERENCE) {
                result_type = operand_type->data.reference.referenced_type;
            } else {
                type_error(checker, expr->pos,
                          "Cannot dereference non-pointer/reference type %s",
                          type_to_string(operand_type));
                return NULL;
            }
            break;
            
        case TOKEN_ARROW:  // <-ch (channel receive)
            result_type = type_check_channel_receive_op(checker, operand_type, expr->pos);
            break;
            
        default:
            type_error(checker, expr->pos, "Unknown unary operator");
            return NULL;
    }

    if (result_type) { result_type = untyped_const_settle_rune(checker, expr, result_type); }
    expr->node_type = result_type;
    return result_type;
}

Type* type_check_assignment_op(TypeChecker* checker, ASTNode* target, Type* target_type, Type* value_type, ASTNode* value_expr, Position pos) {
    if (!checker || !target || !target_type || !value_type) return NULL;

    if (value_type->kind == TYPE_VOID) {
        type_error(checker, value_expr ? value_expr->pos : pos, "used as value");
        return NULL;
    }

    // Fix 2 (comptime-param functions are not first-class values): `f = fill`
    // (f a func-typed variable) would rebind f to a Variable with no
    // func_decl_node — the SAME silent bypass untyped_const_adapt_initializer's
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

    const int assignable = value_assignable(checker, value_expr, value_type, target_type);
    if (assignable < 0) { return NULL; }
    if (assignable == 0) {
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
