// File 1 of a TWO-file local package. Its consts use names that b.go
// declares. (An imported package cannot have a var with a non-constant
// initialiser, so the var case is in decl_order_probe only.) The files are checked in sorted order, so a.go comes first.
package declorder

const Half = Whole / 2

const Name = Prefix

func Get() int { return Half + Extra }

// Name is read through a function: a string const of a package cannot be
// read with a selector from main, a separate defect.
func Label() string { return Name }
