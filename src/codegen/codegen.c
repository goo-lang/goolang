#include "codegen.h"
#include "src/codegen/extern_decl.h"
#include "goo_assert.h"
#include "block_escape.h"
#include "release_decision.h"
#include "local_escape.h"
#include "param_escape.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static int is_value_decl(const ASTNode* decl) {
    return decl->type == AST_CONST_DECL || decl->type == AST_VAR_DECL;
}

// Why a recorded decl list cannot be emitted twice or skipped: the list head
// is recorded BEFORE its declarations are generated, and the only other writer
// of those declarations, generate_file, asks this function first.
// So whichever call arrives first emits them all, and the other finds the
// record. A failure ends the whole compile, so an early record never hides a
// retry that would have run.
// Record `decls` as generated. Returns 1 if it was recorded already.
static int value_decls_claim(CodeGenerator* codegen, ASTNode* decls) {
    for (size_t i = 0; i < codegen->value_decls_done_count; i++) {
        if (codegen->value_decls_done[i] == decls) {
            return 1;
        }
    }
    if (codegen->value_decls_done_count == codegen->value_decls_done_capacity) {
        size_t cap = codegen->value_decls_done_capacity * (size_t)2 + (size_t)8;
        codegen->value_decls_done =
            xrealloc(codegen->value_decls_done, cap * sizeof(ASTNode*));
        codegen->value_decls_done_capacity = cap;
    }
    GOO_ASSERT(codegen->value_decls_done_count < codegen->value_decls_done_capacity);
    codegen->value_decls_done[codegen->value_decls_done_count++] = decls;
    return 0;
}

int codegen_generate_value_decls(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decls) {
    if (!codegen || !checker) {
        return 0;
    }
    if (!decls) {
        return 1;
    }

    if (value_decls_claim(codegen, decls)) {
        return 1;
    }

    for (ASTNode* decl = decls; decl; decl = decl->next) {
        if (!is_value_decl(decl)) {
            continue;
        }
        if (!codegen_generate_declaration(codegen, checker, decl)) {
            return 0;
        }
    }
    return 1;
}

int codegen_generate_unit_value_decls(CodeGenerator* codegen, TypeChecker* checker,
                                      ASTNode** programs, size_t program_count) {
    if (!codegen || !checker || !programs) {
        return 0;
    }

    // The checker's list must be these files' declarations and nothing else.
    // A list from another unit would generate the wrong declarations and
    // skip these, so refuse it and do not fall back to source order.
    size_t expected = 0;
    Position where = {0};
    for (size_t i = 0; i < program_count; i++) {
        ASTNode* decls = ((ProgramNode*)programs[i])->decls;
        for (const ASTNode* decl = decls; decl; decl = decl->next) {
            if (is_value_decl(decl)) {
                expected++;
            }
        }
        if (decls) {
            where = decls->pos;
            if (value_decls_claim(codegen, decls)) {
                codegen_error(codegen, where,
                              "Internal error: const and var declarations generated twice");
                return 0;
            }
        }
    }
    if (expected != checker->value_decl_order_count) {
        codegen_error(codegen, where,
                      "Internal error: %zu const and var declaration(s), but the "
                      "type checker ordered %zu",
                      expected, checker->value_decl_order_count);
        return 0;
    }

    int ok = 1;
    for (size_t i = 0; ok && i < checker->value_decl_order_count; i++) {
        ok = codegen_generate_declaration(codegen, checker, checker->value_decl_order[i]);
    }
    return ok;
}

// The escape analyses and the release plan of one package, which emission reads. The files are
// one unit: a function can call into each of them. A result of the package before this one
// goes away, but the parameter summaries stay, because a later package asks them.
//
// ANALYSIS IS AN OPTIMISATION. After an allocation failure a result is NULL, and emission goes
// on. Without block_escape each allocation site uses the heap, without local_escape each
// address-taken local moves to the heap, and without a plan nothing is released.
void codegen_analyze_unit(CodeGenerator* codegen, ASTNode* const* files, size_t file_count) {
    ParamEscapeResult* pe = param_escape_analyze_files(files, file_count, codegen->param_escape);
    if (pe) { codegen->param_escape = pe; }

    if (codegen->block_escape) { block_escape_result_free(codegen->block_escape); }
    codegen->block_escape = block_escape_analyze_files(files, file_count, pe);

    // C1: which locals may outlive their function. The address-of promotion in
    // escape_prepass.c reads this, so it runs whatever GOO_ARC_RELEASE says.
    if (codegen->local_escape) { local_escape_result_free(codegen->local_escape); }
    codegen->local_escape = local_escape_analyze_files(files, file_count, pe);

    // A KILL SWITCH: GOO_ARC_RELEASE=0 leaves the plan NULL and emits no release at all.
    // arc-release-probe uses it to measure the reclamation, and it is the rollback if a
    // release is wrong.
    if (codegen->release_plan) { release_plan_free(codegen->release_plan); }
    const char* arc_off = getenv("GOO_ARC_RELEASE");
    codegen->release_plan = (arc_off && strcmp(arc_off, "0") == 0)
                                ? NULL : release_plan_build(pe, codegen->local_escape);
}

static int generate_file(CodeGenerator* codegen, TypeChecker* checker, ASTNode* program) {
    if (!program || program->type != AST_PROGRAM) {
        codegen_error(codegen, program ? program->pos : (Position){0}, "Expected program node");
        return 0;
    }

    ProgramNode* prog = (ProgramNode*)program;
    
    // Generate imports (TODO)
    if (prog->imports) {
        ASTNode* import = prog->imports;
        while (import) {
            // TODO: Handle imports
            import = import->next;
        }
    }
    
    // Forward-reference pre-pass: declare all plain-function prototypes before
    // emitting any body, so a call to a function defined later in the file
    // resolves (call sites use LLVMGetNamedFunction). Mirrors the type checker's
    // hoist_function_signatures.
    if (!codegen_predeclare_functions(codegen, checker, prog->decls)) {
        return 0;
    }

    // This function also runs once for each file of each imported package,
    // into this same module.
    int is_main_pass = (checker->current_package == NULL);

    // Function-generics Task 9: stamp every recorded generic instantiation's
    // specialized function BEFORE the body-emitting declaration loop below.
    // Ordering is load-bearing, not cosmetic: main's body is emitted INSIDE
    // that loop, and (once Task 10 rewires call sites) will call a mangled
    // instance symbol like `Id__int64` — that symbol must already exist in
    // the module by the time main's body is generated, exactly like the
    // plain-function predeclare pass above exists so a call to a
    // later-defined function resolves. Running the pass here, right after
    // that predeclare pass, also means an instance body that itself calls an
    // ordinary concrete function finds that callee's prototype already in
    // place.
    //
    // MAIN PACKAGE ONLY: checker->instantiations accumulates across every
    // package + main pass sharing this one TypeChecker (compile_resolved_
    // packages, goo.c) — by the time main's generate_file call
    // reaches here, every package has already been type-checked (and
    // codegen'd), so the full instantiation list is already present. Gating
    // on is_main_pass runs the worklist exactly once instead of once per package (the
    // LLVMGetNamedFunction dedup inside codegen_monomorphize would make a
    // repeat harmless, but there is no reason to redo the work).
    if (is_main_pass && !codegen_monomorphize(codegen, checker)) {
        return 0;
    }

    // Generate declarations: every const and var first (a no-op when the
    // caller already hoisted them across files), then the rest in source
    // order. A function body may use a const or var declared below it, and
    // the declaration registers its name when it is generated.
    if (!codegen_generate_value_decls(codegen, checker, prog->decls)) {
        return 0;
    }
    for (ASTNode* decl = prog->decls; decl; decl = decl->next) {
        if (is_value_decl(decl)) {
            continue;
        }
        if (!codegen_generate_declaration(codegen, checker, decl)) {
            return 0;
        }
    }

    // Must run after the loop: each global and each function that the start
    // code uses must exist in the module. The driver does the same for a
    // package, after the last of its files.
    if (is_main_pass && !codegen_finish_program_start(codegen, checker)) {
        return 0;
    }

    // Phase 7 M1 (`--emit-qir`): stamp `main` with the QIR 1.0 Adaptive Profile
    // entry-point attributes after every declaration's body has been emitted,
    // so `qir_num_qubits` and `qir_num_results` reflect all static and dynamic
    // qubit/result allocations across the module.
    if (is_main_pass && codegen->emit_qir) {
        LLVMValueRef main_fn = LLVMGetNamedFunction(codegen->module, "main");
        if (main_fn) {
            char qbuf[32];
            char rbuf[32];
            snprintf(qbuf, sizeof(qbuf), "%llu", (unsigned long long)codegen->qir_num_qubits);
            snprintf(rbuf, sizeof(rbuf), "%llu", (unsigned long long)codegen->qir_num_results);
            LLVMAddTargetDependentFunctionAttr(main_fn, "entry_point", "");
            LLVMAddTargetDependentFunctionAttr(main_fn, "qir_profiles", "adaptive_profile");
            LLVMAddTargetDependentFunctionAttr(main_fn, "output_labeling_schema", "schema_id");
            LLVMAddTargetDependentFunctionAttr(main_fn, "required_num_qubits", qbuf);
            LLVMAddTargetDependentFunctionAttr(main_fn, "required_num_results", rbuf);
        }
    }

    return codegen->error_count == 0;
}

int codegen_generate_unit(CodeGenerator* codegen, TypeChecker* checker, ASTNode* const* files,
                          size_t file_count) {
    if (!codegen || !checker || !files) { return 0; }
#if !LLVM_AVAILABLE
    codegen_error(codegen, (Position){0}, "LLVM support not available");
    return 0;
#endif
    codegen_analyze_unit(codegen, files, file_count);
    int ok = 1;
    for (size_t i = 0; ok && i < file_count; i++) { ok = generate_file(codegen, checker, files[i]); }
    return ok;
}

// Comptime value params Task 3: does this (non-method) function declaration
// carry any `comptime` parameter? Scoped to plain functions only — a
// comptime-param METHOD is intentionally left on the ordinary single-
// emission codegen path for now (its `n` stays an actual runtime parameter,
// same as before this task): Part B's call-rewiring (call_codegen.c) only
// rewrites a bare identifier call site today, so skipping a method's bare
// emission here without a matching call-site rewrite would leave any
// `obj.M(4)` call resolving to nothing. Not a regression — comptime-param
// methods already worked exactly this way (single emission, runtime `n`)
// before this task; this only changes PLAIN functions. See
// monomorphize.c's comptime worklist doc comment for the same scoping.
static int func_decl_has_comptime_param(FuncDeclNode* fd) {
    for (ASTNode* p = fd->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) continue;
        if (((VarDeclNode*)p)->is_comptime_param) return 1;
    }
    return 0;
}

int codegen_generate_declaration(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
    if (!codegen || !checker || !decl) return 0;

    switch (decl->type) {
        case AST_FUNC_DECL:
            // Function generics Task 4: a generic function template
            // (type_params != NULL) is never emitted directly — it is
            // monomorphized per concrete instantiation (M3). Skip here.
            if (((FuncDeclNode*)decl)->type_params) return 1;
            // Comptime value params Task 3: likewise, a plain (non-method)
            // function with a `comptime` parameter is monomorphized per
            // distinct value tuple (codegen_monomorphize's comptime
            // worklist, monomorphize.c) rather than emitted once under its
            // bare name. See func_decl_has_comptime_param's doc comment for
            // why methods are excluded from this skip.
            if (!((FuncDeclNode*)decl)->receiver &&
                func_decl_has_comptime_param((FuncDeclNode*)decl)) return 1;
            return codegen_generate_function_decl(codegen, checker, decl);
        case AST_VAR_DECL:
            return codegen_generate_var_decl(codegen, checker, decl);
        case AST_CONST_DECL:
            return codegen_generate_const_decl(codegen, checker, decl);
        case AST_EXTERN_DECL:
            return codegen_declare_extern(codegen, checker, (const ExternDeclNode*)decl);
        case AST_CONCEPT_DECL:
            // Concepts are compile-time only and don't generate runtime code
            return 1;
        case AST_TYPE_DECL:
            // Type declarations (e.g. `type Point struct { x int }`)
            // are compile-time only — the named type is registered with
            // the type checker so subsequent references resolve. No
            // runtime artifact is emitted.
            return 1;
        default:
            codegen_error(codegen, decl->pos, "Unknown declaration type for code generation");
            return 0;
    }
}
