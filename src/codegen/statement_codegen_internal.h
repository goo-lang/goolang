// The functions that the files of the statement lowering share. It is private to them.
#ifndef GOO_STATEMENT_CODEGEN_INTERNAL_H
#define GOO_STATEMENT_CODEGEN_INTERNAL_H

#include "codegen.h"

#if LLVM_AVAILABLE

typedef struct {
    LLVMValueRef value;
    const char*  dtor;       // of a held object: its destructor, or NULL
    const char*  local;      // of a held object: the local that owns it; borrowed
} GoBoxItem;

// The heap block that carries a `go` call to its goroutine: the evaluated
// arguments first, then each object that the goroutine holds a reference to.
typedef struct {
    GoBoxItem* items;
    size_t     count;
    size_t     arg_count;    // items[arg_count..count) are the held objects
} GoBox;
#endif

// statement_codegen.c
#if LLVM_AVAILABLE

// Lowers the list from `first` in a scope of its own. It stops at a terminator.
// Returns 0 when a statement fails.
int generate_scoped_statements(CodeGenerator* codegen, TypeChecker* checker, ASTNode* first);
#endif

// multi_assign_codegen.c
#if LLVM_AVAILABLE

// The type of result `i` when `results` is a result tuple, else NULL.
Type* codegen_result_type_at(const Type* results, size_t i);

// Runs the calls of each value in `values` before the statement uses them.
// Value `i` gets the type of result `i`. False on failure.
bool hold_returned_values(CodeGenerator* codegen, TypeChecker* checker, ASTNode* values,
                          const Type* results);

// Converts `value` in place to the type `to`. `value` must be an rvalue.
// `source` is NULL for one result of a call. False on failure.
bool fit_value_to_slot(CodeGenerator* codegen, TypeChecker* checker, Type* to,
                       const ASTNode* source, ValueInfo* value, Position pos);
#endif

// return_codegen.c
#if LLVM_AVAILABLE

// Replaces the address in `value` with the loaded value. It does nothing for
// an rvalue or for a value with no known type.
void load_lvalue_in_place(CodeGenerator* codegen, ValueInfo* value, const char* name);
#endif

// go_codegen.c
#if LLVM_AVAILABLE

// Retains each object that `call` can hold and that this function releases,
// and adds it to `box`. The caller frees box->items, also after false.
bool go_box_retain_held(CodeGenerator* codegen, const ASTNode* call, GoBox* box);

// Emits `goo_go(entry, arg)`. `entry` is a `void(*)(void*)`.
void emit_goo_go(CodeGenerator* codegen, LLVMValueRef entry, LLVMValueRef arg);

// Emits `goo_free(cell)`.
void go_emit_free(CodeGenerator* codegen, LLVMValueRef cell);

// Writes a new thunk name to `name`. Each call gives another name.
void go_thunk_name(char* name, size_t size);
#endif

// defer_codegen.c
#if LLVM_AVAILABLE

// Lowers `go pkg.F(x)`, where `stmt` is the go statement and `call` its call.
// Returns 0 on failure.
int go_package_function(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                        CallExprNode* call);
#endif

#endif
