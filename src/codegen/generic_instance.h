// The instance of a generic function that a call names.
//
// The monomorphizer makes an instance, and a call, a go statement and a deferred call find it
// again by its symbol. All of them get the symbol here, so they cannot disagree. The function
// can be one of this package (`f(x)`) or of an imported one (`pkg.F(x)`), and the symbol has
// the package where the function is declared. Two packages can thus have one name.
#ifndef GENERIC_INSTANCE_H
#define GENERIC_INSTANCE_H

#include "codegen.h"

// The generic function that `call` names, or NULL when the call has no type arguments.
Variable* codegen_generic_callee(TypeChecker* checker, const CallExprNode* call);

// The symbol of one instance of `function`. The caller frees it.
char* codegen_generic_symbol(const Variable* function, Type* const* type_args, size_t type_count,
                             const int64_t* values, size_t value_count);

// The instance that `call` names, with its own signature: the type arguments of the call are in
// the place of the type parameters. NULL when the call has no type arguments, or when there is
// no such instance in the module.
ValueInfo* codegen_generic_instance(CodeGenerator* codegen, TypeChecker* checker,
                                    const CallExprNode* call);

#endif
