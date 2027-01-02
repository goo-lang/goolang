package convpkg

type Meters float64

func (m Meters) Double() Meters { return m * 2 }

type Small int8

type Count int

const Step Count = 4

type List []int

func (l List) Sum() int {
	total := 0
	for _, x := range l {
		total += x
	}
	return total
}

type Table map[string]int

type Label string

func (l Label) Len() int { return len(l) }

type Flag bool

type Point struct{ X, Y int }

func (p Point) Sum() int { return p.X + p.Y }

type Pair struct{ X, Y int }

// A and B have a field that only this package sees.
type A struct{ n int }

type B struct{ n int }

func NewA(n int) A { return A{n} }

func (b B) N() int { return b.n }
