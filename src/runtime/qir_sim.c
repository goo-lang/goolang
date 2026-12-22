// Phase 7 M1 — Deterministic 16-qubit QIR 1.0 Adaptive Profile simulator shim.
// Implements the `@__quantum__qis__*` and `@__quantum__rt__*` symbols so
// hybrid classical-quantum Goo programs link and run deterministically in
// `make test-golden` (-O0 and -O2) and `goo test`.

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "runtime.h"
#include "goo_os.h"

#define QIR_SIM_MAX_QUBITS GOO_QIR_SIM_MAX_QUBITS
#define QIR_SIM_DIM        (1u << QIR_SIM_MAX_QUBITS)
#define QIR_SIM_MAX_RES    GOO_QIR_SIM_MAX_RESULTS

typedef struct {
    double re;
    double im;
} QirComplex;

typedef struct {
    uint16_t   active_mask;
    uint64_t   rng_state;
    bool       results[QIR_SIM_MAX_RES];
    QirComplex sv[QIR_SIM_DIM];
} QirSimState;

#ifndef GOO_SIM_BUILD
// The start of one register's random stream. GOO_QIR_SEED fixes it. Main (owner
// 0) uses the seed itself. A goroutine mixes its id in, because equal streams
// would give every goroutine the same measurement results.
static uint64_t qir_sim_seed(uint64_t owner) {
    static const uint64_t default_seed = 0x5149523153454544ULL;
    uint64_t seed = 0U;
    const char* seed_env = getenv("GOO_QIR_SEED");
    if (seed_env && *seed_env) {
        seed = (uint64_t)strtoull(seed_env, NULL, 0);
    }
    if (seed == 0U) {
        seed = default_seed;
    }
    seed ^= owner * 0x9E3779B97F4A7C15ULL;
    return (seed != 0U) ? seed : default_seed;   // xorshift needs a state that is not 0
}
#endif

// The quantum register of the code that calls. A register belongs to a
// GOROUTINE (main has its own), never to the OS thread: a goroutine that waits
// on a channel gives its thread away and can resume on another one. A qubit
// never leaves its goroutine (qir_ownership.c), so no other goroutine needs it.
static QirSimState* qir_sim_state(void) {
    goo_worker_tls_t* tls = goo_os_tls();
    goo_goroutine_t* g = tls->current;
    void** slot = (g != NULL) ? &g->qir_state : &tls->qir_state;
    if (*slot == NULL) {
        QirSimState* fresh = goo_alloc(sizeof *fresh);
        memset(fresh, 0, sizeof *fresh);
        fresh->sv[0].re = 1.0;
#ifndef GOO_SIM_BUILD
        fresh->rng_state = qir_sim_seed((g != NULL) ? g->id : 0U);
#endif
        *slot = fresh;
    }
    return *slot;
}

#ifdef GOO_SIM_BUILD
// Under the simulator the measurement draws come from the run's one seeded
// stream (the seam), so GOO_SIM_SEED fixes them with the schedule and a trace
// replay covers them. GOO_QIR_SEED is not read.
static double qir_sim_rand_unit(void) {
    return (double)(goo_os_random_u64() >> 11) * (1.0 / 9007199254740992.0);
}
#else
static double qir_sim_rand_unit(void) {
    QirSimState* const sim = qir_sim_state();
    uint64_t x = sim->rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    sim->rng_state = x;
    uint64_t r = x * 2685821657736338717ULL;
    return (double)(r >> 11) * (1.0 / 9007199254740992.0);
}
#endif

// An id that Goo source or the compiler check cannot produce used to wrap onto
// a lower qubit or result through the mask, and the program exited 0 with a
// wrong answer. This check panics instead. It copies the pointer bytes into an
// integer with memcpy, because cppcheck 2.13 raises MISRA 11.6 on a pointer to
// integer cast here, and the findings baseline must not grow.
static unsigned qir_sim_checked_id(void* const* idp, unsigned limit, const char* kind) {
    // The caller masks with (limit - 1u), which holds only for a power of two.
    GOO_ASSERT(limit != 0u && (limit & (limit - 1u)) == 0u);
    uintptr_t raw;
    memcpy(&raw, idp, sizeof raw);
    if (raw >= limit) {
        char msg[128];
        snprintf(msg, sizeof msg,
                 "qir: %s index %llu is out of range (the embedded simulator has %u %ss)", kind,
                 (unsigned long long)raw, limit, kind);
        goo_panic(msg);
    }
    return (unsigned)raw;
}

static unsigned qir_sim_qubit_index(void* q) {
    QirSimState* const sim = qir_sim_state();
    unsigned idx = qir_sim_checked_id(&q, QIR_SIM_MAX_QUBITS, "qubit") & (QIR_SIM_MAX_QUBITS - 1u);
    sim->active_mask |= (uint16_t)(1u << idx);
    return idx;
}

static unsigned qir_sim_result_index(void* r) {
    return qir_sim_checked_id(&r, QIR_SIM_MAX_RES, "result") & (QIR_SIM_MAX_RES - 1u);
}

// Apply a 2x2 unitary [[u00, u01], [u10, u11]] to single qubit `q_idx`.
static void qir_sim_apply_1q(unsigned q_idx,
                             QirComplex u00, QirComplex u01,
                             QirComplex u10, QirComplex u11) {
    QirSimState* const sim = qir_sim_state();
    uint32_t bit = 1u << q_idx;
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        if (i & bit) continue;
        uint32_t j = i | bit;
        QirComplex a = sim->sv[i];
        QirComplex b = sim->sv[j];

        sim->sv[i].re = (u00.re * a.re - u00.im * a.im) + (u01.re * b.re - u01.im * b.im);
        sim->sv[i].im = (u00.re * a.im + u00.im * a.re) + (u01.re * b.im + u01.im * b.re);

        sim->sv[j].re = (u10.re * a.re - u10.im * a.im) + (u11.re * b.re - u11.im * b.im);
        sim->sv[j].im = (u10.re * a.im + u10.im * a.re) + (u11.re * b.im + u11.im * b.re);
    }
}

void __quantum__qis__x__body(void* q);
void __quantum__qis__reset__body(void* q);

void* __quantum__rt__qubit_allocate(void) {
    QirSimState* const sim = qir_sim_state();
    for (unsigned idx = 0; idx < QIR_SIM_MAX_QUBITS; idx++) {
        if (!(sim->active_mask & (uint16_t)(1u << idx))) {
            sim->active_mask |= (uint16_t)(1u << idx);
            __quantum__qis__reset__body((void*)(uintptr_t)idx);
            return (void*)(uintptr_t)idx;
        }
    }
    // Returning qubit 0 here aliased a live qubit and exited 0.
    goo_panic("qir: qubit allocation failed: all 16 simulator qubits are in use");
}

void __quantum__rt__qubit_release(void* q) {
    QirSimState* const sim = qir_sim_state();
    unsigned idx = qir_sim_qubit_index(q);
    __quantum__qis__reset__body(q);
    sim->active_mask &= (uint16_t)~(1u << idx);
}

void __quantum__qis__h__body(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    const double s = 0.70710678118654752440; // 1/sqrt(2)
    qir_sim_apply_1q(idx,
                     (QirComplex){s, 0.0}, (QirComplex){s, 0.0},
                     (QirComplex){s, 0.0}, (QirComplex){-s, 0.0});
}

void __quantum__qis__x__body(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    qir_sim_apply_1q(idx,
                     (QirComplex){0.0, 0.0}, (QirComplex){1.0, 0.0},
                     (QirComplex){1.0, 0.0}, (QirComplex){0.0, 0.0});
}

void __quantum__qis__y__body(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    qir_sim_apply_1q(idx,
                     (QirComplex){0.0, 0.0}, (QirComplex){0.0, -1.0},
                     (QirComplex){0.0, 1.0}, (QirComplex){0.0, 0.0});
}

void __quantum__qis__z__body(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    qir_sim_apply_1q(idx,
                     (QirComplex){1.0, 0.0}, (QirComplex){0.0, 0.0},
                     (QirComplex){0.0, 0.0}, (QirComplex){-1.0, 0.0});
}

void __quantum__qis__s__body(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    qir_sim_apply_1q(idx,
                     (QirComplex){1.0, 0.0}, (QirComplex){0.0, 0.0},
                     (QirComplex){0.0, 0.0}, (QirComplex){0.0, 1.0});
}

void __quantum__qis__s__adj(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    qir_sim_apply_1q(idx,
                     (QirComplex){1.0, 0.0}, (QirComplex){0.0, 0.0},
                     (QirComplex){0.0, 0.0}, (QirComplex){0.0, -1.0});
}

void __quantum__qis__t__body(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    const double s = 0.70710678118654752440;
    qir_sim_apply_1q(idx,
                     (QirComplex){1.0, 0.0}, (QirComplex){0.0, 0.0},
                     (QirComplex){0.0, 0.0}, (QirComplex){s, s});
}

void __quantum__qis__t__adj(void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    const double s = 0.70710678118654752440;
    qir_sim_apply_1q(idx,
                     (QirComplex){1.0, 0.0}, (QirComplex){0.0, 0.0},
                     (QirComplex){0.0, 0.0}, (QirComplex){s, -s});
}

void __quantum__qis__rx__body(double theta, void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    double c = cos(theta * 0.5);
    double s = sin(theta * 0.5);
    qir_sim_apply_1q(idx,
                     (QirComplex){c, 0.0}, (QirComplex){0.0, -s},
                     (QirComplex){0.0, -s}, (QirComplex){c, 0.0});
}

void __quantum__qis__ry__body(double theta, void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    double c = cos(theta * 0.5);
    double s = sin(theta * 0.5);
    qir_sim_apply_1q(idx,
                     (QirComplex){c, 0.0}, (QirComplex){-s, 0.0},
                     (QirComplex){s, 0.0}, (QirComplex){c, 0.0});
}

void __quantum__qis__rz__body(double theta, void* q) {
    unsigned idx = qir_sim_qubit_index(q);
    double c = cos(theta * 0.5);
    double s = sin(theta * 0.5);
    qir_sim_apply_1q(idx,
                     (QirComplex){c, -s}, (QirComplex){0.0, 0.0},
                     (QirComplex){0.0, 0.0}, (QirComplex){c, s});
}

void __quantum__qis__cnot__body(void* c, void* t) {
    QirSimState* const sim = qir_sim_state();
    unsigned c_idx = qir_sim_qubit_index(c);
    unsigned t_idx = qir_sim_qubit_index(t);
    if (c_idx == t_idx) return;
    uint32_t c_bit = 1u << c_idx;
    uint32_t t_bit = 1u << t_idx;
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        if ((i & c_bit) && !(i & t_bit)) {
            uint32_t j = i | t_bit;
            QirComplex tmp = sim->sv[i];
            sim->sv[i] = sim->sv[j];
            sim->sv[j] = tmp;
        }
    }
}

void __quantum__qis__cz__body(void* c, void* t) {
    QirSimState* const sim = qir_sim_state();
    unsigned c_idx = qir_sim_qubit_index(c);
    unsigned t_idx = qir_sim_qubit_index(t);
    if (c_idx == t_idx) return;
    uint32_t mask = (1u << c_idx) | (1u << t_idx);
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        if ((i & mask) == mask) {
            sim->sv[i].re = -sim->sv[i].re;
            sim->sv[i].im = -sim->sv[i].im;
        }
    }
}

void __quantum__qis__swap__body(void* a, void* b) {
    QirSimState* const sim = qir_sim_state();
    unsigned a_idx = qir_sim_qubit_index(a);
    unsigned b_idx = qir_sim_qubit_index(b);
    if (a_idx == b_idx) return;
    uint32_t a_bit = 1u << a_idx;
    uint32_t b_bit = 1u << b_idx;
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        if ((i & a_bit) && !(i & b_bit)) {
            uint32_t j = (i & ~a_bit) | b_bit;
            QirComplex tmp = sim->sv[i];
            sim->sv[i] = sim->sv[j];
            sim->sv[j] = tmp;
        }
    }
}

void __quantum__qis__ccx__body(void* c1, void* c2, void* t) {
    QirSimState* const sim = qir_sim_state();
    unsigned c1_idx = qir_sim_qubit_index(c1);
    unsigned c2_idx = qir_sim_qubit_index(c2);
    unsigned t_idx  = qir_sim_qubit_index(t);
    if (c1_idx == t_idx || c2_idx == t_idx) return;
    uint32_t c_mask = (1u << c1_idx) | (1u << c2_idx);
    uint32_t t_bit  = 1u << t_idx;
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        if (((i & c_mask) == c_mask) && !(i & t_bit)) {
            uint32_t j = i | t_bit;
            QirComplex tmp = sim->sv[i];
            sim->sv[i] = sim->sv[j];
            sim->sv[j] = tmp;
        }
    }
}

static bool qir_sim_project_z(unsigned q_idx) {
    QirSimState* const sim = qir_sim_state();
    uint32_t bit = 1u << q_idx;
    double p1 = 0.0;
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        if (i & bit) {
            p1 += sim->sv[i].re * sim->sv[i].re +
                  sim->sv[i].im * sim->sv[i].im;
        }
    }
    bool outcome;
    if (p1 <= 1e-12) {
        outcome = false;
    } else if (p1 >= 1.0 - 1e-12) {
        outcome = true;
    } else {
        outcome = (qir_sim_rand_unit() < p1);
    }

    double norm_sq = outcome ? p1 : (1.0 - p1);
    double inv_norm = (norm_sq > 1e-30) ? (1.0 / sqrt(norm_sq)) : 1.0;
    for (uint32_t i = 0; i < QIR_SIM_DIM; i++) {
        bool is_one = (i & bit) != 0;
        if (is_one == outcome) {
            sim->sv[i].re *= inv_norm;
            sim->sv[i].im *= inv_norm;
        } else {
            sim->sv[i].re = 0.0;
            sim->sv[i].im = 0.0;
        }
    }
    return outcome;
}

void __quantum__qis__mz__body(void* q, void* r) {
    QirSimState* const sim = qir_sim_state();
    unsigned q_idx = qir_sim_qubit_index(q);
    unsigned r_idx = qir_sim_result_index(r);
    sim->results[r_idx] = qir_sim_project_z(q_idx);
}

void __quantum__qis__reset__body(void* q) {
    unsigned q_idx = qir_sim_qubit_index(q);
    if (qir_sim_project_z(q_idx)) {
        __quantum__qis__x__body(q);
    }
}

bool __quantum__rt__read_result(void* r) {
    const QirSimState* const sim = qir_sim_state();
    unsigned r_idx = qir_sim_result_index(r);
    return sim->results[r_idx];
}
