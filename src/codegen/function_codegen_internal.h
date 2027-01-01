// The functions that the files of the declaration lowering share. It is private to them.
#ifndef GOO_FUNCTION_CODEGEN_INTERNAL_H
#define GOO_FUNCTION_CODEGEN_INTERNAL_H

#include "codegen.h"

#if LLVM_AVAILABLE

// One variable declaration while codegen emits it. type is the type in this
// function instance, which can differ from decl->node_type.
typedef struct {
    ASTNode* decl;
    VarDeclNode* node;
    Type* type;
} VarDeclSite;

// comma_ok_codegen.c

// If the site is `v, ok := m[k]`, sets *rhs to the new {V, i1} value, which the
// caller frees. For each other form, *rhs stays. False: the code generation failed.
bool generate_comma_ok_map(CodeGenerator* codegen, TypeChecker* checker,
                           const VarDeclSite* site, ValueInfo** rhs);

// The same contract as generate_comma_ok_map, for `v, ok := x.(T)`.
bool generate_comma_ok_assert(CodeGenerator* codegen, TypeChecker* checker,
                              const VarDeclSite* site, ValueInfo** rhs);

// The same contract as generate_comma_ok_map, for `v, ok := <-ch`.
bool generate_comma_ok_receive(CodeGenerator* codegen, TypeChecker* checker,
                               const VarDeclSite* site, ValueInfo** rhs);

#endif
#endif
