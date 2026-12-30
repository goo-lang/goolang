#ifndef SHIM_SIGNATURES_H
#define SHIM_SIGNATURES_H

#include "types.h"

// P4.1: a single declarative table of every stdlib-shim CALLABLE symbol
// (fmt/os/math/strings/strconv/errors — the four hardcoded-shim packages
// plus the two source packages that still fall back to a shim per-symbol,
// see type_checker_is_shim_import in type_checker.c). This replaces the old
// param-less `type_function(NULL, 0, ret)` stubs in stdlib_package_lookup
// (expression_checker.c) with REAL parameter lists, so the ordinary call
// checker (CalleeSignature.check) can validate arity and argument types for a
// shim call exactly as it already does for a source-package export — see
// shim_signature_is_known_call's doc comment for the hook.
//
// Ground truth for every signature here is the CODEGEN arm that lowers the
// call (call_codegen.c, codegen_generate_stdlib_call and the bespoke
// fmt.*/strconv.Atoi/errors.* arms) and, one level further down, the
// runtime C prototype it calls (include/runtime.h) — never the OLD checker
// stubs, which carried no parameter info at all. Where a runtime C
// parameter is narrower than Goo's `int` (e.g. os.ReadByte's C `int`
// offset), the table still uses SHIM_PARAM_INT64: codegen already narrows
// via its own int-width coercion (codegen_generate_stdlib_call), and Goo's
// `int` keyword itself denotes int64 (see type_checker.c's "Default int"
// comments) — matching the language-level type keeps `os.ReadByte(path,
// n)` checkable against a plain `int` variable without forcing users to
// spell out int32 to match the C ABI.
//
// Value members (math.Pi, os.Args) are NOT calls and are not in this table
// — stdlib_package_lookup keeps handling them exactly as before.

// A parameter's checked type, expressed as a small tag rather than a Type*
// (built fresh per lookup from `checker`, since Type* construction needs a
// live TypeChecker for its builtin-type table).
typedef enum {
    SHIM_PARAM_STRING,
    SHIM_PARAM_INT64,        // Goo's `int` (int64) — see doc comment above
    SHIM_PARAM_FLOAT64,
    SHIM_PARAM_STRING_SLICE, // []string
    SHIM_PARAM_ERROR,        // the `error` type (?*int8)
    SHIM_PARAM_QUBIT,        // qir.Qubit (seeded in pkg->exports by seed_qir_package_exports)
    SHIM_PARAM_QRESULT,      // qir.Result (seeded in pkg->exports by seed_qir_package_exports)
    // []byte, os.WriteFile's data. Appended last so no earlier tag changes value.
    SHIM_PARAM_BYTE_SLICE,
    SHIM_PARAM_FLOAT32,
    SHIM_PARAM_UINT32,
    SHIM_PARAM_UINT64,
} ShimParamKind;

// A call's return type. Most shims return a plain builtin/slice; a few
// need a builder beyond a bare TypeKind (error, []string, and three flavors
// of !T error-union) — SHIM_RET_ATOI_RESULT, SHIM_RET_STRING_RESULT, and
// SHIM_RET_F64_RESULT are dedicated tags for those, rather than a general
// "builder function pointer": strconv.Atoi and far.Listen/Dial (M2-B1) are
// the !int64/string entries (far's rows added without a new tag — same
// shim_ret_type() case, byte-identical construction), os.ReadLine (P4.8)
// is the !string/string entry, os.ReadFile the ![]byte/string one
// (SHIM_RET_BYTES_RESULT, at the end of the enum), and far.RecvF64
// (M2-B1) is the one !float64/string entry. Entries that share a
// construction share ONE tag (not a tag per call) since building the exact
// same Type via the exact same one-line construction twice would be
// pointless duplication; see shim_ret_type()'s cases for each.
typedef enum {
    SHIM_RET_VOID,
    SHIM_RET_STRING,
    SHIM_RET_FLOAT64,
    SHIM_RET_INT32,
    SHIM_RET_BOOL,
    SHIM_RET_STRING_SLICE,
    SHIM_RET_ERROR,
    SHIM_RET_ATOI_RESULT,    // strconv.Atoi + far.Listen/Dial (all !int: int64 success / string error)
    SHIM_RET_STRING_RESULT,  // os.ReadLine: !string (string success / string error)
    SHIM_RET_F64_RESULT,     // far.RecvF64: !float64 (float64 success / string error)
    SHIM_RET_QUBIT,          // qir.Alloc / qir.QubitAt -> qir.Qubit
    SHIM_RET_QRESULT,        // qir.ResultAt -> qir.Result
    // os.ReadFile: ![]byte ([]byte success / string error), Go's result type.
    // Appended last so no earlier tag changes value.
    SHIM_RET_BYTES_RESULT,
    SHIM_RET_INT64,          // os.FileSize, qsim: Goo `int` (int64)
    SHIM_RET_FLOAT32,
    SHIM_RET_UINT32,
    SHIM_RET_UINT64,
    SHIM_RET_INT64_ERROR,    // two results: (int, error)
} ShimRetKind;

// Returns a fresh type_function() Type* for (package, name)'s call-site
// signature, or NULL if the pair is not a known shim CALLABLE (including
// every value member — math.Pi, os.Args — which the caller must keep
// resolving through its own separate path). `is_variadic`/params on the
// built Type follow the table exactly:
//   - non-variadic entry: param_types = the table's fixed params, in order.
//   - variadic entry with 0 fixed params (Println/Print/Sprint/Sprintln):
//     param_types = NULL, param_count = 0, is_variadic = 1 — the existing
//     skip_variadic_builtin path in the call checker already leaves such a
//     callee's arity/args entirely unchecked (see type_check_call_expr),
//     so these need no new hook.
//   - variadic entry with fixed params (Printf/Sprintf/Errorf): param_types
//     = [the fixed params..., a slice-of-empty-interface "any" placeholder
//     for the variadic tail], is_variadic = 1 — the "any" slice's element
//     type is an empty TYPE_INTERFACE, which type_interface_satisfied
//     accepts for every concrete type (see its "or empty interface" return
///    site), so no variadic argument's type is ever rejected; only the
//     fixed prefix (the format string) is actually checked.
Type* shim_signature_lookup(TypeChecker* checker, const char* package, const char* name);

// True iff (package, name) names a known shim CALLABLE in the table above.
// Hook for the call checker (type_check_call_expr, mirroring the source-
// export TYPE_PACKAGE arm at expression_checker.c:~3609): when a package
// selector's export-scope lookup misses (true for every shim symbol, whose
// seeded Package carries an empty exports scope), re-check here before
// giving up on the signature check — this makes shim calls get real arity/
// arg-type checking without a marker on Type or the AST node, reusing the
// table as the single source of truth for "is this shim callee real."
int shim_signature_is_known_call(const char* package, const char* name);

// True iff the table has a function of this package.
int shim_signature_has_package(const char* package);

// True iff (package, name) is a shim that provably does NOT retain a pointer
// argument past the call AND does NOT return a value aliasing one. 0 for an
// unknown pair, and 0 for every shim whose runtime body has not been audited
// — see the `non_retaining` field's comment in shim_signatures.c for the
// soundness rule and the per-package proofs.
//
// `package` is the import path (SelectorExprNode.package_path), not the name
// before the dot, which can be the name or the alias of a user package.
//
// The escape analyses reach this through goo_callee_is_non_retaining
// (nonretaining.h), which is the single predicate they both consult.
int shim_signature_is_non_retaining(const char* package, const char* name);

// True iff (package, name) is a shim that returns a SLICE whose element slots
// hold values it allocated freshly, so the returned slice is their single
// owner and releasing it should release each of them first.
//
// SEPARATE FROM shim_signature_is_non_retaining, which is about the returned
// slice VALUE aliasing an argument. This is about what is inside it. A shim can
// be non-retaining and still return borrowed elements.
//
// 0 for an unknown pair, 0 for a row that does not spell the bit, and 0 for any
// row whose return kind is not a slice — see the `returns_owned_elems` field's
// comment in shim_signatures.c for the soundness rule and Split's proof.
//
// HALF THE GUARD, as ever: this answers only what the RUNTIME BODY does. The
// caller must still confirm the local really is a slice whose element shape
// puts a releasable pointer at offset 0. codegen_arc_note_local does that.
int shim_signature_returns_owned_elems(const char* package, const char* name);

// The name of the runtime object behind a package value of type `error`, such as
// io.EOF, or NULL. That object is never freed, so a release of it does nothing.
const char* shim_error_value_symbol(const char* package, const char* name);

#endif // SHIM_SIGNATURES_H
