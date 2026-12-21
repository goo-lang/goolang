package rejvarpkg

// Name is a VARIABLE: a const in another package must not read it (#517).
var Name = "pkg"

// Count is a variable too, for the integer form.
var Count = 3

// K is a constant, so a const that reads it stays legal.
const K = "k"
