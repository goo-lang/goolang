// os.WriteFile and the calls on an os.File (src/runtime/os_file.c). This file is the body
// of goo_file.h, so a row selects what each call of the system answers.

#include "../goo_check.h"
#include "goo_file.h"
#include "runtime.h"
#include "src/runtime/file_table.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { ALL = INT32_MAX, FILE_NUMBER = 7 };

// The answers of the next reads and writes: a maximum of bytes, or -errno. ALL repeats.
static const int64_t* g_answers;
static int g_writes;   // calls that move bytes
static char g_disk[4096];
static size_t g_disk_size;
static int64_t g_open_result = FILE_NUMBER;
static int64_t g_close_result;
static uint32_t g_perm;
static int g_flags;
static int g_closes;

// How many of `size` bytes the next call moves, or -errno.
static int64_t next_answer(int64_t file, size_t size) {
    goo_check(file == FILE_NUMBER, "the call names the file");
    const int64_t answer = *g_answers;
    if (answer != ALL) { g_answers++; }
    g_writes++;
    return (answer < (int64_t)size) ? answer : (int64_t)size;
}

int64_t goo_file_pwrite(int64_t file, const void* data, size_t size, int64_t offset) {
    const int64_t n = next_answer(file, size);
    if (n > 0) {
        memcpy(&g_disk[offset], data, (size_t)n);
        const size_t end = (size_t)(offset + n);
        g_disk_size = (end > g_disk_size) ? end : g_disk_size;
    }
    return n;
}

int64_t goo_file_write(int64_t file, const void* data, size_t size) {
    const int64_t n = goo_file_pwrite(file, data, size, (int64_t)g_disk_size);
    if (n > 0) { goo_yield(); }   // a real write gives the token away
    return n;
}

int64_t goo_file_pread(int64_t file, void* data, size_t size, int64_t offset) {
    const size_t rest = ((size_t)offset < g_disk_size) ? (g_disk_size - (size_t)offset) : 0U;
    const int64_t n = next_answer(file, (size < rest) ? size : rest);
    if (n > 0) { memcpy(data, &g_disk[offset], (size_t)n); }
    return n;
}

// The calls that move no bytes give this result.
static int64_t g_result;
static int64_t g_new_size;
static int g_syncs;
static char g_names[2][16];

int64_t goo_file_truncate(int64_t file, int64_t size) {
    goo_check(file == FILE_NUMBER, "the truncate names the file");
    g_new_size = size;
    return g_result;
}

int64_t goo_file_sync(int64_t file) {
    goo_check(file == FILE_NUMBER, "the sync names the file");
    g_syncs++;
    return g_result;
}

int64_t goo_file_rename(const char* from, const char* to) {
    (void)snprintf(g_names[0], sizeof g_names[0], "%s", from);
    (void)snprintf(g_names[1], sizeof g_names[1], "%s", to);
    return g_result;
}

int64_t goo_file_open(const char* path, int flags, uint32_t perm) {
    (void)path;
    g_flags = flags;
    g_perm = perm;
    return g_open_result;
}

int64_t goo_file_close(int64_t file) {
    (void)file;
    g_closes++;
    return g_close_result;
}

static void answer(const int64_t* answers) {
    g_answers = answers;
    g_writes = 0;
    g_disk_size = 0;
    g_closes = 0;
}

static bool disk_holds(const char* text) {
    return (g_disk_size == strlen(text)) && (memcmp(g_disk, text, g_disk_size) == 0);
}

static goo_slice_t bytes_of(const char* text) {
    return (goo_slice_t){ .data = (void*)text, .length = strlen(text), .capacity = strlen(text) };
}

static int64_t g_log;   // the handle of an open file

static int64_t write_log(const char* text, goo_error_t** error) {
    const goo_slice_t data = bytes_of(text);
    return goo_os_file_write_all(g_log, "log", 3, &data, error);
}

static bool says(const goo_error_t* error, const char* text) {
    return (error != NULL) && (strcmp(error->message, text) == 0);
}

static goo_error_t* write_file(const char* path) {
    const goo_slice_t data = bytes_of("data");
    return goo_os_write_file(path, (int64_t)strlen(path), &data, 0100640);
}

// Frees the error of the last call, and tells if it had this text.
static bool said(goo_error_t* error, const char* text) {
    const bool same = says(error, text);
    goo_error_free(error);
    return same;
}

static char g_buffer[8];

static int64_t read_at(size_t size, int64_t offset, goo_error_t** error) {
    memset(g_buffer, '-', sizeof g_buffer);
    const goo_slice_t data = { .data = g_buffer, .length = size, .capacity = sizeof g_buffer };
    return goo_os_file_read_at(g_log, "log", 3, &data, offset, error);
}

static int64_t write_at(const char* text, int64_t offset, goo_error_t** error) {
    const goo_slice_t data = bytes_of(text);
    return goo_os_file_write_at(g_log, "log", 3, &data, offset, error);
}

static int64_t open_file(const char* name, int64_t length, goo_error_t** error) {
    return goo_os_file_open(name, length, O_RDWR | O_CREAT, 0600, error);
}

static int g_ready;   // goroutines at the start of write_line. One worker, so no lock.

static void write_line(void* text) {
    goo_error_t* error = NULL;
    g_ready++;
    while (g_ready < 2) { goo_yield(); }   // no goroutine writes before both run
    (void)write_log((const char*)text, &error);
    goo_check(error == NULL, "the write of a goroutine gives no error");
}

int main(void) {
    goo_check_expect(12);
    goo_error_t* error = NULL;
    static const int64_t all[] = { ALL };
    goo_scheduler_init(1);
    g_log = goo_file_table_add(FILE_NUMBER);

    goo_check_row(0, "a Write continues after a short write");
    static const int64_t short_writes[] = { 2, 1, ALL };
    answer(short_writes);
    goo_check(write_log("abcdef", &error) == 6, "the count is that of all bytes");
    goo_check((error == NULL) && (g_writes == 3) && disk_holds("abcdef"), "three calls write the text one time");

    goo_check_row(1, "an error after a part gives the count of that part");
    static const int64_t full[] = { 4, -ENOSPC };
    answer(full);
    goo_check(write_log("abcdef", &error) == 4, "four bytes arrived");
    goo_check(says(error, "write log: no space left on device"), "the text is that of Go");
    goo_error_free(error);
    static const int64_t stopped[] = { 4, 0 };
    answer(stopped);
    goo_check((write_log("abcdef", &error) == 4) && (error != NULL), "a write with no progress is an error");
    goo_error_free(error);

    goo_check_row(2, "a Write of no bytes is one call, so a full disk is an error");
    static const int64_t full_now[] = { -ENOSPC };
    answer(full_now);
    const goo_slice_t nothing = { .data = NULL, .length = 0, .capacity = 0 };
    goo_check(goo_os_file_write_all(g_log, "log", 3, &nothing, &error) == 0, "no byte arrived");
    goo_check((error != NULL) && (g_writes == 1), "the call gives its error");
    goo_error_free(error);

    goo_check_row(3, "the bytes of one Write stay together");
    static const int64_t one_byte_each[] = { 1, 1, 1, 1, 1, 1, 1, 1, ALL };
    answer(one_byte_each);
    (void)goo_go(write_line, "aaaa");
    (void)goo_go(write_line, "bbbb");
    goo_scheduler_wait();
    goo_check(disk_holds("aaaabbbb") || disk_holds("bbbbaaaa"), "no byte of the other goroutine is between them");

    goo_check_row(4, "a File that is not open gives the error of Go");
    answer(all);
    const goo_slice_t data = bytes_of("x");
    goo_check(goo_os_file_write_all(0, "", 0, &data, &error) == 0, "no byte arrived");
    goo_check(error == &goo_os_err_invalid.error, "the zero File gives os.ErrInvalid");
    int64_t result = -1;
    goo_check(goo_file_table_close(g_log, &result) && (result == 0), "the handle closes");
    goo_check(g_closes == 1, "the file closes too, so no Write holds it");
    goo_check(write_log("x", &error) == 0, "no byte arrives after a close");
    goo_check(says(error, "write log: file already closed"), "the text names the file");
    goo_check(goo_error_is(error, &goo_os_err_closed.error) == 1, "errors.Is finds os.ErrClosed");
    goo_error_free(error);
    goo_check(g_writes == 0, "no call reached the system");

    goo_check_row(5, "os.WriteFile names the step that failed, and errors.Is finds the reason");
    static const struct { int err; const char* text; struct goo_fixed_error* value; } reasons[] = {
        { ENOENT, "open f: no such file or directory", &goo_os_err_not_exist },
        { EEXIST, "open f: file exists", &goo_os_err_exist },
        { ENOTEMPTY, "open f: directory not empty", &goo_os_err_exist },
        { EACCES, "open f: permission denied", &goo_os_err_permission },
        { EPERM, "open f: operation not permitted", &goo_os_err_permission },
    };
    for (size_t i = 0; i < sizeof reasons / sizeof reasons[0]; i++) {
        g_open_result = -reasons[i].err;
        error = write_file("f");
        goo_check(says(error, reasons[i].text), "the text of the open");
        goo_check(goo_error_is(error, &reasons[i].value->error) == 1, "the value behind the text");
        goo_error_free(error);
    }
    g_open_result = -EIO;
    error = write_file("f");
    goo_check(says(error, "open f: input/output error") && (error->cause == NULL), "a reason with no value");
    goo_error_free(error);
    g_open_result = FILE_NUMBER;
    g_close_result = -EIO;
    answer(all);
    error = write_file("f");
    goo_check(says(error, "close f: input/output error"), "an error of the close is not lost");
    goo_error_free(error);
    answer(full_now);
    error = write_file("f");
    goo_check(says(error, "write f: no space left on device"), "the first error counts");
    goo_check(g_closes == 1, "the file closes after an error too");
    goo_error_free(error);
    goo_check((g_flags == (O_WRONLY | O_CREAT | O_TRUNC)) && (g_perm == 0640U), "the flags, and the permission bits only");

    goo_check_row(6, "os.Stdout and os.Stderr are immortal");
    goo_check((goo_os_stdout.file.handle == 1) && (goo_os_stderr.file.handle == 2), "their handles");
    goo_check(goo_os_stdout.file.name.length == strlen(goo_os_stdout.name), "the length of the name");
    goo_retain(&goo_os_stdout.file);
    goo_release(&goo_os_stdout.file);
    goo_release(&goo_os_stdout.file);
    goo_release(goo_os_stdout.file.name.data);
    goo_check((goo_os_stdout.header[0] == GOO_RC_IMMORTAL) && (goo_os_stdout.name_header[0] == GOO_RC_IMMORTAL),
              "ARC does not change their headers");

    goo_check_row(7, "os.OpenFile gives a handle, or the error of Go");
    answer(all);
    g_log = open_file("log", 3, &error);
    goo_check((g_log > 0) && (error == NULL), "the handle");
    goo_check((g_flags == (O_RDWR | O_CREAT)) && (g_perm == 0600U), "the flags and the permissions");
    g_open_result = -ENOENT;
    goo_check(open_file("log", 3, &error) == 0, "no handle");
    goo_check(goo_error_is(error, &goo_os_err_not_exist.error) == 1, "errors.Is finds os.ErrNotExist");
    goo_check(said(error, "open log: no such file or directory"), "the text of an open");
    g_open_result = FILE_NUMBER;
    (void)open_file("a\0b", 3, &error);
    goo_check((error != NULL) && (error->cause == NULL), "a name with a NUL byte is refused");
    goo_error_free(error);
    goo_check((open_file(NULL, 0, &error) > 0) && (error == NULL), "the system answers for an empty name");

    goo_check_row(8, "ReadAt fills the buffer, and only the end of the file or an error stops it");
    memcpy(g_disk, "abcdef", 6);
    static const int64_t short_reads[] = { 2, 1, ALL };
    answer(short_reads);
    g_disk_size = 6;
    goo_check((read_at(5, 1, &error) == 5) && (error == NULL), "three calls fill the buffer");
    goo_check((memcmp(g_buffer, "bcdef---", 8) == 0) && (g_writes == 3), "each byte has its place");
    answer(all);
    g_disk_size = 6;
    goo_check((read_at(8, 4, &error) == 2) && (error == NULL), "fewer bytes with no error are the end of the file");
    goo_check(read_at(8, 9, &error) == 0, "there is nothing behind the end");
    static const int64_t bad_disk[] = { 2, -EIO };
    answer(bad_disk);
    g_disk_size = 6;
    goo_check(read_at(6, 0, &error) == 2, "two bytes came before the error");
    goo_check(said(error, "read log: input/output error"), "the text of a read");

    goo_check_row(9, "WriteAt writes each byte at its offset");
    answer(short_writes);
    memcpy(g_disk, "......", 6);
    goo_check((write_at("abcd", 2, &error) == 4) && (error == NULL), "three calls write the text");
    goo_check(disk_holds("..abcd") && (g_writes == 3), "the bytes before the offset stay");
    answer(full);
    goo_check(write_at("abcdef", 0, &error) == 4, "four bytes arrived");
    goo_check(said(error, "write log: no space left on device"), "the text of a write");
    answer(stopped);
    goo_check((write_at("abcdef", 0, &error) == 4) && (error != NULL), "WriteAt with no progress is an error");
    goo_error_free(error);

    goo_check_row(10, "a negative offset and an empty buffer make no call");
    answer(all);
    goo_check((read_at(4, -1, &error) == 0) && said(error, "readat log: negative offset"), "the text of ReadAt");
    goo_check((write_at("x", -1, &error) == 0) && said(error, "writeat log: negative offset"), "the text of WriteAt");
    goo_check((read_at(0, 0, &error) == 0) && (error == NULL), "an empty ReadAt has no error");
    goo_check((write_at("", 0, &error) == 0) && (error == NULL), "an empty WriteAt has no error");
    goo_check(g_writes == 0, "no call reached the system");

    goo_check_row(11, "Truncate, Sync, Rename and Close give the error of the system");
    goo_check((goo_os_file_truncate(g_log, "log", 3, 5) == NULL) && (g_new_size == 5), "the new size");
    goo_check((goo_os_file_sync(g_log, "log", 3) == NULL) && (g_syncs == 1), "one sync");
    goo_check(goo_os_rename("a-", 1, "bc-", 2) == NULL, "a rename");
    goo_check((strcmp(g_names[0], "a") == 0) && (strcmp(g_names[1], "bc") == 0), "the two names have a length");
    g_result = -EIO;
    goo_check(said(goo_os_file_truncate(g_log, "log", 3, 5), "truncate log: input/output error"), "a truncate that failed");
    goo_check(said(goo_os_file_sync(g_log, "log", 3), "sync log: input/output error"), "a sync that failed");
    g_result = -EEXIST;
    error = goo_os_rename("a", 1, "bc", 2);
    goo_check(goo_error_is(error, &goo_os_err_exist.error) == 1, "errors.Is finds os.ErrExist");
    goo_check(said(error, "rename a bc: file exists"), "a rename that failed");
    goo_check(said(goo_os_rename("a", 1, "b\0c", 3), "rename a b: invalid argument"), "a second name with a NUL byte is refused");
    g_close_result = -EIO;
    goo_check(said(goo_os_file_close(g_log, "log", 3), "close log: input/output error"), "a close that failed");
    goo_check(said(goo_os_file_close(g_log, "log", 3), "close log: file already closed"), "a second close");
    goo_check(said(goo_os_file_truncate(g_log, "log", 3, 5), "truncate log: file already closed"), "a truncate after the close");
    goo_check(said(goo_os_file_sync(g_log, "log", 3), "sync log: file already closed"), "a sync after the close");
    goo_check((read_at(1, 0, &error) == 0) && said(error, "read log: file already closed"), "a read after the close");
    goo_check((write_at("x", 0, &error) == 0) && said(error, "write log: file already closed"), "a write after the close");
    goo_check((read_at(0, 0, &error) == 0) && (error == NULL), "an empty ReadAt after the close has no error");
    goo_check(goo_os_file_close(0, "", 0) == &goo_os_err_invalid.error, "the zero File gives os.ErrInvalid");
    goo_check(goo_os_file_sync(0, "", 0) == &goo_os_err_invalid.error, "for each call");

    // The table is full, so the file must not stay open with no handle.
    int64_t handle = 1;
    while (handle > 0) { handle = goo_file_table_add(FILE_NUMBER); }
    g_closes = 0;
    goo_check(open_file("log", 3, &error) == 0, "no handle is left");
    goo_check(said(error, "open log: too many open files") && (g_closes == 1), "the file closes again");
    return goo_check_done("os_file");
}
