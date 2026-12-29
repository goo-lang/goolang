// Package constvalue has one constant of each kind for package_const_value_probe.
package constvalue

import "math"

type Metres float64
type Ratio float32
type Flag bool
type Level int8

const Planck = 6.62607015e-34
const Third = 1.0 / 3
const Half float32 = 0.5
const Tenth = float32(0.1)
const Whole float64 = 3
const Circle = 2 * math.Pi
const Height Metres = 1.5
const Slope = Ratio(0.25)
const Negative = -2.5

const Exact = true
const Loose bool = !Exact
const Many = Atoms > 2
const Ready Flag = true

const Atoms = 3
const Offset = int64(-7)
const High = Level(100)
const Mask = 1<<63 | 1
const Letter = 'g'
const Name = "goo" + ""

func Value() float64 { return Planck }
func Set() bool      { return Many }

// Local has a constant with the name of an exported one, which keeps its value.
func Local() float64 {
	const Third = 9.5
	return Third
}
