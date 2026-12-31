// The errors of the package os.
#ifndef OS_ERROR_H
#define OS_ERROR_H

#include "runtime.h"

// The name of a file in a message. It can hold each byte, so it has a length.
struct file_name {
    const char* text;
    size_t length;
};

// The error value of Go that errors.Is finds behind an errno, for example
// os.ErrNotExist behind ENOENT, or NULL.
goo_error_t* goo_os_error_value(int err);

// "<op> <name>: <reason>", as the PathError of Go. `err` is an errno.
goo_error_t* goo_os_error(const char* op, struct file_name name, int err);

// The same for a file that the program closed.
goo_error_t* goo_os_closed_error(const char* op, struct file_name name);

// The same for a negative offset. errors.Is finds no value behind it.
goo_error_t* goo_os_offset_error(const char* op, struct file_name name);

// "rename <from> <to>: <reason>", as the LinkError of Go.
goo_error_t* goo_os_rename_error(struct file_name from, struct file_name to, int err);

#endif // OS_ERROR_H
