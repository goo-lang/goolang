#include "src/runtime/confirmed.h"

#include "goo_os.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    goo_string_t name;   // a copy
    int64_t      value;
} value_t;

// In the order of the names, so a search needs few steps when a test confirms each entry of
// a log. The lock of goo_mutex_once protects them.
static value_t* g_values;
static size_t g_count;
static size_t g_room;
static _Atomic(goo_mutex_t*) g_lock;

static int compare(goo_string_t a, const char* name, size_t size) {
    const size_t common = (a.length < size) ? a.length : size;
    size_t i = 0;
    while ((i < common) && (a.data[i] == name[i])) { i++; }
    if (i < common) { return ((unsigned char)a.data[i] < (unsigned char)name[i]) ? -1 : 1; }
    return (a.length > size) - (a.length < size);
}

// The place of the name, or the place where it belongs.
static size_t place_of(const char* name, size_t size) {
    size_t from = 0;
    size_t to = g_count;
    while (from < to) {
        const size_t middle = from + ((to - from) / 2U);
        if (compare(g_values[middle].name, name, size) < 0) {
            from = middle + 1U;
        } else {
            to = middle;
        }
    }
    return from;
}

static bool is_at(size_t at, const char* name, size_t size) {
    return (at < g_count) && (compare(g_values[at].name, name, size) == 0);
}

static void insert(size_t at, const char* name, size_t size, int64_t value) {
    if (g_count == g_room) {
        g_room = (g_room == 0U) ? 16U : (g_room * 2U);
        g_values = xrealloc(g_values, g_room * sizeof *g_values);
    }
    char* const copy = xmalloc(size + 1U);
    if (size != 0U) { memcpy(copy, name, size); }
    copy[size] = '\0';
    memmove(&g_values[at + 1U], &g_values[at], (g_count - at) * sizeof *g_values);
    g_values[at] = (value_t){ .name = { .data = copy, .length = size }, .value = value };
    g_count++;
}

void goo_crash_restore(const char* name, int64_t size, int64_t value) {
    const size_t at = place_of(name, (size_t)size);
    if (is_at(at, name, (size_t)size)) {
        g_values[at].value = value;
    } else {
        insert(at, name, (size_t)size, value);
    }
}

void goo_crash_confirm(const char* name, int64_t size, int64_t value) {
    goo_mutex_t* const lock = goo_mutex_once(&g_lock);
    goo_mutex_lock(lock);
    goo_crash_restore(name, size, value);
    goo_mutex_unlock(lock);
}

int64_t goo_crash_confirmed(const char* name, int64_t size) {
    goo_mutex_t* const lock = goo_mutex_once(&g_lock);
    goo_mutex_lock(lock);
    const size_t at = place_of(name, (size_t)size);
    const int64_t value = is_at(at, name, (size_t)size) ? g_values[at].value : 0;
    goo_mutex_unlock(lock);
    return value;
}

int goo_crash_is_confirmed(const char* name, int64_t size) {
    goo_mutex_t* const lock = goo_mutex_once(&g_lock);
    goo_mutex_lock(lock);
    const bool is = is_at(place_of(name, (size_t)size), name, (size_t)size);
    goo_mutex_unlock(lock);
    return is ? 1 : 0;
}

void goo_crash_forget(void) {
    for (size_t i = 0; i < g_count; i++) { free(g_values[i].name.data); }
    g_count = 0;
}

size_t goo_crash_count(void) { return g_count; }

goo_string_t goo_crash_at(size_t at, int64_t* value) {
    GOO_ASSERT(at < g_count);
    *value = g_values[at].value;
    return g_values[at].name;
}
