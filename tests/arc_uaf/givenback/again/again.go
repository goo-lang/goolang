package again

import "./givenback"

// The answer of givenback goes through this package to the caller.

func Text(n int) string { return givenback.Text(n) }

func Global() string { return givenback.Global() }

func Same(b []byte) []byte { return givenback.SameByFunction(b) }

func Pointer(n int) *givenback.Box {
	p := givenback.Pointer(n)
	return p
}

func InBox(b []byte) *givenback.Box {
	p := givenback.InBox(b)
	return p
}
