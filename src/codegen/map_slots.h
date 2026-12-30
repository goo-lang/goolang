// The i64 slot in which the runtime holds a key or a value of a map: into the slot, and back.
#ifndef MAP_SLOTS_H
#define MAP_SLOTS_H

#include "codegen.h"

// VALUES. An integer, a bool, a char, a pointer, a map and a channel are in the slot
// itself. Each other type goes into a heap box, and the slot holds the address of the box.
int codegen_map_value_is_inline(Type* value_type);
LLVMValueRef codegen_map_value_to_slot(CodeGenerator* codegen, LLVMValueRef value, Type* value_type);
// Slot 0 of a boxed type is a missing key, and it gives the zero value of the type.
LLVMValueRef codegen_map_slot_to_value(CodeGenerator* codegen, LLVMValueRef slot, Type* value_type);

// KEYS. The slot of a string, struct or interface key holds an address too, but the runtime
// compares what is there, not the address. A string key is never boxed: its {ptr, len} is
// on the stack, and the runtime copies it when it inserts the key.
//
// Call codegen_box_map_key_if_needed first, at each site that has a key from the source.
// A map with an interface key type needs a key of that same type. This function boxes a
// concrete key, converts a key of another interface type, and puts the result into `key_val`.
// Each other key stays as it is. Returns 0 after an error.
int codegen_box_map_key_if_needed(CodeGenerator* codegen, TypeChecker* checker,
                                  ValueInfo* key_val, Type* key_type, Position pos);
// `key_val` is the result of the key expression. When it is an lvalue (a[i], p.X, s[i]),
// this function loads the key from its address. A NULL `key_type` means the type of `key_val`.
LLVMValueRef codegen_map_key_to_slot(CodeGenerator* codegen, TypeChecker* checker,
                                     ValueInfo* key_val, Type* key_type);
LLVMValueRef codegen_map_slot_to_key(CodeGenerator* codegen, LLVMValueRef slot, Type* key_type);

// The map pointer a runtime call needs. A struct field or index result comes
// back as an lvalue ADDRESS, so load the pointer from it first (C6).
LLVMValueRef codegen_map_handle(CodeGenerator* codegen, ValueInfo* map_val);

#endif
