// The initial value of a package variable: is it data in the object, or code at start?
#ifndef GOO_CODEGEN_STATIC_DATA_H
#define GOO_CODEGEN_STATIC_DATA_H

#include "codegen.h"

#include <stdbool.h>

// Can the initial value `value` of a package variable of the type `type` go into the object as
// data? It can when it is a constant, or an array, a slice or a struct literal with only such
// values in it. Each constant expression in it gets the literal of its exact value here
// (ast_constant_slot), so its code needs no builder. When the answer is false, the value needs
// the start code (start_codegen.c), and nothing in `value` has a wrong literal.
//
// The constants that `value` names must have their code already
// (codegen_generate_unit_value_decls).
bool codegen_value_is_static_data(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value,
                                  Type* type);

#endif // GOO_CODEGEN_STATIC_DATA_H
