/* include/qsim.h - a seeded state-vector simulator for up to 20 qubits.
 *
 * The Goo package `qsim` (shim rows in src/types/shim_signatures.c) calls
 * these functions. Every parameter and result is a scalar, so every shim row
 * is non-retaining. Qubit 0 is the least significant bit of a basis index
 * (the Qiskit convention).
 *
 * Every shot is drawn from goo_os_random_u64(), in one place only
 * (qsim_sample_into in src/runtime/qsim.c). In production the seed is the
 * decimal environment variable GOO_SEED. Under `goo run --sim` the run's seed
 * fixes the draws and the trace records each sample.
 *
 * The trace note "qsim.sample" has two words. Word `a` counts qsim draws
 * ONLY: it is the number of qsim draws made before this sample, and it is not
 * the position in the shared random stream (the scheduler's picks and
 * sim_wake_one draw from the same stream, and `a` does not count them). Word
 * `b` is a hash of the histogram.
 */
#ifndef GOO_QSIM_H
#define GOO_QSIM_H
#include <stdint.h>

#define GOO_QSIM_MAX_QUBITS 20
#define GOO_QSIM_MAX_HANDLES 64
#define GOO_QSIM_MAX_SHOTS 10000000

/* Gate op codes of goo_qsim_gate. */
enum {
    GOO_QSIM_OP_H = 0, GOO_QSIM_OP_X = 1, GOO_QSIM_OP_Y = 2, GOO_QSIM_OP_Z = 3,
    GOO_QSIM_OP_S = 4, GOO_QSIM_OP_RX = 5, GOO_QSIM_OP_RY = 6, GOO_QSIM_OP_RZ = 7,
    GOO_QSIM_OP_CX = 8, GOO_QSIM_OP_CZ = 9, GOO_QSIM_OP_SDG = 10
};

/* A new |0...0> state. Returns a handle >= 1. A qubit count outside 1..20 or
 * a full table is a panic. */
int64_t goo_qsim_new(int64_t nqubits);
void goo_qsim_free(int64_t h);

/* One gate. For CX and CZ, a is the control and b is the target. Other ops
 * ignore b. Only RX, RY and RZ read theta. A bad handle, op or qubit, or
 * a == b for a two-qubit op, is a panic. */
void goo_qsim_gate(int64_t h, int64_t op, int64_t a, int64_t b, double theta);

/* Draws `shots` basis states (1..10,000,000) and keeps the histogram, sorted by
 * basis index. Returns the number of distinct outcomes. */
int64_t goo_qsim_sample(int64_t h, int64_t shots);
int64_t goo_qsim_outcome(int64_t h, int64_t i);
int64_t goo_qsim_count(int64_t h, int64_t i);

/* The exact probability of a basis state. It makes no draw. */
double goo_qsim_prob(int64_t h, int64_t basis);
#endif
