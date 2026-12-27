#include "c_abi.h"

#include <stddef.h>

bool c_abi_is_scalar(const Type* type) {
    switch (type->kind) {
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_POINTER:
            return true;
        default:
            return false;
    }
}

bool c_abi_is_float(const Type* type) {
    return (type->kind == TYPE_FLOAT32) || (type->kind == TYPE_FLOAT64);
}

const char* c_abi_extension(const Type* type, bool extends_words) {
    switch (type->kind) {
        case TYPE_BOOL:
        case TYPE_UINT8:
        case TYPE_UINT16:
            return "zeroext";
        case TYPE_INT8:
        case TYPE_INT16:
            return "signext";
        case TYPE_INT32:
        case TYPE_UINT32:
            return extends_words ? "signext" : NULL;
        default:
            return NULL;
    }
}
