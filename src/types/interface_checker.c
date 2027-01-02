// Decides whether a type implements an interface.
#include "types.h"
#include "embedding.h"
#include "src/types/operator_types.h"
#include "src/types/type_checker_internal.h"
#include <stdlib.h>
#include <string.h>

// The package of the method that `embedded` promotes from its owner.
static const struct Package* promoted_method_package(const EmbedResult* embedded,
                                                     const char* name) {
    if (embedded->via_interface) {
        for (const InterfaceMethod* m = embedded->owner->data.interface.methods; m; m = m->next) {
            if (strcmp(m->name, name) == 0) {
                return m->package;
            }
        }
    }
    return type_receiver_owner_package(embedded->owner);
}

// type_interface_satisfied for a value whose static type is an interface.
static int interface_satisfied_by_interface(const Type* iface, const Type* source,
                                            const char** method_out, const char** reason_out) {
    const InterfaceMethod* missing = type_interface_missing(source, iface);
    if (!missing) {
        return 1;
    }
    *method_out = missing->name;
    *reason_out = "missing";
    for (const InterfaceMethod* m = source->data.interface.methods; m; m = m->next) {
        if (strcmp(m->name, missing->name) == 0) {
            *reason_out = (m->package == missing->package) ? "signature mismatch" : "unexported";
        }
    }
    return 0;
}

// P4-3: does `concrete`'s method set satisfy interface `iface`? A concrete type
// implements an interface iff, for every interface method, it has a method
// registered under its mangled name "T__m" whose signature matches (params after
// the receiver, plus the return type). The empty interface is satisfied by every
// type. On failure returns 0 and writes the offending method name + reason to
// *method_out / *reason_out (for a clear "X does not implement Y" diagnostic).
int type_interface_satisfied(TypeChecker* checker, Type* iface,
                             Type* concrete, const char** method_out,
                             const char** reason_out) {
    if (!iface || iface->kind != TYPE_INTERFACE || !concrete) return 0;
    if (concrete->kind == TYPE_INTERFACE) {
        return interface_satisfied_by_interface(iface, concrete, method_out, reason_out);
    }

    const char* tn = type_receiver_name(concrete);
    for (InterfaceMethod* im = iface->data.interface.methods; im; im = im->next) {
        // No nameable receiver type → cannot have methods → missing.
        if (!tn) { *method_out = im->name; *reason_out = "missing"; return 0; }

        char* mangled = type_method_mangled_name(tn, im->name);
        // P4.3 review-fix (MAJOR): a package-owned concrete's methods live in
        // its declaring package's exports, not the current scope — without
        // the owner-routed lookup, `kinds.Rect` could never satisfy
        // `kinds.Shaper` from main ("missing method Area"). Touches ONLY
        // where method existence is resolved; the receiver-kind method-set
        // rules below (P2.1) and the RTTI implementer collector are
        // deliberately untouched (see recv-kind collector coupling note).
        Variable* mv = mangled
            ? type_checker_lookup_method(checker, concrete, im->name, mangled)
            : NULL;
        free(mangled);
        Type* impl = NULL;
        int via_embed = 0;
        int embed_via_pointer = 0;
        // The promoted method came from an embedded INTERFACE's method list,
        // so `impl` is receiver-less and the receiver-kind rule does not
        // apply. See EmbedResult.via_interface.
        int via_embedded_iface = 0;
        const struct Package* package = type_receiver_owner_package(concrete);
        if (!mv || !mv->type || mv->type->kind != TYPE_FUNCTION) {
            // Not directly declared — promoted method via embedding? Also
            // through a POINTER to a struct: Go's *Outer method set includes
            // Outer's promoted methods (the #109 pair, part 2 — safe only now
            // that codegen boxes pointer concretes correctly; before that fix
            // this gate was the shield between users and the miscompile).
            Type* embed_root = concrete;
            if (embed_root->kind == TYPE_POINTER &&
                embed_root->data.pointer.pointee_type &&
                embed_root->data.pointer.pointee_type->kind == TYPE_STRUCT) {
                embed_root = embed_root->data.pointer.pointee_type;
            }
            Type* impl_via_embed = NULL;
            if (embed_root->kind == TYPE_STRUCT) {
                EmbedResult er = embedding_resolve(checker, embed_root, im->name);
                if (er.kind == EMBED_METHOD) {
                    impl_via_embed = er.type;
                    via_embed = 1;
                    embed_via_pointer = er.via_pointer;
                    via_embedded_iface = er.via_interface;
                    package = promoted_method_package(&er, im->name);
                }
            }
            if (!impl_via_embed) {
                *method_out = im->name; *reason_out = "missing"; return 0;
            }
            impl = impl_via_embed;
        } else {
            impl = mv->type;
        }
        if (!name_is_exported(im->name) && (package != im->package)) {
            *method_out = im->name; *reason_out = "unexported"; return 0;
        }

        // Fix 2 (comptime-param functions are not first-class values): a
        // method with any `comptime` parameter cannot satisfy an interface
        // method — interface dispatch calls (`d.Do(x)`) never resolve a
        // concrete callee Variable, so the per-argument comptime-constant
        // check of a call (capture_comptime_argument, which walks the callee's
        // func_decl_node) is never reached for them. Without this gate a
        // comptime-param method structurally satisfied a plain interface
        // method (matched by Type equality alone — is_comptime_param lives
        // only on the AST) and a runtime value reached the comptime slot in
        // total silence. reason_out="comptime" is a sentinel every caller of
        // type_interface_satisfied special-cases for a dedicated diagnostic
        // instead of the generic "does not implement" message. Fix round 2
        // note: since declare_function_signature now rejects comptime
        // parameters on method DECLARATIONS outright, this gate is
        // currently an unreachable backstop — kept so interface
        // satisfaction stays safe on its own terms if method declarations
        // are ever re-admitted (the method-specialization follow-up).
        if (impl->kind == TYPE_FUNCTION && impl->data.function.has_comptime_params) {
            *method_out = im->name; *reason_out = "comptime"; return 0;
        }

        // Receiver-kind soundness (Go method-set rule): a pointer-receiver
        // method is in the method set of *T only, not value T. Direct: reject a
        // value concrete for a pointer-receiver method. Embedded: a value outer
        // still holds the promoted method iff the embedding path crossed a
        // pointer field (embed_via_pointer). A pointer concrete is always fine.
        // A method promoted from an embedded INTERFACE has no receiver to
        // classify, and the rule it would express is already enforced
        // elsewhere: whatever concrete was stored into the interface field had
        // its own receiver kind checked at THAT assignment. Go agrees — an
        // embedded interface's methods are in the method set of the outer
        // value, not only of a pointer to it, which is exactly what makes
        // `sort.Reverse` return a VALUE `reverse` that still satisfies
        // `Interface`.
        if (!via_embedded_iface) {
            int concrete_is_ptr = (concrete->kind == TYPE_POINTER);
            int method_is_ptr_recv =
                impl->data.function.param_count >= 1 &&
                impl->data.function.param_types[0] &&
                impl->data.function.param_types[0]->kind == TYPE_POINTER;
            if (method_is_ptr_recv && !concrete_is_ptr &&
                (!via_embed || !embed_via_pointer)) {
                *method_out = im->name;
                *reason_out = "pointer-receiver";
                return 0;
            }
        }

        // A registered method carries the receiver as params[0]; the interface
        // method's function type has no receiver. So a match requires
        // impl.param_count == want.param_count + 1 and the tails to be equal.
        // A method promoted from an embedded interface is ALREADY receiver-less
        // (it is itself an InterfaceMethod type), so it aligns at offset 0.
        Type* want = im->type;
        size_t want_params = want ? want->data.function.param_count : 0;
        size_t recv_off = via_embedded_iface ? 0 : 1;
        if (impl->data.function.param_count != want_params + recv_off) {
            *method_out = im->name; *reason_out = "signature mismatch"; return 0;
        }
        for (size_t k = 0; k < want_params; k++) {
            if (!type_equals(impl->data.function.param_types[k + recv_off],
                             want->data.function.param_types[k])) {
                *method_out = im->name; *reason_out = "signature mismatch"; return 0;
            }
        }
        // Variadicity is part of the signature (Go): a method declaring
        // `ns []int` does NOT implement an interface method declaring
        // `ns ...int`, nor the converse — even though the #105 variadic model
        // lowers both spellings to the same []int slot, which is exactly why
        // the type_equals loop above cannot see the difference. Without this,
        // the two spellings became interchangeable the moment the interface
        // builder started wrapping `...T` (see the AST_INTERFACE_TYPE member
        // loop in type_from_ast): nothing miscompiled, since the thunk forwards
        // a slice either way, but the program that compiled was not the one the
        // author wrote. Same "signature mismatch" reason as its siblings so all
        // three type_interface_satisfied callers keep their existing wording.
        if (!!(want && want->data.function.is_variadic) !=
            !!impl->data.function.is_variadic) {
            *method_out = im->name; *reason_out = "signature mismatch"; return 0;
        }
        Type* want_ret = want ? want->data.function.return_type : NULL;
        if (want_ret && want_ret->kind != TYPE_VOID &&
            !type_equals(impl->data.function.return_type, want_ret)) {
            *method_out = im->name; *reason_out = "signature mismatch"; return 0;
        }
    }
    return 1;  // every method satisfied (or empty interface)
}

// Fix 2: see the declaration in types.h. One place for the
// comptime-method-can't-satisfy-an-interface wording so all three
// type_interface_satisfied callers (check_interface_assign below, the
// call-argument interface check in expression_checker.c, and the type-switch
// case check above) report it identically instead of falling through to
// their own generic "X does not implement Y (reason method M)" message,
// which would otherwise render the "comptime" sentinel as if it were a
// method name ("... (comptime method Do)").
void report_comptime_method_not_satisfied(TypeChecker* checker, Position pos,
                                          const char* method) {
    type_error(checker, pos,
        "method '%s' has comptime parameters and cannot satisfy an interface method",
        method ? method : "?");
}

// Fix 2: see the declaration in types.h. Deliberately does NOT walk into
// call->function — every caller of this helper is a VALUE-consuming site
// (var-decl init, assignment RHS, return expression, a non-callee call
// argument); the callee position of a direct call is checked separately
// (capture_comptime_argument's walk of the callee's func_decl_node) and
// must keep accepting a flagged type there.
int reject_comptime_function_value(TypeChecker* checker, ASTNode* src_expr,
                                   Type* t, Position pos, const char* context) {
    if (!t || t->kind != TYPE_FUNCTION || !t->data.function.has_comptime_params)
        return 1;
    const char* name = NULL;
    if (src_expr) {
        if (src_expr->type == AST_IDENTIFIER) {
            name = ((IdentifierNode*)src_expr)->name;
        } else if (src_expr->type == AST_SELECTOR_EXPR) {
            // A bound method value (`s.Fill`, no call) — the selector IS the
            // method name.
            name = ((SelectorExprNode*)src_expr)->selector;
        }
    }
    type_error(checker, pos,
        "function '%s' has comptime parameters and cannot be %s",
        name ? name : type_to_string(t), context ? context : "used as a value");
    return 0;
}

// P4-3: assignability into an interface-typed target. When `target` is an
// interface, accept iff `src` is that interface (or a concrete implementer);
// otherwise fall back to ordinary type_compatible. Emits the implementation
// diagnostic itself on failure (returns 0). `pos` anchors the error.
int check_interface_assign(TypeChecker* checker, Type* src, Type* target,
                           Position pos) {
    if (!target || target->kind != TYPE_INTERFACE) {
        return type_compatible(src, target);
    }

    // P2.8 FIX F1 (cascade-suppression completeness): a poisoned source
    // (bound to a previously failed declaration — see register_declared_
    // names_after_failure) must not spawn a SECOND diagnostic here. Single
    // choke point: every check_interface_assign caller (var-decl,
    // multi-assign, call arguments, struct/map/array-literal elements,
    // index-assign, select-case bind) routes through this one function, so
    // guarding this entry covers all of them uniformly — mirrors the
    // binary-op choke point's silent-pass pattern.
    if (src && type_is_poison(src)) return 1;
    // F3 fix: bare nil literal (TYPE_UNKNOWN, the sentinel type_check_literal
    // gives TOKEN_NIL) is Go's SIXTH nilable kind — interface — alongside
    // the five type_is_nilable_ref_kind covers. Must be short-circuited
    // BEFORE the does-not-implement check below, or `var i I = nil` /
    // `i = nil` are wrongly routed into type_interface_satisfied as if nil
    // were a concrete type ("nil does not implement I (missing method M)").
    // Return position already got this right via its own separate TYPE_
    // UNKNOWN guard (type_checker.c's return-statement check, above this
    // function); this brings var-init/assignment/struct-and-map-literal-
    // field/index-assign/type-switch-case (every check_interface_assign
    // caller) into agreement. Codegen already boxes a TYPE_UNKNOWN concrete
    // to the zero {NULL,NULL} interface value (codegen_interface_box's own
    // TYPE_UNKNOWN guard) — this is purely a type-check routing fix, no
    // codegen change needed.
    if (src && src->kind == TYPE_UNKNOWN) return 1;

    const char* method = NULL;
    const char* reason = NULL;
    if (type_interface_satisfied(checker, target, src, &method, &reason)) return 1;

    if (reason && strcmp(reason, "comptime") == 0) {
        report_comptime_method_not_satisfied(checker, pos, method);
        return 0;
    }
    const char* iname = target->data.interface.name ? target->data.interface.name
                                                    : "interface";
    const char* cname = src ? type_receiver_name(src) : NULL;
    type_error(checker, pos, "%s does not implement %s (%s method %s)",
               cname ? cname : type_to_string(src), iname,
               reason ? reason : "missing", method ? method : "?");
    return 0;
}

// Go: one operand must be assignable to the type of the other, and both types must
// have `==`. An interface has it: a dynamic type without `==` panics at run time.
static bool check_interface_comparison(TypeChecker* checker, Type* left_type, Type* right_type,
                                       TokenType op, Position pos) {
    if (op != TOKEN_EQ && op != TOKEN_NE) {
        const Type* interface = (left_type->kind == TYPE_INTERFACE) ? left_type : right_type;
        type_error(checker, pos, "operator %s is not defined on the interface %s",
                   type_comparison_symbol(op), type_to_string(interface));
        return false;
    }
    const char* method = NULL;
    const char* reason = NULL;
    if (left_type->kind == TYPE_INTERFACE && right_type->kind == TYPE_INTERFACE) {
        if (type_interface_satisfied(checker, left_type, right_type, &method, &reason) ||
            type_interface_satisfied(checker, right_type, left_type, &method, &reason)) {
            return true;
        }
        type_error(checker, pos, "Cannot compare incompatible types %s and %s",
                   type_to_string(left_type), type_to_string(right_type));
        return false;
    }
    const bool left_is_interface = left_type->kind == TYPE_INTERFACE;
    Type* interface = left_is_interface ? left_type : right_type;
    Type* concrete = left_is_interface ? right_type : left_type;
    // The constraint of a type parameter answers for it (type_check_parameter_comparison).
    if (concrete->kind != TYPE_PARAM && type_uncomparable_part(concrete)) {
        type_error(checker, pos, "invalid operation: %s %s %s (%s cannot be compared)",
                   type_to_string(left_type), type_comparison_symbol(op), type_to_string(right_type),
                   type_to_string(concrete));
        return false;
    }
    return check_interface_assign(checker, concrete, interface, pos) != 0;
}

// A nil and a nullable have rules of their own in type_check_comparison_op.
static bool compares_an_interface(const Type* left, const Type* right) {
    return (left->kind == TYPE_INTERFACE || right->kind == TYPE_INTERFACE) &&
           left->kind != TYPE_UNKNOWN && right->kind != TYPE_UNKNOWN &&
           !type_is_nullable(left) && !type_is_nullable(right);
}

Type* type_check_comparison(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op,
                            Position pos) {
    if (!compares_an_interface(left_type, right_type)) {
        return type_check_comparison_op(checker, left_type, right_type, op, pos);
    }
    return check_interface_comparison(checker, left_type, right_type, op, pos)
        ? type_checker_get_builtin(checker, TYPE_BOOL) : NULL;
}
