// The 0xbe-filling malloc wrapper behind dirty_malloc.h. See that header for
// why it exists and how a test target links it.

#include "dirty_malloc.h"
#include <string.h>

// A plain counter: the suites that link this are single-threaded.
static unsigned long g_dirty_mallocs;

void* __wrap_malloc(size_t size) {
    void* p = __real_malloc(size);
    if (p) {
        memset(p, 0xbe, size);
        g_dirty_mallocs++;
    }
    return p;
}

unsigned long dirty_malloc_count(void) {
    return g_dirty_mallocs;
}
