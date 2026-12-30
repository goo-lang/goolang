// os.WriteFile and the calls on an os.File. An error of a call goes to the caller, who
// owns it, and NULL is no error.
#include "src/runtime/file_table.h"
#include "src/runtime/os_error.h"

#include "goo_file.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>

// The path of a standard file has 11 letters.
#define STANDARD_FILE(object, number)                                                   \
    .header = {GOO_RC_IMMORTAL, 0},                                                     \
    .file = {.handle = (number), .name = {.data = (object).name, .length = 11U}},       \
    .name_header = {GOO_RC_IMMORTAL, 0}

struct goo_fixed_file goo_os_stdout = {
    STANDARD_FILE(goo_os_stdout, 1),
    .name = "/dev/stdout",
};
struct goo_fixed_file goo_os_stderr = {
    STANDARD_FILE(goo_os_stderr, 2),
    .name = "/dev/stderr",
};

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

// The empty string of Goo can have no address, and it is a name that no file has.
static struct file_name name_of(const char* text, int64_t length) {
    return (struct file_name){ .text = (text != NULL) ? text : "", .length = (size_t)length };
}

// The error of a call of goo_file.h, or NULL.
static goo_error_t* error_of(const char* op, struct file_name name, int64_t code) {
    return (code < 0) ? goo_os_error(op, name, (int)-code) : NULL;
}

// goo_file_open for a name that can hold a NUL byte.
static int64_t open_name(struct file_name name, int flags, int64_t perm) {
    char* const path = goo_os_name_copy(name.text, (int64_t)name.length);
    if (path == NULL) {
        return -EINVAL;
    }
    const int64_t file = goo_file_open(path, flags, (uint32_t)perm & MODE_BITS);
    goo_free(path);
    return file;
}

goo_error_t* goo_os_write_file(const char* path, int64_t path_len, const goo_slice_t* data, int64_t perm) {
    const struct file_name name = name_of(path, path_len);
    const int64_t file = (data != NULL) ? open_name(name, O_WRONLY | O_CREAT | O_TRUNC, perm) : -EINVAL;
    if (file < 0) {
        return error_of("open", name, file);
    }
    int64_t written = 0;
    const int err = write_all(file, data, &written);
    const int64_t closed = goo_file_close(file);
    return (err != 0) ? goo_os_error("write", name, err) : error_of("close", name, closed);
}

int64_t goo_os_file_open(const char* name, int64_t name_len, int64_t flags, int64_t perm, goo_error_t** error) {
    const struct file_name path = name_of(name, name_len);
    const int64_t file = open_name(path, (int)flags, perm);
    int64_t handle = file;
    if (file >= 0) {
        handle = goo_file_table_add(file);
        if (handle < 0) {
            (void)goo_file_close(file);
        }
    }
    *error = error_of("open", path, handle);
    return (handle < 0) ? 0 : handle;
}

// The error of a handle that names no open file. Handle 0 is the zero value of File.
static goo_error_t* no_file(const char* op, int64_t handle, struct file_name name) {
    return (handle == 0) ? &goo_os_err_invalid.error : goo_os_closed_error(op, name);
}

// Begins a call on the file. False means that *error says why the call cannot begin.
static bool begin(const char* op, int64_t handle, struct file_name name, int64_t* file, goo_error_t** error) {
    *error = NULL;
    if (goo_file_table_acquire(handle, file)) {
        return true;
    }
    *error = no_file(op, handle, name);
    return false;
}

int64_t goo_os_file_write_all(int64_t handle, const char* name, int64_t name_len, const goo_slice_t* data,
                              goo_error_t** error) {
    const struct file_name path = name_of(name, name_len);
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

// ReadAt and WriteAt differ in these fields only.
struct transfer {
    const char* op;           // for the error of a call
    const char* offset_op;    // for the error of a negative offset
    bool is_write;
};

// Moves bytes until all of them moved, or a call gives 0 or an error. Gives the last
// answer of a call.
static int64_t move_all(bool is_write, int64_t file, const goo_slice_t* data, int64_t offset, int64_t* moved) {
    char* const bytes = (char*)data->data;
    const int64_t size = (int64_t)data->length;
    int64_t n = 1;
    *moved = 0;
    while ((*moved < size) && (n > 0)) {
        const int64_t left = size - *moved;
        n = is_write ? goo_file_pwrite(file, &bytes[*moved], (size_t)left, offset + *moved)
                     : goo_file_pread(file, &bytes[*moved], (size_t)left, offset + *moved);
        *moved += (n > 0) ? n : 0;
    }
    return n;
}

static int64_t transfer_at(const struct transfer* kind, int64_t handle, struct file_name name,
                           const goo_slice_t* data, int64_t offset, goo_error_t** error) {
    *error = NULL;
    if ((handle != 0) && (offset < 0)) {
        *error = goo_os_offset_error(kind->offset_op, name);
        return 0;
    }
    if ((handle != 0) && (data->length == 0U)) {
        return 0;   // no call, so a closed file gives no error, as in Go
    }
    int64_t file = 0;
    if (!begin(kind->op, handle, name, &file, error)) {
        return 0;
    }
    int64_t moved = 0;
    const int64_t last = move_all(kind->is_write, file, data, offset, &moved);
    goo_file_table_release(handle);
    const bool is_stuck = kind->is_write && (last == 0);   // Go gives io.ErrUnexpectedEOF
    *error = error_of(kind->op, name, is_stuck ? -(int64_t)EIO : last);
    return moved;
}

int64_t goo_os_file_read_at(int64_t handle, const char* name, int64_t name_len, const goo_slice_t* data,
                            int64_t offset, goo_error_t** error) {
    static const struct transfer read = { .op = "read", .offset_op = "readat", .is_write = false };
    return transfer_at(&read, handle, name_of(name, name_len), data, offset, error);
}

int64_t goo_os_file_write_at(int64_t handle, const char* name, int64_t name_len, const goo_slice_t* data,
                             int64_t offset, goo_error_t** error) {
    static const struct transfer write = { .op = "write", .offset_op = "writeat", .is_write = true };
    return transfer_at(&write, handle, name_of(name, name_len), data, offset, error);
}

goo_error_t* goo_os_file_truncate(int64_t handle, const char* name, int64_t name_len, int64_t size) {
    const struct file_name path = name_of(name, name_len);
    int64_t file = 0;
    goo_error_t* error = NULL;
    if (begin("truncate", handle, path, &file, &error)) {
        const int64_t code = goo_file_truncate(file, size);
        goo_file_table_release(handle);
        error = error_of("truncate", path, code);
    }
    return error;
}

goo_error_t* goo_os_file_sync(int64_t handle, const char* name, int64_t name_len) {
    const struct file_name path = name_of(name, name_len);
    int64_t file = 0;
    goo_error_t* error = NULL;
    if (begin("sync", handle, path, &file, &error)) {
        const int64_t code = goo_file_sync(file);
        goo_file_table_release(handle);
        error = error_of("sync", path, code);
    }
    return error;
}

goo_error_t* goo_os_file_close(int64_t handle, const char* name, int64_t name_len) {
    const struct file_name path = name_of(name, name_len);
    int64_t code = 0;
    return goo_file_table_close(handle, &code) ? error_of("close", path, code) : no_file("close", handle, path);
}

goo_error_t* goo_os_rename(const char* from, int64_t from_len, const char* to, int64_t to_len) {
    const struct file_name old_name = name_of(from, from_len);
    const struct file_name new_name = name_of(to, to_len);
    char* const old = goo_os_name_copy(old_name.text, from_len);
    char* const new = goo_os_name_copy(new_name.text, to_len);
    const int64_t code = ((old != NULL) && (new != NULL)) ? goo_file_rename(old, new) : -EINVAL;
    goo_free(old);
    goo_free(new);
    return (code < 0) ? goo_os_rename_error(old_name, new_name, (int)-code) : NULL;
}
