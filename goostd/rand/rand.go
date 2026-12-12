// Package rand: pseudo-random numbers with the common API of Go's math/rand.
//
// THE NUMBERS ARE NOT GO'S. The API matches (Seed, Intn, Int63, Float64,
// Perm, Shuffle, New, NewSource and their neighbours), but the generator is
// SplitMix64, not Go's additive lagged Fibonacci source, so a given seed gives
// a different sequence than Go does. A program that depends on Go's exact
// stream for a seed must not be ported unchanged. The decision and its
// alternative (vendoring Go's source bit for bit) are recorded in the PR that
// added this package.
//
// The top-level functions share one generator seeded with 1, which is Go's
// behaviour before Go 1.20 and makes a program reproducible. Go 1.20 and later
// seed it randomly unless Seed is called; call Seed for a fresh stream.
//
// Not provided: Read, ExpFloat64, NormFloat64, NewZipf. A call to any of them
// is a compile error naming the missing member, never a silent stand-in.
package rand

// A Source is a uniformly distributed stream of int64 values in [0, 1<<63).
type Source interface {
	Int63() int64
	Seed(seed int64)
}

// A Source64 is a Source that also gives uniformly distributed uint64 values.
type Source64 interface {
	Int63() int64
	Seed(seed int64)
	Uint64() uint64
}

// splitMix is SplitMix64 (Steele, Lea and Flood, 2014): a 64-bit counter
// stepped by the golden-ratio increment and passed through a bijective mixer.
// It passes BigCrush, every seed gives a full 2^64 period, and it needs no
// table, which suits a package that must compile under Goo's frontend.
type splitMix struct {
	state uint64
}

func (s *splitMix) Seed(seed int64) {
	s.state = uint64(seed)
}

func (s *splitMix) Uint64() uint64 {
	s.state = s.state + 0x9e3779b97f4a7c15
	z := s.state
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

func (s *splitMix) Int63() int64 {
	return int64(s.Uint64() >> 1)
}

// NewSource returns a new Source seeded with seed. It also implements
// Source64.
func NewSource(seed int64) Source {
	s := &splitMix{}
	s.Seed(seed)
	return s
}

// A Rand is a source of random numbers.
type Rand struct {
	src Source
}

// New returns a Rand that takes its numbers from src.
func New(src Source) *Rand {
	return &Rand{src: src}
}

// Seed resets the generator to the state seed gives.
func (r *Rand) Seed(seed int64) {
	r.src.Seed(seed)
}

// Int63 returns a non-negative int64.
func (r *Rand) Int63() int64 {
	return r.src.Int63()
}

// Uint64 returns a uint64. A Source without Uint64 gives two Int63 draws.
func (r *Rand) Uint64() uint64 {
	if s64, ok := r.src.(Source64); ok {
		return s64.Uint64()
	}
	return uint64(r.src.Int63())>>31 | uint64(r.src.Int63())<<32
}

// Uint32 returns a uint32.
func (r *Rand) Uint32() uint32 {
	return uint32(r.Int63() >> 31)
}

// Int31 returns a non-negative int32.
func (r *Rand) Int31() int32 {
	return int32(r.Int63() >> 32)
}

// Int returns a non-negative int.
func (r *Rand) Int() int {
	return int(r.Int63())
}

// Int63n returns an int64 in [0, n). It panics if n <= 0. Draws above the
// largest multiple of n are rejected, so every result is equally likely.
func (r *Rand) Int63n(n int64) int64 {
	if n <= 0 {
		panic("invalid argument to Int63n")
	}
	if n&(n-1) == 0 {
		return r.Int63() & (n - 1)
	}
	const maxInt63 int64 = 9223372036854775807
	limit := maxInt63 - (maxInt63%n+1)%n
	v := r.Int63()
	for v > limit {
		v = r.Int63()
	}
	return v % n
}

// Int31n returns an int32 in [0, n). It panics if n <= 0.
func (r *Rand) Int31n(n int32) int32 {
	if n <= 0 {
		panic("invalid argument to Int31n")
	}
	return int32(r.Int63n(int64(n)))
}

// Intn returns an int in [0, n). It panics if n <= 0.
func (r *Rand) Intn(n int) int {
	if n <= 0 {
		panic("invalid argument to Intn")
	}
	return int(r.Int63n(int64(n)))
}

// Float64 returns a float64 in [0.0, 1.0): the top 53 bits of a draw, scaled,
// so the result is exact and never 1.0.
func (r *Rand) Float64() float64 {
	return float64(r.Int63()>>10) * (1.0 / 9007199254740992.0)
}

// Float32 returns a float32 in [0.0, 1.0).
func (r *Rand) Float32() float32 {
	return float32(r.Int63()>>39) * (1.0 / 16777216.0)
}

// Perm returns a permutation of the ints [0, n), built by the inside-out
// Fisher-Yates shuffle.
func (r *Rand) Perm(n int) []int {
	m := make([]int, n)
	for i := 0; i < n; i++ {
		j := r.Intn(i + 1)
		m[i] = m[j]
		m[j] = i
	}
	return m
}

// Shuffle puts n elements in a random order, calling swap(i, j) to exchange
// two of them. It panics if n < 0.
func (r *Rand) Shuffle(n int, swap func(i, j int)) {
	if n < 0 {
		panic("invalid argument to Shuffle")
	}
	for i := n - 1; i > 0; i-- {
		j := r.Intn(i + 1)
		swap(i, j)
	}
}

// The top-level functions share this generator. It is made on first use, so
// no package-level initialiser has to run.
var globalRand *Rand

func global() *Rand {
	if globalRand == nil {
		globalRand = New(NewSource(1))
	}
	return globalRand
}

// Seed resets the shared generator.
func Seed(seed int64) { global().Seed(seed) }

// Int63 returns a non-negative int64 from the shared generator.
func Int63() int64 { return global().Int63() }

// Uint32 returns a uint32 from the shared generator.
func Uint32() uint32 { return global().Uint32() }

// Uint64 returns a uint64 from the shared generator.
func Uint64() uint64 { return global().Uint64() }

// Int31 returns a non-negative int32 from the shared generator.
func Int31() int32 { return global().Int31() }

// Int returns a non-negative int from the shared generator.
func Int() int { return global().Int() }

// Int63n returns an int64 in [0, n) from the shared generator.
func Int63n(n int64) int64 { return global().Int63n(n) }

// Int31n returns an int32 in [0, n) from the shared generator.
func Int31n(n int32) int32 { return global().Int31n(n) }

// Intn returns an int in [0, n) from the shared generator.
func Intn(n int) int { return global().Intn(n) }

// Float64 returns a float64 in [0.0, 1.0) from the shared generator.
func Float64() float64 { return global().Float64() }

// Float32 returns a float32 in [0.0, 1.0) from the shared generator.
func Float32() float32 { return global().Float32() }

// Perm returns a permutation of [0, n) from the shared generator.
func Perm(n int) []int { return global().Perm(n) }

// Shuffle shuffles n elements with the shared generator.
func Shuffle(n int, swap func(i, j int)) { global().Shuffle(n, swap) }
