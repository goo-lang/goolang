package givenback

import "fmt"

var (
	kept = "first" + fmt.Sprint(1)
	rows = [][]byte{[]byte("row" + fmt.Sprint(1))}
	Make = func(n int) string { return kept }
)

func digits(n int) string { return fmt.Sprint(n) }
