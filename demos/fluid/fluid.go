// Fluid: the flow past a round cylinder, in the terminal.
//
// This one file builds with goo and with go, and both compute the same bits:
//
//	bin/goo run demos/fluid/fluid.go
//	go run demos/fluid/fluid.go
//
// The method is Lattice Boltzmann, D2Q9 with one relaxation time. Each cell holds nine
// populations, one for each direction of movement. In a step they move by one cell, and
// then they go a part of the way to their equilibrium. README.md explains the options.
package main

import (
	"fmt"
	"math"
	"os"
	"strconv"
	"time"
)

const (
	stepsPerFrame = 12
	framesPerSec  = 30
	grain         = 2 // a cell of the picture is grain x grain cells of the flow

	// The relaxation time tau is 0.5 + 3*speed*diameter/reynolds. This method becomes unstable
	// when tau is below about 0.53, and with the speed 0.1 that is this limit.
	maxReynoldsPerCell = 10
)

// speed is how far the flow that comes in moves, in cells for each step. It is a variable
// because Go calculates an expression of constants exactly, and Goo does not yet (issue 721).
var speed = 0.1

// The nine directions, and the weight of each one. opposite[d] is the direction back.
var (
	dirX     = [9]int{0, 1, 0, -1, 0, 1, -1, -1, 1}
	dirY     = [9]int{0, 0, 1, 0, -1, 1, 1, -1, -1}
	opposite = [9]int{0, 3, 4, 1, 2, 7, 8, 5, 6}
	weight   = [9]float64{4.0 / 9, 1.0 / 9, 1.0 / 9, 1.0 / 9, 1.0 / 9, 1.0 / 36, 1.0 / 36, 1.0 / 36, 1.0 / 36}
)

const (
	cellFluid = 0 // each neighbour is fluid or edge
	cellNear  = 1 // fluid beside the cylinder
	cellSolid = 2
)

// flow is the state of the simulation. The populations of direction d are at d*cells.
type flow struct {
	width, height int
	cells         int
	omega         float64 // 1/tau, the part of the way to the equilibrium in one step
	now, next     []float64
	kind          []byte
}

// equilibrium is the population of direction d for a density and a velocity.
//
// EACH PRODUCT THAT GOES INTO A SUM IS float64(a*b). Without that, Go may round a*b+c only
// once, and it does so on arm64 and with GOAMD64=v3. Then the last bit of a value is
// different, and after some thousand steps the picture is different.
func equilibrium(d int, density, ux, uy float64) float64 {
	along := float64(float64(dirX[d])*ux) + float64(float64(dirY[d])*uy)
	square := float64(ux*ux) + float64(uy*uy)
	sum := 1 + float64(3*along) + float64(4.5*float64(along*along)) - float64(1.5*square)
	return weight[d] * density * sum
}

func newFlow(width, height, diameter int, tau float64) *flow {
	f := &flow{width: width, height: height, cells: width * height, omega: 1 / tau}
	f.now = make([]float64, 9*f.cells)
	f.next = make([]float64, 9*f.cells)
	f.kind = make([]byte, f.cells)
	centreX := width / 5
	centreY := height / 2
	f.placeCylinder(centreX, centreY, diameter)
	for i := 0; i < f.cells; i++ {
		// The flow behind the cylinder starts with a movement to the side. Without it, the two
		// halves stay equal and no vortex separates for a long time.
		x := i%width - centreX
		y := i/width - centreY
		uy := 0.0
		if x > 0 && x < 3*diameter && y > -diameter && y < diameter {
			uy = speed / 2
		}
		for d := 0; d < 9; d++ {
			f.now[d*f.cells+i] = equilibrium(d, 1, speed, uy)
		}
	}
	copy(f.next, f.now)
	return f
}

func (f *flow) placeCylinder(centreX, centreY, diameter int) {
	for y := 1; y < f.height-1; y++ {
		for x := 1; x < f.width-1; x++ {
			dx := 2 * (x - centreX)
			dy := 2*(y-centreY) + 1
			if dx*dx+dy*dy <= diameter*diameter {
				f.kind[y*f.width+x] = cellSolid
			}
		}
	}
	for y := 1; y < f.height-1; y++ {
		for x := 1; x < f.width-1; x++ {
			i := y*f.width + x
			for d := 1; d < 9 && f.kind[i] == cellFluid; d++ {
				if f.kind[i+dirY[d]*f.width+dirX[d]] == cellSolid {
					f.kind[i] = cellNear
				}
			}
		}
	}
}

// arrive returns the population of direction d that moves into cell i. What comes from the
// cylinder is the population that went there, reflected.
func (f *flow) arrive(d, i int) float64 {
	from := i - dirY[d]*f.width - dirX[d]
	if f.kind[from] == cellSolid {
		return f.now[opposite[d]*f.cells+i]
	}
	return f.now[d*f.cells+from]
}

// step does one time step: movement, reflection, relaxation, and then the edges.
func (f *flow) step() {
	n := f.cells
	w := f.width
	now := f.now
	next := f.next
	omega := f.omega
	for y := 1; y < f.height-1; y++ {
		for i := y*w + 1; i < y*w+w-1; i++ {
			kind := f.kind[i]
			if kind == cellSolid {
				continue
			}
			p0 := now[i]
			p1 := now[n+i-1]
			p2 := now[2*n+i-w]
			p3 := now[3*n+i+1]
			p4 := now[4*n+i+w]
			p5 := now[5*n+i-w-1]
			p6 := now[6*n+i-w+1]
			p7 := now[7*n+i+w+1]
			p8 := now[8*n+i+w-1]
			if kind == cellNear {
				p1 = f.arrive(1, i)
				p2 = f.arrive(2, i)
				p3 = f.arrive(3, i)
				p4 = f.arrive(4, i)
				p5 = f.arrive(5, i)
				p6 = f.arrive(6, i)
				p7 = f.arrive(7, i)
				p8 = f.arrive(8, i)
			}
			density := p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7 + p8
			ux := (p1 + p5 + p8 - p3 - p6 - p7) / density
			uy := (p2 + p5 + p6 - p4 - p7 - p8) / density

			// equilibrium() for the nine directions, with the common parts taken out.
			base := 1 - float64(1.5*(float64(ux*ux)+float64(uy*uy)))
			straight := float64(density * (1.0 / 9))
			diagonal := float64(density * (1.0 / 36))
			xx := base + float64(4.5*float64(ux*ux))
			yy := base + float64(4.5*float64(uy*uy))
			sum := ux + uy
			diff := ux - uy
			ss := base + float64(4.5*float64(sum*sum))
			dd := base + float64(4.5*float64(diff*diff))
			next[i] = p0 + float64(omega*(float64(density*(4.0/9)*base)-p0))
			next[n+i] = p1 + float64(omega*(float64(straight*(xx+float64(3*ux)))-p1))
			next[2*n+i] = p2 + float64(omega*(float64(straight*(yy+float64(3*uy)))-p2))
			next[3*n+i] = p3 + float64(omega*(float64(straight*(xx-float64(3*ux)))-p3))
			next[4*n+i] = p4 + float64(omega*(float64(straight*(yy-float64(3*uy)))-p4))
			next[5*n+i] = p5 + float64(omega*(float64(diagonal*(ss+float64(3*sum)))-p5))
			next[6*n+i] = p6 + float64(omega*(float64(diagonal*(dd-float64(3*diff)))-p6))
			next[7*n+i] = p7 + float64(omega*(float64(diagonal*(ss-float64(3*sum)))-p7))
			next[8*n+i] = p8 + float64(omega*(float64(diagonal*(dd+float64(3*diff)))-p8))
		}
	}
	// The left, upper and lower edges keep the equilibrium of newFlow. The right edge takes the
	// values beside it, so that the flow can leave.
	for d := 0; d < 9; d++ {
		for y := 1; y < f.height-1; y++ {
			i := d*n + y*w + w - 1
			next[i] = next[i-1]
		}
	}
	f.now, f.next = next, now
}

// velocity returns the velocity in cell i, which is 0 in the cylinder.
func (f *flow) velocity(i int) (float64, float64) {
	if f.kind[i] == cellSolid {
		return 0, 0
	}
	n := f.cells
	p := f.now
	density := 0.0
	for d := 0; d < 9; d++ {
		density += p[d*n+i]
	}
	ux := (p[n+i] + p[5*n+i] + p[8*n+i] - p[3*n+i] - p[6*n+i] - p[7*n+i]) / density
	uy := (p[2*n+i] + p[5*n+i] + p[6*n+i] - p[4*n+i] - p[7*n+i] - p[8*n+i]) / density
	return ux, uy
}

// curl is how fast the flow turns around cell i. The sign is the direction.
func (f *flow) curl(i int) float64 {
	_, right := f.velocity(i + 1)
	_, left := f.velocity(i - 1)
	below, _ := f.velocity(i + f.width)
	above, _ := f.velocity(i - f.width)
	return (right - left) - (below - above)
}

// screen is the one buffer of the program. Each frame uses it again, so that the memory stays
// constant.
type screen struct {
	columns, rows int
	data          []byte
	used          int
}

func newScreen(columns, rows int) *screen {
	// Two colours and one character need up to 39 bytes, and the end of a line needs 5.
	return &screen{columns: columns, rows: rows, data: make([]byte, rows*(columns*39+5)+8)}
}

func (s *screen) text(t string) {
	for i := 0; i < len(t); i++ {
		s.data[s.used] = t[i]
		s.used++
	}
}

// number writes a value from 0 to 255.
func (s *screen) number(v int) {
	if v >= 100 {
		s.data[s.used] = byte('0' + v/100)
		s.used++
	}
	if v >= 10 {
		s.data[s.used] = byte('0' + v/10%10)
		s.used++
	}
	s.data[s.used] = byte('0' + v%10)
	s.used++
}

func (s *screen) colour(rgb int) {
	s.number(rgb >> 16)
	s.text(";")
	s.number(rgb >> 8 & 255)
	s.text(";")
	s.number(rgb & 255)
}

// colourOf returns the colour of one cell of the picture: grey in the cylinder, and else red
// or blue for the two directions of rotation.
func colourOf(f *flow, x, y, diameter int) int {
	total := 0.0
	for dy := 0; dy < grain; dy++ {
		for dx := 0; dx < grain; dx++ {
			column := x*grain + dx
			row := y*grain + dy
			if column == 0 || row == 0 || column == f.width-1 || row == f.height-1 {
				continue
			}
			i := row*f.width + column
			if f.kind[i] == cellSolid {
				return 0xb0b0b0
			}
			total += f.curl(i)
		}
	}
	amount := total * float64(diameter) * (60 / speed / grain / grain)
	red := amount >= 1
	if !red {
		amount = -amount
	}
	level := 255 // also for a value that is too large for an int, or not a number
	if amount < 255 {
		level = int(amount)
	}
	strong := 14 + level*241/255
	middle := 14 + level*level*150/65025
	weak := 20 + level*30/255
	if red {
		return strong<<16 | middle<<8 | weak
	}
	return weak<<16 | (middle+level/5)<<8 | strong
}

// draw puts the complete picture into the buffer. The character is the upper half of a cell
// of the terminal, so its two colours are two cells of the picture.
func (s *screen) draw(f *flow, diameter int) {
	s.used = 0
	s.text("\x1b[H")
	for row := 0; row < s.rows; row++ {
		lastUpper := -1
		lastLower := -1
		for column := 0; column < s.columns; column++ {
			upper := colourOf(f, column, 2*row, diameter)
			lower := colourOf(f, column, 2*row+1, diameter)
			if upper != lastUpper || lower != lastLower {
				s.text("\x1b[38;2;")
				s.colour(upper)
				s.text(";48;2;")
				s.colour(lower)
				s.text("m")
				lastUpper = upper
				lastLower = lower
			}
			s.text("▀")
		}
		s.text("\x1b[0m\n")
	}
}

type options struct {
	frames, columns, rows int
	reynolds              int // 0 if the user gave none
	check                 bool
}

const usage = `usage: fluid [-frames N] [-columns N] [-rows N] [-reynolds N] [-check]
  -frames    how many frames, 30 in a second (900)
  -columns   width of the picture in characters (80)
  -rows      height of the picture in lines (23)
  -reynolds  Reynolds number: vortices separate from about 50 (120, or the limit if it is less)
  -check     no picture: print checksums of the flow and of all frames`

// parse returns the options, or a text that says what is wrong.
func parse(args []string) (options, string) {
	o := options{frames: 900, columns: 80, rows: 23}
	for i := 0; i < len(args); i++ {
		name := args[i]
		if name == "-check" {
			o.check = true
			continue
		}
		if name != "-frames" && name != "-columns" && name != "-rows" && name != "-reynolds" {
			return o, "unknown option " + name
		}
		i++
		if i == len(args) {
			return o, name + " needs a number"
		}
		value, err := strconv.Atoi(args[i])
		if err != nil || value < 1 || value > 1000000 {
			return o, name + " needs a number from 1 to 1000000, and not " + args[i]
		}
		switch name {
		case "-frames":
			o.frames = value
		case "-columns":
			o.columns = value
		case "-rows":
			o.rows = value
		case "-reynolds":
			o.reynolds = value
		}
	}
	if o.columns < 40 || o.columns > 500 || o.rows < 12 || o.rows > 200 {
		return o, "the picture must have 40 to 500 columns and 12 to 200 rows"
	}
	return o, ""
}

// show sends bytes to the terminal. If nobody reads them any more, the program ends.
func show(data []byte) {
	if _, err := os.Stdout.Write(data); err != nil {
		fmt.Fprintln(os.Stderr, "fluid: cannot write the picture:", err)
		os.Exit(1)
	}
}

// mix adds one value to a checksum (FNV-1a with 64 bits at a time).
func mix(sum, value uint64) uint64 {
	return (sum ^ value) * 1099511628211
}

func main() {
	o, problem := parse(os.Args[1:])
	if problem != "" {
		fmt.Fprintln(os.Stderr, "fluid:", problem)
		fmt.Fprintln(os.Stderr, usage)
		os.Exit(2)
	}
	width := o.columns * grain
	height := o.rows * 2 * grain
	diameter := height / 6
	limit := maxReynoldsPerCell * diameter
	if o.reynolds == 0 {
		o.reynolds = 120
		if limit < 120 {
			o.reynolds = limit
		}
	}
	if o.reynolds > limit {
		fmt.Fprintf(os.Stderr, "fluid: with %d rows, the Reynolds number can be %d or less, because the method is unstable above that\n",
			o.rows, limit)
		os.Exit(2)
	}
	tau := 0.5 + float64(3*speed*float64(diameter)/float64(o.reynolds))
	f := newFlow(width, height, diameter, tau)
	s := newScreen(o.columns, o.rows)
	if o.check {
		check(f, s, o.frames, diameter)
		return
	}
	show([]byte("\x1b[2J"))
	start := time.Now().UnixNano()
	for frame := 1; frame <= o.frames; frame++ {
		for i := 0; i < stepsPerFrame; i++ {
			f.step()
		}
		s.draw(f, diameter)
		show(s.data[:s.used])
		due := start + int64(frame)*1000000000/framesPerSec
		for time.Now().UnixNano() < due {
			time.Sleep(time.Millisecond)
		}
	}
}

// check runs with no picture and no pause. The checksums hold each bit of the flow at the end,
// and each byte of all frames.
func check(f *flow, s *screen, frames, diameter int) {
	picture := uint64(14695981039346656037)
	flowSum := picture
	vortices := 0
	lastRise := 0
	period := 0
	low := false
	// Four diameters behind the centre, the flow goes up and down one time for each pair of
	// vortices. The small movements of the first steps do not count.
	column := f.width/5 + 4*diameter
	if column > f.width-2 {
		column = f.width - 2 // a short channel ends before that
	}
	probe := f.height/2*f.width + column
	for frame := 0; frame < frames; frame++ {
		for i := 1; i <= stepsPerFrame; i++ {
			f.step()
			_, uy := f.velocity(probe)
			if uy < -speed/5 {
				low = true
			}
			if low && uy > speed/5 {
				low = false
				now := frame*stepsPerFrame + i
				vortices++
				period = now - lastRise
				lastRise = now
			}
		}
		s.draw(f, diameter)
		for i := 0; i < s.used; i++ {
			picture = mix(picture, uint64(s.data[i]))
		}
	}
	for i := 0; i < len(f.now); i++ {
		flowSum = mix(flowSum, math.Float64bits(f.now[i]))
	}
	fmt.Printf("cells %d x %d, cylinder %d, steps %d\n", f.width, f.height, diameter, frames*stepsPerFrame)
	fmt.Println("flow", flowSum)
	fmt.Println("picture", picture)
	fmt.Printf("vortex pairs %d, last period %d steps\n", vortices, period)
}
