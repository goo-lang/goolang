package rows

import "errors"

// The functions of the table in BUILD. helper.go holds the functions that they call.

type Box struct{ Text string }

type Counter struct{ N int }

func LocalSlice(n int) int {
	b := make([]byte, n&7+1)
	return len(b)
}

func LocalString(b []byte) int {
	s := string(b)
	return len(s)
}

func HelperString(b []byte) int {
	s := makeString(b)
	return len(s)
}

func HelperReads(n int) int {
	var a [32]byte
	a[0] = byte(n)
	return firstBit(a[:])
}

func OnlyReads(b []byte) int { return len(b) + int(b[0]) }

func NewString(b []byte) string { return string(b) }

func NewSlice(n int) []byte {
	b := make([]byte, n&7+1)
	return b
}

func NewPointer(n int) *Counter { return &Counter{N: n} }

func NewStringOrError(b []byte) !string { return string(b) }

func StringOfHelper(b []byte) string { return makeString(b) }

func AppendThenString(b []byte) string {
	x := []byte{}
	x = append(x, b[0])
	return string(x)
}

func AppendedSlice(b []byte) []byte {
	x := []byte{}
	x = append(x, b[0])
	return x
}

func Parameter(s string) string { return s }

func StringAndLength(b []byte) (string, int) { return string(b), 1 }

func StringAndNil(b []byte) (string, error) {
	if len(b) == 0 {
		return "", errEmpty
	}
	return string(b), nil
}

var errEmpty = errors.New("empty")

func StructWithString(b []byte) Box { return Box{Text: string(b)} }

func SliceOfNew(b []byte) []string {
	x := []string{}
	x = append(x, string(b))
	return x
}

func PointerCallsMethod(n int) int {
	c := new(Counter)
	c.set(n)
	return c.N
}

func (c *Counter) set(n int) { c.N = n }

func (c *Counter) StringInMethod(b []byte) int {
	s := string(b)
	return len(s) + c.N
}
