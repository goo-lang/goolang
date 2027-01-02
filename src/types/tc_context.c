// The TypeChecker accessors, extracted so they stop closing a dependency cycle.
//
// WHY THIS FILE EXISTS. Measured with nm on the built objects, 2026-08-30:
// src/types held one seven-file cycle -- embedding, expression_checker,
// expression_helpers, lane_ownership, ownership_checker, shim_signatures,
// type_checker -- and Bazel cannot express a cycle, so all seven had to share
// one coarse target and none of them could be tested on its own.
//
// Four of the edges into type_checker.c carried one or two symbols each, and
// every one of those symbols was an accessor rather than a decision:
//
//   shim_signatures -> type_checker   type_checker_error_type, ..._get_builtin
//   embedding       -> type_checker   type_checker_lookup_method
//   lane_ownership  -> type_checker   type_checker_lookup_variable
//   ownership_checker -> type_checker type_checker_lookup_variable
//
// A fifth edge came back with the qir shim (c2243d1e): shim_signatures called
// type_checker_find_package, which re-closed the cycle and broke the static
// link of //tests/unit/types:shim_signatures_test. It is a lookup too, so it
// lives here as well.
//
// Moving the four accessors here cuts all four edges. embedding.c and
// shim_signatures.c leave the cycle entirely and become their own targets.
//
// WHAT MAY LIVE HERE. Reads of TypeChecker state, and nothing that decides
// anything. Every function below is a lookup or a constructor over the
// checker's own tables. If a function here ever needs to report a type error,
// consult a statement, or walk an expression, it belongs back in
// type_checker.c -- and putting it here would re-close the cycle it exists to
// cut, which the link would report as a dependency loop rather than silently.
//
// The whole file depends on src/types/types.c and on no other file in this
// package. scope_lookup_variable, type_receiver_owner_package, type_nullable
// and type_pointer are all defined there. Outside the package it uses only
// src/comptime/comptime_value.c, for comptime_context_lookup_func.
#include "types.h"
#include "comptime.h"  // comptime_context_lookup_func: order-independent func registry
#include <stdlib.h>
#include <string.h>

Type* type_checker_get_builtin(const TypeChecker* checker, TypeKind kind) {
    if (!checker || !checker->builtin_types || kind >= TYPE_COUNT) {
        return NULL;
    }
    return checker->builtin_types[kind];
}

// v1 `error` = `?*int8` (a nullable pointer). Single source of truth so the
// `error` keyword, the n,err destructure, and errors.New stay in lockstep —
// Phase 6's real error struct / `.Error()` changes only this.
Type* type_checker_error_type(const TypeChecker* checker) {
    Type* t = type_nullable(type_pointer(type_checker_get_builtin(checker, TYPE_INT8)));
    // Phase 6 Task 3: tag the nullable so `.Error()` dispatch (type checker +
    // codegen) can recognize "this is the error type" without re-deriving its
    // shape. type_nullable() always auto-derives a name (e.g. "?*int8" here),
    // so it is never NULL at this point — overwrite it unconditionally rather
    // than guarding on !t->name (which would never fire).
    if (t) {
        free(t->name);
        t->name = xstrdup("error");
    }
    return t;
}

Variable* type_checker_lookup_variable(TypeChecker* checker, const char* name) {
    if (!checker || !checker->current_scope) {
        return NULL;
    }
    return scope_lookup_variable(checker->current_scope, name);
}

bool name_is_exported(const char* name) {
    return (name != NULL) && (name[0] >= 'A') && (name[0] <= 'Z');
}

// P4.3 (packages-B): see the doc comment on the declaration (types.h) for the
// full rationale. Dispatch is decided by the receiver type's OWNER, never by
// which scope happens to resolve the bare mangled name first (review-fix,
// CRITICAL): a main-package method with the same receiver-type name AND
// method name ("Point__Scale") used to hijack cross-package dispatch because
// the bare current-scope lookup ran first.
//
//   - owner set, owner != current_package (a cross-package receiver): the
//     owning package's exports are the ONLY legitimate source — Go's rule
//     is that methods on a package's type can only be defined in that
//     package, so NO fallback to the current scope exists (a bare hit there
//     is by construction a different, same-named type's method, or an
//     out-of-package method declaration Go itself would reject). Gated on
//     the METHOD name being exported (see the declaration comment for why
//     the mangled name's own leading case is not sufficient).
//   - owner == current_package (a package's own body checking/codegen'ing
//     calls on its own types): the method Variable lives in the
//     package scope under the bare name — exports aren't even populated
//     until the whole body has been checked (package_export_filter runs
//     last) — so the current-scope lookup is the correct source, and
//     unexported methods are correctly callable intra-package.
//   - owner NULL (a main-declared or anonymous/builtin receiver): the scope of
//     main. It is not the current one in an instance of an imported generic
//     function, and the package there can have a type with the same name.
Variable* type_checker_lookup_method(TypeChecker* checker, const Type* recv_type,
                                      const char* method_name, const char* mangled_name) {
    if (!checker || !mangled_name) {
        return NULL;
    }
    struct Package* owner = type_receiver_owner_package(recv_type);
    if (owner && owner != checker->current_package) {
        if (checker->all_methods_visible && owner->scope) {
            return scope_lookup_variable(owner->scope, mangled_name);
        }
        if (!name_is_exported(method_name)) {
            return NULL;
        }
        return scope_lookup_variable(owner->exports, mangled_name);
    }
    if (!owner && checker->current_package) {
        return checker->main_scope ? scope_lookup_variable(checker->main_scope, mangled_name) : NULL;
    }
    return type_checker_lookup_variable(checker, mangled_name);
}

Package* type_checker_named_package(TypeChecker* checker, const char* name, const char** path) {
    if (checker->in_codegen) {
        return type_checker_find_package(checker, *path);
    }
    const Variable* found = type_checker_lookup_variable(checker, name);
    const bool is_package = found && found->type && (found->type->kind == TYPE_PACKAGE);
    Package* package = is_package ? found->package : NULL;
    *path = package ? package->import_path : NULL;
    return package;
}

Package* type_checker_selector_package(TypeChecker* checker, SelectorExprNode* selector) {
    if (!selector->expr || (selector->expr->type != AST_IDENTIFIER)) {
        return NULL;
    }
    const char* name = ((const IdentifierNode*)selector->expr)->name;
    return type_checker_named_package(checker, name, &selector->package_path);
}

bool variable_names_type(const Variable* variable) {
    return variable->is_builtin && variable->type && !variable->package &&
           variable->type->kind != TYPE_FUNCTION;
}

// Linear search of the package registry by canonical import path.
Package* type_checker_find_package(TypeChecker* checker, const char* import_path) {
    if (!checker || !import_path) {
        return NULL;
    }
    for (Package* pkg = checker->packages; pkg; pkg = pkg->next) {
        if (pkg->import_path && strcmp(pkg->import_path, import_path) == 0) {
            return pkg;
        }
    }
    return NULL;
}

// Does a user-declared symbol shadow the predeclared type `name`? Go permits
// shadowing predeclared identifiers, so a value or function named `int`/`byte`
// makes `int(x)` an ordinary reference/call, not a conversion. Two sources:
//   1. scope_lookup_variable — a variable, or a top-level function declared
//      *before* this use (functions are registered in scope as decls are
//      processed in order).
//   2. comptime_context_lookup_func — every top-level function, bound in the
//      program pre-pass regardless of source order, so a *forward*-declared
//      `func int(...)` is honored too. Methods (receiver != NULL) belong to a
//      type's method set and do NOT shadow the conversion, so they are
//      excluded — otherwise a method coincidentally named `int` would
//      over-reject legitimate `int(x)` conversions.
// Codegen mirrors this via type_checker_lookup_variable so the two stages agree
// (avoids the silent miscompile where the checker calls through but codegen
// still converts).
int name_is_user_shadowed(TypeChecker* checker, const char* name) {
    if (!checker || !name) { return 0; }
    // fix/builtin-shadow-seeding: exclude is_builtin matches. Type-conversion
    // names (int/string/...) are never registered in scope at all, so any
    // scope_lookup_variable hit for those was already guaranteed to be a real
    // user variable/function. But the nine call-builtins (len/cap/append/...)
    // this arc newly gates through this same helper ARE unconditionally
    // pre-seeded into the global scope as is_builtin Variables
    // (type_checker_add_builtin_functions) — without this check, an
    // UNSHADOWED len/cap/append/... would "find itself" via scope_lookup_
    // variable and be misreported as user-shadowed, skipping the builtin
    // arm's real type checking for every ordinary (non-shadowing) call.
    const Variable* existing = scope_lookup_variable(checker->current_scope, name);
    if (existing && !existing->is_builtin) { return 1; }
    if (checker->comptime_type_ctx && checker->comptime_type_ctx->comptime_ctx) {
        ASTNode* fn = comptime_context_lookup_func(
            checker->comptime_type_ctx->comptime_ctx, name);
        if (fn && fn->type == AST_FUNC_DECL && !((FuncDeclNode*)fn)->receiver) {
            return 1;
        }
    }
    return 0;
}
