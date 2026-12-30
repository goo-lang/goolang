// Package constother has constants with the names of package constvalue and other values.
// It also passes on a constant of that package.
package constother

import "constvalue"

const Third = 0.25
const Exact = false
const Atoms = 4
const Name = "other"
const Double = constvalue.Third * 2
const Copy = constvalue.Exact
