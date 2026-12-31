// The border between the runtime and the files of the operating system.
//
// Each result is a count, a size, a file number or 0, and a negative one is -errno.
// There is no error text here, so that two bodies cannot give two texts. A body
// continues after a signal, and it gives the run token to another goroutine while a
// call can wait. A read or a write can move fewer bytes than the caller asked for.
#ifndef GOO_FILE_H
#define GOO_FILE_H

#include <stddef.h>
#include <stdint.h>

// The most calls on a disk that run at one time. The scheduler has a thread for each,
// besides the threads of the other calls that wait.
#define GOO_FILE_CALLS_MAX 256

// `flags` are the flags of open(2). The number is not always a descriptor.
int64_t goo_file_open(const char* path, int flags, uint32_t perm);
int64_t goo_file_read(int64_t file, void* data, size_t size);
int64_t goo_file_write(int64_t file, const void* data, size_t size);
int64_t goo_file_pread(int64_t file, void* data, size_t size, int64_t offset);
int64_t goo_file_pwrite(int64_t file, const void* data, size_t size, int64_t offset);
int64_t goo_file_size(int64_t file);
int64_t goo_file_truncate(int64_t file, int64_t size);
// After a 0, the bytes of the writes that ended before this call survive a power cut. A
// directory is a file too, and its sync keeps the names in it.
int64_t goo_file_sync(int64_t file);
// Replaces a file `to`. A directory `to` gives -EEXIST, as in Go.
int64_t goo_file_rename(const char* from, const char* to);
int64_t goo_file_path_size(const char* path);
// The number is free after this call, also when the result is an error.
int64_t goo_file_close(int64_t file);

#endif // GOO_FILE_H
