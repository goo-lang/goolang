package keepstate

type Box struct{ Text string }

type Value struct{ N int }

type Collector struct{ all []string }

func (c *Collector) Add(s string) { c.all = append(c.all, s) }

func (c *Collector) First() string { return c.all[0] }

var (
	Kept   string
	Tail   string
	Table  = map[int]string{}
	List   []string
	Shelf  Box
	Ptr    *Value
	Helped string
	given  = "abc" + string(rune(65))
	Hooked string
	Hook   = func(s string) { Hooked = s }
	Queue  = make(chan string, 2)
	Sink   = &Collector{}
	Any    any
	Direct string
	Late   func() string
)

func keep(s string) { Helped = s }

func give() string { return given }

func Given() string { return given }
