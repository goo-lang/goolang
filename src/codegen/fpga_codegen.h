#ifndef GOO_FPGA_CODEGEN_H
#define GOO_FPGA_CODEGEN_H

#include "codegen.h"

// Each function returns 0 when it writes no file.
int codegen_emit_mlir(CodeGenerator* codegen, TypeChecker* checker,
                      ASTNode* program, const char* filename);
int codegen_emit_sv(CodeGenerator* codegen, TypeChecker* checker,
                    ASTNode* program, const char* filename);

#endif
