// File 1 of a TWO-file local package. Its variables need the methods that b.go declares.
package methodorder

type Writer interface {
	Write(p []byte) (int, error)
}

var Default Writer = sink{}
var Start = sink{}.Size()
