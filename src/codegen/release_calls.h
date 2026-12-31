// The one place that builds a call which releases a heap object (ARC).
//
// The callers decide WHICH object to release and prove that the release is right: the locals
// of a function in arc_locals.c, a string operand in expression_codegen.c, the message of an
// error in function_codegen.c, and the references of a goroutine in statement_codegen.c.
#ifndef RELEASE_CALLS_H
#define RELEASE_CALLS_H

#include "codegen.h"

#if LLVM_AVAILABLE
// Release `obj` one time. `dtor` names the runtime destructor of its contents, or is NULL.
// False: no call was built, so the object leaks.
bool codegen_call_release(CodeGenerator* codegen, LLVMValueRef obj, const char* dtor);

// Release the `len` elements of the slice buffer `buffer`, each `stride` bytes long, but not
// the buffer. False: no call was built, so the elements leak.
bool codegen_call_release_elements(CodeGenerator* codegen, LLVMValueRef buffer, LLVMValueRef len,
                                   int64_t stride);
#endif

#endif
