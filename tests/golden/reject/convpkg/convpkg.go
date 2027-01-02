package convpkg

type Small int8

type List []int

type A struct{ n int }

func NewA(n int) A { return A{n} }

type Rows []struct{ n int }
