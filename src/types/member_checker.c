// Checks the forms that take a part of a value or package: selector, index and
// slice expression.
#include "init_order.h"
#include "types.h"
#include "embedding.h"
#include "src/types/const_fold.h"
#include "src/types/untyped_const.h"
#include "shim_signatures.h"  // P4.1: declarative stdlib-shim call signatures
#include "src/types/expression_checker_internal.h"
#include <stdlib.h>
#include <string.h>

// The array type when `type` is a pointer to an array, else NULL.
static const Type* pointed_array(const Type* type) {
    if (type->kind != TYPE_POINTER) { return NULL; }
    const Type* pointee = type->data.pointer.pointee_type;
    return (pointee && (pointee->kind == TYPE_ARRAY)) ? pointee : NULL;
}

// `op operand`, a node that the checker adds, with its type already known.
static ASTNode* typed_unary(TokenType op, ASTNode* operand, Type* type) {
    ASTNode* node = (ASTNode*)ast_unary_expr_new(op, operand, operand->pos);
    node->node_type = type;
    return node;
}

Type* type_check_index_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_INDEX_EXPR) return NULL;
    
    IndexExprNode* index = (IndexExprNode*)expr;
    
    Type* expr_type = type_check_expression(checker, index->expr);
    Type* index_type = type_check_expression(checker, index->index);
    
    if (!expr_type || !index_type) return NULL;

    if (expr_type->kind == TYPE_VOID) {
        type_error(checker, index->expr->pos, "used as value");
        return NULL;
    }
    if (index_type->kind == TYPE_VOID) {
        type_error(checker, index->index->pos, "used as value");
        return NULL;
    }
    
    // Check index type — integer for array/slice/string; a map's key can be
    // any of its admitted key kinds (string, integer, bool, char, pointer —
    // see the AST_MAP_TYPE comparability gate), so map indexing skips this
    // integer requirement and is checked against its own key type in the
    // switch below instead.
    if (expr_type->kind != TYPE_MAP && !type_is_integer(index_type)) {
        type_error(checker, index->index->pos,
                  "Array index must be integer, got %s", type_to_string(index_type));
        return NULL;
    }
    
    // `p[i]` for a pointer to an array is `(*p)[i]` in Go. The rewrite leaves each
    // later pass with a form that it knows.
    if (pointed_array(expr_type)) {
        expr_type = expr_type->data.pointer.pointee_type;
        index->expr = typed_unary(TOKEN_MULTIPLY, index->expr, expr_type);
    }

    Type* element_type = NULL;
    
    switch (expr_type->kind) {
        case TYPE_ARRAY: {
            element_type = expr_type->data.array.element_type;
            // Go rejects a CONSTANT out-of-bounds array index at COMPILE time
            // (`arr[5]` on a [3]int is "index 5 out of bounds [0:3]"; a negative
            // constant folds to a huge unsigned value and so also fails). Fold a
            // constant index and check it against the static length; a
            // non-constant index falls through to the runtime bounds check
            // (goo_bounds_check) instead.
            uint64_t ci;
            if (goo_fold_const_int_ctx(checker, index->index, &ci)) {
                if ((int64_t)ci < 0) {
                    type_error(checker, index->index->pos,
                               "array index %lld must not be negative", (long long)ci);
                    return NULL;
                }
                // Fix round 4: a comptime-length array's `length` here is
                // the TEMPLATE placeholder — validating a const index
                // against it falsely rejected `buf[3]` on `[n]int` with
                // "out of bounds [0:1]", a bound the user never wrote.
                // Defer the upper-bound check to instance time (the codegen
                // index paths re-check against the instance's re-derived
                // REAL length and hard-fail a genuine violation); ordinary
                // arrays (comptime_length == 0) keep this check unchanged.
                // The negative-index rejection above stays unconditional —
                // invalid at every instance.
                if (!expr_type->data.array.comptime_length &&
                    ci >= (uint64_t)expr_type->data.array.length) {
                    type_error(checker, index->index->pos,
                               "array index %llu out of bounds [0:%zu]",
                               (unsigned long long)ci, expr_type->data.array.length);
                    return NULL;
                }
            }
            break;
        }
        case TYPE_SLICE:
            element_type = expr_type->data.slice.element_type;
            break;
        case TYPE_MAP: {
            // For maps, check if index type is compatible with key type. An
            // interface-typed key (Task 2, interface-typed map keys) accepts
            // any concrete implementer (boxed at codegen via
            // codegen_box_map_key_if_needed) — plain type_compatible rejects
            // a concrete implementer outright (it isn't the interface type
            // itself), so route interface-typed keys through
            // check_interface_assign instead, mirroring the map-literal
            // value check above (and this function's own key check). This
            // is the single type-check choke point for `m[k]` reads AND
            // `m[k] = v` assignments (the assignment's LHS is type-checked
            // as this same index expression) and comma-ok reads.
            Type* want_key = expr_type->data.map.key_type;
            if (want_key->kind == TYPE_INTERFACE) {
                if (!check_interface_assign(checker, index_type, want_key, index->index->pos)) {
                    return NULL;
                }
            } else {
                // Arc 9 (i): gate constant keys against the declared key
                // width — `m[300]` (read, write, or comma-ok; this arm is
                // the single choke point for all three) on a map[int8]int
                // must reject like Go instead of passing the raw folded
                // i64 to the runtime, where it can never equal any key
                // that is genuinely in the int8 domain. Literal-rooted
                // shapes adapt (stamping the key to the declared width —
                // codegen widens it back by signedness, exactly); const
                // identifiers are judged by the shared representability
                // core. Non-constant keys keep the plain compatibility
                // check — a typed narrow variable is in-domain by
                // construction.
                if (type_is_integer(want_key)) {
                    if (untyped_const_is_int_rooted(checker, index->index, 0)) {
                        if (!untyped_const_adapt_int(checker, index->index,
                                                       want_key, 0, 1))
                            return NULL;
                        index_type = want_key;
                    } else if (untyped_const_check_int_fits(checker, index->index,
                                                         want_key) < 0) {
                        return NULL;
                    }
                }
                const int assignable = value_assignable(checker, index->index, index_type, want_key);
                if (assignable == 0) {
                    type_error(checker, index->index->pos,
                              "Map key type mismatch: expected %s, got %s",
                              type_to_string(want_key),
                              type_to_string(index_type));
                }
                if (assignable <= 0) { return NULL; }
            }
            element_type = expr_type->data.map.value_type;
            break;
        }
        case TYPE_STRING:
            // Go: s[i] yields the i-th byte (type byte == uint8). The result
            // is a value, not an addressable lvalue — strings are immutable, so
            // `s[i] = x` is rejected separately in the assignment checker. The
            // matching codegen lives in codegen_generate_index_expr (TYPE_STRING).
            element_type = type_checker_get_builtin(checker, TYPE_UINT8);
            break;
        default:
            type_error(checker, index->expr->pos, 
                      "Cannot index type %s", type_to_string(expr_type));
            return NULL;
    }
    
    expr->node_type = element_type;
    return element_type;
}

// True when `expr`, already checked, names storage that stays valid after the
// expression, so Go permits `&expr`. A map value can move, and the result of a
// call is a temporary.
static bool names_storage(const ASTNode* expr) {
    while (expr) {
        const ASTNode* base = NULL;
        if (expr->type == AST_IDENTIFIER) {
            return true;
        } else if (expr->type == AST_UNARY_EXPR) {
            return ((const UnaryExprNode*)expr)->operator == TOKEN_MULTIPLY;
        } else if (expr->type == AST_SELECTOR_EXPR) {
            base = ((const SelectorExprNode*)expr)->expr;
            if (base->node_type && (base->node_type->kind == TYPE_POINTER)) { return true; }
        } else if (expr->type == AST_INDEX_EXPR) {
            base = ((const IndexExprNode*)expr)->expr;
            if (!base->node_type || (base->node_type->kind == TYPE_MAP)) { return false; }
            if (base->node_type->kind == TYPE_SLICE) { return true; }
        } else {
            return false;
        }
        expr = base;
    }
    return false;
}

// True in the body of a function with a comptime parameter. The checker reads such a
// body one time, before any call gives the parameter its value.
static bool in_comptime_body(const TypeChecker* checker) {
    for (const Scope* scope = checker->current_scope; scope; scope = scope->parent) {
        for (const Variable* var = scope->variables; var; var = var->next) {
            const ASTNode* decl = var->decl_node;
            if (decl && (decl->type == AST_VAR_DECL) && ((const VarDeclNode*)decl)->is_comptime_param) {
                return true;
            }
        }
    }
    return false;
}

// Go refuses a constant bound of an array slice that is negative, above the length
// or out of order. False after an error. The bounds check of the generated code judges
// what is not known here: the length of a comptime array, and in a comptime body each
// name, because a constant there can depend on the parameter (`const k = n - 1`).
static bool check_const_array_bounds(TypeChecker* checker, const SliceIndexExprNode* slice,
                                     const Type* array) {
    ASTNode* const bounds[] = {slice->low, slice->high};
    const uint64_t length = array->data.array.length;
    GooConstInt values[] = {{0, GOO_CONST_NONNEG}, {length, GOO_CONST_NONNEG}};
    bool known[] = {true, false};
    TypeChecker* const names = in_comptime_body(checker) ? NULL : checker;
    for (size_t i = 0; i < 2U; i++) {
        if (!bounds[i]) { continue; }
        known[i] = goo_fold_const_int_signed(names, bounds[i], &values[i]) != 0;
        if (!known[i]) { continue; }
        if (values[i].sign == GOO_CONST_SIGN_UNKNOWN) {
            type_error(checker, bounds[i]->pos, "slice bound is a constant that needs more than 64 bits");
            return false;
        }
        if (values[i].sign == GOO_CONST_NEG) {
            type_error(checker, bounds[i]->pos, "slice bound %lld must not be negative",
                       (long long)values[i].bits);
            return false;
        }
        if (!array->data.array.comptime_length && (values[i].bits > length)) {
            type_error(checker, bounds[i]->pos, "slice bound %llu out of range for an array of length %zu",
                       (unsigned long long)values[i].bits, array->data.array.length);
            return false;
        }
    }
    if (known[0] && known[1] && (values[0].bits > values[1].bits)) {
        type_error(checker, slice->high->pos, "invalid slice bounds: %llu is less than %llu",
                   (unsigned long long)values[1].bits, (unsigned long long)values[0].bits);
        return false;
    }
    return true;
}

// F5: `base[low:high]` slice/substring. A substring is a string and a reslice is
// the same slice type. A slice of an array shares the memory of the array, and Go
// defines `a[low:high]` as a slice of `&a`. The rewrite says so in the tree, so each
// pass that decides how long `a` lives sees its address taken.
Type* type_check_slice_index_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SLICE_INDEX_EXPR) return NULL;

    SliceIndexExprNode* slice = (SliceIndexExprNode*)expr;

    Type* base_type = type_check_expression(checker, slice->expr);
    if (!base_type) return NULL;
    if (base_type->kind == TYPE_VOID) {
        type_error(checker, slice->expr->pos, "used as value");
        return NULL;
    }

    // Bounds are optional (open-ended slices `s[low:]`, `s[:high]`, `s[:]`);
    // codegen defaults an omitted low to 0 and an omitted high to len.
    if (slice->low) {
        Type* low_type = type_check_expression(checker, slice->low);
        if (!low_type) return NULL;
        if (low_type->kind == TYPE_VOID) {
            type_error(checker, slice->low->pos, "used as value");
            return NULL;
        }
        if (!type_is_integer(low_type)) {
            type_error(checker, slice->low->pos,
                       "Slice low bound must be integer, got %s", type_to_string(low_type));
            return NULL;
        }
    }
    if (slice->high) {
        Type* high_type = type_check_expression(checker, slice->high);
        if (!high_type) return NULL;
        if (high_type->kind == TYPE_VOID) {
            type_error(checker, slice->high->pos, "used as value");
            return NULL;
        }
        if (!type_is_integer(high_type)) {
            type_error(checker, slice->high->pos,
                       "Slice high bound must be integer, got %s", type_to_string(high_type));
            return NULL;
        }
    }

    if ((base_type->kind == TYPE_STRING) || (base_type->kind == TYPE_SLICE)) {
        expr->node_type = base_type;
        return base_type;
    }
    if (base_type->kind == TYPE_ARRAY) {
        if (!names_storage(slice->expr)) {
            type_error(checker, slice->expr->pos,
                       "cannot slice an array that is not in a variable (type %s)",
                       type_to_string(base_type));
            return NULL;
        }
        base_type = type_pointer(base_type);
        slice->expr = typed_unary(TOKEN_BIT_AND, slice->expr, base_type);
    }
    const Type* array = pointed_array(base_type);
    if (!array) {
        type_error(checker, slice->expr->pos,
                   "Cannot slice type %s (only a string, a slice, an array or a pointer to an array)",
                   type_to_string(base_type));
        return NULL;
    }
    if (!check_const_array_bounds(checker, slice, array)) { return NULL; }
    Type* element = array->data.array.element_type;
    expr->node_type = type_slice(element);
    return expr->node_type;
}

// `*os.File`, with the File of goostd/os/file.go. A second File type would not be the
// same type for codegen, which knows a struct by the address of its Type. NULL is for a
// package os without its source.
static Type* os_file_pointer_type(TypeChecker* checker) {
    Package* os_pkg = type_checker_find_package(checker, "os");
    if (!os_pkg || !os_pkg->exports) return NULL;
    Variable* fv = scope_lookup_variable(os_pkg->exports, "File");
    if (!fv || !fv->type) return NULL;
    return type_pointer(fv->type);
}

static Type* stdlib_package_lookup(TypeChecker* checker,
                                   const char* package,
                                   const char* name) {
    if (!checker || !package || !name) return NULL;

    // os.Args -> []string. A package VALUE member, not a call — mirrors
    // math.Pi below (no type_function wrapper). Real argv is captured
    // once at process entry (codegen's is_entry_main prologue calling
    // goo_os_args_init); argv[0] is always present for a real process,
    // so len(os.Args) >= 1 always holds even with no extra args.
    if (strcmp(package, "os") == 0 && strcmp(name, "Args") == 0) {
        Type* string_t = type_checker_get_builtin(checker, TYPE_STRING);
        return type_slice(string_t);
    }

    // os.Stdout / os.Stderr -> *os.File. Package VALUE members, like os.Args.
    // Written as two separate arms, not one combined condition, because
    // check_stdlib_coverage.sh extracts value members by pattern-matching the
    // one-package-one-name shape of the comparisons below. A combined
    // `(name == "Stdout" || name == "Stderr")` compiles identically and is
    // INVISIBLE to that extractor, which would leave both symbols ungated
    // while the gate still reported PASS.
    //
    // Do not spell that extractor pattern out literally anywhere in this file:
    // the extractor greps the SOURCE, so a comment quoting the shape is
    // matched as if it were a real arm and invents a phantom symbol.
    if (strcmp(package, "os") == 0 && strcmp(name, "Stdout") == 0) {
        return os_file_pointer_type(checker);
    }
    if (strcmp(package, "os") == 0 && strcmp(name, "Stderr") == 0) {
        return os_file_pointer_type(checker);
    }

    // math.Pi -> float64. A package VALUE member, not a call — the
    // returned type is the value's type, no type_function wrapper.
    double math_value = 0.0;
    if (strcmp(package, "math") == 0 && goo_math_const(name, &math_value)) {
        return type_checker_get_builtin(checker, TYPE_FLOAT64);
    }

    if (shim_error_value_symbol(package, name)) {
        return type_checker_error_type(checker);
    }

    return shim_signature_lookup(checker, package, name);
}

// For the escape analyses, which see no scope. Codegen checks a generic body again for each
// instance, and `x.m` can then be a method of another type. No declaration is right for all
// of them, so a second answer that differs from the first gives NULL.
static void record_func_decl(SelectorExprNode* selector, const Variable* function) {
    const bool checked_before = selector->base.node_type != NULL;
    const bool changed = checked_before && selector->func_decl != function->func_decl_node;
    selector->func_decl = changed ? NULL : function->func_decl_node;
}

// Struct embedding desugar: rewrite `o.X` into `(o.Hop1.Hop2).X` in place, so
// every downstream consumer (lvalue addressing, method receiver auto-address,
// pointer auto-deref) sees only constructs that already ship. Promotion in Go
// is DEFINED as this sugar — the rewrite is the spec, executed.
static ASTNode* embed_wrap_base(ASTNode* base, const EmbedResult* r, Position pos) {
    for (size_t i = 0; i < r->len; i++) {
        SelectorExprNode* s = (SelectorExprNode*)xmalloc(sizeof(SelectorExprNode));
        s->base.type = AST_SELECTOR_EXPR;
        s->base.pos = pos;
        s->base.node_type = NULL;
        s->base.next = NULL;
        s->base.tail = NULL;
        s->expr = base;
        s->selector = xstrdup(r->path[i]);
        s->constant = NULL;
        s->package_path = NULL;
        s->func_decl = NULL;
        base = (ASTNode*)s;
    }
    return base;
}

// P3.6 (method values): type_strip_receiver builds the func type a method
// selector yields in VALUE position. It lived here as a static until codegen
// became a second consumer, and now lives in types.c — see include/types.h
// for the contract and the reason for the move.

// The type of `pkg.Name`, or NULL after a message. A package with source has a Package
// whose `exports` scope holds copies of its A-Z symbols with their real signatures, so
// these come first. The table of the shims is for the names that have no source.
static Type* package_member_type(TypeChecker* checker, SelectorExprNode* selector, bool is_callee) {
    const char* name = selector->selector;
    const Position pos = selector->base.pos;
    Package* package = type_checker_selector_package(checker, selector);
    if (package) {
        const Variable* exp = scope_lookup_variable(package->exports, name);
        if (exp && exp->type && exp->type->kind == TYPE_FUNCTION && exp->type->data.function.extern_decl) {
            type_error(checker, pos, "extern \"C\": '%s' can only be called", name);
            return NULL;
        }
        if (exp && exp->is_generic && !is_callee && !checker->in_codegen) {
            type_error(checker, pos, "generic function '%s' can only be called (not supported yet as a value)", name);
            return NULL;
        }
        if (exp && exp->type) {
            record_func_decl(selector, exp);
            return exp->type;
        }
        // The table of the shims goes by import path, so `import f "fmt"` and a user
        // package with the name `fmt` both find the correct function.
        // A name with a small letter is for the Goo source of that package only.
        const bool visible = name_is_exported(name) || (package == checker->current_package) || checker->in_codegen;
        Type* shim = visible ? stdlib_package_lookup(checker, package->import_path, name) : NULL;
        if (shim) {
            return shim;
        }
    }
    type_error(checker, pos, "Package '%s' has no member '%s'", ((IdentifierNode*)selector->expr)->name, name);
    return NULL;
}

Type* type_check_selector_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SELECTOR_EXPR) return NULL;

    SelectorExprNode* selector = (SelectorExprNode*)expr;
    if (!checker->in_codegen) {
        selector->package_path = NULL;   // this check of the node decides
    }

    // P3.6 (method values): capture-and-clear the call-position flag the
    // caller (type_check_call_expr) set for us, immediately. Cleared before
    // the recursive base-expression check just below (selector->expr —
    // e.g. `c` in `c.get` — is never itself a call callee) so that check
    // can't inherit it; restored around the embedding re-invocation further
    // down (this function calling itself after embed_wrap_base rewrites the
    // AST), which resolves this SAME logical selector post-rewrite and must
    // see the original call-position verdict again.
    int is_call_callee = checker->selector_call_position;
    checker->selector_call_position = 0;

    Type* expr_type = type_check_expression(checker, selector->expr);
    if (!expr_type) return NULL;

    if (expr_type->kind == TYPE_VOID) {
        type_error(checker, selector->expr->pos, "used as value");
        return NULL;
    }

    // P2.8 FIX F1 (cascade-suppression completeness): a poisoned base
    // expression (bound to a previously failed declaration — see
    // register_declared_names_after_failure) must not spawn a SECOND
    // diagnostic here. Single choke point, mirroring type_check_binary_
    // expr's guard: every struct/package/interface resolution below falls
    // through to "Selector on non-struct, non-package type" on a mismatch,
    // so guarding this one entry (e.g. a poisoned composite-literal
    // variable's `.field` access) covers all of them uniformly.
    if (type_is_poison(expr_type)) {
        expr->node_type = expr_type;
        return expr_type;
    }

    if (expr_type->kind == TYPE_PACKAGE && selector->expr->type == AST_IDENTIFIER) {
        Type* member = package_member_type(checker, selector, is_call_callee);
        if (member) {
            expr->node_type = member;
        }
        return member;
    }

    // Struct field access (also covers *Struct via the codegen layer
    // which dereferences pointers automatically). Walk the fields of
    // the resolved struct Type until we find a matching name.
    Type* struct_type = expr_type;
    if (struct_type->kind == TYPE_POINTER &&
        struct_type->data.pointer.pointee_type &&
        struct_type->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        struct_type = struct_type->data.pointer.pointee_type;
    }
    if (struct_type->kind == TYPE_STRUCT) {
        for (size_t i = 0; i < struct_type->data.struct_type.field_count; i++) {
            StructField* f = &struct_type->data.struct_type.fields[i];
            if (f->name && strcmp(f->name, selector->selector) == 0) {
                expr->node_type = f->type;
                return f->type;
            }
        }
        // Not a field — try a method `T__selector`. Methods are registered
        // as ordinary functions under their mangled name, so a plain
        // variable lookup resolves them. Returns the method's function type;
        // the call expression then yields its return type.
        const char* tn = type_receiver_name(struct_type);
        if (tn) {
            char* mangled = type_method_mangled_name(tn, selector->selector);
            // P4.3: struct_type may be a package-owned receiver type (e.g.
            // shapes.Point) — its method Variable is never in main's own
            // scope chain; see type_checker_lookup_method's doc comment.
            Variable* m = mangled
                ? type_checker_lookup_method(checker, struct_type, selector->selector, mangled)
                : NULL;
            free(mangled);
            if (m && m->type && m->type->kind == TYPE_FUNCTION) {
                init_order_use(checker, m);
                record_func_decl(selector, m);
                if (is_call_callee) {
                    // Existing method-CALL path, byte-for-byte unchanged:
                    // the receiver stays spliced as params[0] — see
                    // type_check_call_expr's recv_offset logic just above
                    // this function in the file.
                    expr->node_type = m->type;
                    return m->type;
                }
                // P4.7 (sync shim): reached only when !is_call_callee (the
                // is_call_callee branch above always returns). sync.Mutex /
                // sync.WaitGroup methods lower directly to goo_sync_*
                // runtime wrappers keyed off the CALL SITE's receiver
                // expression (call_codegen.c) — there is no goo_pkg__sync__
                // symbol for a bound thunk to close over (sync has no Goo
                // source body; see type_checker_is_shim_import). Reject method
                // VALUES here, mirroring the interface method-value scope
                // cut above, rather than let this reach codegen and either
                // crash or bind the wrong thing. Rejection (not a thunk
                // that also calls the wrapper) is the v1 choice — sync
                // method values are rare in practice and the thunk path
                // would need its own lazy-init-aware codegen with no reuse
                // from the direct-call path built for B3.
                {
                    Package* owner = type_receiver_owner_package(struct_type);
                    // import_path, not ->name: ->name is the call-site
                    // identifier (`import s "sync"` sets it to "s"), which
                    // would silently miss this check under an alias.
                    // import_path is the canonical path, alias-independent.
                    if (owner && owner->import_path && strcmp(owner->import_path, "sync") == 0) {
                        type_error(checker, expr->pos,
                                   "method values on sync.%s are not supported in v1 "
                                   "(call %s directly)",
                                   tn, selector->selector);
                        return NULL;
                    }
                }
                // P3.6: value position (`f := c.get`, a callback argument, a
                // struct field initializer, ...) — yield the receiver-
                // STRIPPED signature (params[1..]) so `f` type-checks and
                // calls as a plain 0-or-more-arg func value. The receiver
                // itself is bound into the func value's env cell at codegen
                // time (composite_codegen.c's method arm); nothing here
                // allocates or copies — this is a pure type-level view.
                Type* stripped = type_strip_receiver(m->type);
                if (!stripped) return NULL;
                expr->node_type = stripped;
                return stripped;
            }
        }
        EmbedResult er = embedding_resolve(checker, struct_type, selector->selector);
        if (er.kind == EMBED_FIELD || er.kind == EMBED_METHOD) {
            selector->expr = embed_wrap_base(selector->expr, &er, expr->pos);
            // Re-resolve: each inserted hop is a real (embedded) field, and
            // the leaf is now a direct member of its owner. Restore the
            // call-position verdict captured at entry — this recursive call
            // resolves the SAME logical selector (post-rewrite), so it must
            // see it again, not the cleared default.
            checker->selector_call_position = is_call_callee;
            return type_check_selector_expr(checker, expr);
        }
        if (er.kind == EMBED_AMBIGUOUS) {
            type_error(checker, expr->pos,
                       "ambiguous selector '%s' (found via %s and %s)",
                       selector->selector, er.ambig_a, er.ambig_b);
            return NULL;
        }
        type_error(checker, expr->pos, "Struct has no field or method '%s'", selector->selector);
        return NULL;
    }

    // Interface method access (P4-4): resolve the selector in the interface's
    // method set. The method's function type carries NO receiver (unlike a
    // struct method's mangled function), so a call `a.M(args)` checks its args
    // directly against the method signature.
    if (expr_type->kind == TYPE_INTERFACE) {
        for (InterfaceMethod* im = expr_type->data.interface.methods; im; im = im->next) {
            if (im->name && strcmp(im->name, selector->selector) == 0) {
                // P3.6 follow-up (sub-B review): interface METHOD VALUES
                // (`f := i.m`) are a v1 scope cut — binding needs vtable
                // dispatch through the bound thunk, which doesn't exist.
                // Reject HERE with an accurate positioned message; without
                // this the value passes typecheck and dies at codegen with
                // a misleading "Selector can only be applied to struct
                // types" attributed to the wrong line.
                if (!is_call_callee) {
                    type_error(checker, expr->pos,
                               "method values on interface types are not supported in v1 "
                               "(call the method directly, or bind from the concrete type)");
                    return NULL;
                }
                expr->node_type = im->type;
                return im->type;
            }
        }
        type_error(checker, expr->pos, "%s has no method '%s'",
                   expr_type->data.interface.name ? expr_type->data.interface.name
                                                  : "interface",
                   selector->selector);
        return NULL;
    }

    // error.Error() -> string (Phase 6 Task 3). The error type is the tagged
    // nullable handle (name=="error"); it carries no method set, so it must
    // be special-cased here BEFORE the named-type method lookup below (which
    // would look for a nonexistent "error__Error" function and fall through
    // to the generic rejection).
    if (type_is_error(expr_type) &&
        strcmp(selector->selector, "Error") == 0) {
        Type* ret = type_checker_get_builtin(checker, TYPE_STRING);
        expr->node_type = ret;
        return ret;
    }

    // Named non-struct type (e.g. `type IntSlice []int`) method call: resolve
    // `Name__selector` exactly like the struct method path above (1199-1208).
    // P3.6: same call-vs-value fork as that path too — a named-int method in
    // value position (`f := n.double`) yields the receiver-stripped
    // signature, while a call callee keeps the spliced receiver for
    // type_check_call_expr's recv_offset logic. A call can also go through a
    // pointer to the named type (`p.double()`, p *MyInt), which `defer` needs
    // (see defer_bind_receiver). A method VALUE through a pointer
    // falls through to the rejection below.
    const Type* named = expr_type;
    if (is_call_callee && expr_type->kind == TYPE_POINTER && expr_type->data.pointer.pointee_type) {
        named = expr_type->data.pointer.pointee_type;
    }
    if (named->name) {
        char* mangled = type_method_mangled_name(named->name, selector->selector);
        // P4.3: same package-owned-receiver fallback as the struct arm above.
        Variable* m = mangled
            ? type_checker_lookup_method(checker, named, selector->selector, mangled)
            : NULL;
        free(mangled);
        if (m && m->type && m->type->kind == TYPE_FUNCTION) {
            init_order_use(checker, m);
            record_func_decl(selector, m);
            if (is_call_callee) {
                expr->node_type = m->type;
                return m->type;
            }
            Type* stripped = type_strip_receiver(m->type);
            if (!stripped) return NULL;
            expr->node_type = stripped;
            return stripped;
        }
    }

    // Function generics Tier B: a method call on a bounded type parameter.
    // `x.M()` where x : TYPE_PARAM resolves M against the bound interface's
    // method set (the checker sees the abstract T; monomorphization later
    // dispatches to the concrete type's M). An `any` (0-method) bound has no
    // methods, so an attempted method call correctly reaches the reject below.
    if (expr_type->kind == TYPE_PARAM &&
        expr_type->data.type_param.constraint &&
        expr_type->data.type_param.constraint->kind == TYPE_INTERFACE) {
        Type* bound = expr_type->data.type_param.constraint;
        for (InterfaceMethod* im = bound->data.interface.methods; im; im = im->next) {
            if (im->name && strcmp(im->name, selector->selector) == 0) {
                expr->node_type = im->type;
                return im->type;
            }
        }
        type_error(checker, expr->pos,
                   "type parameter %s (constraint %s) has no method '%s'",
                   expr_type->data.type_param.name ? expr_type->data.type_param.name : "T",
                   bound->data.interface.name ? bound->data.interface.name : "interface",
                   selector->selector);
        return NULL;
    }

    type_error(checker, expr->pos, "Selector on non-struct, non-package type");
    return NULL;
}
