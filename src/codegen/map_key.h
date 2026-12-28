// How a map treats its key type, and the call that makes a map.
#ifndef MAP_KEY_H
#define MAP_KEY_H

#include "codegen.h"

// The key_kind argument of goo_map_new_sv at map-creation sites (GOO_MAPKEY_STRING=0,
// INLINE=1, STRUCT=2, IFACE=3 in include/runtime.h).
int codegen_map_key_kind(Type* key_type);

// Make an empty map with keys of `key_type`, with the comparison and the
// hash function that the runtime needs for it. NULL after a diagnostic.
LLVMValueRef codegen_emit_map_new(CodeGenerator* codegen, TypeChecker* checker, Type* key_type, Position pos);

#endif
