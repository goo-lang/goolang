// os.WriteFile and the calls on an os.File. An error of a call goes to the caller, who
// owns it, and NULL is no error.
#include "src/runtime/file_table.h"
#include "src/runtime/os_error.h"

#include "goo_file.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>

#define STANDARD_FILE(object, number, path)                                                  \
    {                                                                                        \
        .header = {GOO_RC_IMMORTAL, 0},                                                      \
        .file = {.handle = (number), .name = {.data = (object).name, .length = sizeof(path) - 1U}}, \
        .name_header = {GOO_RC_IMMORTAL, 0},                                                 \
        .name = {path},                                                                      \
    }

struct goo_fixed_file goo_os_stdout = STANDARD_FILE(goo_os_stdout, 1, "/dev/stdout");
struct goo_fixed_file goo_os_stderr = STANDARD_FILE(goo_os_stderr, 2, "/dev/stderr");

// Writes all bytes, and continues after a short write. Gives 0 or an errno, and the
// count of the bytes that arrived. No bytes are one call also, as in Go: a full disk
// or a closed pipe is then an error.
static int write_all(int64_t file, const goo_slice_t* data, int64_t* written) {
    const char* const bytes = (const char*)data->data;
    const int64_t size = (int64_t)data->length;
    GOO_ASSERT((size == 0) || (bytes != NULL));
    *written = 0;
    do {
        const char* const rest = (size == 0) ? "" : &bytes[*written];
        const int64_t left = size - *written;
        const int64_t n = goo_file_write(file, rest, (size_t)left);
        if (n < 0) {
            return (int)-n;
        }
        if ((n == 0) && (size != 0)) {
            return EIO;   // Go gives io.ErrUnexpectedEOF
        }
        GOO_ASSERT(n <= left);
        *written += n;
    } while (*written < size);
    return 0;
}

// The permissions, and the bits for set-user-ID, set-group-ID and sticky.
#define MODE_BITS 0xFFFU

static goo_error_t* write_file(const char* path, const goo_slice_t* data, uint32_t perm) {
    const struct file_name name = { .text = path, .length = strlen(path) };
    const int64_t file = goo_file_open(path, O_WRONLY | O_CREAT | O_TRUNC, perm);
    if (file < 0) {
        return goo_os_error("open", name, (int)-file);
    }
    int64_t written = 0;
    const int err = write_all(file, data, &written);
    const int64_t closed = goo_file_close(file);
    if (err != 0) {
        return goo_os_error("write", name, err);
    }
    return (closed < 0) ? goo_os_error("close", name, (int)-closed) : NULL;
}

goo_error_t* goo_os_write_file(const char* path, int64_t path_len, const goo_slice_t* data, int64_t perm) {
    char* const name = (data != NULL) ? goo_os_name_copy(path, path_len) : NULL;
    if (name == NULL) {
        return goo_os_error("open", (struct file_name){ .text = path, .length = (size_t)path_len }, EINVAL);
    }
    const uint32_t mode = (uint32_t)perm & MODE_BITS;
    goo_error_t* const error = write_file(name, data, mode);
    goo_free(name);
    return error;
}

// Begins a call on the file. False means that *error says why the call cannot begin.
static bool begin(const char* op, int64_t handle, struct file_name name, int64_t* file, goo_error_t** error) {
    *error = NULL;
    if (goo_file_table_acquire(handle, file)) {
        return true;
    }
    // Handle 0 is the zero value of File.
    *error = (handle == 0) ? &goo_os_err_invalid.error : goo_os_closed_error(op, name);
    return false;
}

int64_t goo_os_file_write_all(int64_t handle, const char* name, int64_t name_len, const goo_slice_t* data,
                              goo_error_t** error) {
    const struct file_name path = { .text = name, .length = (size_t)name_len };
    int64_t file = 0;
    if (!begin("write", handle, path, &file, error)) {
        return 0;
    }
    // One Write can need more than one call of the system. The lock keeps its bytes
    // together.
    goo_gmutex_t* const lock = goo_file_table_write_lock(handle);
    goo_gmutex_lock(lock);
    int64_t written = 0;
    const int err = write_all(file, data, &written);
    goo_gmutex_unlock(lock);
    goo_file_table_release(handle);
    if (err != 0) {
        *error = goo_os_error("write", path, err);
    }
    return written;
}
