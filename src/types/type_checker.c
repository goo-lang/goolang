#include "init_order.h"
#include "types.h"
#include "comptime.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/type_checker_internal.h"

// Helper function to duplicate strings (per-file str_dup idiom under -std=c23).
static char* str_dup(const char* str) {
    if (!str) return NULL;
    size_t len = strlen(str);
    char* dup = malloc(len + 1);
    if (dup) {
        strcpy(dup, str);
    }
    return dup;
}

// Type checker initialization and cleanup

// The predeclared types that are one builtin Type. `error` and `any` are not here:
// each has its own constructor.
Type* predeclared_type(const TypeChecker* checker, const char* name) {
    static const struct { const char* name; TypeKind kind; } table[] = {
        {"void", TYPE_VOID},       {"bool", TYPE_BOOL},       {"string", TYPE_STRING}, {"char", TYPE_CHAR},
        {"int8", TYPE_INT8},       {"int16", TYPE_INT16},     {"int32", TYPE_INT32},   {"int64", TYPE_INT64},
        {"uint8", TYPE_UINT8},     {"uint16", TYPE_UINT16},   {"uint32", TYPE_UINT32}, {"uint64", TYPE_UINT64},
        {"float32", TYPE_FLOAT32}, {"float64", TYPE_FLOAT64},
        {"int", TYPE_INT64},       // 64 bits here, as in Go on a 64-bit machine
        {"uint", TYPE_UINT64},
        {"rune", TYPE_INT32},      {"byte", TYPE_UINT8},      // Go's aliases
        {"float", TYPE_FLOAT64},   // not in Go
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strcmp(table[i].name, name) == 0) return type_checker_get_builtin(checker, table[i].kind);
    }
    return NULL;
}

TypeChecker* type_checker_new(void) {
    // calloc, not malloc: the assignments below name most fields, but a field
    // they miss (current_return_type was one) must read as NULL, not as heap
    // bytes. A `try` outside any function reads it.
    TypeChecker* checker = xcalloc(1, sizeof(TypeChecker));
    if (!checker) return NULL;

    checker->resolve_pending_decl = type_checker_resolve_pending_decl;
    checker->current_scope = scope_new(NULL);
    checker->next_scope_id = 1;
    checker->builtin_types = NULL;
    checker->current_file = NULL;
    checker->error_count = 0;
    checker->warning_count = 0;
    checker->refuse_extern_calls = false;
    checker->type_cache = NULL;
    checker->type_cache_size = 0;
    checker->type_cache_capacity = 0;

    // stdlib Phase 0: package registry empty; NULL current_package == main.
    checker->packages = NULL;
    checker->current_package = NULL;

    // Function generics Task 6: no recorded generic-call instantiations yet.
    checker->instantiations = NULL;

    // Comptime value params Task 3: no recorded comptime-call instantiations yet.
    checker->comptime_instantiations = NULL;

    // gofmt-syntax-b Task 3: not inside any switch/select clause body yet.
    checker->fallthrough_ctx = FALLTHROUGH_CTX_NONE;

    // Codegen-hardening R1-TC: zero every counter in the consolidated
    // per-function scratch struct (literal_stack_len, active_type_param_
    // count, label_count, goto_label_count, arena_chain_depth) in one shot —
    // mirrors the six individual zero-inits this replaces. Array CONTENTS
    // (label_names, goto_label_names, goto_label_arena_depth, ...) are only
    // ever read up to their paired counter, so they need no upfront init;
    // memset is used anyway (over leaving them uninitialized) since it's no
    // more expensive and leaves no ambiguity for a future field added here.
    memset(&checker->tc_fctx, 0, sizeof(checker->tc_fctx));

    // M11-types-const-integrate (part A): set up a comptime context so
    // that is_comptime const-decl RHS expressions can be routed through
    // comptime_eval_expression. The wrapper owns the type-level scaffold
    // (registered TypeFunctions, computed-type cache); the inner raw
    // context is what comptime_eval_expression actually consumes. Both
    // are torn down in type_checker_free.
    ComptimeContext* raw = comptime_context_new(NULL);
    checker->comptime_type_ctx = raw ? comptime_type_context_new(raw) : NULL;
    if (raw) {
        raw->resolve_type = comptime_declared_kind;
        raw->resolve_env = checker;
    }

    // P3.6 (method values): no selector is being checked as a call callee
    // at construction time — see the field's doc comment (types.h).
    checker->selector_call_position = 0;

    type_checker_init_builtins(checker);

    return checker;
}

void type_checker_free(TypeChecker* checker) {
    if (!checker) return;

    scope_free(checker->current_scope);
    scope_free(checker->import_builtins);
    free(checker->value_decl_order);   // the array only: the nodes are borrowed
    init_order_discard(checker);       // a failed check leaves its unit open
    discard_waiting_types(checker);

    // Free builtin types
    if (checker->builtin_types) {
        for (int i = 0; i < TYPE_COUNT; i++) {
            if (checker->builtin_types[i]) {
                type_free(checker->builtin_types[i]);
            }
        }
        free(checker->builtin_types);
    }

    // Free type cache
    if (checker->type_cache) {
        for (size_t i = 0; i < checker->type_cache_size; i++) {
            if (checker->type_cache[i]) {
                type_free(checker->type_cache[i]);
            }
        }
        free(checker->type_cache);
    }

    // comptime_type_context_free does NOT free the inner raw context —
    // that's the caller's responsibility. Order: capture the raw pointer,
    // free the wrapper, free the raw.
    if (checker->comptime_type_ctx) {
        ComptimeContext* raw = checker->comptime_type_ctx->comptime_ctx;
        comptime_type_context_free(checker->comptime_type_ctx);
        if (raw) comptime_context_free(raw);
    }

    // Free the imported-package registry. Each Package owns its two strings and
    // its exports scope; scope_free tears down the fresh Variable copies (their
    // shared Type* pointers are NOT owned by the Variable, so no double-free).
    Package* pkg = checker->packages;
    while (pkg) {
        Package* next = pkg->next;
        free(pkg->import_path);
        free(pkg->name);
        scope_free(pkg->exports);
        scope_free(pkg->scope);
        comptime_func_table_free(pkg->comptime_functions);
        // P6 M1: the package's per-file ASTs, whose ownership
        // compile_resolved_packages transferred here (empty if the graph still
        // owns them). Freed last, after the exports scope whose Variables'
        // func_decl_node pointed into them — scope_free frees only the Variable
        // copies, never the AST nodes they reference, so the order is not
        // load-bearing, only tidy.
        //
        // Element-by-element because each file's PROGRAM node is an independent
        // root: ast_node_free recurses into ->next, so these must never be
        // chained (see Package.owned_asts in types.h).
        for (size_t ai = 0; ai < pkg->owned_ast_count; ai++) {
            ast_node_free(pkg->owned_asts[ai]);
        }
        free(pkg->owned_asts);
        // Freed only now, with the ASTs: every Position in them points at one of
        // these strings (see Package.owned_file_names).
        for (size_t fi = 0; fi < pkg->owned_file_name_count; fi++) {
            free(pkg->owned_file_names[fi]);
        }
        free(pkg->owned_file_names);
        free(pkg);
        pkg = next;
    }

    // Function generics Task 6: free the instantiation-record list itself
    // (fn is a Scope-owned Variable* freed by scope_free above; args[i] are
    // Type* pointers owned by the type checker/interning system, same
    // non-ownership as everywhere else in this function — only the array and
    // the list nodes are this list's own allocations).
    //
    // Comptime+generic composition (sub-project 2): comptime_values is this
    // same node's second malloc'd payload (0/NULL for a generic-only seed,
    // so free(NULL) is a safe no-op) — freed here alongside args so a
    // composed seed's two payloads are torn down exactly once, together,
    // never independently.
    GenericInstantiation* inst = checker->instantiations;
    while (inst) {
        GenericInstantiation* next = inst->next;
        free(inst->args);
        free(inst->comptime_values);
        free(inst);
        inst = next;
    }

    // Comptime value params Task 3: free the comptime-instantiation-record
    // list itself, mirroring the GenericInstantiation teardown just above —
    // fn is a Scope-owned Variable* freed by scope_free above; only the
    // values array and the list nodes are this list's own allocations.
    ComptimeInstantiation* cinst = checker->comptime_instantiations;
    while (cinst) {
        ComptimeInstantiation* next = cinst->next;
        free(cinst->values);
        free(cinst);
        cinst = next;
    }

    free(checker->current_file);
    free(checker);
}

// Create a package namespace and push it onto the registry, or return the
// EXISTING namespace when this import path is already registered. Strings are
// copied (str_dup); the exports scope starts empty and is filled by the caller
// via package_export_filter once the package body has been checked.
//
// Interning by import path is Go semantics — one package instance per path —
// and it is load-bearing for the shim packages that export TYPES. Minting a
// second Package for "sync"/"time" (which happened whenever both main and a
// vendored/local package imported one) ran the bespoke
// seeders twice, minting a SECOND Type* for Mutex/Time. codegen's struct
// cache is keyed on Type* POINTER identity (codegen_get_struct_type,
// type_mapping.c), so the second Type* missed the cache and called
// LLVMStructCreateNamed("Time") again — LLVM renamed it %Time.0, and any
// BY-VALUE crossing of that boundary then failed module verification with a
// raw verifier dump and no binary:
//
//   %t1 = load %Time.0, ptr %t, align 4
//   %Time = type { i64 }  %2 = call i64 @goo_pkg__timeshare__Stamp(%Time.0 %t1)
//
// Returning the existing instance is what lets the seeders' own idempotence
// guards (`if (scope_lookup_variable(pkg->exports, "Mutex")) return;`) fire,
// so the second seeding call is a clean no-op with no second Type*.
//
// `name` is the name in the package clause. An alias is not a name of the package:
// bind_file_imports puts it into the scope of the file that has the import.
Package* type_checker_add_package(TypeChecker* checker, const char* import_path, const char* name) {
    if (!checker || !import_path || !name) return NULL;

    Package* existing = type_checker_find_package(checker, import_path);
    if (existing) return existing;

    Package* pkg = xmalloc(sizeof(Package));
    if (!pkg) return NULL;

    pkg->import_path = str_dup(import_path);
    pkg->name = str_dup(name);
    pkg->exports = scope_new(NULL);
    pkg->scope = NULL;
    pkg->comptime_functions = NULL;
    pkg->state = 0;  // unvisited
    // P6 M1: all set by compile_resolved_packages on success (one AST and one
    // source path per file).
    pkg->owned_asts = NULL;
    pkg->owned_ast_count = 0;
    pkg->owned_file_names = NULL;
    pkg->owned_file_name_count = 0;
    pkg->next = checker->packages;
    checker->packages = pkg;

    return pkg;
}

// Copy every capitalised (A-Z leading) top-level symbol of `pkg_scope` into
// `exports`. Each export is a FRESH Variable (variable_new) so that pkg_scope
// and exports never co-own a Variable node — variable_free frees only the name
// (str_dup'd copy) and the comptime value, never the shared Type*, so sharing
// the Type* pointer across the two scopes is safe.
//
// P6 M1 (comptime-wall lift): the copy also carries `func_decl_node` and
// `owner_pkg` (== `owner`). The FuncDeclNode back-reference is what lets a
// `pkg.Fill(4, ...)` selector call — which resolves to THIS export copy as its
// callee (expression_checker.c) — capture its comptime argument and record a
// seed for the monomorphizer. `owner_pkg` then package-qualifies the symbol of the
// instance, and names the package in whose scope its body is generated. For a
// non-function export `func_decl_node` is NULL (a no-op copy); `owner_pkg` is
// set on every export uniformly (only ever read for function seeds).
void package_export_filter(Scope* pkg_scope, Scope* exports, struct Package* owner) {
    if (!pkg_scope || !exports) return;

    for (Variable* v = pkg_scope->variables; v; v = v->next) {
        if (!name_is_exported(v->name)) {
            continue;  // only exported (capitalised) top-level symbols
        }
        Variable* copy = variable_new(v->name, v->type, v->declared_pos);
        if (!copy) continue;
        copy->is_initialized = v->is_initialized;
        copy->mutability = v->mutability;
        copy->is_builtin = v->is_builtin;
        copy->func_decl_node = v->func_decl_node;
        copy->owner_pkg = owner;
        copy->is_generic = v->is_generic;
        copy->generic_decl = v->generic_decl;
        copy->type_param_count = v->type_param_count;
        copy->generic_home = v->generic_home;
        copy->is_package_var = (v->decl_node != NULL) && (v->decl_node->type == AST_VAR_DECL);
        // Arc 12 (p): carry the folded-constant cache — this export copy is
        // what goo_lookup_pkg_const resolves `pkg.K` through, so without it
        // every cross-package const was unfoldable: the representability
        // gates fell open AND codegen had no value to materialize.
        copy->has_const_int_value = v->has_const_int_value;
        copy->const_int_value = v->const_int_value;
        copy->has_const_float_value = v->has_const_float_value;
        copy->const_float_value = v->const_float_value;
        copy->is_untyped_const = v->is_untyped_const;
        copy->is_untyped_int = v->is_untyped_int;
        copy->const_int_sign = v->const_int_sign;
        copy->has_typed_const_value = v->has_typed_const_value;
        copy->typed_const_value = v->typed_const_value;
        copy->typed_const_sign = v->typed_const_sign;
        // The string twin: `pkg.K` for a string const has no other source.
        if (v->has_const_string_value &&
            !variable_set_const_string(copy, v->const_string_value, v->const_string_len)) {
            variable_free(copy);
            continue;
        }
        if (!scope_add_variable(exports, copy)) {
            // Duplicate name already present in exports — discard the copy.
            variable_free(copy);
        }
    }
}

void type_checker_init_builtins(TypeChecker* checker) {
    if (!checker) return;
    
    checker->builtin_types = malloc(sizeof(Type*) * TYPE_COUNT);
    if (!checker->builtin_types) return;
    
    memset(checker->builtin_types, 0, sizeof(Type*) * TYPE_COUNT);
    
    // Initialize builtin types
    checker->builtin_types[TYPE_VOID] = type_void();
    checker->builtin_types[TYPE_BOOL] = type_bool();
    checker->builtin_types[TYPE_INT8] = type_int(8, 1);
    checker->builtin_types[TYPE_INT16] = type_int(16, 1);
    checker->builtin_types[TYPE_INT32] = type_int(32, 1);
    checker->builtin_types[TYPE_INT64] = type_int(64, 1);
    checker->builtin_types[TYPE_UINT8] = type_int(8, 0);
    checker->builtin_types[TYPE_UINT16] = type_int(16, 0);
    checker->builtin_types[TYPE_UINT32] = type_int(32, 0);
    checker->builtin_types[TYPE_UINT64] = type_int(64, 0);
    checker->builtin_types[TYPE_FLOAT32] = type_float(32);
    checker->builtin_types[TYPE_FLOAT64] = type_float(64);
    checker->builtin_types[TYPE_STRING] = type_string_type();
    checker->builtin_types[TYPE_CHAR] = type_char();
    checker->builtin_types[TYPE_POISON] = type_poison();

    // Add built-in functions to the global scope
    type_checker_add_builtin_functions(checker);

    Scope* const entry = checker->current_scope;
    checker->import_builtins = scope_new(NULL);
    checker->current_scope = checker->import_builtins;
    type_checker_add_builtin_functions(checker);
    checker->current_scope = entry;
}

// type_checker_get_builtin and type_checker_error_type moved to tc_context.c.
// They are accessors, and shim_signatures.c reached in here for both, which
// was one of the four edges closing this package's seven-file cycle.

// Go 1.18+ predeclared `any` = the empty interface (`interface{}`) — exactly
// the Type the AST_INTERFACE_TYPE case below builds for a bodyless
// `interface {}` (0 methods, unnamed). No special satisfaction/dispatch
// handling is needed beyond that: every concrete type trivially implements
// zero methods. Interface-typed map keys (Task 2, map_key_type_is_valid below)
// admit `any` the same as any other TYPE_INTERFACE key. A fresh Type is
// built on every call, mirroring AST_INTERFACE_TYPE (which does the same for
// every `interface{}` occurrence) — codegen never keys anything off this
// Type's pointer, only off its type_identity — so two distinct `any` Type
// instances never diverge in codegen.
Type* type_checker_any_type(void) {
    Type* result = type_new(TYPE_INTERFACE);
    if (!result) return NULL;
    result->data.interface.methods = NULL;
    result->data.interface.method_count = 0;
    result->data.interface.name = NULL;
    result->data.interface.is_synthesized = 0;
    result->data.interface.source_concept = NULL;
    return result;
}

void type_checker_add_builtin_functions(TypeChecker* checker) {
    if (!checker || !checker->current_scope) return;
    
    // make_chan(type, capacity) -> chan type
    // For now, treat make_chan as a generic function - we'll handle it specially in expression checking
    Type* make_chan_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* make_chan_var = variable_new("make_chan", make_chan_type, (Position){0, 0, 0, "builtin"});
    if (make_chan_var) {
        make_chan_var->is_builtin = 1;
        make_chan_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, make_chan_var);
    }
    
    // println(args...) -> void
    Type* println_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]); // variadic
    Variable* println_var = variable_new("println", println_type, (Position){0, 0, 0, "builtin"});
    if (println_var) {
        println_var->is_builtin = 1;
        println_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, println_var);
    }
    
    // print(args...) -> void
    Type* print_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]); // variadic
    Variable* print_var = variable_new("print", print_type, (Position){0, 0, 0, "builtin"});
    if (print_var) {
        print_var->is_builtin = 1;
        print_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, print_var);
    }

    // panic(v) -> void (does not return; codegen lowers to goo_panic). Marked
    // variadic so the signature check is skipped — the single arg may be any
    // type (a string message, or an error value whose message is extracted).
    Type* panic_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    panic_type->data.function.is_variadic = 1;
    Variable* panic_var = variable_new("panic", panic_type, (Position){0, 0, 0, "builtin"});
    if (panic_var) {
        panic_var->is_builtin = 1;
        panic_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, panic_var);
    }

    // len(slice|array|string) -> int  (single-arg builtin; the codegen
    // path dispatches on the arg's TypeKind)
    Type* len_type = type_function(NULL, 0, checker->builtin_types[TYPE_INT64]); // Go: len -> int (64-bit)
    Variable* len_var = variable_new("len", len_type, (Position){0, 0, 0, "builtin"});
    if (len_var) {
        len_var->is_builtin = 1;
        len_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, len_var);
    }

    // delete(m, k) -> void. Removes k from map m (no-op if absent); codegen
    // lowers to goo_map_delete_sv. Registered like panic (void-returning,
    // predeclared) so the bare identifier resolves before the call is
    // special-cased in type_check_call_expr.
    Type* delete_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* delete_var = variable_new("delete", delete_type, (Position){0, 0, 0, "builtin"});
    if (delete_var) {
        delete_var->is_builtin = 1;
        delete_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, delete_var);
    }

    // close(ch) -> void (P3.1). Registered like delete (void-returning,
    // predeclared) so the bare identifier resolves before the call is
    // special-cased in type_check_call_expr; codegen lowers it to
    // goo_chan_close.
    Type* close_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* close_var = variable_new("close", close_type, (Position){0, 0, 0, "builtin"});
    if (close_var) {
        close_var->is_builtin = 1;
        close_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, close_var);
    }

    // recover (P3.5, user decision 2026-07-10: minimum v1 scope). Registered
    // ONLY so `recover()` resolves and reaches the clean v1-unsupported
    // rejection in type_check_call_expr — without this it dies earlier with
    // the misleading "Undefined variable 'recover'". Full panic unwinding
    // is post-v1; every call is rejected there.
    Type* recover_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* recover_var = variable_new("recover", recover_type, (Position){0, 0, 0, "builtin"});
    if (recover_var) {
        recover_var->is_builtin = 1;
        recover_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, recover_var);
    }

    // make(map[K]V[, hint]) / make([]T, n[, cap]) -> map/slice value.
    // Registered like delete/panic (void-returning stub signature is
    // irrelevant — the call is always special-cased below) so the bare
    // identifier resolves rather than tripping "Undefined variable 'make'"
    // in any path that looks it up before the special case fires.
    Type* make_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* make_var = variable_new("make", make_type, (Position){0, 0, 0, "builtin"});
    if (make_var) {
        make_var->is_builtin = 1;
        make_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, make_var);
    }

    // cap(slice) -> int and append(slice, elem) -> slice. Both are
    // special-cased in type_check_call_expr (cap returns int; append's
    // result type is the first arg's slice type); registered here so the
    // bare identifiers resolve consistently with len.
    Type* cap_type = type_function(NULL, 0, checker->builtin_types[TYPE_INT64]); // Go: cap -> int (64-bit)
    Variable* cap_var = variable_new("cap", cap_type, (Position){0, 0, 0, "builtin"});
    if (cap_var) {
        cap_var->is_builtin = 1;
        cap_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, cap_var);
    }
    Type* append_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* append_var = variable_new("append", append_type, (Position){0, 0, 0, "builtin"});
    if (append_var) {
        append_var->is_builtin = 1;
        append_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, append_var);
    }

    // copy(dst, src) -> int. Real checking (dst/src compatibility, incl. the
    // copy(dst []byte, src string) case) lives in the dedicated arm in
    // type_check_call_expr, mirroring append; registered here so the bare
    // identifier resolves consistently with len/cap/append.
    Type* copy_type = type_function(NULL, 0, checker->builtin_types[TYPE_INT64]); // Go: copy -> int (64-bit)
    Variable* copy_var = variable_new("copy", copy_type, (Position){0, 0, 0, "builtin"});
    if (copy_var) {
        copy_var->is_builtin = 1;
        copy_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, copy_var);
    }

    // clear(m) / clear(s) -> void (Go 1.21). Map: removes every entry;
    // slice: zeroes every element up to len (len/cap unchanged). Real
    // checking (map-or-slice kind gate) lives in the dedicated arm in
    // type_check_call_expr, mirroring close/delete; registered here
    // (void-returning stub, predeclared) so the bare identifier resolves
    // rather than tripping "Undefined variable 'clear'".
    Type* clear_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* clear_var = variable_new("clear", clear_type, (Position){0, 0, 0, "builtin"});
    if (clear_var) {
        clear_var->is_builtin = 1;
        clear_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, clear_var);
    }

    // min(a, b, ...) / max(a, b, ...) -> the smallest/largest argument (Go
    // 1.21). Variadic, 1+ args; the real signature — and result type,
    // which depends on the arguments the way append's does — is
    // special-cased in the dedicated arm in type_check_call_expr. Marked
    // variadic (like panic) so the stub signature itself is never
    // consulted; registered so the bare identifier resolves rather than
    // tripping "Undefined variable 'min'"/'max'.
    Type* min_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    min_type->data.function.is_variadic = 1;
    Variable* min_var = variable_new("min", min_type, (Position){0, 0, 0, "builtin"});
    if (min_var) {
        min_var->is_builtin = 1;
        min_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, min_var);
    }
    Type* max_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    max_type->data.function.is_variadic = 1;
    Variable* max_var = variable_new("max", max_type, (Position){0, 0, 0, "builtin"});
    if (max_var) {
        max_var->is_builtin = 1;
        max_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, max_var);
    }

    // error(msg) -> !T: constructs the error case of the enclosing function's
    // error-union return type. Registered here so the bare identifier resolves
    // like len/cap/append; the call itself is special-cased in
    // type_check_call_expr (requires exactly one string arg, only valid inside
    // a function returning !T).
    Type* error_type = type_function(NULL, 0, checker->builtin_types[TYPE_VOID]);
    Variable* error_var = variable_new("error", error_type, (Position){0, 0, 0, "builtin"});
    if (error_var) {
        error_var->is_builtin = 1;
        error_var->is_initialized = 1;
        scope_add_variable(checker->current_scope, error_var);
    }

    // NOTE (stdlib Phase 0, Task 4): TYPE_PACKAGE markers for the stdlib-shim
    // packages ({fmt,os,strings,math,strconv,errors}) are NO LONGER seeded here
    // unconditionally. They are now seeded CONDITIONALLY on a real `import` by
    // the driver (src/compiler/goo.c) via type_checker_seed_package_marker,
    // carrying a Package*. This matches Go semantics (a symbol is in scope only
    // if its package is imported) and unifies stdlib + user-package marker
    // handling through one code path. Backward compat is preserved: no `.goo`
    // program uses a stdlib selector without importing its package, so a
    // no-import program is unaffected.
}

// Seed a TYPE_PACKAGE marker for an imported package into the current scope,
// carrying the resolved Package* so selector resolution can reach its exports.
// Single seeding path for BOTH conditional stdlib-shim markers and real user
// packages (goo.c), replacing the old always-on seeding above. A duplicate name
// (e.g. the same package imported twice) is freed and ignored. Returns the
// marker Variable on success, NULL otherwise.
Variable* type_checker_seed_package_marker(TypeChecker* checker,
                                           const char* name, Package* package) {
    if (!checker || !checker->current_scope || !name) return NULL;
    Type* pkg_type = type_new(TYPE_PACKAGE);
    Variable* marker = variable_new(name, pkg_type, (Position){0, 0, 0, "import"});
    if (!marker) return NULL;
    marker->is_builtin = 1;
    marker->is_initialized = 1;
    marker->package = package;  // resolved Package* (may be NULL for pure markers)
    if (!scope_add_variable(checker->current_scope, marker)) {
        variable_free(marker);  // duplicate import of same name — harmless
        return NULL;
    }
    return marker;
}

// Scope management

void scope_push(TypeChecker* checker) {
    if (!checker) return;
    
    Scope* new_scope = scope_new(checker->current_scope);
    if (new_scope) {
        new_scope->scope_id = checker->next_scope_id++;
        checker->current_scope = new_scope;
    }
}

void scope_pop(TypeChecker* checker) {
    if (!checker || !checker->current_scope) return;
    
    Scope* old_scope = checker->current_scope;
    checker->current_scope = old_scope->parent;
    scope_free(old_scope);
}

// type_checker_lookup_variable and type_checker_lookup_method moved to
// tc_context.c. lane_ownership.c and ownership_checker.c reached in here for
// the first, and embedding.c for the second.


// Function generics Task 3: active-type-param stack. Pushed by
// declare_function_signature and type_check_function_decl before resolving a
// generic function's param/return/body types, popped on every return path of
// both (see their callers below) so a leaked type param can't leak into a
// sibling function checked afterward.
void type_checker_push_type_param(TypeChecker* checker, Type* tp) {
    if (!checker || !tp) return;
    if (checker->tc_fctx.active_type_param_count < 32)
        checker->tc_fctx.active_type_params[checker->tc_fctx.active_type_param_count++] = tp;
}

void type_checker_pop_type_params(TypeChecker* checker, size_t to_count) {
    if (!checker) return;
    checker->tc_fctx.active_type_param_count = to_count;
}

// Function generics Task 6: record one resolved generic-call instantiation,
// pushed onto the head of checker->instantiations for the monomorphizer
// (Task 9) to consume after type checking finishes. See type_check_generic_call
// (expression_checker.c) for the sole caller today. Takes ownership of `args` —
// the caller must pass an array it does not otherwise hold a reference to (the
// caller's own copy, independent of e.g. the same call's CallExprNode.type_args)
// and must not free or reuse it afterward. `call_site` is stored for a possible
// future per-callsite diagnostic; the field is otherwise unused by Task 9.
//
// Comptime+generic composition (sub-project 2): `comptime_values`/
// `comptime_value_n` extend this recorder for a composed call (function
// declares both `[T]` and `comptime` params) — same ownership-transfer
// contract as `args`, independent allocation, freed alongside it in
// type_checker_free. A generic-only call passes NULL/0 (GenericInstantiation's
// documented 0/NULL default for a generic-only seed) — malloc(0)-then-free
// and a bare NULL both behave identically for `free`, so the on-error
// `free(comptime_values)` paths below are safe regardless of which the
// caller passed.
void type_check_record_instantiation(TypeChecker* checker, Variable* fn,
                                     Type** args, size_t n,
                                     int64_t* comptime_values, size_t comptime_value_n,
                                     struct ASTNode* call_site) {
    (void)call_site;
    if (!checker || !fn) { free(args); free(comptime_values); return; }
    GenericInstantiation* inst = xmalloc(sizeof(GenericInstantiation));
    if (!inst) { free(args); free(comptime_values); return; }
    inst->fn = fn;
    inst->args = args;
    inst->n = n;
    inst->comptime_values = comptime_values;
    inst->comptime_value_n = comptime_value_n;
    inst->next = checker->instantiations;
    checker->instantiations = inst;
}

// Comptime value params Task 3: record one resolved comptime-call
// instantiation, pushed onto the head of checker->comptime_instantiations
// for the monomorphizer (codegen_monomorphize, monomorphize.c) to consume
// after type checking finishes. Mirrors type_check_record_instantiation
// immediately above, one axis over — see that function's doc comment for
// the shared ownership/ordering rationale. Sole caller: type_check_call_expr
// (expression_checker.c), once per call site with comptime_value_arg_count > 0.
void type_check_record_comptime_instantiation(TypeChecker* checker, Variable* fn,
                                               int64_t* values, size_t n,
                                               struct ASTNode* call_site) {
    (void)call_site;
    if (!checker || !fn) { free(values); return; }
    ComptimeInstantiation* inst = xmalloc(sizeof(ComptimeInstantiation));
    if (!inst) { free(values); return; }
    inst->fn = fn;
    inst->values = values;
    inst->n = n;
    inst->next = checker->comptime_instantiations;
    checker->comptime_instantiations = inst;
}

// Innermost-first: a nested function (were that ever legal) would shadow an
// outer type param of the same name, matching ordinary scope lookup.
Type* type_checker_lookup_type_param(TypeChecker* checker, const char* name) {
    if (!checker || !name) return NULL;
    for (size_t i = checker->tc_fctx.active_type_param_count; i-- > 0; ) {
        Type* tp = checker->tc_fctx.active_type_params[i];
        if (tp && tp->data.type_param.name &&
            strcmp(tp->data.type_param.name, name) == 0)
            return tp;
    }
    return NULL;
}

// Register a synthetic, codegen-introduced binding in the current type-checker
// scope. The defer lowering (codegen) snapshots each deferred call's arguments
// at the defer site and rewrites those argument AST nodes to synthetic
// identifiers (`__goo_deferN_argM`). When the deferred call is re-emitted at
// function exit, codegen re-runs the type checker over the rewritten call to
// recover its return type; without a binding for these synthetic names the
// checker would report a spurious "Undefined variable" for each one (the real
// snapshot value lives only in codegen's value table). Declaring the name with
// its actual snapshotted type lets re-checking resolve cleanly and pass the
// callee's argument-compatibility check. Idempotent: refreshes the type if the
// name already exists (the same synthetic name can recur across functions).
void type_checker_declare_synthetic(TypeChecker* checker, const char* name, Type* type) {
    if (!checker || !checker->current_scope || !name) return;

    // The deferred call is re-emitted at FUNCTION exit, after every nested
    // block scope codegen pushed has been popped. Bind the name in the
    // enclosing function's own scope so it outlives the block that held the
    // `defer` statement.
    Scope* home = checker->current_scope;
    while (home->parent && !home->is_function_boundary) home = home->parent;

    Variable* existing = scope_lookup_variable(home, name);
    if (existing) {
        if (type) existing->type = type;
        existing->is_initialized = 1;
        return;
    }

    Variable* var = variable_new(name, type, (Position){0, 0, 0, "defer-snapshot"});
    if (!var) return;
    var->is_builtin = 1;       // synthetic, not user-shadowable
    var->is_initialized = 1;
    scope_add_variable(home, var);
}
