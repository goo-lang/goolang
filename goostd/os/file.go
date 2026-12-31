// Package os gives a program the files of the computer. This directory holds the part
// that is Goo source. The compiler knows the other functions, for example ReadFile
// (src/types/shim_signatures.c).
package os

import (
	"errors"
	"io"
)

// The flags of OpenFile have the numbers of Linux.
const (
	O_RDONLY int = 0x0
	O_WRONLY int = 0x1
	O_RDWR   int = 0x2
	O_APPEND int = 0x400
	O_CREATE int = 0x40
	O_EXCL   int = 0x80
	O_SYNC   int = 0x101000
	O_TRUNC  int = 0x200
)

// FileMode holds the permissions of a file.
type FileMode uint32

// File is an open file. The zero value names no file. A File has no finalizer, so a
// program must call Close.
type File struct {
	// struct goo_fixed_file in include/runtime.h has the same three fields.
	handle     int
	name       string
	appendMode bool
}

// Open opens a file or a directory for reading.
func Open(name string) (*File, error) {
	return OpenFile(name, O_RDONLY, 0)
}

// OpenFile opens a file with the flags. A file that O_CREATE makes gets the permissions
// of perm, and the umask of the process removes some of them.
func OpenFile(name string, flag int, perm FileMode) (*File, error) {
	handle, err := fileOpen(name, flag, int(perm&0777))
	if err != nil {
		return nil, err
	}
	return &File{handle: handle, name: name, appendMode: flag&O_APPEND != 0}, nil
}

// id gives the arguments that name the file for a function of the runtime. A nil File is
// the zero File there, and each call on it gives ErrInvalid.
func (f *File) id() (int, string) {
	if f == nil {
		return 0, ""
	}
	return f.handle, f.name
}

// Write writes the bytes of b. It gives an error when n != len(b).
func (f *File) Write(b []byte) (n int, err error) {
	handle, name := f.id()
	return fileWrite(handle, name, b)
}

// ReadAt reads len(b) bytes from the offset. When n < len(b), the error is not nil, and
// at the end of the file it is io.EOF.
func (f *File) ReadAt(b []byte, off int64) (n int, err error) {
	handle, name := f.id()
	n, err = fileReadAt(handle, name, b, int(off))
	if err == nil && n < len(b) {
		return n, io.EOF
	}
	return n, err
}

// WriteAt writes the bytes of b at the offset. It gives an error when n != len(b), and
// for a file with O_APPEND, because Linux ignores the offset there.
func (f *File) WriteAt(b []byte, off int64) (n int, err error) {
	if f != nil && f.appendMode {
		return 0, errors.New("os: invalid use of WriteAt on file opened with O_APPEND")
	}
	handle, name := f.id()
	return fileWriteAt(handle, name, b, int(off))
}

// Truncate changes the size of the file. The new part of a file that grows has zeros.
func (f *File) Truncate(size int64) error {
	handle, name := f.id()
	return fileTruncate(handle, name, int(size))
}

// Sync gives control back when the bytes of the file are on the disk. The name of a new
// file needs a Sync of its directory also.
func (f *File) Sync() error {
	handle, name := f.id()
	return fileSync(handle, name)
}

// Close closes the file. A call that is in progress on another goroutine ends first, but
// Close does not wait for it. A later call gives ErrClosed.
func (f *File) Close() error {
	handle, name := f.id()
	return fileClose(handle, name)
}
