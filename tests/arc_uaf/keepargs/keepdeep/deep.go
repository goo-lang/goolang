package keepdeep

type Item struct{ N int }

var Slot []byte

// Keep is called from keepargs, so main reaches it through two packages.
func Keep(b []byte) { Slot = b }

func Same(b []byte) []byte { return b }

func Count(b []byte) int { return len(b) }
