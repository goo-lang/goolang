// What the compiler and the runtime must agree on, byte for byte: the header of an object, the
// kinds of a map key, and the start of a hash. The compiler writes these values into a
// program, and the runtime reads them.
//
// The compiler includes this header and not runtime.h, so a change of the runtime does not
// compile the compiler again.
#ifndef GOO_OBJECT_LAYOUT_H
#define GOO_OBJECT_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// ARC object header (ADR 0002 step 1)
// ---------------------------------------------------------------------------
// Every goo_alloc'd object carries a header IMMEDIATELY BEFORE its payload,
// the way malloc itself does: goo_alloc(n) allocates GOO_OBJ_HEADER_SIZE + n
// and returns base + GOO_OBJ_HEADER_SIZE. Callers keep seeing the object
// address, so no codegen change and no C shim is affected by the layout.
//
// 16 bytes, not 8: the payload must keep max_align_t guarantees, and arena.c
// already aligns to 16 (GOO_ARENA_ALIGNMENT), so 16 is the consistent choice.
//
// TWO POINTER KINDS HAVE NO HEADER, and every operation below is a no-op on
// them rather than undefined behaviour:
//
//   - goo_zerobase. Every zero-size allocation aliases one static byte, so a
//     header read through it reads whatever precedes a static and a header
//     write CORRUPTS it.
//   - NULL.
//
// A THIRD kind has no header and is NOT checked for, because it cannot be
// detected at runtime: an arena pointer. goo_arena_alloc bump-allocates and
// returns a bare interior pointer, so goo_release on one would read a header
// out of the previous object's tail and then free an interior pointer. The
// guarantee that this never happens is STATIC, and it is the whole subject of
// docs/superpowers/specs/2026-07-28-arc-arena-coexistence.md: block_escape
// routes a site to the heap whenever a callee retains that argument, so an
// arena pointer can only ever bind to a parameter proven non-escaping, and no
// retain or release is emitted for such a parameter. If that analysis ever
// under-marks, THIS is where the damage lands.
#define GOO_OBJ_HEADER_SIZE ((size_t)16)

// IMMORTAL: an object that is never freed, whatever the traffic on it.
//
// A Goo string LITERAL is the motivating case, and it was a FOURTH headerless
// pointer kind with nothing excluding it. codegen_const_string_value emitted a
// literal as { i8* -> private constant global, i64 len }, so goo_release on one
// would compute `global - 16` and hand a .rodata address to free(). NULL and
// goo_zerobase are checked for; an arena pointer is excluded by static proof;
// a literal was excluded by nothing at all. `last := ""` in bench/daemon is
// exactly that shape, so the first release consumer would have aborted on the
// benchmark it exists to fix.
//
// The fix makes the pointer kind SELF-DESCRIBING instead of demanding another
// static proof: a literal's global now carries a real header whose count is
// this sentinel, and retain/release/free are no-ops on it. That is the Swift
// and Objective-C immortal-object trick.
//
// UINT64_MAX, not 0, and the difference matters. 0 already means "not a
// counted object" for a headerless pointer, so reusing it would make
// goo_release's underflow panic unreachable — a real caller bug would then
// pass silently. A live counted object is 1 or more and can never reach
// UINT64_MAX, so the sentinel is unambiguous.
#define GOO_RC_IMMORTAL UINT64_MAX

// The first value of each hash of a struct key. The compiler makes the hash function of a
// struct type, and the runtime compares its results.
#define GOO_HASH_SEED 0x8A5CD789635D2DFFULL

// How a map compares and owns a key slot (goo_map_new_sv).
enum { GOO_MAPKEY_STRING = 0, GOO_MAPKEY_INLINE = 1, GOO_MAPKEY_STRUCT = 2, GOO_MAPKEY_IFACE = 3 };

#endif // GOO_OBJECT_LAYOUT_H
