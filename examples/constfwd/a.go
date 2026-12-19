// File 1 of a TWO-file local package. Its functions use a const and a var
// that b.go declares. The files compile in sorted order, so a.go is emitted
// first and the names are not yet registered when its bodies are generated.
package constfwd

func Scaled(x int) int { return x * Factor }

func Label() string { return Prefix + "-" + Suffix }

func Counter() int { return Start + 1 }
