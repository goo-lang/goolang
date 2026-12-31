package keepstate

// Each function makes a string and gives it to something that lives longer than the call.
// Everything that keeps it is in state.go, so the analysis of this file alone cannot see it.

func Global(b []byte) {
	t := string(b)
	Kept = t
}

func PartOfString(b []byte) {
	t := string(b)
	Tail = t[1:]
}

func InMap(b []byte) {
	t := string(b)
	Table[1] = t
}

func InSlice(b []byte) {
	t := string(b)
	List = append(List, t)
}

func InStruct(b []byte) {
	t := string(b)
	Shelf.Text = t
}

func Pointer(n int) {
	x := &Value{N: n}
	Ptr = x
}

func ByHelper(b []byte) {
	t := string(b)
	keep(t)
}

func OfHelper() int {
	t := give()
	t = t + "x"
	return len(t)
}

func ByVariable(b []byte) {
	t := string(b)
	Hook(t)
}

func InChannel(b []byte) {
	t := string(b)
	Queue <- t
}

func ByMethod(b []byte) {
	t := string(b)
	Sink.Add(t)
}

func InInterface(b []byte) {
	t := string(b)
	Any = t
}

// The local has the name of a package variable of state.go.
func SameName(b []byte) string {
	Kept := string(b)
	u := Kept
	return u
}

func ByAddress(b []byte) {
	t := string(b)
	p := &Direct
	*p = t
}

func InClosure(b []byte) {
	t := string(b)
	Late = func() string { return t }
}
