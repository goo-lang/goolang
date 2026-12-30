#include "src/codegen/generator.h"
#include "block_escape.h"
#include "local_escape.h"
#include "param_escape.h"
#include "release_decision.h"
#include "src/codegen/escape_prepass.h"
#include "src/codegen/extern_symbols.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/no_heap.h"
#include "src/codegen/package_values.h"
#include "src/codegen/runtime_functions.h"
#include "src/codegen/values.h"
#include <stdlib.h>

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
    codegen->package_values = NULL;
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

    // The start code (start_codegen.c) is empty until a unit adds to it.
    codegen->deferred_global_inits = NULL;
    codegen->deferred_global_init_count = 0;
    codegen->deferred_global_init_capacity = 0;
    codegen->init_functions = NULL;
    codegen->init_function_count = 0;
    codegen->package_starts = NULL;
    codegen->package_start_count = 0;
    codegen->has_hidden_start = false;
    codegen->hidden_start_pos = (Position){0};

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

    runtime_functions_declare(codegen);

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
    codegen_free_package_values(codegen);
    
    if (codegen->type_cache) {
        free(codegen->type_cache);
    }

    free(codegen->struct_cache_keys);
    free(codegen->struct_cache_vals);

    free(codegen->structeq_cache_keys);
    free(codegen->structeq_cache_vals);

    free(codegen->typeeq_cache_keys);
    free(codegen->typeeq_cache_vals);

    // The start code lists hold borrowed pointers (globals and functions owned
    // by the module, expressions by the AST, types by the type system) — free
    // only the arrays.
    free(codegen->deferred_global_inits);
    free(codegen->init_functions);
    free(codegen->package_starts);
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
    no_heap_free(codegen);
#else
    free(codegen->error_message);
    free(codegen->current_file);
#endif
    
    free(codegen);
}
