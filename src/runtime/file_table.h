// The table of open files. A handle names a slot and the generation of that slot, so
// an old handle never reaches a file that came later. A call on a file holds it: the
// file closes when the program closed it and the last such call ended.
#ifndef FILE_TABLE_H
#define FILE_TABLE_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

// `file` is a number of goo_file.h, and the table closes it. Gives a handle, or
// -EMFILE when the table is full. Handle 0 names no file, and 1 and 2 are the standard
// output and the standard error of the process.
int64_t goo_file_table_add(int64_t file);

// Begins a call on the file. False means that the handle is closed. Each true answer
// needs one goo_file_table_release.
bool goo_file_table_acquire(int64_t handle, int64_t* file);
void goo_file_table_release(int64_t handle);

// The lock of the writes that have no offset. Only between an acquire and its release.
goo_gmutex_t* goo_file_table_write_lock(int64_t handle);

// False means that the handle is closed. If a call on the file is in progress, the
// file closes later, and *result is 0. Otherwise *result is that of goo_file_close.
bool goo_file_table_close(int64_t handle, int64_t* result);

#endif // FILE_TABLE_H
