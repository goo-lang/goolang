package arenahook

type Item struct{ N int }

// `hook` here is the parameter, and state.go declares a function with that name.
func ByParameter(hook func(*Item)) {
	arena {
		t := &Item{N: 41}
		hook(t)
	}
}

func ByLocal(keep func(*Item)) {
	hook := func(t *Item) { keep(t) }
	arena {
		t := &Item{N: 42}
		hook(t)
	}
}

// The function hook keeps nothing, so this object stays in the arena.
func ByFunction() int {
	n := 0
	arena {
		t := &Item{N: 43}
		hook(t)
		n = t.N
	}
	return n
}
