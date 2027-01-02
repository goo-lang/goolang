#include "src/codegen/generic_instance.h"

#include <stdlib.h>

#include "src/codegen/instance_names.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "xalloc.h"

Variable* codegen_generic_callee(TypeChecker* checker, const CallExprNode* call) {
    if (call->type_arg_count == 0U) {
        return NULL;
    }
    const ASTNode* callee = call->function;
    if (callee->type == AST_INDEX_EXPR) {
        callee = ((const IndexExprNode*)callee)->expr;
    }
    Variable* function = NULL;
    if (callee->type == AST_IDENTIFIER) {
        function = type_checker_lookup_variable(checker, ((const IdentifierNode*)callee)->name);
    } else if (callee->type == AST_SELECTOR_EXPR) {
        // By the path that the checker recorded. The name of an import is in the scope of its
        // file, which is not current while the monomorphizer runs.
        const SelectorExprNode* selector = (const SelectorExprNode*)callee;
        const Package* package = type_checker_find_package(checker, selector->package_path);
        Scope* exports = package ? package->exports : NULL;
        function = exports ? scope_lookup_variable(exports, selector->selector) : NULL;
    }
    return (function && function->is_generic) ? function : NULL;
}

char* codegen_generic_symbol(const Variable* function, Type* const* type_args, size_t type_count,
                             const int64_t* values, size_t value_count) {
    const Package* home = function->generic_home;
    char* qualified = home ? codegen_pkg_mangled_symbol(home->import_path, function->name) : NULL;
    char* symbol = codegen_mangle_combined_instance(qualified ? qualified : function->name,
                                                    type_args, type_count, values, value_count);
    free(qualified);
    return symbol;
}

ValueInfo* codegen_generic_instance(CodeGenerator* codegen, TypeChecker* checker,
                                    const CallExprNode* call) {
    const Variable* function = codegen_generic_callee(checker, call);
    if (!function) {
        return NULL;
    }
    // In the body of another instance, the arguments name the type parameters of that one.
    Type** type_args = xmalloc(sizeof(Type*) * call->type_arg_count);
    for (size_t i = 0; i < call->type_arg_count; i++) {
        Type* type_arg = call->type_args[i];
        type_args[i] = type_substitute(type_arg, codegen->active_subst, codegen->active_subst_n);
    }
    char* symbol = codegen_generic_symbol(function, type_args, call->type_arg_count,
                                          call->comptime_value_args, call->comptime_value_arg_count);
    LLVMValueRef instance = LLVMGetNamedFunction(codegen->module, symbol);
    free(symbol);
    ValueInfo* result = NULL;
    if (instance) {
        Type* generic_type = function->type;
        result = value_info_new(function->name, instance,
                                type_substitute(generic_type, type_args, call->type_arg_count));
    }
    free(type_args);
    return result;
}
