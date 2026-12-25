// File 2: the declarations that a.go uses.
package typeorder

type Header struct {
	Name string
}

func (h Header) Title() string { return "<" + h.Name + ">" }

type Items []Item
type Item int

const Size = 10
