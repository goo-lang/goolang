// The functions that the files of the expression lowering share. It is private to them.
#ifndef GOO_EXPRESSION_CODEGEN_INTERNAL_H
#define GOO_EXPRESSION_CODEGEN_INTERNAL_H

#include "codegen.h"

// expression_codegen.c
#if LLVM_AVAILABLE

// The runtime setter for one map store, never NULL. The owning setter takes a release
// number, so call this one time for each store that you emit.
const char* codegen_map_setter_name(CodeGenerator* codegen, ASTNode* key_expr,
                                    Type* key_type);

// Releases the string of `operand` if no name can hold it. Call it only after the last
// instruction that reads `operand_val`.
void codegen_release_temp_concat_operand(CodeGenerator* codegen,
                                         ASTNode* operand,
                                         LLVMValueRef operand_val);

// `m[k]++` or `m[k] op= e` (hold `e` first). Returns the old value for `++` and `--`,
// else the new one. NULL after a message, or with no message when `m` is not a map.
ValueInfo* codegen_map_index_rmw(CodeGenerator* codegen, TypeChecker* checker,
                                 ASTNode* index_node, ASTNode* stmt);
#endif

// operator_codegen.c
#if LLVM_AVAILABLE

// `left op right`, where `left_val` is the loaded left operand of the BinaryExprNode `expr`.
// Evaluates the right operand and frees `left_val`. NULL after a message.
ValueInfo* codegen_binary_op_on(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                TokenType op, ValueInfo* left_val);
#endif

// assignment_codegen.c
#if LLVM_AVAILABLE

// `x op= e`, with `x` evaluated one time. Returns the new value, or NULL after a message.
ValueInfo* codegen_generate_compound_assign(CodeGenerator* codegen, TypeChecker* checker,
                                            ASTNode* expr);

// `target = value`, also for `_` and `m[k]`. Returns the value, or NULL after a message.
ValueInfo* codegen_generate_assign(CodeGenerator* codegen, TypeChecker* checker,
                                   ASTNode* expr);
#endif

#endif
