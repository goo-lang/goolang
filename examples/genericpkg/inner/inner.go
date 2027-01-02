package inner

// The same names as in package genericpkg and in package main, with other bodies.
func twice[T any](x T) []T { return []T{x, x, x} }

func Count[T any](x T) int { return len(twice(x)) }

func First[T comparable](xs ...T) T {
	var zero T
	for _, x := range xs {
		if x != zero {
			return x
		}
	}
	return zero
}
