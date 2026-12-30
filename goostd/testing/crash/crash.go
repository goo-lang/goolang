// Package crash remembers what a program promised, for a test that a power cut stops.
//
// `goo test --sim --fault=power-cut` starts a test again on the disk that is left. The disk
// cannot show that a value is absent which the program already gave to a client. So a test
// calls Confirm at the point where the program makes that promise, and the next start
// compares the disk with Confirmed.
//
// The compiler gives the names with a small letter (src/types/shim_signatures.c), and
// src/runtime/confirmed.c holds the values.
package crash

// Confirm remembers a value under a name, outside the disk. A later value replaces it. Each
// test starts with no value, and a stop of the test does not lose one.
func Confirm(name string, value int) {
	confirm(name, value)
}

// Confirmed gives the last value that Confirm got for the name, in this start of the test or
// in an earlier one. Without such a value, ok is false.
func Confirmed(name string) (value int, ok bool) {
	return confirmed(name), isConfirmed(name)
}
