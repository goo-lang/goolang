package keepargs

import "./keepargs/keepdeep"

type Box struct{ Bytes []byte }

type Collector struct{ all [][]byte }

func (c *Collector) Add(b []byte) { c.all = append(c.all, b) }

func (c *Collector) First() []byte { return c.all[0] }

var (
	Kept    []byte
	Part    []byte
	Shelf   Box
	Table   = map[int][]byte{}
	List    [][]byte
	Any     any
	Queue   = make(chan []byte, 1)
	Late    func() []byte
	Helped  []byte
	Sink    = &Collector{}
	Hooked  []byte
	Hook    = func(b []byte) { Hooked = b }
	Locals  []byte
	Seconds []byte
	Several [][]byte
	Ptr     *keepdeep.Item
)

func keep(b []byte) { Helped = b }
