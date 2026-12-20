package conststr

// Name is read by main with a selector (issue #510).
const Name = "pkg"

// Full names an earlier string const of this package (issue #509).
const Full = Name + "-full"

const Count = 3

func Label() string { return Full }
