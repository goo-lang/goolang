# ADR 0007 — no vector types yet: loop shape and `--target-cpu` first

Date: 2026-12-12
Status: **accepted** (2026-12-12). Design only, no code.

## Context

The queue held "PR J: portable vector types", lowered to LLVM `<N x T>`
vectors. ADR 0003 asked for `noalias` from the lane-ownership proof to come
first, and its 2026-08-01 addendum moved the blocker again: the lanes deficit
was reloaded slice headers and a copy-back in `goostd/lanes`, not a missing
compiler feature.

Goo's priority order is **safe, then simple, then fast**. A vector type is a
performance feature that adds language surface: new types, operators, loads
and stores from slices, lane access, masks, printing, and rules for each. So
the question this ADR answers is whether the speed is real and only reachable
through new types.

## Measurements (2026-12-12, one sitting, Fedora, AMD Ryzen 9 5950X)

All Goo builds are `-O2`. "native" is `--target-cpu=native` (AVX2, PR H).
Every row of a table prints the same answer.

### 1. Auto-vectorization already works on element-wise loops

`tests/target_cpu/axpy.goo` (`y[i] = a*x[i] + y[i]`) vectorizes at `-O2` with
128-bit SSE2 on the default CPU, and with 256-bit AVX registers under
`--target-cpu=haswell`. `target_cpu_probe` gates both.

### 2. MNIST: the bottleneck was loop shape, not vector width

A two-layer MNIST network (60,000 training images, 10,000 test images; test
accuracy 9505/10000 in every row).

| build | time | peak RSS |
|---|---|---|
| Goo, as written | 4.3–5.0 s | 61 MB |
| Goo, as written, native | 4.3–4.8 s | 61 MB |
| Go, as written | 4.8–5.1 s | 93 MB |
| **Goo, inner loops swapped** | **0.85 s** | 61 MB |
| **Goo, inner loops swapped, native** | **0.62 s** | 61 MB |
| Go, inner loops swapped | 1.67 s | 94 MB |

As written, the hot loop is `s = s + x*w1[k*nHid+j]`: a floating-point
REDUCTION over `k` with a strided column access. LLVM may not vectorize a
float reduction, because reordering the additions changes the rounding, and
the strided access misses the cache. AVX changes nothing.

Swapping the loops (`k` outside, `h[j] += x*row[j]` inside) is an element-wise
loop over contiguous memory. Each `h[j]` still adds its terms in the same
order, so the result is bit-identical. It runs **5.3x faster**, gains another
27% from `native`, and is **2.7x faster than Go** on the same change.

### 3. A contiguous dot product: the one case types would reach

`dot1` sums `a[i]*b[i]` in order. `dot4` keeps four independent accumulators,
which is the reordering a vector type would let a programmer ask for.

| build | default | native |
|---|---|---|
| `dot1`, in order | 0.52 s | 0.52 s |
| `dot4`, four accumulators | 0.31 s | 0.31 s |

Four accumulators are **1.7x** faster, already expressible in today's Goo,
with no new type. A C reference with `-ffast-math` was attempted to bound what
full vectors would reach, and clang removed the loop entirely, so there is no
ceiling figure. This ADR does not claim one.

## Options

| option | safe | simple | fast |
|---|---|---|---|
| A. Portable vector types (`<N x T>` in the language) | yes, if every op is defined | **no**: a new type family and its rules | best on reductions, unmeasured |
| B. Opt-in reassociation (a "fast-math" scope) | **weaker**: results depend on the optimizer | small syntax, large semantic change | vectorizes reductions |
| C. Library kernels (`Dot`, `Axpy`) with a documented summation order | yes | no language change | reductions only, where used |
| D. Loop shape plus `--target-cpu`, gated | yes | no language change | 2.7x Go on MNIST |

## Decision

**D now. Vector types (A) are deferred, and reassociation (B) is rejected.**

1. Keep `--target-cpu` (PR H) and the `target_cpu_probe` gate, which proves
   that an element-wise loop vectorizes and widens with the CPU.
2. Document loop shape as the performance lever: an element-wise inner loop
   over contiguous memory vectorizes, and a reduction does not. MNIST is the
   worked example.
3. Do not add a reassociation scope. It makes a program's numeric result
   depend on the optimizer and the CPU, which costs determinism (safe) for
   speed (fast), in the wrong order.

## When to revisit

Reopen A or C only with a measured workload where a contiguous floating-point
reduction dominates, AND manual accumulators leave a gap worth the surface.
Try C first: a library function with a fixed, documented summation order adds
no syntax and keeps results reproducible. A comes after C has been measured
and found short.

ADR 0003's throughput route stands and is separate: the `goostd/lanes`
library changes (bind `ctx.scratch` to a local, swap rather than copy back),
then `noalias` scope metadata.

## Consequences

- No new language surface. The type checker, codegen and ARC get no vector
  case to get wrong.
- The speed in section 2 depends on how a loop is written. That is a
  documentation and teaching cost, paid instead of a language cost.
- A program built with `--target-cpu` runs only on CPUs with its features. The
  default stays generic x86-64.
- Reductions stay at scalar speed unless written with several accumulators.
