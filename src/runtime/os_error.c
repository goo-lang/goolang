#include "src/runtime/os_error.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

// All fields of a fixed error, except its text.
#define FIXED_ERROR(object)                                         \
    .header = {GOO_RC_IMMORTAL, 0},                                 \
    .error = {.message = (object).text, .code = -1, .cause = NULL}, \
    .text_header = {GOO_RC_IMMORTAL, 0}

struct goo_fixed_error goo_os_err_invalid = {
    FIXED_ERROR(goo_os_err_invalid),
    .text = "invalid argument",
};
struct goo_fixed_error goo_os_err_permission = {
    FIXED_ERROR(goo_os_err_permission),
    .text = "permission denied",
};
struct goo_fixed_error goo_os_err_exist = {
    FIXED_ERROR(goo_os_err_exist),
    .text = "file already exists",
};
struct goo_fixed_error goo_os_err_not_exist = {
    FIXED_ERROR(goo_os_err_not_exist),
    .text = "file does not exist",
};
struct goo_fixed_error goo_os_err_closed = {
    FIXED_ERROR(goo_os_err_closed),
    .text = "file already closed",
};

goo_error_t* goo_os_error_value(int err) {
    switch (err) {
        case EACCES:
        case EPERM:
            return &goo_os_err_permission.error;
        case EEXIST:
        case ENOTEMPTY:
            return &goo_os_err_exist.error;
        case ENOENT:
            return &goo_os_err_not_exist.error;
        default:
            return NULL;
    }
}

static goo_error_t* path_error(const char* op, struct file_name name, char first, const char* rest,
                               goo_error_t* cause) {
    GOO_ASSERT(name.length <= (size_t)INT_MAX);
    const size_t size = strlen(op) + 1U + name.length + 2U + 1U + strlen(rest) + 1U;
    char* const text = goo_alloc(size);
    const int length = snprintf(text, size, "%s %.*s: %c%s", op, (int)name.length, name.text, first, rest);
    GOO_ASSERT((length > 0) && ((size_t)length < size));
    goo_error_t* const error = goo_error_wrap((goo_string_t){ .data = text, .length = (size_t)length }, cause);
    goo_free(text);   // goo_error_wrap made a copy
    return error;
}

goo_error_t* goo_os_error(const char* op, struct file_name name, int err) {
    // The reasons of C are those of Go, but they begin with a capital letter.
    const char* const reason = strerror(err);
    return path_error(op, name, (char)tolower((unsigned char)reason[0]), &reason[1], goo_os_error_value(err));
}

goo_error_t* goo_os_closed_error(const char* op, struct file_name name) {
    const char* const reason = goo_os_err_closed.text;
    return path_error(op, name, reason[0], &reason[1], &goo_os_err_closed.error);
}

goo_error_t* goo_os_offset_error(const char* op, struct file_name name) {
    return path_error(op, name, 'n', "egative offset", NULL);
}

goo_error_t* goo_os_rename_error(struct file_name from, struct file_name to, int err) {
    const size_t length = from.length + 1U + to.length;
    char* const text = goo_alloc(length);
    memcpy(text, from.text, from.length);
    text[from.length] = ' ';
    memcpy(&text[from.length + 1U], to.text, to.length);
    goo_error_t* const error = goo_os_error("rename", (struct file_name){ .text = text, .length = length }, err);
    goo_free(text);
    return error;
}
