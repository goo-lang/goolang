package givenback

// Functions that give a value to their caller. The caller frees what is new and nobody else
// holds, and it must not free the other values.

type Box struct {
	Bytes []byte
	Text  string
}

func Text(n int) string {
	s := "t"
	s = s + digits(n)
	return s
}

func Bytes(n int) []byte { return []byte("bytes" + digits(n)) }

func Pointer(n int) *Box { return &Box{Text: digits(n)} }

func ByFunction(n int) string { return Text(n) }

func ByLocal(n int) string {
	t := Text(n)
	u := Text(n + 1)
	if len(t) > len(u) {
		return u
	}
	return t
}

func OrError(n int) !string {
	if n < 0 {
		return error("negative")
	}
	s := digits(n)
	return s
}

func Two(n int) (string, []byte) {
	s := Text(n)
	b := []byte(s)
	return s, b
}

// The values below have a second holder.

func Global() string { return kept }

func Part(n int) string {
	kept = "kept" + digits(n)
	return kept[1:]
}

func Stored(n int) string {
	s := "stored" + digits(n)
	kept = s
	return s
}

func Element() []byte { return rows[0] }

func InBox(b []byte) *Box { return &Box{Bytes: b} }

func Same(b []byte) []byte { return b }

func SameByFunction(b []byte) []byte { return Same(b) }

func Maybe(b []byte, n int) []byte {
	if n == 0 {
		return b
	}
	return []byte("fresh")
}

func ByVariable(n int) string { return Make(n) }

func Both(n int) (string, string) {
	s := Text(n)
	return s, s
}
