// The last generation of a slot in the table of open files. Here a slot has 4
// generations (file_table_4_generations in src/runtime/BUILD).

#include "../goo_check.h"
#include "goo_file.h"
#include "src/runtime/file_table.h"

#include <stdint.h>

int64_t goo_file_close(int64_t file) {
    (void)file;
    return 0;
}

int main(void) {
    goo_check_expect(1);
    goo_check_row(0, "a slot is not used again after its last generation, so no old handle comes back");
    enum { GENERATIONS = 4 };
    int64_t handles[GENERATIONS];
    int64_t result = -1;
    for (int i = 0; i < GENERATIONS; i++) {
        handles[i] = goo_file_table_add(7);
        goo_check((uint32_t)handles[i] == (uint32_t)handles[0], "the same slot serves again");
        goo_check(goo_file_table_close(handles[i], &result), "the file closes");
    }
    const int64_t next = goo_file_table_add(7);
    goo_check((uint32_t)next != (uint32_t)handles[0], "the next file gets another slot");
    for (int i = 0; i < GENERATIONS; i++) {
        int64_t file = -1;
        goo_check(!goo_file_table_acquire(handles[i], &file), "an old handle stays closed");
    }
    goo_check(goo_file_table_close(next, &result), "the last file closes");
    return goo_check_done("file_generation");
}
