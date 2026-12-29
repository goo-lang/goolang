// The code of one package: the names that it sees in the type checker, and their LLVM values.
#ifndef PACKAGE_VALUES_H
#define PACKAGE_VALUES_H

#include "codegen.h"
#include "src/types/package_scope.h"

// Makes `pkg` the current package of the checker and of codegen. The value table then
// holds the constants and the variables of `pkg` only: none at the first call, and at a
// later call those that the code of the package made. It must not be called inside a
// function that codegen makes.
PackageOuter codegen_enter_package(CodeGenerator* codegen, TypeChecker* checker, Package* pkg);

// Ends the innermost codegen_enter_package, which returned `outer`.
void codegen_leave_package(CodeGenerator* codegen, TypeChecker* checker, PackageOuter outer);

// For codegen_free.
void codegen_free_package_values(CodeGenerator* codegen);

#endif // PACKAGE_VALUES_H
