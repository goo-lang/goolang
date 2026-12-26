// File 1 of a TWO-file local package. Its types use types and a constant that b.go
// declares. The files are checked in sorted order, so a.go comes first.
package typeorder

type Record struct {
	Header
	items Items
	grid  [Size]Item
}

func New(name string) Record {
	return Record{Header: Header{Name: name}, items: Items{4, 5, 6}}
}

func (r Record) Sum() int {
	total := len(r.grid)
	for _, it := range r.items {
		total = total + int(it)
	}
	return total
}
