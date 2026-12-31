package sizes

// `kept` holds the string of the caller after the second store.
func Size(name string) int {
	kept := name + "."
	kept = name
	return len(kept)
}
