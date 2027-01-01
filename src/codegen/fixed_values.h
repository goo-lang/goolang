// The value of an object that exists before the program starts: an error or a standard file.
#ifndef GOO_FIXED_VALUES_H
#define GOO_FIXED_VALUES_H

#include "codegen.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "object_layout.h"   // GOO_RC_IMMORTAL / GOO_OBJ_HEADER_SIZE, for the headered slice backing
#include "shim_signatures.h"
#include "src/codegen/alloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/element_access.h"
#include "src/codegen/function_values.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"

// fixed_values.c
#if LLVM_AVAILABLE

// A constant pointer to the value in the goo_fixed_error or the goo_fixed_file `symbol` of the
// runtime. It points after the header of the object. It declares the symbol, and it emits no code.
LLVMValueRef fixed_value_address(CodeGenerator* codegen, const char* symbol);
#endif

#endif
