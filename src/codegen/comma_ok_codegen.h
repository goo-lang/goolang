// The interface of comma_ok_codegen.c. It is private to the declaration lowering.
#ifndef GOO_COMMA_OK_CODEGEN_H
#define GOO_COMMA_OK_CODEGEN_H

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
bool codegen_generate_comma_ok_map(CodeGenerator* codegen, TypeChecker* checker,
                                   const VarDeclSite* site, ValueInfo** rhs);

// The same contract as codegen_generate_comma_ok_map, for `v, ok := x.(T)`.
bool codegen_generate_comma_ok_assert(CodeGenerator* codegen, TypeChecker* checker,
                                      const VarDeclSite* site, ValueInfo** rhs);

// The same contract as codegen_generate_comma_ok_map, for `v, ok := <-ch`.
bool codegen_generate_comma_ok_receive(CodeGenerator* codegen, TypeChecker* checker,
                                       const VarDeclSite* site, ValueInfo** rhs);

#endif
#endif
