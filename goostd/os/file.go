// Package os gives a program the files of the computer. This directory holds the part
// that is Goo source. The compiler knows the other functions, for example ReadFile
// (src/types/shim_signatures.c).
package os

// File is an open file. The zero value names no file.
type File struct {
	// struct goo_fixed_file in include/runtime.h has the same two fields.
	handle int
	name   string
}

// Write writes the bytes of b. It gives an error when n != len(b).
func (f *File) Write(b []byte) (n int, err error) {
	if f == nil {
		return fileWrite(0, "", b)
	}
	return fileWrite(f.handle, f.name, b)
}
