// File 2: the type and the methods that a.go uses.
package methodorder

type sink struct{}

// Counter is a type that another package names.
type Counter struct{ N int }

func (s sink) Size() int { return base * 2 }

func (sink) Write(p []byte) (int, error) { return len(p) + 100, nil }

var base = 21
