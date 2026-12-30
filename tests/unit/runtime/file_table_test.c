// The table of open files (src/runtime/file_table.c). This file is the body of
// goo_file_close, so a row sees each close and can hold one.

#include "../goo_check.h"
#include "goo_file.h"
#include "src/runtime/file_table.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

enum { FILES = 400, THREADS = 8, ROUNDS = 20000, SHARED = 4 };

// The number of a file is its index here, plus FIRST_FILE.
enum { FIRST_FILE = 1000, FILES_MAX = FIRST_FILE + (THREADS * ROUNDS) + FILES };
static atomic_int g_closes[FILES_MAX];
static atomic_int g_users[FILES_MAX];
static atomic_int g_wrong;

int64_t goo_file_close(int64_t file) {
    if (atomic_load(&g_users[file]) != 0) { atomic_fetch_add(&g_wrong, 1); }
    atomic_fetch_add(&g_closes[file], 1);
    return (file == (FIRST_FILE + 1)) ? -EIO : 0;
}

static bool is_open(int64_t handle, int64_t want) {
    int64_t file = -1;
    if (!goo_file_table_acquire(handle, &file)) { return false; }
    goo_file_table_release(handle);
    return file == want;
}

// One of the shared handles changes all the time: a thread closes it and puts a new
// file in its place, while the others use it.
static _Atomic int64_t g_shared[SHARED];
static atomic_int g_next_file = FIRST_FILE + FILES;

static void* use_and_replace(void* arg) {
    const unsigned seed = (unsigned)(uintptr_t)arg;
    for (unsigned i = 0; i < ROUNDS; i++) {
        _Atomic int64_t* const place = &g_shared[(i + seed) % SHARED];
        const int64_t handle = atomic_load(place);
        int64_t file = -1;
        if (goo_file_table_acquire(handle, &file)) {
            atomic_fetch_add(&g_users[file], 1);
            if (atomic_load(&g_closes[file]) != 0) { atomic_fetch_add(&g_wrong, 1); }
            atomic_fetch_sub(&g_users[file], 1);
            goo_file_table_release(handle);
        }
        int64_t result = 0;
        if (((i % 8U) == seed) && goo_file_table_close(handle, &result)) {
            atomic_store(place, goo_file_table_add(atomic_fetch_add(&g_next_file, 1)));
        }
    }
    return NULL;
}

int main(void) {
    goo_check_expect(7);
    int64_t file = -1;
    int64_t result = -1;

    goo_check_row(0, "handles 1 and 2 are the standard output and the standard error, and 0 is no file");
    goo_check(is_open(1, 1) && is_open(2, 2), "the two standard files are open");
    goo_check(!goo_file_table_acquire(0, &file), "handle 0 is not open");

    goo_check_row(1, "a handle that nobody gave is not open");
    static const int64_t strange[] = { 3, 63, 64, 1048575, 1048576, INT32_MAX, UINT32_MAX, -1, INT64_MIN, INT64_MAX,
                                       ((int64_t)1 << 32) | 1 };
    for (size_t i = 0; i < sizeof strange / sizeof strange[0]; i++) {
        goo_check(!goo_file_table_acquire(strange[i], &file), "the handle has no file");
        goo_check(!goo_file_table_close(strange[i], &result), "no file to close");
    }

    goo_check_row(2, "a close with no call in progress gives the result of the close, one time");
    const int64_t first = goo_file_table_add(FIRST_FILE);
    const int64_t bad = goo_file_table_add(FIRST_FILE + 1);
    goo_check(is_open(first, FIRST_FILE) && is_open(bad, FIRST_FILE + 1), "each handle reaches its file");
    goo_check(goo_file_table_close(first, &result) && (result == 0), "the close is good");
    goo_check(goo_file_table_close(bad, &result) && (result == -EIO), "the close gives its error");
    goo_check(!goo_file_table_close(first, &result), "a second close is refused");
    goo_check((atomic_load(&g_closes[FIRST_FILE]) == 1) && (atomic_load(&g_closes[FIRST_FILE + 1]) == 1), "one close for each");

    goo_check_row(3, "an old handle does not reach the file that came later");
    const int64_t later = goo_file_table_add(FIRST_FILE + 2);
    const int64_t last = goo_file_table_add(FIRST_FILE + 3);
    goo_check(((uint32_t)later == (uint32_t)bad) && ((uint32_t)last == (uint32_t)first), "the slots serve again");
    goo_check((later != bad) && (last != first), "with other handles");
    goo_check(!goo_file_table_acquire(first, &file) && !goo_file_table_close(bad, &result), "the old handles stay closed");
    goo_check(is_open(later, FIRST_FILE + 2) && is_open(last, FIRST_FILE + 3), "the new handles are open");

    goo_check_row(4, "the file closes when the last call on it ends");
    goo_check(goo_file_table_acquire(last, &file) && goo_file_table_acquire(last, &file), "two calls begin");
    goo_check(goo_file_table_close(last, &result) && (result == 0), "close does not wait");
    goo_check(!goo_file_table_acquire(last, &file) && !goo_file_table_close(last, &result), "no new call and no second close");
    goo_check((uint32_t)goo_file_table_add(FIRST_FILE + 4) != (uint32_t)last, "nobody gets the slot");
    goo_file_table_release(last);
    goo_check(atomic_load(&g_closes[FIRST_FILE + 3]) == 0, "one call is in progress, so the file is open");
    goo_file_table_release(last);
    goo_check(atomic_load(&g_closes[FIRST_FILE + 3]) == 1, "the last call closed the file");

    goo_check_row(5, "more files than one block holds");
    static int64_t handles[FILES];
    for (int i = 5; i < FILES; i++) { handles[i] = goo_file_table_add(FIRST_FILE + i); }
    int right = 0;
    for (int i = 5; i < FILES; i++) { right += is_open(handles[i], FIRST_FILE + i) ? 1 : 0; }
    goo_check(right == (FILES - 5), "each handle reaches its file");
    for (int i = 5; i < FILES; i++) { right -= (goo_file_table_close(handles[i], &result) && (result == 0)) ? 1 : 0; }
    goo_check(right == 0, "each file closes");

    goo_check_row(6, "threads that use, close and add: no use of a closed file, and one close for each file");
    for (int i = 0; i < SHARED; i++) { atomic_store(&g_shared[i], goo_file_table_add(atomic_fetch_add(&g_next_file, 1))); }
    pthread_t threads[THREADS];
    for (uintptr_t i = 0; i < THREADS; i++) {
        goo_check(pthread_create(&threads[i], NULL, use_and_replace, (void*)i) == 0, "a thread");
    }
    for (int i = 0; i < THREADS; i++) { pthread_join(threads[i], NULL); }
    for (int i = 0; i < SHARED; i++) { goo_check(goo_file_table_close(atomic_load(&g_shared[i]), &result), "the last files close"); }
    goo_check(atomic_load(&g_wrong) == 0, "no file closed during a call, and no call began on a closed file");
    int once = 0;
    const int made = atomic_load(&g_next_file);
    for (int i = FIRST_FILE + FILES; i < made; i++) { once += (atomic_load(&g_closes[i]) == 1) ? 1 : 0; }
    goo_check(once == (made - FIRST_FILE - FILES), "each file closed one time");
    goo_check(made > (FIRST_FILE + FILES + 1000), "the threads replaced many files");

    return goo_check_done("file_table");
}
