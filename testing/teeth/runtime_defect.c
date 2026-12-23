/*
 * Two deliberate errors INSIDE src/runtime, to prove that --config=asan and
 * --config=ubsan see the runtime of a compiled Goo program (issue #613).
 *
 * runtime_defect.sh links this file into a Goo program. The constructor runs
 * before main and gives a runtime function a bad argument, so the wrong access
 * is an instruction of src/runtime and not of this file. Without a sanitizer
 * each access stays in memory that the process owns, and the program is green.
 *
 * The ASan error must be a plain load in runtime code. A memcpy in the runtime
 * would not do: ASan replaces memcpy itself, so it reports a bad memcpy also
 * when the runtime has no sanitizer code.
 */
#include <stdint.h>
#include <stdlib.h>

int32_t goo_utf8_decode(const char* data, int64_t len, int64_t i, int32_t* rune_out);
uint64_t goo_obj_refcount(const void* ptr);

__attribute__((constructor)) static void runtime_defect(void) {
    /* Out of bounds: the first byte announces three more, and the length says
     * that they exist, but the block ends after the first. The load of
     * block[8] lands in malloc's own padding. */
    char* block = malloc(8);
    if (block == NULL) {
        abort();
    }
    block[7] = (char)0xF0;
    int32_t rune = 0;
    goo_utf8_decode(block, 12, 7, &rune);
    free(block);

    /* Misaligned: the object header is a struct of uint64_t. */
    static _Alignas(16) unsigned char object[64];
    goo_obj_refcount(object + 17);
}
