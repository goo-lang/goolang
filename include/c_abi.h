// What crosses a call between Goo and C, and how the registers hold it. One rule for
// both directions: a C call of an exported Goo function and a Goo call of extern "C".
#ifndef C_ABI_H
#define C_ABI_H

#include "types.h"

#include <stdbool.h>

// One machine word or a 64-bit integer: bool, an integer with a fixed width or a
// pointer. A string, a slice and the other kinds have two or more words, and C and Goo
// do not pass them in the same way.
bool c_abi_is_scalar(const Type* type);

// A float32 or a float64. It crosses only from a program of the host to C. A freestanding
// object has soft floats, and on i386 C returns a float in a register that they do not use.
bool c_abi_is_float(const Type* type);

// "signext" or "zeroext" for a value that does not fill its register, else NULL. The
// reader of the value trusts the upper bits, and LLVM leaves them undefined with no
// attribute. `extends_words`: a 32-bit value fills a 64-bit register with its sign,
// also an unsigned one (riscv64).
const char* c_abi_extension(const Type* type, bool extends_words);

#endif
