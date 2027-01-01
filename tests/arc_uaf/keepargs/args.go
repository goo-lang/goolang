package keepargs

import "./keepargs/keepdeep"

// Each function gets a value of the caller and lets something else keep it, or gives it back.
// The package of the caller has no other knowledge of that than the summary of the function.

func Global(b []byte) { Kept = b }

func PartOf(b []byte) { Part = b[1:3] }

func InStruct(b []byte) { Shelf.Bytes = b }

func InMap(b []byte) { Table[1] = b }

func InSlice(b []byte) { List = append(List, b) }

func InInterface(b []byte) { Any = b }

func InChannel(b []byte) { Queue <- b }

func InClosure(b []byte) {
	Late = func() []byte { return b }
}

func ByHelper(b []byte) { keep(b) }

func ByMethod(b []byte) { Sink.Add(b) }

func ByVariable(b []byte) { Hook(b) }

func ByPackage(b []byte) { keepdeep.Keep(b) }

func ByLocal(b []byte) {
	c := b
	d := c
	Locals = d
}

func Same(b []byte) []byte { return b }

func Pick(a, b []byte, first bool) []byte {
	if first {
		return a
	}
	return keepdeep.Same(b)
}

func Second(a, b []byte) int {
	Seconds = b
	return len(a)
}

func Wrap(b []byte) *Box { return &Box{Bytes: b} }

func Fill(box *Box, b []byte) { box.Bytes = b }

func Rest(n int, all ...[]byte) { Several = append(Several, all[n]) }

func Pointer(p *keepdeep.Item) { Ptr = p }

func Count(b []byte) int { return keepdeep.Count(b) }
