// The parts of a binary operation on two values that codegen already has.
//
// The first group makes the two operands agree, because an LLVM instruction refuses operands
// of different widths. The second group emits the operations that need more than one
// instruction. expression_codegen.c evaluates the operands and selects the operator.
#ifndef BINARY_OPS_H
#define BINARY_OPS_H

#include "codegen.h"

// If exactly one operand is an integer literal and the widths differ, give the literal the
// type of the other operand. Two typed operands do not change. Not for a shift.
void binary_op_fit_int_literal(CodeGenerator* codegen,
                               const ASTNode* left_ast, ValueInfo* left,
                               const ASTNode* right_ast, ValueInfo* right);
// Give a float32 and a float64 operand one width. If exactly one of them is an expression of
// literals (`2.5`, `-(1 + 0.5)`), it gets the width of the other one. Else the narrower one is
// extended. A named constant is not such an expression.
void binary_op_fit_float_widths(CodeGenerator* codegen,
                                const ASTNode* left_ast, ValueInfo* left,
                                const ASTNode* right_ast, ValueInfo* right);
// Convert an integer operand to the integer type `operation`.
void binary_op_cast_operand(CodeGenerator* codegen, ValueInfo* operand, Type* operation);
// Extend the narrower of two integers, or of two floats, to the type of the other one.
void binary_op_widen_narrower(CodeGenerator* codegen,
                              LLVMValueRef* a, int a_signed,
                              LLVMValueRef* b, int b_signed);

// Emit a panic for the divisor 0. The builder is then on the path where it is not 0.
void binary_op_check_divisor(CodeGenerator* codegen, LLVMValueRef divisor,
                             ASTNode* expr);
// Signed `left / right` or `left % right`, with the result of Go for a divisor of -1. Call
// binary_op_check_divisor first.
LLVMValueRef binary_op_signed_divrem(CodeGenerator* codegen, LLVMValueRef left,
                                     LLVMValueRef right, bool is_div);

// Each comparison below gives an i1, or NULL after it reported an error at `expr` or `pos`.
// `want_equal` selects == or !=.
LLVMValueRef binary_op_string_eq(CodeGenerator* codegen,
                                 LLVMValueRef a, LLVMValueRef b,
                                 int want_equal, const ASTNode* expr);
// `pred` is the signed predicate of <, <=, > or >=.
LLVMValueRef binary_op_string_cmp(CodeGenerator* codegen,
                                  LLVMValueRef a, LLVMValueRef b,
                                  LLVMIntPredicate pred, const ASTNode* expr);
LLVMValueRef binary_op_struct_eq(CodeGenerator* codegen, TypeChecker* checker,
                                 Type* type, LLVMValueRef l, LLVMValueRef r,
                                 int want_equal, Position pos);
// `==` of two payloads of the type `payload_type`: from two nullables, or from a nullable and a
// plain value. The caller handles nil.
LLVMValueRef binary_op_nullable_payload_eq(CodeGenerator* codegen, const Type* payload_type,
                                           LLVMValueRef a, LLVMValueRef b, const ASTNode* expr);

#endif
