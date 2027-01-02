// Package gencomptime is a fixture of examples/generic_pkg_comptime_probe.goo.
package gencomptime

type pair struct{ a, b int }

// Count has a type parameter and a comptime parameter.
func Count[T any](comptime n int, x T) int {
	p := pair{n, 1}
	return p.a + p.b
}

func double[T any](comptime n int, x T) int { return n * 2 }

// Nested calls a function of this package with both kinds of parameter.
func Nested[T any](x T) int { return double(5, x) }

func pick[T any](x T) T { return x }

// Picked has a comptime parameter only, and its body calls a generic function.
func Picked(comptime n int, x int) int { return pick(x) + n }

// Plain is not generic, and its call makes an instance too.
func Plain() int { return double(6, "s") }
