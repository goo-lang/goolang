#include "codegen.h"
#include "extern_codegen.h"
#include "goo_assert.h"
#include "block_escape.h"
#include "release_decision.h"
#include "local_escape.h"
#include "param_escape.h"
#include "value_scope.h"
#include "src/codegen/extern_symbols.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/values.h"
#include "src/codegen/wasm.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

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
    codegen->object_address_lives_on = codegen_object_address_lives_on;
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

#endif
