package rows

func makeString(b []byte) string { return string(b) }

func firstBit(b []byte) int { return int(b[0]) & 1 }

// LocalInHelperFile and ArenaInHelperFile use memory in the second file of the package only.
func LocalInHelperFile(b []byte) int {
	s := string(b)
	return len(s)
}

func ArenaInHelperFile(n int) int {
	total := 0
	arena {
		c := new(Counter)
		c.N = n
		total = c.N
	}
	return total
}
