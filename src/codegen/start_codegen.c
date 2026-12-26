// The code that runs before the first statement of main. In each package, the variables
// that need code get their values, in the order of init_order.c. Then the init
// functions run, files in order. A package comes after the packages that it imports.
//
// A package that needs such code gets the function goo.start under its own symbol
// prefix. The goo.start of the program calls these, and then does the same work for
// main. A program that needs no code at start has no goo.start.

#include "codegen.h"
#include "init_functions.h"
#include "xalloc.h"

#include <stdbool.h>
#include <stdlib.h>

#if LLVM_AVAILABLE

static const char START_NAME[] = "goo.start";

static LLVMValueRef add_start_function(CodeGenerator* codegen, const char* symbol) {
    LLVMTypeRef type = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), NULL, 0, 0);
    return LLVMAddFunction(codegen->module, symbol, type);
}

// main calls goo.start only if it exists, so the prototype must exist before the body of
// main is generated. Each call of this function comes before any body of main.
static void need_program_start(CodeGenerator* codegen) {
    if (!LLVMGetNamedFunction(codegen->module, START_NAME)) {
        (void)add_start_function(codegen, START_NAME);
    }
}

static void call_start_function(CodeGenerator* codegen, LLVMValueRef function) {
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(function), function, NULL, 0, "");
}

void codegen_call_program_start(CodeGenerator* codegen) {
    LLVMValueRef start = LLVMGetNamedFunction(codegen->module, START_NAME);
    if (start) { call_start_function(codegen, start); }
}

void codegen_defer_global_init(CodeGenerator* codegen, const TypeChecker* checker,
                               LLVMValueRef global, ASTNode* expr, Type* declared_type,
                               Position pos) {
    if (!checker->current_package) { need_program_start(codegen); }
    if (codegen->deferred_global_init_count == codegen->deferred_global_init_capacity) {
        codegen->deferred_global_init_capacity = codegen->deferred_global_init_capacity * 2U + 8U;
        codegen->deferred_global_inits =
            xrealloc(codegen->deferred_global_inits,
                     codegen->deferred_global_init_capacity * sizeof(DeferredGlobalInit));
    }
    DeferredGlobalInit* entry = &codegen->deferred_global_inits[codegen->deferred_global_init_count];
    entry->global = global;
    entry->expr = expr;
    entry->declared_type = declared_type;
    entry->pos = pos;
    codegen->deferred_global_init_count++;
}

// A symbol contains only the short name of its package. So two packages with one short
// name share their symbols, as do two spellings of one import path ("p" and "./p"), and
// the start code of the second would be lost with no message.
static int refuse_shared_name(CodeGenerator* codegen, const TypeChecker* checker, Position pos) {
    codegen_error(codegen, pos,
                  "two import paths give a package with the name '%s', and it has code that "
                  "runs before main; use one path for a package, and one name for each package",
                  checker->current_package->name);
    return 0;
}

static void note_hidden_start(CodeGenerator* codegen, Position pos) {
    if (codegen->has_hidden_start) { return; }
    codegen->has_hidden_start = true;
    codegen->hidden_start_pos = pos;
}

static int collect_init_function(CodeGenerator* codegen, TypeChecker* checker,
                                 const FuncDeclNode* func) {
    if (codegen->freestanding) {
        codegen_error(codegen, func->base.pos,
                      "an init function needs code at start, and a freestanding object has no "
                      "start code");
        return 0;
    }
    char* symbol = codegen_package_symbol_name(checker, func->name);
    LLVMValueRef function = LLVMGetNamedFunction(codegen->module, symbol ? symbol : func->name);
    free(symbol);
    if (!function) {
        codegen_error(codegen, func->base.pos, "Internal error: '%s' has no prototype", func->name);
        return 0;
    }
    if (LLVMCountBasicBlocks(function) != 0U) {
        return refuse_shared_name(codegen, checker, func->base.pos);
    }
    codegen->init_functions = xrealloc(codegen->init_functions,
                                       (codegen->init_function_count + 1U) * sizeof(InitFunction));
    codegen->init_functions[codegen->init_function_count] = (InitFunction){function, func->base.pos};
    codegen->init_function_count++;
    note_hidden_start(codegen, func->base.pos);
    return 1;
}

int codegen_collect_init_functions(CodeGenerator* codegen, TypeChecker* checker,
                                   ASTNode** programs, size_t program_count) {
    for (size_t i = 0; i < program_count; i++) {
        for (const ASTNode* decl = ((const ProgramNode*)programs[i])->decls; decl; decl = decl->next) {
            if (decl->type != AST_FUNC_DECL) { continue; }
            const FuncDeclNode* func = (const FuncDeclNode*)decl;
            if (func_decl_is_init(func) && !collect_init_function(codegen, checker, func)) {
                return 0;
            }
        }
    }
    if (!checker->current_package && (codegen->init_function_count > 0U)) {
        need_program_start(codegen);
    }
    return 1;
}

void codegen_run_at_start(CodeGenerator* codegen, LLVMValueRef package_start) {
    need_program_start(codegen);
    codegen->package_starts = xrealloc(codegen->package_starts,
                                       (codegen->package_start_count + 1U) * sizeof(LLVMValueRef));
    codegen->package_starts[codegen->package_start_count] = package_start;
    codegen->package_start_count++;
}

// Gives one package variable its value, as a `var` in a function body does.
static int generate_deferred_init(CodeGenerator* codegen, TypeChecker* checker,
                                  const DeferredGlobalInit* deferred) {
    Type* var_type = deferred->declared_type;
    LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, var_type);
    if (!llvm_type) {
        codegen_error(codegen, deferred->pos, "Failed to convert type for deferred global initializer");
        return 0;
    }

    const bool is_nil = (deferred->expr->type == AST_LITERAL) &&
                        (((const LiteralNode*)deferred->expr)->literal_type == TOKEN_NIL);
    ValueInfo* value;
    if (is_nil && var_type &&
        ((var_type->kind == TYPE_NULLABLE) || type_is_nilable_ref_kind(var_type))) {
        value = codegen_generate_null_literal(codegen, checker, var_type);
    } else {
        value = codegen_generate_expression(codegen, checker, deferred->expr);
    }
    if (!value) {
        codegen_error(codegen, deferred->pos, "Failed to generate deferred global initializer");
        return 0;
    }
    if (!codegen_apply_local_init_pipeline(codegen, checker, var_type, llvm_type, value, deferred->pos)) {
        return 0;
    }
    LLVMBuildStore(codegen->builder, value->llvm_value, deferred->global);

    // Nothing marks the value as "never free". Ownership is a proof about
    // the local that a release belongs to (returns_fresh.c), and a value
    // that comes from a package variable never has that proof. A mark is
    // also not possible here: the value can be a view with no header.
    value_info_free(value);
    return 1;
}

// The packages in order, then the variables and the init functions of the unit in hand.
// While a package is the unit, no package is in the list yet.
static int generate_start_body(CodeGenerator* codegen, TypeChecker* checker) {
    for (size_t i = 0; i < codegen->package_start_count; i++) {
        call_start_function(codegen, codegen->package_starts[i]);
    }
    for (size_t i = 0; i < codegen->deferred_global_init_count; i++) {
        if (!generate_deferred_init(codegen, checker, &codegen->deferred_global_inits[i])) {
            return 0;
        }
    }
    for (size_t i = 0; i < codegen->init_function_count; i++) {
        call_start_function(codegen, codegen->init_functions[i].function);
    }
    LLVMBuildRetVoid(codegen->builder);

    codegen->package_start_count = 0;
    codegen->deferred_global_init_count = 0;
    codegen->init_function_count = 0;
    return 1;
}

static int fill_start_function(CodeGenerator* codegen, TypeChecker* checker,
                               LLVMValueRef start, const char* symbol) {
    FunctionInfo* info = function_info_new(symbol, start, NULL);
    if (!info) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                      "Failed to create function info for %s", symbol);
        return 0;
    }
    info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, start, "entry");

    LLVMValueRef saved_function = codegen->current_function;
    FunctionInfo* saved_info = codegen->current_function_info;
    LLVMBasicBlockRef saved_block = LLVMGetInsertBlock(codegen->builder);

    codegen_enter_function(codegen, info);
    codegen_set_insert_point(codegen, info->entry_block);
    const int ok = generate_start_body(codegen, checker);
    codegen_exit_function(codegen);

    codegen->current_function = saved_function;
    codegen->current_function_info = saved_info;
    if (saved_block) { LLVMPositionBuilderAtEnd(codegen->builder, saved_block); }
    function_info_free(info);
    return ok;
}

int codegen_finish_package_start(CodeGenerator* codegen, TypeChecker* checker, LLVMValueRef* start) {
    *start = NULL;
    const bool has_vars = codegen->deferred_global_init_count > 0U;
    if (!has_vars && (codegen->init_function_count == 0U)) { return 1; }

    char* symbol = codegen_package_symbol_name(checker, START_NAME);
    if (!symbol) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Internal error: a package has no name");
        return 0;
    }
    const Position pos = has_vars ? codegen->deferred_global_inits[0].pos
                                  : codegen->init_functions[0].pos;
    note_hidden_start(codegen, pos);
    int ok;
    if (LLVMGetNamedFunction(codegen->module, symbol)) {
        ok = refuse_shared_name(codegen, checker, pos);
    } else {
        *start = add_start_function(codegen, symbol);
        LLVMSetLinkage(*start, LLVMInternalLinkage);
        ok = fill_start_function(codegen, checker, *start, symbol);
    }
    free(symbol);
    return ok;
}

int codegen_finish_program_start(CodeGenerator* codegen, TypeChecker* checker) {
    if ((codegen->package_start_count == 0U) && (codegen->deferred_global_init_count == 0U) &&
        (codegen->init_function_count == 0U)) {
        // No code at start, or a later file of main: the first one filled the function.
        return 1;
    }
    LLVMValueRef start = LLVMGetNamedFunction(codegen->module, START_NAME);
    if (!start || (LLVMCountBasicBlocks(start) != 0U)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                      "Internal error: %s cannot take more code", START_NAME);
        return 0;
    }
    return fill_start_function(codegen, checker, start, START_NAME);
}

#endif // LLVM_AVAILABLE
