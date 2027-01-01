package rows

func makeString(b []byte) string { return string(b) }

func firstBit(b []byte) int { return int(b[0]) & 1 }
