#include "src/types/package_exports.h"
#include <stdlib.h>

// P4.7 (packages-B, B3): mint a synthesized TYPE_STRUCT for sync.Mutex /
// sync.WaitGroup — a single opaque-pointer field (zero-value NULL), so
// `var mu sync.Mutex` allocas 8 zeroed bytes and is usable immediately
// (Go's zero-value contract; see src/runtime/sync_shim.c for the lazy-init
// runtime side). owner_package is stamped directly here (this Type is
// never reached via type_check_type_decl, the ordinary stamping site — see
// that function's own owner_package comment) so B2's cross-package method
// resolution (type_checker_lookup_method / type_receiver_owner_package)
// treats it exactly like a real source-package exported struct: zero new
// checker logic needed beyond this seeding.
static Type* sync_make_opaque_struct(const TypeChecker* checker, Package* pkg, const char* name) {
    Type* opaque_ptr = type_pointer(type_checker_get_builtin(checker, TYPE_INT8));
    if (!opaque_ptr) return NULL;

    Type* result = type_new(TYPE_STRUCT);
    if (!result) return NULL;
    result->data.struct_type.fields = xcalloc(1, sizeof(StructField));
    if (!result->data.struct_type.fields) { free(result); return NULL; }
    result->data.struct_type.field_count = 1;
    result->data.struct_type.fields[0].name = xstrdup("_state");
    result->data.struct_type.fields[0].type = opaque_ptr;
    result->data.struct_type.fields[0].offset = 0;
    result->data.struct_type.name = xstrdup(name);
    result->size = sizeof(void*);
    result->align = sizeof(void*);
    result->owner_package = pkg;
    return result;
}

// Register `name` -> `type` as an exported TYPE in pkg->exports. is_builtin=1
// mirrors type_check_type_decl's own discriminator (type_checker.c), which
// B1's type_from_ast AST_BASIC_TYPE arm requires before resolving an export
// as a type name (guards against a same-named VALUE export shadowing it —
// see that arm's doc comment).
static void sync_export_type(Package* pkg, const char* name, Type* type) {
    Variable* v = variable_new(name, type, (Position){0, 0, 0, "sync"});
    if (!v) return;
    v->is_builtin = 1;
    v->is_initialized = 1;
    if (!scope_add_variable(pkg->exports, v)) variable_free(v);
}

// Register a method Variable "T__method" directly in pkg->exports, under
// B2's cross-package mangled-name convention (type_checker_lookup_method
// falls back to owner->exports keyed on exactly this name once a lookup in
// the current scope chain misses — true for every sync method call, since
// main's scope chain never held these Variables in the first place).
// is_builtin=0: the call-signature-check gate in type_check_call_expr
// demands `!m->is_builtin`, mirroring an ordinary user-defined method's
// Variable (type_check_function_decl never sets is_builtin either).
// Receiver is always a pointer (*Mutex / *WaitGroup) — every sync method
// mutates shared state, matching Go's sync package.
// `is_variadic` marks the built function Type variadic. With only the spliced
// receiver in param_types, `declared` at the call checker's arity gate is 0, so
// min_args is 0 and ANY argument count is admitted and left unchecked — the same
// effect fmt's Println rows get, reached differently because a method always has
// at least the receiver and so can never have the NULL param_types those rows
// rely on. testing.T's methods use it: their arguments are consumed by the
// codegen intercept, not by the signature.
static void sync_export_method(Package* pkg, Type* recv_struct, const char* method_name,
                                Type** param_types, size_t param_count, Type* return_type,
                                int is_variadic) {
    char* mangled = type_method_mangled_name(recv_struct->data.struct_type.name, method_name);
    if (!mangled) return;

    Type* recv_ptr = type_pointer(recv_struct);
    size_t total = param_count + 1;
    Type** all_params = malloc(sizeof(Type*) * total);
    if (!all_params) { free(mangled); return; }
    all_params[0] = recv_ptr;
    for (size_t i = 0; i < param_count; i++) all_params[i + 1] = param_types[i];
    Type* func_type = type_function(all_params, total, return_type);
    if (func_type) func_type->data.function.is_variadic = is_variadic;
    free(all_params);

    Variable* v = variable_new(mangled, func_type, (Position){0, 0, 0, "sync"});
    free(mangled);
    if (!v) return;
    v->is_initialized = 1;
    if (!scope_add_variable(pkg->exports, v)) variable_free(v);
}

// Populate the sync package's exports: types Mutex/WaitGroup plus their
// method set (Mutex.Lock/Unlock, WaitGroup.Add/Done/Wait — the roadmap's
// P4.7 acceptance surface). Non-static (declared in package_exports.h): called from
// BOTH goo.c's seed_imported_stdlib_markers (main's own `import "sync"`)
// and type_checker.c's seed_package_own_shim_imports (a vendored/local
// package's own `import "sync"` — P6 M2-B1 Task 10). Idempotence guard: a
// package can reach this seeding from at most one of those two call sites
// in practice (each Package* is seeded once, keyed by import path via
// type_checker_add_package), but the guard makes double-seeding a same
// Package* harmless rather than relying on that invariant — cheap
// insurance against a duplicate Mutex/WaitGroup export if a future caller
// ever seeds the same Package* twice.
void seed_sync_package_exports(const TypeChecker* checker, Package* pkg) {
    if (scope_lookup_variable(pkg->exports, "Mutex")) return;

    Type* void_t = type_checker_get_builtin(checker, TYPE_VOID);
    Type* int_t = type_checker_get_builtin(checker, TYPE_INT64);  // Go "int"

    Type* mutex_t = sync_make_opaque_struct(checker, pkg, "Mutex");
    Type* wg_t = sync_make_opaque_struct(checker, pkg, "WaitGroup");
    if (!mutex_t || !wg_t) return;

    sync_export_type(pkg, "Mutex", mutex_t);
    sync_export_type(pkg, "WaitGroup", wg_t);

    sync_export_method(pkg, mutex_t, "Lock", NULL, 0, void_t, 0);
    sync_export_method(pkg, mutex_t, "Unlock", NULL, 0, void_t, 0);

    Type* add_params[] = { int_t };
    sync_export_method(pkg, wg_t, "Add", add_params, 1, void_t, 0);
    sync_export_method(pkg, wg_t, "Done", NULL, 0, void_t, 0);
    sync_export_method(pkg, wg_t, "Wait", NULL, 0, void_t, 0);
}

// `os` exports a TYPE WITH A METHOD SET (File.Write), which is the same reason
// sync and testing are bespoke: stdlib_package_lookup returns a bare Type for a
// (package, name) pair and cannot model a method set, and shim_signatures.c's
// SHIM_TABLE has no way to express a receiver.
//
// The struct mirrors sync's opaque shape, with ONE difference that matters: the
// single field is the file DESCRIPTOR, and the runtime agrees that it sits at
// offset 0 (struct goo_os_file, src/runtime/io.c). No Goo program can name the
// field, so the fd stays as private as it was when os.Stdout was a bare int64 —
// what changes is that it now has a method set and a stable address.
//
// os.File.Write is NOT backed by a Goo function. Its implementation is a
// codegen-emitted adapter carrying this exact signature, which calls the scalar
// runtime goo_os_file_write and packs the (int, error) result. The adapter is
// named with the ordinary mangled package symbol, so every existing consumer —
// the direct method-call path and the interface thunk builder alike — resolves
// it with no special case. See codegen_get_or_emit_shim_method_adapter.
void seed_os_package_exports(const TypeChecker* checker, Package* pkg) {
    if (scope_lookup_variable(pkg->exports, "File")) return;

    Type* file_t = sync_make_opaque_struct(checker, pkg, "File");
    if (!file_t) return;
    sync_export_type(pkg, "File", file_t);

    // Write(p []byte) (int, error) — Go's exact signature. The tuple result is
    // a real multi-value return, the same shape a user function written
    // `func f() (int, error)` produces, so `n, err := w.Write(p)` destructures
    // through the ordinary path.
    Type* byte_t = type_checker_get_builtin(checker, TYPE_UINT8);
    Type* bytes_t = type_slice(byte_t);
    Type* int_t = type_checker_get_builtin(checker, TYPE_INT64);   // Go "int"
    Type* err_t = type_checker_error_type(checker);
    if (!bytes_t || !int_t || !err_t) return;

    // A multi-value result is an ANONYMOUS struct whose fields carry the
    // parser's synthetic `_0`, `_1` names — the same shape
    // declare_function_signature builds for `func f() (int, error)` and the
    // same shape the comma-ok arms synthesize. Building it by hand here rather
    // than inventing a tuple type is what lets `n, err := w.Write(p)`
    // destructure through the ordinary path with no new case anywhere.
    Type* ret_t = type_new(TYPE_STRUCT);
    if (!ret_t) return;
    ret_t->data.struct_type.fields = xcalloc(2, sizeof(StructField));
    if (!ret_t->data.struct_type.fields) { free(ret_t); return; }
    ret_t->data.struct_type.field_count = 2;
    ret_t->data.struct_type.name = NULL;
    ret_t->data.struct_type.is_result_list = true;
    ret_t->data.struct_type.fields[0].name = xstrdup("_0");
    ret_t->data.struct_type.fields[0].type = int_t;
    ret_t->data.struct_type.fields[0].offset = 0;
    ret_t->data.struct_type.fields[1].name = xstrdup("_1");
    ret_t->data.struct_type.fields[1].type = err_t;
    ret_t->data.struct_type.fields[1].offset = 0;

    Type* params[] = { bytes_t };
    sync_export_method(pkg, file_t, "Write", params, 1, ret_t, 0);
}

// Phase 7 M1 (Quantum QIR): seed the `qir` package's two opaque handle types,
// `qir.Qubit` and `qir.Result`. Both are single-field opaque structs (`_state`
// pointer at offset 0) stamped with `owner_package = pkg` so type identity and
// `--emit-program` JSON serialization treat them identically to `sync.Mutex`
// and `os.File`. All `qir.*` functions live in `src/types/shim_signatures.c`,
// which looks up these exact `Type*` pointers out of `pkg->exports` to preserve
// pointer identity across annotations and call signatures.
void seed_qir_package_exports(const TypeChecker* checker, Package* pkg) {
    if (scope_lookup_variable(pkg->exports, "Qubit")) {
        return;
    }

    Type* qubit_t = sync_make_opaque_struct(checker, pkg, "Qubit");
    Type* result_t = sync_make_opaque_struct(checker, pkg, "Result");
    if (!qubit_t || !result_t) {
        return;
    }

    sync_export_type(pkg, "Qubit", qubit_t);
    sync_export_type(pkg, "Result", result_t);
}

// `goo test`: the testing package's exports. A bespoke shim for the same reason
// sync is one — it exports a TYPE WITH A METHOD SET, which
// stdlib_package_lookup's per-symbol table cannot model (it returns a bare Type
// for a (package, name) pair, never a method set).
//
// It also CANNOT live in shim_signatures.c's SHIM_TABLE: ShimParamKind is a
// closed enum (STRING/INT64/FLOAT64/ERROR/STRING_SLICE) with no func kind, and
// testing.Run takes func(*T). This path builds real Type*, so a func-typed
// parameter is an ordinary type_function — which is exactly why the design uses
// it.
// Defined below, beside seed_time_package_exports. Forward-declared because
// this function sits next to its sync sibling for readability rather than after
// the helper it borrows. Named `shim_` not `time_`: it exports a package-level
// function for ANY bespoke shim, and testing uses it too — a name that implies
// one package is what made the stdlib-coverage scanner attribute testing.Run to
// `time`.
static void shim_export_func(Package* pkg, const char* name, Type** param_types,
                             size_t param_count, Type* return_type);

void seed_testing_package_exports(const TypeChecker* checker, Package* pkg) {
    if (scope_lookup_variable(pkg->exports, "T")) return;

    Type* void_t   = type_checker_get_builtin(checker, TYPE_VOID);
    Type* string_t = type_checker_get_builtin(checker, TYPE_STRING);

    // Opaque one-pointer struct, exactly like sync.Mutex: the runtime owns the
    // real per-test state and Goo only ever passes *T around.
    Type* t_ty = sync_make_opaque_struct(checker, pkg, "T");
    if (!t_ty) return;
    sync_export_type(pkg, "T", t_ty);

    // Run(name string, fn func(*T)) — the func-typed parameter that rules out
    // the SHIM_TABLE route. Passing the test as a VALUE is what lets the runtime
    // own its frame, which is what makes t.Fatal able to stop a test at all.
    Type* tp_ty = type_pointer(t_ty);
    Type* fn_params[] = { tp_ty };
    Type* fn_ty = type_function(fn_params, 1, void_t);
    Type* run_params[] = { string_t, fn_ty };
    shim_export_func(pkg, "Run", run_params, 2, void_t);
    shim_export_func(pkg, "Summary", NULL, 0, void_t);

    // Methods are declared with ZERO fixed params: their arguments are consumed
    // by the codegen intercept (call_codegen.c), the same way the variadic fmt
    // rows are left unchecked here.
    sync_export_method(pkg, t_ty, "Error", NULL, 0, void_t, 1);
    // The -f variants: their FORMAT plus arguments are consumed by the codegen
    // intercept, which hands the whole call to fmt.Sprintf's own lowering.
    sync_export_method(pkg, t_ty, "Errorf", NULL, 0, void_t, 1);
    sync_export_method(pkg, t_ty, "Logf",   NULL, 0, void_t, 1);
    sync_export_method(pkg, t_ty, "Log",   NULL, 0, void_t, 1);
    sync_export_method(pkg, t_ty, "Fail",  NULL, 0, void_t, 0);
    // Fatal/Fatalf/FailNow: Error/Errorf/Fail plus a stop. The stop happens in
    // the runtime, which owns the test's call frame.
    sync_export_method(pkg, t_ty, "Fatal",   NULL, 0, void_t, 1);
    sync_export_method(pkg, t_ty, "Fatalf",  NULL, 0, void_t, 1);
    sync_export_method(pkg, t_ty, "FailNow", NULL, 0, void_t, 0);
}

// P4.6 (packages-C, C1): mint the Time struct — a single int64 field holding
// wall-clock nanoseconds since the Unix epoch. Unlike sync's opaque-pointer
// field (lazy runtime init required — a zero-filled pthread_mutex_t is not
// portably valid), a plain int64 IS its own valid zero value: `var t
// time.Time` zero-values to nanos=0 and is immediately meaningful (the Unix
// epoch), so no lazy-init machinery is needed on the runtime side at all —
// see src/runtime/time_shim.c, which is a stateless wrap of the platform
// clock primitives. owner_package is stamped directly here for the same
// reason sync_make_opaque_struct stamps it: this Type never passes through
// type_check_type_decl, the ordinary stamping site.
static Type* time_make_time_struct(const TypeChecker* checker, Package* pkg) {
    Type* nanos_t = type_checker_get_builtin(checker, TYPE_INT64);
    if (!nanos_t) return NULL;

    Type* result = type_new(TYPE_STRUCT);
    if (!result) return NULL;
    result->data.struct_type.fields = xcalloc(1, sizeof(StructField));
    if (!result->data.struct_type.fields) { free(result); return NULL; }
    result->data.struct_type.field_count = 1;
    result->data.struct_type.fields[0].name = xstrdup("_nanos");
    result->data.struct_type.fields[0].type = nanos_t;
    result->data.struct_type.fields[0].offset = 0;
    result->data.struct_type.name = xstrdup("Time");
    result->size = sizeof(int64_t);
    result->align = sizeof(int64_t);
    result->owner_package = pkg;
    return result;
}

// P4.6 (packages-C, C1): mint the Duration type — Go's `type Duration
// int64` — via the same named-type clone type_check_type_decl uses for an
// ordinary user `type MyInt int` (type_checker.c: clone the shared int64
// builtin singleton rather than mutate it in place, since every other int64
// value in the program shares that singleton pointer). This gives
// time.Duration a genuinely distinct Type (so diagnostics print "Duration",
// and `time.Duration` resolves as a real type name via the same
// is_builtin=1 export mechanism sync.Mutex uses) while staying int64-KIND
// compatible for every arithmetic/argument check downstream — those compare
// operand KIND and WIDTH only (type_check_arithmetic_op,
// expression_checker.c's numeric argument-compatibility gate), never name
// identity, which is exactly the effect Go's untyped-constant rule gives
// `50 * time.Millisecond`.
static Type* time_make_duration_type(const TypeChecker* checker, Package* pkg) {
    Type* builtin = type_checker_get_builtin(checker, TYPE_INT64);
    if (!builtin) return NULL;
    Type* result = type_copy(builtin);
    if (!result) return NULL;
    free(result->name);
    result->name = xstrdup("Duration");
    result->owner_package = pkg;
    return result;
}

// Register `name` -> `type` as an exported TYPE in pkg->exports — same
// contract as sync_export_type (is_builtin=1 is what lets B1's
// type_from_ast AST_BASIC_TYPE arm resolve `time.Duration`/`time.Time` as
// type names, not a same-named value export).
static void time_export_type(Package* pkg, const char* name, Type* type) {
    Variable* v = variable_new(name, type, (Position){0, 0, 0, "time"});
    if (!v) return;
    v->is_builtin = 1;
    v->is_initialized = 1;
    if (!scope_add_variable(pkg->exports, v)) variable_free(v);
}

// Register a package-level VALUE member (Nanosecond/Microsecond/Millisecond/
// Second) — is_builtin stays 0, unlike time_export_type above: these names
// resolve as ordinary VALUES (mirrors math.Pi/os.Args), never as type names,
// so they must not satisfy the type_from_ast is_builtin=1 gate that
// time_export_type's Duration/Time exports rely on.
static void time_export_value(Package* pkg, const char* name, Type* type) {
    Variable* v = variable_new(name, type, (Position){0, 0, 0, "time"});
    if (!v) return;
    v->is_initialized = 1;
    if (!scope_add_variable(pkg->exports, v)) variable_free(v);
}

// Register a plain package-level function Variable (Sleep, Now — no
// receiver splicing, unlike a method). expression_checker.c's package-
// function-call arm resolves these straight out of pkg->exports by
// identity, same mechanism as a real source-compiled package's exports.
static void shim_export_func(Package* pkg, const char* name, Type** param_types,
                              size_t param_count, Type* return_type) {
    Type* func_type = type_function(param_types, param_count, return_type);
    if (!func_type) return;
    Variable* v = variable_new(name, func_type, (Position){0, 0, 0, "time"});
    if (!v) return;
    v->is_initialized = 1;
    if (!scope_add_variable(pkg->exports, v)) variable_free(v);
}

// Register a method Variable "T__method" under B2's cross-package mangled-
// name convention, exactly like sync_export_method, EXCEPT the receiver is
// a VALUE (`recv_struct` itself), not `type_pointer(recv_struct)` — Go: all
// of time.Time's methods (UnixNano included) are value receivers, since
// Time is an immutable value type, unlike every sync primitive (which
// mutates shared state through a pointer receiver).
static void time_export_method(Package* pkg, Type* recv_struct, const char* method_name,
                                Type** param_types, size_t param_count, Type* return_type) {
    char* mangled = type_method_mangled_name(recv_struct->data.struct_type.name, method_name);
    if (!mangled) return;

    size_t total = param_count + 1;
    Type** all_params = malloc(sizeof(Type*) * total);
    if (!all_params) { free(mangled); return; }
    all_params[0] = recv_struct;
    for (size_t i = 0; i < param_count; i++) all_params[i + 1] = param_types[i];
    Type* func_type = type_function(all_params, total, return_type);
    free(all_params);

    Variable* v = variable_new(mangled, func_type, (Position){0, 0, 0, "time"});
    free(mangled);
    if (!v) return;
    v->is_initialized = 1;
    if (!scope_add_variable(pkg->exports, v)) variable_free(v);
}

// Populate the time package's exports: types Duration/Time, functions
// Sleep(Duration)/Now() Time, method Time.UnixNano() int64, and the four
// Duration constants. Mirrors seed_sync_package_exports's structure but
// every export here is a plain package-level symbol (no receiver splicing)
// except UnixNano, and UnixNano's receiver is a VALUE (Go: `func (t Time)
// UnixNano() int64`) rather than sync's uniform pointer receiver — see
// time_export_method's doc comment. Non-static (declared in package_exports.h) and
// idempotence-guarded for the same reason seed_sync_package_exports is —
// see that function's doc comment.
void seed_time_package_exports(const TypeChecker* checker, Package* pkg) {
    if (scope_lookup_variable(pkg->exports, "Duration")) return;

    Type* void_t = type_checker_get_builtin(checker, TYPE_VOID);
    Type* int64_t_ty = type_checker_get_builtin(checker, TYPE_INT64);

    Type* duration_t = time_make_duration_type(checker, pkg);
    Type* time_t_ty = time_make_time_struct(checker, pkg);
    if (!duration_t || !time_t_ty) return;

    time_export_type(pkg, "Duration", duration_t);
    time_export_type(pkg, "Time", time_t_ty);

    Type* sleep_params[] = { duration_t };
    shim_export_func(pkg, "Sleep", sleep_params, 1, void_t);
    shim_export_func(pkg, "Now", NULL, 0, time_t_ty);

    // time.After(Duration) <-chan Time
    Type* after_params[] = { duration_t };
    shim_export_func(pkg, "After", after_params, 1,
                     type_directed_channel(time_t_ty, CHANNEL_RECEIVE_ONLY));

    time_export_method(pkg, time_t_ty, "UnixNano", NULL, 0, int64_t_ty);

    // Duration constants (Go: Nanosecond=1, Microsecond=1e3, Millisecond=1e6,
    // Second=1e9). Only the TYPE is seeded here — expression_checker.c's
    // generic package-export lookup resolves `time.Millisecond` to this
    // Duration Type with no further checker changes needed (same path Sleep/
    // Now use). The actual constant VALUE is emitted by a codegen intercept
    // (composite_codegen.c, math.Pi's pattern) since there is no general
    // codegen path for an arbitrary package-level exported value member.
    time_export_value(pkg, "Nanosecond", duration_t);
    time_export_value(pkg, "Microsecond", duration_t);
    time_export_value(pkg, "Millisecond", duration_t);
    time_export_value(pkg, "Second", duration_t);
}
