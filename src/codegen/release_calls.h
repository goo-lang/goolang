// The one place that builds a call which releases a heap object (ARC).
//
// The callers decide WHICH object to release and prove that the release is right: the locals
// of a function in arc_locals.c, a string operand in expression_codegen.c, the message of an
// error in function_codegen.c, and the references of a goroutine in statement_codegen.c.
#ifndef RELEASE_CALLS_H
#define RELEASE_CALLS_H

#include "codegen.h"

// Each release has a number, and --arc-releases selects the ones that the compiler emits. That
// finds a wrong release by a binary search. An excluded release has a number too, and only its
// call is missing: a leak, and no other difference in the program.

#if LLVM_AVAILABLE
typedef enum {
    RELEASE_SCOPE_EXIT,
    RELEASE_ITERATION_END,
    RELEASE_BEFORE_STORE,
    RELEASE_REPLACED_BUFFER,
    RELEASE_SLICE_ELEMENTS,
    RELEASE_STRING_OPERAND,
    RELEASE_ERROR_MESSAGE,
    RELEASE_GOROUTINE_BOX,
    RELEASE_MAP_KEY,
    RELEASE_KIND_COUNT,
} ReleaseKind;

// What the list of --arc-releases says about one release.
typedef struct {
    ReleaseKind kind;
    const char* local;    // the local that holds the object, or NULL
    const Position* pos;  // NULL: the statement that codegen began last
} ReleaseNote;

// Give the next release its number, and say if the compiler emits it. The two functions below
// do this. Only a map key needs it by itself, because its release is in the setter of the map.
bool codegen_number_release(CodeGenerator* codegen, ReleaseNote note);

// Release `obj` one time. `dtor` names the runtime destructor of its contents, or is NULL.
// False: the call cannot be built, so the object leaks.
bool codegen_call_release(CodeGenerator* codegen, LLVMValueRef obj, const char* dtor,
                          ReleaseNote note);

// Release the `len` elements of the slice buffer `buffer`, each `stride` bytes long, but not
// the buffer. False: the call cannot be built, so the elements leak.
bool codegen_call_release_elements(CodeGenerator* codegen, LLVMValueRef buffer, LLVMValueRef len,
                                   int64_t stride, ReleaseNote note);
#endif

#endif
