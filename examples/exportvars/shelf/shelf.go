package shelf

import "./exportvars/deep"

type Item struct {
	Name  string
	Count int
	Tags  []string
}

func (i *Item) Add(n int) { i.Count += n }

func (i Item) Total() int { return i.Count * 2 }

var N = 3

var Sum = add(deep.Base, N)

var Name = "shelf"

var Ratio = 0.5

var On bool

var L = []int{1, 2, 3}

var Grid [3]int

var M = map[string]int{"a": 1}

var One = Item{Name: "one", Count: 1}

var Ref = &Item{Name: "ref", Count: 10}

var Items []Item

var Ch = make(chan int, 2)

var Apply = twice

var Any any

var Err error

var First = 1

var Second = 2

func add(a, b int) int { return a + b }

func twice(n int) int { return 2 * n }

func thrice(n int) int { return 3 * n }

func UseThrice() { Apply = thrice }

func GetN() int { return N }

func GetName() string { return Name }

func State() (int, int, int, int) { return N, len(L), Grid[1], One.Count }

func Mixed() string { return Name + deep.Names[0] }
