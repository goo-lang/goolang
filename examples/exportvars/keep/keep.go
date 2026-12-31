package keep

type Box struct {
	Buf  []byte
	Next *Box
}

type Shape interface{ Size() int }

func (b *Box) Size() int { return int(b.Buf[0]) }

func (b *Box) Set(p []byte) { b.Buf = p }

var B []byte

var S string

var L []string

var BB [][]byte

var M = map[string][]byte{}

var One Box

var P *Box

var I *int

var A any

var F func() int

var Arr [2][]byte

var E error

var Sh Shape

var C = make(chan []byte, 4)

func First() int { return int(B[0]) }

func Text() string { return S }
