// The contract between a freestanding Goo object (`goo build --target`) and the C
// program that links it. The object refers to these five functions and to no other
// symbol, and the C program defines them. None of them may return: the Goo code after
// the call does not exist. (On ARMv5 it can also need the __aeabi_ division functions of
// libgcc, because that processor has no divide instruction.)
//
// The numbers have 64 bits on each target, because a Goo int has 64 bits. Do not use
// size_t for them: on a 32-bit target the arguments after it are then wrong.
#ifndef GOO_FREESTANDING_H
#define GOO_FREESTANDING_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// panic with a constant message, a division by zero, and other failures.
_Noreturn void goo_panic(const char *message);
// panic with a string value. It has no NUL at its end.
_Noreturn void goo_panic_n(const char *message, int64_t length);
// a[index] with an index outside the length.
_Noreturn void goo_bounds_fail(int64_t index, int64_t length, const char *file, int32_t line);
// a[low:high:max] with bounds that are not legal.
_Noreturn void goo_slice_bounds_fail(int64_t low, int64_t high, int64_t max, const char *file, int32_t line);
// A load or a store through a nil pointer.
_Noreturn void goo_nil_deref_fail(const char *file, int32_t line);

#ifdef __cplusplus
}
#endif

#endif
