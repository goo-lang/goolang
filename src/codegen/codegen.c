#include "codegen.h"
#include "extern_codegen.h"
#include "goo_assert.h"
#include "block_escape.h"
#include "release_decision.h"
#include "local_escape.h"
#include "param_escape.h"
#include "value_scope.h"
#include "src/codegen/alloc.h"
#include "src/codegen/coerce.h"
#include "src/codegen/extern_symbols.h"
#include "src/codegen/wasm.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// P4.3 (packages-B): the single source of truth for the `goo_pkg__<pkg>__
// <base>` mangling scheme, taking the package NAME directly rather than
// reading it off checker->current_package. codegen_package_symbol_name
// (below) covers the DEFINITION side, where the current package being
// codegen'd IS the owner. Cross-package method CALL/VALUE sites need the
// opposite direction: codegen'ing main (current_package == NULL) but
// calling a method whose RECEIVER type is owned by some OTHER, already-
// compiled package (type_receiver_owner_package, types.h) — this variant
// lets those call sites build the exact same symbol from that package's own
// name. Returns NULL if either argument is NULL/empty; malloc'd, caller frees.
char* codegen_pkg_mangled_symbol(const char* pkg_name, const char* base) {
    if (!pkg_name || !pkg_name[0] || !base) return NULL;
    size_t need = strlen("goo_pkg__") + strlen(pkg_name) + strlen("__")
                + strlen(base) + 1;
    char* out = malloc(need);
    if (!out) return NULL;
    snprintf(out, need, "goo_pkg__%s__%s", pkg_name, base);
    return out;
}

// stdlib Phase 0 (Task 4): compute the LLVM symbol name for a top-level symbol
// emitted while codegenning a non-main package. For the main package
// (checker->current_package == NULL) this returns NULL and a method keeps the
// BARE name `T__m` (codegen_symbol_name has the other names). Otherwise it returns a
// malloc'd `goo_pkg__<pkg>__<base>` (caller frees). `base` is the type-checker
// lookup key — the bare function name for a plain/top-level function, or the
// method-mangled `T__m` for a method — so BOTH plain functions and methods (and
// any future top-level symbol) get the package prefix and never collide with
// main's bare symbols. This is the single source of truth for cross-package
// mangling, shared by function_codegen.c and error_union_codegen.c.
char* codegen_package_symbol_name(TypeChecker* checker, const char* base) {
    if (!checker || !checker->current_package
                 || !checker->current_package->name || !base) {
        return NULL;
    }
    return codegen_pkg_mangled_symbol(checker->current_package->name, base);
}

// A bare name of package main is also a C name (issue #723): the linker gives a
// function `write` of the program to the runtime, and the optimiser takes a function
// `sqrt` for the C function. So the main package has a prefix too, with a dot, which no
// name in C or Goo has. A method (T__m) and a generic instance (f__int64) keep their names.
// The names in an object of --target stay, because C calls them.
char* codegen_symbol_name(const CodeGenerator* codegen, TypeChecker* checker, const char* name) {
    GOO_ASSERT(codegen != NULL && checker != NULL && name != NULL);
    if (checker->current_package) {
        return codegen_package_symbol_name(checker, name);
    }
    if (codegen->freestanding || (strcmp(name, "main") == 0)) {
        return NULL;
    }
    static const char prefix[] = "goo_main.";
    const size_t size = sizeof(prefix) + strlen(name);
    char* symbol = xmalloc(size);
    snprintf(symbol, size, "%s%s", prefix, name);
    return symbol;
}

// Code generator initialization and cleanup

CodeGenerator* codegen_new(const char* module_name __attribute__((unused))) {
#if LLVM_AVAILABLE
    // Zeroed, not xmalloc: a field that no line below sets would otherwise
    // start with whatever the heap held. func_lit_counter is one, and it is
    // the suffix of every `__goo_lit_<n>` name, so the emitted IR changed from
    // run to run under a PIE build (measured 2026-11-28 with the clang 23.1.5
    // build: two runs on examples/main_exit_probe.goo gave two names).
    CodeGenerator* codegen = xcalloc(1, sizeof(CodeGenerator));
    if (!codegen) return NULL;
    
    // Initialize LLVM core
    codegen->context = LLVMContextCreate();
    codegen->module = LLVMModuleCreateWithNameInContext(module_name, codegen->context);
    codegen->builder = LLVMCreateBuilderInContext(codegen->context);
    
    codegen->target_machine = NULL;
    codegen->current_function = NULL;
    codegen->current_function_info = NULL;
    
    // Initialize symbol tables
    codegen->value_table = NULL;
    codegen->value_table_size = 0;
    codegen->value_table_capacity = 0;
    
    codegen->type_cache = NULL;
    codegen->type_cache_size = 0;
    codegen->type_cache_capacity = 0;

    codegen->struct_cache_keys = NULL;
    codegen->struct_cache_vals = NULL;
    codegen->struct_cache_size = 0;
    codegen->struct_cache_cap = 0;

    codegen->structeq_cache_keys = NULL;
    codegen->structeq_cache_vals = NULL;
    codegen->structeq_cache_size = 0;
    codegen->structeq_cache_cap = 0;
    codegen->structeq_counter = 0;

    codegen->typeeq_cache_keys = NULL;
    codegen->typeeq_cache_vals = NULL;
    codegen->typeeq_cache_size = 0;
    codegen->typeeq_cache_cap = 0;
    codegen->typeeq_counter = 0;
    codegen->uncmpeq_fn = NULL;

    // Loop-context stack (break/continue targets) starts empty.
    codegen->cfctx.loop_depth = 0;

    // gofmt-syntax-b Task 1: no label pending a push yet. loop_label/
    // loop_is_loop need no init — every slot < loop_depth is written before
    // it is ever read (set at push time, same convention as
    // loop_break_bb/loop_continue_bb above, which also start uninitialized).
    codegen->cfctx.pending_label = NULL;

    // gofmt-syntax-b Task 2: no goto labels registered yet (per-function
    // reset happens in codegen_enter_function, since — unlike loop_depth —
    // this table isn't push/pop self-balancing within a function).
    codegen->cfctx.goto_label_count = 0;

    // gofmt-syntax-b Task 3: fallthrough-target stack starts empty — push/
    // pop self-balances within codegen_generate_switch_stmt, same
    // convention as loop_depth above.
    codegen->cfctx.fallthrough_depth = 0;

    // Arena-regions Task 3: arena stack starts empty — codegen_emit_alloc
    // stays on the goo_alloc path until Task 6's `arena{}` lowering pushes.
    codegen->arena_depth = 0;
    // Arena-regions Task 7c: no analysis result until codegen_generate_
    // program runs param_escape_analyze/block_escape_analyze over the
    // program it's about to emit.
    codegen->block_escape = NULL;
    codegen->release_plan = NULL;
    codegen->local_escape = NULL;
    codegen->local_escape_program = NULL;
    codegen->param_escape = NULL;

    // Error reporting
    codegen->current_file = NULL;
    codegen->error_count = 0;
    codegen->warning_count = 0;
    
    // Target information
    codegen->target_triple = NULL;
    codegen->target_cpu = NULL;
    codegen->target_features = NULL;
    codegen->sim_link = 0;

    // P3.10: driver overwrites this from -O right after codegen_new.
    codegen->opt_level = 0;

    // P3.11: driver overwrites these from -l/--link right after codegen_new.
    codegen->link_libs = NULL;
    codegen->link_lib_count = 0;

    // Driver overwrites these from --linker/--link-flag right after
    // codegen_new, the same way it does link_libs above.
    codegen->linker = NULL;
    codegen->link_flags = NULL;
    codegen->link_flag_count = 0;

    // WebAssembly configuration
    codegen->wasm_configured = 0;
    codegen->is_wasm_target = 0;

    // Deferred global initializers (Task 2 / var-init cluster) — empty
    // until codegen_generate_var_decl's module-scope path defers one.
    codegen->deferred_global_inits = NULL;
    codegen->deferred_global_init_count = 0;
    codegen->deferred_global_init_capacity = 0;

    // Function-generics Task 8: substitution environment — unset (NULL/0)
    // until Task 9/10 populate it around a monomorphized instantiation's
    // codegen. NULL here makes codegen_resolve_type identity and TYPE_PARAM
    // unreachable in codegen_type_to_llvm on the non-generic path.
    codegen->active_subst = NULL;
    codegen->active_subst_n = 0;

    // Function-generics Task 9: no override until codegen_generate_function_
    // instance installs one around a single instantiation's stamping.
    codegen->symbol_override = NULL;
    codegen->emit_qir = 0;
    codegen->qir_num_qubits = 0;
    codegen->qir_num_results = 0;

    // Comptime value params Task 3: no active comptime instance until
    // codegen_generate_comptime_function_instance installs one around a
    // single instantiation's stamping (monomorphize.c) — mirrors
    // active_subst/active_subst_n just above, one axis over.
    codegen->active_comptime_values = NULL;
    codegen->active_comptime_value_n = 0;

    // Declare runtime functions
    codegen_declare_runtime_functions(codegen);
    
    // Configure WebAssembly-specific features if targeting WASM
    if (codegen->target_triple && strstr(codegen->target_triple, "wasm32")) {
        codegen->is_wasm_target = 1;
        codegen_declare_wasm_runtime_functions(codegen);
        codegen_configure_wasm_concurrency(codegen);
    }
    
    return codegen;
#else
    // calloc as in the LLVM branch above, so the two branches agree: a field
    // this branch does not assign reads as zero, not as heap bytes.
    CodeGenerator* codegen = xcalloc(1, sizeof(CodeGenerator));
    if (!codegen) return NULL;

    codegen->error_message = xstrdup("LLVM support not available in this build");
    codegen->llvm_unavailable = 1;
    codegen->current_file = NULL;
    codegen->error_count = 0;
    codegen->warning_count = 0;
    return codegen;
#endif
}

void codegen_free(CodeGenerator* codegen) {
    if (!codegen) return;
    codegen_free_externs(codegen);
    
#if LLVM_AVAILABLE
    if (codegen->builder) {
        LLVMDisposeBuilder(codegen->builder);
    }
    if (codegen->module) {
        LLVMDisposeModule(codegen->module);
    }
    if (codegen->context) {
        LLVMContextDispose(codegen->context);
    }
    if (codegen->target_machine) {
        LLVMDisposeTargetMachine(codegen->target_machine);
    }
    
    // Free symbol tables
    if (codegen->value_table) {
        for (size_t i = 0; i < codegen->value_table_size; i++) {
            if (codegen->value_table[i]) {
                value_info_free(codegen->value_table[i]);
            }
        }
        free(codegen->value_table);
    }
    
    if (codegen->type_cache) {
        free(codegen->type_cache);
    }

    free(codegen->struct_cache_keys);
    free(codegen->struct_cache_vals);

    free(codegen->structeq_cache_keys);
    free(codegen->structeq_cache_vals);

    free(codegen->typeeq_cache_keys);
    free(codegen->typeeq_cache_vals);

    // The deferred-init array holds borrowed pointers (globals owned by the
    // module, expressions by the AST, types by the type system) — free only
    // the array itself.
    free(codegen->deferred_global_inits);
    // Borrowed pointers into the AST: free only the array.
    free(codegen->value_decls_done);
    codegen_interface_rows_free(codegen->interface_rows);

    free(codegen->current_file);
    free(codegen->target_triple);
    free(codegen->target_cpu);
    free(codegen->target_features);

    // Arena-regions Task 7c: free the block-escape analysis result computed
    // at codegen_generate_program entry (borrowed AST-node pointers inside
    // it are not owned, so this frees only the result's own storage).
    if (codegen->block_escape) {
        block_escape_result_free(codegen->block_escape);
    }
    if (codegen->release_plan) {
        release_plan_free(codegen->release_plan);
    }
    if (codegen->local_escape) {
        local_escape_result_free(codegen->local_escape);
    }
    if (codegen->param_escape) {
        param_escape_result_free(codegen->param_escape);
    }
#else
    free(codegen->error_message);
    free(codegen->current_file);
#endif
    
    free(codegen);
}

static int is_value_decl(const ASTNode* decl) {
    return decl->type == AST_CONST_DECL || decl->type == AST_VAR_DECL;
}

// Why a recorded decl list cannot be emitted twice or skipped: the list head
// is recorded BEFORE its declarations are generated, and the only other writer
// of those declarations, codegen_generate_program, asks this function first.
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
    checker->in_codegen = true;
    for (size_t i = 0; ok && i < checker->value_decl_order_count; i++) {
        ok = codegen_generate_declaration(codegen, checker, checker->value_decl_order[i]);
    }
    checker->in_codegen = false;
    return ok;
}

static int generate_program(CodeGenerator* codegen, TypeChecker* checker, ASTNode* program) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, program->pos, "LLVM support not available");
    return 0;
#endif
    
    if (program->type != AST_PROGRAM) {
        codegen_error(codegen, program->pos, "Expected program node");
        return 0;
    }

    // Arena-regions Task 7c: run the param-escape (7a) and block-escape (7b)
    // analyses over the SAME `program` AST codegen is about to emit from, so
    // every alloc-site ASTNode* pointer codegen_emit_alloc later passes to
    // codegen_arena_eligible matches a decision recorded here by identity.
    // codegen_generate_program may run once per package (main pass plus one
    // pass per imported package into this same module) — the re-entry guard
    // frees any prior result before overwriting so repeat calls don't leak.
    // Analysis is an optimization, not a correctness precondition: if either
    // step returns NULL (allocation failure), leave block_escape NULL and
    // CONTINUE — codegen_arena_eligible then treats every site as escaping
    // (heap), which is the same fail-safe default this gate already has for
    // every unclassified site. Do NOT abort codegen on analysis failure.
    if (codegen->block_escape) {
        block_escape_result_free(codegen->block_escape);
        codegen->block_escape = NULL;
    }
    ParamEscapeResult* pe = param_escape_analyze(program);
    codegen->block_escape = block_escape_analyze(program, pe); // does NOT retain pe

    // C1: which locals may outlive their function. The address-of promotion
    // in function_codegen.c reads this, so it runs whatever GOO_ARC_RELEASE
    // says. A NULL result (allocation failure) promotes every address-taken
    // local: a leak, never a dangling pointer.
    if (codegen->local_escape) {
        local_escape_result_free(codegen->local_escape);
        codegen->local_escape = NULL;
    }
    codegen->local_escape = local_escape_analyze(program, pe); // does NOT retain pe
    codegen->local_escape_program = program;
    // Kept, not freed: the pointer-receiver rule reads it during emission.
    if (codegen->param_escape) { param_escape_result_free(codegen->param_escape); }
    codegen->param_escape = pe;

    // T4: the release plan, from the SAME `program`, for the same reason the two
    // analyses above run here -- a verdict is looked up by (function name, local
    // name) while that function is being emitted. release_plan_analyze runs
    // param_escape and local_escape itself, so it takes no summaries.
    //
    // A KILL SWITCH, because this is the first feature in the compiler that frees
    // memory: GOO_ARC_RELEASE=0 leaves the plan NULL and emits no release at all.
    // release_plan_should_release is conservative on a NULL plan, so the whole
    // feature turns off through one door. arc-release-probe uses it to measure the
    // reclamation differentially, and it is the rollback if this misbehaves.
    if (codegen->release_plan) {
        release_plan_free(codegen->release_plan);
        codegen->release_plan = NULL;
    }
    {
        const char* arc_off = getenv("GOO_ARC_RELEASE");
        if (!(arc_off && strcmp(arc_off, "0") == 0)) {
            codegen->release_plan = release_plan_analyze(program);
        }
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

    // goo.global_init belongs to the MAIN package only (Task 2b):
    // codegen_generate_program also runs once per imported package into this
    // same module, and a package can never defer (codegen_generate_var_decl
    // rejects package-scope deferral cleanly). The prototype is created by
    // the first deferral (codegen_defer_global_init), which happens while
    // the const and var declarations are generated, before any function
    // body, so main's prologue finds it whatever file or line holds the var.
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
    // packages, goo.c) — by the time main's codegen_generate_program call
    // reaches here, every package has already been type-checked (and
    // codegen'd), so the full instantiation list is already present. Gating
    // on is_main_pass, as the goo.global_init fill below is, runs the worklist exactly once instead of once per package (the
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

    // Fill in goo.global_init's body from whatever was deferred while
    // generating the declarations above. Must run after the loop: every
    // global and every function this initializer might call (e.g. `var w =
    // double(x)`) needs to already exist in the module. Main pass only —
    // see is_main_pass above.
    if (is_main_pass && !codegen_generate_global_init_function(codegen, checker)) {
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

// Main code generation entry point
int codegen_generate_program(CodeGenerator* codegen, TypeChecker* checker, ASTNode* program) {
    if (!codegen || !checker || !program) { return 0; }
    checker->in_codegen = true;
    const int ok = generate_program(codegen, checker, program);
    checker->in_codegen = false;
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

#if LLVM_AVAILABLE

// Value management
ValueInfo* value_info_new(const char* name, LLVMValueRef llvm_value, Type* goo_type) {
    ValueInfo* info = xmalloc(sizeof(ValueInfo));
    if (!info) return NULL;
    
    info->name = name ? xstrdup(name) : NULL;
    info->llvm_value = llvm_value;
    info->goo_type = goo_type;
    info->is_lvalue = 0;
    info->is_moved = 0;
    info->is_initialized = 1;
    
    return info;
}

void value_info_free(ValueInfo* info) {
    if (!info) return;
    free(info->name);
    free(info);
}

ValueInfo* codegen_lookup_value(CodeGenerator* codegen, const char* name) {
    if (!codegen || !name) return NULL;

    // Search from the end so the most-recently added binding shadows earlier
    // ones.  This gives correct LIFO (innermost-scope-wins) semantics without
    // a full scope stack.  It also fixes the multiple-catch-block bug where
    // each `catch e {}` adds a new entry for `e`; FIFO would always return the
    // first entry (wrong alloca), whereas LIFO correctly returns the latest.
    for (size_t i = codegen->value_table_size; i > 0; i--) {
        ValueInfo* info = codegen->value_table[i - 1];
        if (info && info->name && strcmp(info->name, name) == 0) {
            return info;
        }
    }

    return NULL;
}

int codegen_add_value(CodeGenerator* codegen, ValueInfo* info) {
    if (!codegen || !info) return 0;
    
    // Resize table if needed
    if (codegen->value_table_size >= codegen->value_table_capacity) {
        size_t new_capacity = codegen->value_table_capacity == 0 ? 16 : codegen->value_table_capacity * 2;
        ValueInfo** new_table = realloc(codegen->value_table, sizeof(ValueInfo*) * new_capacity);
        if (!new_table) return 0;
        
        codegen->value_table = new_table;
        codegen->value_table_capacity = new_capacity;
    }
    
    codegen->value_table[codegen->value_table_size++] = info;
    return 1;
}

// Function management  
FunctionInfo* function_info_new(const char* name, LLVMValueRef function, Type* goo_type) {
    // calloc, not malloc: function_info_free() frees arc_release_slots, which
    // was otherwise defined only once codegen_enter_function() ran.
    FunctionInfo* info = xcalloc(1, sizeof(FunctionInfo));
    if (!info) return NULL;
    
    info->name = name ? xstrdup(name) : NULL;
    info->function = function;
    info->function_type = LLVMGetElementType(LLVMTypeOf(function));
    info->goo_type = goo_type;
    
    info->entry_block = NULL;
    info->exit_block = NULL;
    info->return_value = NULL;
    
    info->locals = NULL;
    info->local_count = 0;
    info->local_capacity = 0;

    info->named_results = NULL;
    info->named_result_count = 0;

    info->deferred_count = 0;

    info->has_defer = 0;
    info->defer_inline_env = 0;
    info->defer_inline_push = 0;
    info->defer_frame = NULL;

    return info;
}

const char* codegen_plan_key(const CodeGenerator* codegen) {
    const FunctionInfo* info = codegen->current_function_info;
    return (info && info->is_planned) ? info->name : NULL;
}

void function_info_free(FunctionInfo* info) {
    if (info) {
        // T4: the slots are LLVM values; the names are ours.
        for (size_t i = 0; i < info->arc_release_count; i++) {
            free(info->arc_release_slots[i].name);
        }
        free(info->arc_release_slots);
        info->arc_release_slots = NULL;
        info->arc_release_count = 0;
        info->arc_release_capacity = 0;
    }
    if (!info) return;
    
    free(info->name);

    for (size_t i = 0; i < info->named_result_count; i++) {
        free(info->named_results[i].name);
    }
    free(info->named_results);

    if (info->locals) {
        for (size_t i = 0; i < info->local_count; i++) {
            if (info->locals[i]) {
                value_info_free(info->locals[i]);
            }
        }
        free(info->locals);
    }
    
    free(info);
}

int codegen_enter_function(CodeGenerator* codegen, FunctionInfo* func_info) {
    if (!codegen || !func_info) return 0;

    codegen->current_function = func_info->function;
    codegen->current_function_info = func_info;
    // Capture the current value table position — anything added past
    // this point belongs to this function and gets cleared on exit.
    // Codegen hardening R2a: the mark is read via vscope_enter, but kept in
    // this field (not a local) because codegen_generate_func_lit's nested-
    // emission save/restore needs to snapshot/restore it across a nested
    // codegen_enter_function/codegen_exit_function pair — see
    // include/value_scope.h.
    codegen->value_table_function_start = vscope_enter(codegen);
    // T4: each function collects its own release slots. FunctionInfo is per
    // function, so a nested function literal cannot inherit its parent's list.
    func_info->arc_release_slots = NULL;
    func_info->arc_release_count = 0;
    func_info->arc_release_capacity = 0;

    // gofmt-syntax-b Task 2: this function's goto-label table starts empty
    // — the previous function's labels/blocks must not leak in (blocks are
    // created once and never popped, unlike the loop stack, so this reset
    // has to be explicit; see ControlFlowContext's doc comment,
    // codegen_cfctx.h). Codegen hardening R1: cfctx_reset is exactly
    // `cfctx->goto_label_count = 0` — same effect as before, named so a
    // future per-function-reset addition to ControlFlowContext has one
    // call site to extend instead of a field write to remember to add here.
    cfctx_reset(&codegen->cfctx);

    return 1;
}

void codegen_exit_function(CodeGenerator* codegen) {
    if (!codegen) return;

    // Truncate the value table back to its pre-function size so this
    // function's locals don't leak into the next function's lookups.
    // Per-info free isn't done here because value_info_free's call
    // pattern in this codebase is inconsistent — the entries stay
    // logically dead and will be overwritten by future adds.
    vscope_exit(codegen, codegen->value_table_function_start);

    codegen->current_function = NULL;
    codegen->current_function_info = NULL;
}

// Helper functions
LLVMValueRef codegen_create_alloca(CodeGenerator* codegen, LLVMTypeRef type, const char* name) {
    if (!codegen || !type) return NULL;

    return LLVMBuildAlloca(codegen->builder, type, name);
}

// Map slot classification (spec 2026-07-04-func-map-values): inline types
// ride the i64 slot as a cast; everything else (funcvals, strings, floats,
// structs, slices, interfaces, ...) is heap-boxed and the slot holds the
// box pointer. TYPE_MAP/TYPE_CHAN are opaque runtime pointers — inline.
// Non-static: the write/literal sites (expression_codegen.c) and the
// lvalue guard (Task 4) consult it too; declared in codegen.h.
int codegen_map_value_is_inline(Type* v) {
    if (!v) return 0;
    return type_is_integer(v) || v->kind == TYPE_BOOL || v->kind == TYPE_CHAR ||
           v->kind == TYPE_POINTER || v->kind == TYPE_MAP || v->kind == TYPE_CHANNEL;
}

LLVMValueRef codegen_map_value_to_slot(CodeGenerator* codegen, LLVMValueRef value, Type* value_type) {
    if (!codegen || !value || !value_type) return NULL;
    // The form of the slot follows the type of the instance: code outside the
    // generic function reads the same map as a `map[string]int`.
    value_type = codegen_instance_type(codegen, value_type);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    if (value_type->kind == TYPE_POINTER || value_type->kind == TYPE_MAP ||
        value_type->kind == TYPE_CHANNEL) {
        return LLVMBuildPtrToInt(codegen->builder, value, i64, "map_slot");
    }
    if (!codegen_map_value_is_inline(value_type)) {
        // Boxed value: goo_alloc(sizeof V), store, slot = box pointer.
        // ABI size via LLVMSizeOf — padding-correct (chan-padded lesson).
        // Boxes leak on overwrite/delete by decision (no GC yet; same as
        // closure envs and interface boxes).
        LLVMTypeRef vt = codegen_type_to_llvm(codegen, value_type);
        if (!vt) return NULL;
        LLVMValueRef size = LLVMSizeOf(vt);
        LLVMValueRef box = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
        // `nil` arrives as a null POINTER constant, one word. A boxed type
        // (slice, interface, funcval) is wider, so a plain store would leave
        // the rest of the box unwritten: `m[k] = nil; append(m[k], v)` then
        // read a length and capacity that nothing set (#530). The zero value
        // of every boxed type that accepts nil is all zero bits.
        LLVMValueRef stored = value;
        if (LLVMIsAConstantPointerNull(value) && LLVMGetTypeKind(vt) != LLVMPointerTypeKind) {
            stored = LLVMConstNull(vt);
        }
        // A plain value for a nullable value type (`m[k] = 1` on a
        // map[K]?int) must be WRAPPED as { has_value, value }. Stored raw,
        // it filled part of the box only, and the read took its low bit as
        // the flag (#535). The literal 1 is an i32, so it is widened to the
        // base type first.
        if (value_type->kind == TYPE_NULLABLE && LLVMTypeOf(stored) != vt) {
            Type* base = value_type->data.nullable.base_type;
            // A nullable type always names the type it wraps.
            GOO_ASSERT(base != NULL);
            LLVMTypeRef base_llvm = codegen_type_to_llvm(codegen, base);
            if (!base_llvm) {
                return NULL;
            }
            LLVMValueRef inner = codegen_coerce_to_type(codegen, stored, 1, base_llvm);
            stored = codegen_create_nullable_with_value(codegen, value_type, inner, base);
            if (!stored) {
                return NULL;
            }
        }
        // The box has the size of vt. A value of another type would leave
        // part of it unwritten, or write past its end.
        GOO_ASSERT(LLVMTypeOf(stored) == vt);
        LLVMBuildStore(codegen->builder, stored, box);
        return LLVMBuildPtrToInt(codegen->builder, box, i64, "map_slot");
    }
    // Sign-extend a SIGNED integer when widening into the slot, so a negative
    // value narrower than the slot keeps its sign (e.g. the i32 literal -1
    // into a map[string]int64 must read back as -1, not 4294967295). Integer
    // literals are always emitted i32, so this widening is real. Unsigned,
    // bool, and char zero-extend. The read truncates back to V's width.
    LLVMBool is_signed = (value_type->kind >= TYPE_INT8 && value_type->kind <= TYPE_INT64);
    return LLVMBuildIntCast2(codegen->builder, value, i64, is_signed, "map_slot");
}

LLVMValueRef codegen_map_slot_to_value(CodeGenerator* codegen, LLVMValueRef slot, Type* value_type) {
    if (!codegen || !slot || !value_type) return NULL;
    value_type = codegen_instance_type(codegen, value_type);
    LLVMTypeRef vt = codegen_type_to_llvm(codegen, value_type);
    if (!vt) return NULL;
    if (value_type->kind == TYPE_POINTER || value_type->kind == TYPE_MAP ||
        value_type->kind == TYPE_CHANNEL) {
        return LLVMBuildIntToPtr(codegen->builder, slot, vt, "map_val");
    }
    if (!codegen_map_value_is_inline(value_type)) {
        // Boxed value with the ZERO GUARD: goo_map_get_sv returns 0 on a
        // missing key, and loading through slot 0 would be a null deref.
        // slot == 0  →  V's zero value (nil funcval / "" string / zero struct);
        // otherwise  →  load the value out of the box (copy semantics).
        LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
        LLVMValueRef is_miss = LLVMBuildICmp(codegen->builder, LLVMIntEQ, slot,
                                             LLVMConstInt(i64, 0, 0), "map_miss");
        LLVMBasicBlockRef cur = LLVMGetInsertBlock(codegen->builder);
        LLVMValueRef fn = LLVMGetBasicBlockParent(cur);
        LLVMBasicBlockRef load_bb =
            LLVMAppendBasicBlockInContext(codegen->context, fn, "map_unbox");
        LLVMBasicBlockRef done_bb =
            LLVMAppendBasicBlockInContext(codegen->context, fn, "map_unbox_done");
        LLVMBuildCondBr(codegen->builder, is_miss, done_bb, load_bb);
        LLVMPositionBuilderAtEnd(codegen->builder, load_bb);
        LLVMValueRef box = LLVMBuildIntToPtr(
            codegen->builder, slot,
            LLVMPointerTypeInContext(codegen->context, 0), "map_box");
        LLVMValueRef loaded = LLVMBuildLoad2(codegen->builder, vt, box, "map_boxed_val");
        LLVMBuildBr(codegen->builder, done_bb);
        LLVMPositionBuilderAtEnd(codegen->builder, done_bb);
        LLVMValueRef phi = LLVMBuildPhi(codegen->builder, vt, "map_val");
        LLVMValueRef zero = LLVMConstNull(vt);
        LLVMValueRef inc_vals[2] = { zero, loaded };
        LLVMBasicBlockRef inc_bbs[2] = { cur, load_bb };
        LLVMAddIncoming(phi, inc_vals, inc_bbs, 2);
        return phi;
    }
    return LLVMBuildIntCast2(codegen->builder, slot, vt, /*isSigned=*/0, "map_val");
}

// Map key kind for goo_map_new_sv: STRING(0) for string keys, INLINE(1) for
// integer/uint/bool/rune/byte/pointer, STRUCT(2) for a struct key compared
// via the map's synthesized per-field comparator (goo.structeq.<id>, see
// codegen_get_or_emit_struct_key_eq below), IFACE(3) for an interface-typed
// key compared via the runtime's goo_iface_key_eq (Task 2). Matches
// runtime.h's GOO_MAPKEY_* enum.
int codegen_map_key_kind(Type* key_type) {
    if (key_type && key_type->kind == TYPE_INTERFACE) return 3 /*GOO_MAPKEY_IFACE*/;
    if (key_type && key_type->kind == TYPE_STRUCT) return 2 /*GOO_MAPKEY_STRUCT*/;
    return (key_type && key_type->kind == TYPE_STRING) ? 0 /*GOO_MAPKEY_STRING*/ : 1 /*INLINE*/;
}

// Wrap a raw `char*` into the goo string aggregate `{i8*, i64}` via
// goo_string_new (copies the bytes, so the binding stays valid independent of
// the source) — the same construction the map-range loop already used inline
// for its string key (statement_codegen.c, pre-Task-2). Centralized here so
// codegen_map_slot_to_key can share it. Falls back to declaring the extern if
// codegen_declare_runtime_functions hasn't run yet (shouldn't happen in
// practice, but mirrors the defensive LLVMGetNamedFunction-or-declare pattern
// used throughout this codebase, e.g. codegen_alloc_local's goo_alloc lookup).
LLVMValueRef codegen_string_from_cstr(CodeGenerator* codegen, LLVMValueRef cptr) {
    if (!codegen || !cptr) return NULL;
    LLVMContextRef ctx = codegen->context;
    LLVMValueRef mkstr_fn = LLVMGetNamedFunction(codegen->module, "goo_string_new");
    if (!mkstr_fn) {
        LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
        LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef string_type = LLVMStructTypeInContext(ctx, (LLVMTypeRef[]){ ptr_type, i64 }, 2, 0);
        LLVMTypeRef mkstr_params[] = { ptr_type };
        LLVMTypeRef mkstr_fn_type = LLVMFunctionType(string_type, mkstr_params, 1, 0);
        mkstr_fn = LLVMAddFunction(codegen->module, "goo_string_new", mkstr_fn_type);
    }
    LLVMValueRef args[1] = { cptr };
    return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(mkstr_fn),
                          mkstr_fn, args, 1, "kstr_wrap");
}

// Copy `len` bytes at `ptr` into a fresh goo string via
// goo_string_new_with_length (length-exact, so embedded NULs survive, which
// goo_string_new's strlen would cut).
LLVMValueRef codegen_string_from_bytes(CodeGenerator* codegen, LLVMValueRef ptr, LLVMValueRef len) {
    if (!codegen || !ptr || !len) { return NULL; }
    LLVMContextRef ctx = codegen->context;
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_string_new_with_length");
    if (!fn) {
        LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
        LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef string_type = LLVMStructTypeInContext(ctx, (LLVMTypeRef[]){ ptr_type, i64 }, 2, 0);
        LLVMTypeRef params[] = { ptr_type, i64 };
        fn = LLVMAddFunction(codegen->module, "goo_string_new_with_length",
                             LLVMFunctionType(string_type, params, 2, 0));
    }
    LLVMValueRef args[2] = { ptr, len };
    return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 2, "kstr_copy");
}

LLVMValueRef codegen_map_handle(CodeGenerator* codegen, ValueInfo* map_val) {
    if (!map_val || !map_val->is_lvalue || !map_val->goo_type) {
        return map_val ? map_val->llvm_value : NULL;
    }
    LLVMTypeRef mt = codegen_type_to_llvm(codegen, map_val->goo_type);
    if (!mt) { return map_val->llvm_value; }
    return LLVMBuildLoad2(codegen->builder, mt, map_val->llvm_value, "map_load");
}

// Interface-typed map keys (Task 2): box a concrete key value into the map's
// declared TYPE_INTERFACE key type before codegen_map_key_to_slot packs it —
// mirrors the box-before-slot pattern every interface-typed map VALUE site
// already applies via codegen_interface_box (expression_codegen.c's map
// literal and `m[k] = v` arms). Every call site that packs a user-supplied
// key (assignment, plain/comma-ok read, delete, compound-assign RMW, map
// literal entries) calls this FIRST, then passes the (possibly rewritten)
// key_val on to codegen_map_key_to_slot.
//
// A no-op (returns 1 immediately) unless key_type is TYPE_INTERFACE and the
// key expression's OWN static type is another type (a concrete one, or another
// interface) —
// covering both existing behaviors unchanged: (a) every non-interface-keyed
// map (the overwhelming majority of call sites) skips this entirely; (b) a
// key whose static type is ALREADY that interface (`var s any = 5; m[s] = v`)
// falls straight through to codegen_map_key_to_slot's own is_lvalue reload,
// which is correct there since the map's declared key type and the key
// expression's type are the same interface struct type.
//
// Why this can't be folded into codegen_map_key_to_slot itself: that
// function's is_lvalue reload loads `key_val->llvm_value` using the
// DECLARED key type `kt`'s LLVM type, assuming the storage it points at
// already has that type. For a concrete key into an interface-keyed map
// (e.g. `m[1] = 10` where m is map[any]int), that assumption is false — `1`
// is an i64 rvalue (or an i64* alloca if it came from a variable), not a
// `{vtable,data}` pair. Boxing must happen — and any is_lvalue reload of the
// CONCRETE value must happen using the CONCRETE type — strictly before
// codegen_map_key_to_slot ever sees kt=TYPE_INTERFACE, hence a separate
// pre-step rather than an arm inside that function.
//
// Mutates `key_val` in place (llvm_value/goo_type/is_lvalue) on success.
// Returns 1 on success (including the no-op cases above), 0 on failure
// (already reported via codegen_error).
int codegen_box_map_key_if_needed(CodeGenerator* codegen, TypeChecker* checker,
                                  ValueInfo* key_val, Type* key_type, Position pos) {
    if (!key_val || !key_type || key_type->kind != TYPE_INTERFACE) return 1;
    if (!codegen_needs_interface_box(codegen, key_type, key_val->goo_type)) return 1;

    LLVMValueRef raw = key_val->llvm_value;
    if (key_val->is_lvalue) {
        LLVMTypeRef llvm_t = codegen_type_to_llvm(codegen, key_val->goo_type);
        if (!llvm_t) return 0;
        raw = LLVMBuildLoad2(codegen->builder, llvm_t, raw, "mapkey_concrete_load");
    }
    LLVMValueRef boxed = codegen_interface_box(codegen, checker, key_type, key_val->goo_type, raw, pos);
    if (!boxed) {
        codegen_error(codegen, pos, "failed to box map key into interface key type");
        return 0;
    }
    key_val->llvm_value = boxed;
    key_val->goo_type = key_type;
    key_val->is_lvalue = 0;
    return 1;
}

// Pack a key value into the i64 slot. STRING: store the {ptr, len} aggregate
// in a stack GooStrKey and PtrToInt its address (NOT codegen_map_value_to_slot
// — that heap-boxes strings; the runtime compares by length and bytes, so the
// address carries no identity). INLINE: reuse the value-slot packer (its
// inline arm is exactly PtrToInt/ZExt/SExt/bitcast — safe to share because
// map keys are restricted to inline-eligible types; Task 3's typecheck gate
// enforces that).
//
// `key_val` carries is_lvalue: a key expression that is itself an lvalue
// (slice/array element `a[i]`, struct field `p.X`, string byte-index `s[i]`
// — codegen_generate_index_expr/codegen_generate_selector_expr always return
// those as is_lvalue=1 with llvm_value the element/field ADDRESS, not the
// value) must be loaded to its rvalue here before packing — mirrored from
// the value/RHS load every value-slot call site already does. Without this
// load, INLINE keys would sext/zext a `ptr` (LLVM verifier failure) and
// STRING keys would ExtractValue a raw address instead of the string
// aggregate (compiler SIGSEGV).
LLVMValueRef codegen_map_key_to_slot(CodeGenerator* codegen, TypeChecker* checker,
                                     ValueInfo* key_val, Type* key_type) {
    (void)checker;
    if (!codegen || !key_val || !key_val->llvm_value) return NULL;
    Type* kt = key_type ? key_type : key_val->goo_type;
    LLVMValueRef raw = key_val->llvm_value;
    if (key_val->is_lvalue && kt) {
        LLVMTypeRef llvm_kt = codegen_type_to_llvm(codegen, kt);
        if (llvm_kt) {
            raw = LLVMBuildLoad2(codegen->builder, llvm_kt, raw, "mapkey_load");
        }
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    if (kt && kt->kind == TYPE_STRING) {
        // The slot is a pointer to a GooStrKey {ptr, len} (include/runtime.h),
        // which has the string aggregate's own layout, so the whole aggregate
        // is stored. Passing only the char* lost the length. The header lives
        // in an entry-block alloca, so a map write in a loop does not grow the
        // stack; the runtime copies it on insert and never keeps this pointer.
        LLVMTypeRef str_ty = codegen_type_to_llvm(codegen, kt);
        if (!str_ty) { return NULL; }
        LLVMValueRef hdr = codegen_create_entry_alloca(codegen, str_ty, "kstr_hdr");
        if (!hdr) { return NULL; }
        LLVMBuildStore(codegen->builder, raw, hdr);
        return LLVMBuildPtrToInt(codegen->builder, hdr, i64, "kstr_slot");
    }
    if (kt && kt->kind == TYPE_STRUCT) {
        // Heap-copy the struct key (mirrors codegen_map_value_to_slot's
        // boxed-value arm): two DISTINCT copies with equal fields must
        // still hit the same map entry, which the synthesized
        // goo.structeq.<id> comparator (not pointer identity) provides —
        // the slot only needs to carry an address the comparator can
        // dereference. `raw` is already the loaded struct VALUE (composite
        // literals and identifiers both yield rvalues here; the is_lvalue
        // load above already ran for lvalue key expressions).
        LLVMTypeRef sty = codegen_type_to_llvm(codegen, kt);
        if (!sty) return NULL;
        LLVMValueRef size = LLVMSizeOf(sty);
        LLVMValueRef mem = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
        LLVMBuildStore(codegen->builder, raw, mem);
        return LLVMBuildPtrToInt(codegen->builder, mem, i64, "skey_slot");
    }
    if (kt && kt->kind == TYPE_INTERFACE) {
        // Interface-typed map keys (Task 2): heap-copy the boxed `{vtable,
        // data}` value — mirrors the struct arm immediately above exactly
        // (an interface key is, ABI-wise, just another two-pointer
        // aggregate). `raw` is already the loaded interface VALUE: either
        // the key expression's own static type was already TYPE_INTERFACE
        // (is_lvalue load above used kt == the interface struct type, which
        // is correct), or the caller pre-boxed a concrete key into this
        // interface via codegen_box_map_key_if_needed before reaching here
        // (every call site that packs a user-supplied key does this — see
        // that helper's doc comment). Two DISTINCT boxes of the SAME dynamic
        // type+value must still hit the same map entry, which
        // goo_iface_key_eq (not pointer identity) provides — the slot only
        // needs to carry an address the comparator can dereference.
        LLVMTypeRef ifty = codegen_type_to_llvm(codegen, kt);
        if (!ifty) return NULL;
        LLVMValueRef size = LLVMSizeOf(ifty);
        LLVMValueRef mem = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
        LLVMBuildStore(codegen->builder, raw, mem);
        return LLVMBuildPtrToInt(codegen->builder, mem, i64, "ikey_slot");
    }
    // Arc 9 (i) rider: truncate an integer key into the DECLARED key
    // domain before packing. The checker deliberately admits a wider
    // plain variable as a key (the v1 narrowing-laxness wall), and lax
    // narrowing means truncation everywhere else — so `m[k]` with k
    // int64 = 261 on a map[int8]int must hit key 5, not store a raw 261
    // that coexists with 5 (a silent map[int64]). Trunc-then-widen: the
    // coerce narrows raw to kt's width (no-op when already exact), and
    // the slot packer below re-widens to i64 by kt's signedness. This is
    // the single key funnel, so set/get/comma-ok/literal-init/delete all
    // agree.
    if (kt && type_is_integer(kt)) {
        LLVMTypeRef llvm_kt = codegen_type_to_llvm(codegen, kt);
        if (llvm_kt) {
            int src_signed = key_val->goo_type
                             ? type_is_signed(key_val->goo_type) : 1;
            raw = codegen_coerce_to_type(codegen, raw, src_signed, llvm_kt);
        }
    }
    return codegen_map_value_to_slot(codegen, raw, kt);
}

// Inverse for range key binding. STRING: the slot is the entry's stored
// GooStrKey*; load its {ptr, len} and copy the bytes into a fresh string, so
// the loop variable stays valid if the entry is deleted during the walk.
// INLINE: reuse the value unpacker.
LLVMValueRef codegen_map_slot_to_key(CodeGenerator* codegen, LLVMValueRef slot, Type* key_type) {
    if (!codegen || !slot) return NULL;
    if (key_type && key_type->kind == TYPE_STRING) {
        LLVMTypeRef str_ty = codegen_type_to_llvm(codegen, key_type);
        if (!str_ty) { return NULL; }
        LLVMValueRef hp = LLVMBuildIntToPtr(codegen->builder, slot,
                                            LLVMPointerType(str_ty, 0), "kstr_hdr");
        LLVMValueRef stored = LLVMBuildLoad2(codegen->builder, str_ty, hp, "kstr_stored");
        // Two named locals, not two call arguments: C leaves the order of
        // argument evaluation unspecified, so gcc and clang emitted these two
        // extractvalue instructions in opposite orders and the IR differed
        // between compilers.
        LLVMValueRef kstr_ptr = LLVMBuildExtractValue(codegen->builder, stored, 0, "kstr_ptr");
        LLVMValueRef kstr_len = LLVMBuildExtractValue(codegen->builder, stored, 1, "kstr_len");
        return codegen_string_from_bytes(codegen, kstr_ptr, kstr_len);
    }
    if (key_type && key_type->kind == TYPE_STRUCT) {
        LLVMTypeRef sty = codegen_type_to_llvm(codegen, key_type);
        if (!sty) return NULL;
        LLVMValueRef sp = LLVMBuildIntToPtr(codegen->builder, slot,
                                           LLVMPointerType(sty, 0), "skey_ptr");
        return LLVMBuildLoad2(codegen->builder, sty, sp, "skey_val");
    }
    if (key_type && key_type->kind == TYPE_INTERFACE) {
        // Interface-typed map keys (Task 2): inverse of codegen_map_key_to_
        // slot's TYPE_INTERFACE arm — IntToPtr the slot back to a pointer to
        // the boxed `{vtable, data}` value and load it. Used by range-over-
        // map's key binding (statement_codegen.c).
        LLVMTypeRef ifty = codegen_type_to_llvm(codegen, key_type);
        if (!ifty) return NULL;
        LLVMValueRef ip = LLVMBuildIntToPtr(codegen->builder, slot,
                                           LLVMPointerType(ifty, 0), "ikey_ptr");
        return LLVMBuildLoad2(codegen->builder, ifty, ip, "ikey_val");
    }
    return codegen_map_slot_to_value(codegen, slot, key_type);
}

LLVMValueRef codegen_create_entry_alloca(CodeGenerator* codegen, LLVMTypeRef type, const char* name) {
    if (!codegen || !type || !codegen->current_function_info) return NULL;
    
    // Save current position
    LLVMBasicBlockRef current_block = LLVMGetInsertBlock(codegen->builder);
    
    // Move to beginning of entry block
    LLVMBasicBlockRef entry = codegen->current_function_info->entry_block;
    if (!entry) {
        entry = LLVMGetEntryBasicBlock(codegen->current_function);
    }
    
    LLVMValueRef first_instruction = LLVMGetFirstInstruction(entry);
    if (first_instruction) {
        LLVMPositionBuilderBefore(codegen->builder, first_instruction);
    } else {
        LLVMPositionBuilderAtEnd(codegen->builder, entry);
    }
    
    // Create alloca
    LLVMValueRef alloca = LLVMBuildAlloca(codegen->builder, type, name);
    
    // Restore position
    if (current_block) {
        LLVMPositionBuilderAtEnd(codegen->builder, current_block);
    }
    
    return alloca;
}

// codegen_create_block moved to codegen_context.c. cfctx.c reached in here for
// it, and that was the other edge.

void codegen_set_insert_point(CodeGenerator* codegen, LLVMBasicBlockRef block) {
    if (!codegen || !block) return;
    
    LLVMPositionBuilderAtEnd(codegen->builder, block);
}

#endif
