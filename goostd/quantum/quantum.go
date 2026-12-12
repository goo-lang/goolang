// Package quantum: a Qiskit-shaped circuit API on top of the qsim state-vector
// simulator.
//
// A Circuit is a list of gates. Run builds a fresh qsim state, applies the
// gates, samples every qubit and frees the state, so goroutines may call Run
// at the same time: no state is shared. Bitstrings put qubit n-1 first, as
// Qiskit prints them. A Paulis string follows the same order: letter j (from
// 0, left to right) acts on qubit n-1-j.
//
// A bad argument panics with a message that names the value. Every check runs
// before the simulator state exists, so no path leaks a handle.
//
// At most 64 qsim states can be live at once (GOO_QSIM_MAX_HANDLES in
// include/qsim.h). Each Run holds one state until it returns, so 64 goroutines
// can be inside Run together. A 65th concurrent Run panics with the message
// "qsim: no free handle (the table holds 64 states)".
//
// Under `goo run --sim` the sampling draws come from the run's one seed, so a
// seed replays a hybrid run exactly (gates: sim_quantum_replay_probe,
// sim_quantum_seed_probe, sim_quantum_kernel_probe). The package has no QPU
// backend and no speed claim. One shim call is split from a map-index
// assignment target below because an imported package cannot resolve it.
package quantum

import (
	"fmt"
	"qsim"
)

// The qsim op codes (include/qsim.h).
const (
	opH   = 0
	opX   = 1
	opY   = 2
	opZ   = 3
	opS   = 4
	opRX  = 5
	opRY  = 6
	opRZ  = 7
	opCX  = 8
	opCZ  = 9
	opSDG = 10
)

const maxQubits = 20

type gate struct {
	op    int
	a     int
	b     int
	theta float64
}

// A Circuit is a qubit count and the gates applied so far, in order.
type Circuit struct {
	n   int
	ops []gate
}

// A Term is Coeff times a tensor product of Paulis, one letter (I, X, Y or Z)
// for each qubit, qubit n-1 first.
type Term struct {
	Coeff  float64
	Paulis string
}

// NewCircuit returns an empty circuit on n qubits, 1 to 20.
func NewCircuit(n int) *Circuit {
	if n < 1 {
		panic(fmt.Sprintf("quantum: NewCircuit(%d): want at least 1 qubit", n))
	}
	if n > maxQubits {
		panic(fmt.Sprintf("quantum: NewCircuit(%d): at most %d qubits", n, maxQubits))
	}
	return &Circuit{n: n}
}

// NumQubits returns the qubit count.
func (c *Circuit) NumQubits() int {
	return c.n
}

func (c *Circuit) check(q int) {
	if q < 0 || q >= c.n {
		panic(fmt.Sprintf("quantum: qubit %d out of range [0,%d)", q, c.n))
	}
}

func (c *Circuit) one(op int, q int, theta float64) {
	c.check(q)
	c.ops = append(c.ops, gate{op, q, 0, theta})
}

func (c *Circuit) H(q int)                 { c.one(opH, q, 0.0) }
func (c *Circuit) X(q int)                 { c.one(opX, q, 0.0) }
func (c *Circuit) Y(q int)                 { c.one(opY, q, 0.0) }
func (c *Circuit) Z(q int)                 { c.one(opZ, q, 0.0) }
func (c *Circuit) S(q int)                 { c.one(opS, q, 0.0) }
func (c *Circuit) RX(q int, theta float64) { c.one(opRX, q, theta) }
func (c *Circuit) RY(q int, theta float64) { c.one(opRY, q, theta) }
func (c *Circuit) RZ(q int, theta float64) { c.one(opRZ, q, theta) }

// CX is a controlled NOT: ctrl is the control, tgt the target.
func (c *Circuit) CX(ctrl, tgt int) {
	c.check(ctrl)
	c.check(tgt)
	if ctrl == tgt {
		panic(fmt.Sprintf("quantum: CX(%d, %d): control and target are the same qubit", ctrl, tgt))
	}
	c.ops = append(c.ops, gate{opCX, ctrl, tgt, 0.0})
}

// CZ is a controlled Z. It is symmetric in a and b.
func (c *Circuit) CZ(a, b int) {
	c.check(a)
	c.check(b)
	if a == b {
		panic(fmt.Sprintf("quantum: CZ(%d, %d): the two qubits are the same qubit", a, b))
	}
	c.ops = append(c.ops, gate{opCZ, a, b, 0.0})
}

func checkShots(who string, shots int) {
	if shots < 1 {
		panic(fmt.Sprintf("quantum: %s: shots %d, want at least 1", who, shots))
	}
}

func checkTerms(c *Circuit, h []Term) {
	for i := 0; i < len(h); i++ {
		p := h[i].Paulis
		if len(p) != c.n {
			panic(fmt.Sprintf("quantum: term \"%s\" has %d letters, circuit has %d qubits", p, len(p), c.n))
		}
		for j := 0; j < len(p); j++ {
			ch := p[j]
			if ch != 'I' && ch != 'X' && ch != 'Y' && ch != 'Z' {
				panic(fmt.Sprintf("quantum: term \"%s\": letter \"%s\" is not one of I, X, Y, Z", p, string(ch)))
			}
		}
	}
}

// build applies ops to a fresh state of n qubits and returns its handle. The
// caller frees it.
func build(n int, ops []gate) int {
	h := qsim.New(n)
	for i := 0; i < len(ops); i++ {
		g := ops[i]
		qsim.Gate(h, g.op, g.a, g.b, g.theta)
	}
	return h
}

func bitstring(n int, basis int) string {
	b := make([]byte, n)
	for j := 0; j < n; j++ {
		// Character j is qubit n-1-j.
		if (basis>>(n-1-j))&1 == 1 {
			b[j] = '1'
		} else {
			b[j] = '0'
		}
	}
	return string(b)
}

func runOps(n int, ops []gate, shots int) map[string]int {
	h := build(n, ops)
	k := qsim.Sample(h, shots)
	out := make(map[string]int)
	for i := 0; i < k; i++ {
		// Goo defect: a shim call inside a map-index assignment target does
		// not resolve when this package is imported (Undefined variable
		// 'qsim'). Keep the call on its own line until it is fixed.
		v := qsim.Outcome(h, i)
		out[bitstring(n, v)] = qsim.Count(h, i)
	}
	qsim.Free(h)
	return out
}

// Run measures every qubit shots times and returns the count of each
// bitstring, qubit n-1 first. The draws come from the process random source
// (GOO_SEED, or the seed of a --sim run), so two calls in one process differ.
func Run(c *Circuit, shots int) map[string]int {
	checkShots("Run", shots)
	return runOps(c.n, c.ops, shots)
}

// rotated returns the gates of c plus the basis change that turns each X or Y
// letter of a term into a Z measurement.
func rotated(c *Circuit, t Term) []gate {
	ops := make([]gate, 0, len(c.ops)+2*c.n)
	ops = append(ops, c.ops...)
	for j := 0; j < c.n; j++ {
		q := c.n - 1 - j
		switch t.Paulis[j] {
		case 'X':
			ops = append(ops, gate{opH, q, 0, 0.0})
		case 'Y':
			ops = append(ops, gate{opSDG, q, 0, 0.0})
			ops = append(ops, gate{opH, q, 0, 0.0})
		}
	}
	return ops
}

// support returns the basis-index mask of the qubits a term acts on.
func support(n int, p string) int {
	m := 0
	for j := 0; j < n; j++ {
		if p[j] != 'I' {
			m = m | (1 << (n - 1 - j))
		}
	}
	return m
}

func parity(x int) int {
	p := 0
	for x != 0 {
		p = p ^ (x & 1)
		x = x >> 1
	}
	return p
}

// Expectation estimates the sum of Coeff times <Paulis> over h from shots
// draws for each term. A term of all I adds its Coeff with no draw.
func Expectation(c *Circuit, h []Term, shots int) float64 {
	checkShots("Expectation", shots)
	checkTerms(c, h)
	total := 0.0
	for i := 0; i < len(h); i++ {
		mask := support(c.n, h[i].Paulis)
		if mask == 0 {
			total += h[i].Coeff
			continue
		}
		counts := runOps(c.n, rotated(c, h[i]), shots)
		// An integer sum: float addition in map order would change the
		// result from run to run, and replay compares results byte for byte.
		signed := 0
		for k, v := range counts {
			basis := 0
			for j := 0; j < c.n; j++ {
				if k[j] == '1' {
					basis = basis | (1 << (c.n - 1 - j))
				}
			}
			if parity(basis&mask) == 1 {
				signed -= v
			} else {
				signed += v
			}
		}
		total += h[i].Coeff * (float64(signed) / float64(shots))
	}
	return total
}

// ExactExpectation is Expectation from the exact probabilities, with no draw.
func ExactExpectation(c *Circuit, h []Term) float64 {
	checkTerms(c, h)
	total := 0.0
	for i := 0; i < len(h); i++ {
		mask := support(c.n, h[i].Paulis)
		if mask == 0 {
			total += h[i].Coeff
			continue
		}
		hd := build(c.n, rotated(c, h[i]))
		avg := 0.0
		for basis := 0; basis < (1 << c.n); basis++ {
			p := qsim.Prob(hd, basis)
			if parity(basis&mask) == 1 {
				avg -= p
			} else {
				avg += p
			}
		}
		qsim.Free(hd)
		total += h[i].Coeff * avg
	}
	return total
}
