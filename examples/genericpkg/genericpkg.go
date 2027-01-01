// Package genericpkg has generic functions for generic_pkg_probe.
package genericpkg

import (
	"strings"

	"./genericpkg/inner"
)

type Ordered interface {
	~int | ~int8 | ~float64 | ~string
}

type Named interface{ Name() string }

type item struct{ label string }

func (it item) Name() string { return "wrong item" }

var calls int

const limit = 2

// A name that main has too.
func twice[T any](x T) []T { return []T{x, x} }

func isNaN[T Ordered](x T) bool { return x != x }

func Less[T Ordered](x, y T) bool { return (isNaN(x) && !isNaN(y)) || x < y }

func Max[T Ordered](first T, rest ...T) T {
	best := first
	for _, x := range rest {
		if Less(best, x) {
			best = x
		}
	}
	return best
}

func Twice[T any](x T) int {
	calls++
	return len(twice(x))*10 + inner.Count(x)
}

func Calls() int { return calls }

func First[T comparable](xs ...T) T { return inner.First(xs...) }

func Describe[T Named](x T) string {
	it := item{label: strings.ToUpper(x.Name())}
	return it.label + " in " + it.Name()
}

// The address of a local and a closure over a parameter: both need the heap.
func Box[T any](x T) *T {
	y := x
	return &y
}

func Keep[T any](x T) func() T { return func() T { return x } }

func Fill[T any](x T) []T {
	var out []T
	for i := 0; i < limit; i++ {
		out = append(out, x)
	}
	return out
}

func Send[T any](to func(T), x T) { to(x) }

// Ordinary functions that need instances before main has any.
func Biggest() string { return Max("a", "c", "b") }

var start = inner.First(0, 7)

func Start() int { return start }
