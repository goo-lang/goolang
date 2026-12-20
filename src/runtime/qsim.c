// A seeded state-vector simulator for up to 20 qubits: the C side of the Goo
// package qsim. See include/qsim.h for the contract.
//
// Bit order: qubit 0 is the least significant bit of the basis index.
// Gate matrices are Qiskit's, for example RX(t) = exp(-i t X / 2).
//
// WHY ONE FILE SERVES BOTH ARCHIVES. Shots are drawn only through
// goo_os_random_u64() and reported through goo_os_trace_note(). The seam
// supplies a seeded stream in production (GOO_SEED) and the run's stream under
// `goo run --sim`, so this object needs no GOO_SIM_BUILD copy.
//
// WHY ONE DRAWING FUNCTION. qsim_sample_into is the only place that calls
// goo_os_random_u64(). Replay of recorded QPU shots replaces the source of the
// shots inside this one function and nothing else.

#include "qsim.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "goo_os.h"
#include "runtime.h"

typedef struct {
    int64_t n;      // distinct outcomes
    int64_t* idx;   // basis indices, ascending
    int64_t* cnt;   // shots for each index
} qsim_hist_t;

typedef struct {
    int64_t nqubits;
    int64_t dim;    // 2^nqubits
    double* amp;    // dim pairs of (re, im)
    qsim_hist_t hist;
} qsim_state_t;

static qsim_state_t* g_table[GOO_QSIM_MAX_HANDLES];
static _Atomic(goo_mutex_t*) g_lock;
// Draws that qsim made so far (qir_sim.c also draws from goo_os_random_u64,
// and those draws are not counted here). Guarded by the handle-table lock.
static uint64_t g_draws;

// The lock is made on first use. A thread that loses the race frees its copy.
static goo_mutex_t* qsim_lock(void) {
    goo_mutex_t* m = atomic_load_explicit(&g_lock, memory_order_acquire);
    if (m != NULL) {
        return m;
    }
    goo_mutex_t* fresh = goo_mutex_new();
    goo_mutex_t* expected = NULL;
    // The exchange is outside the condition: the cppcheck of CI (2.13) does
    // not resolve a name declared with `_Atomic(T)` in a controlling
    // expression.
    const bool installed = atomic_compare_exchange_strong(&g_lock, &expected, fresh);
    if (installed) {
        return fresh;
    }
    goo_mutex_free(fresh);
    return expected;
}

// A panic message with one value in it. The caller holds the lock or not, as
// the flag says. The lock is released first, because goo_panic does not return
// and a held lock would block the exit path of a deferred function.
static void qsim_fail(bool locked, const char* fmt, int64_t value) __attribute__((noreturn));
static void qsim_fail(bool locked, const char* fmt, int64_t value) {
    char msg[128];
    snprintf(msg, sizeof msg, fmt, (long long)value);
    if (locked) {
        goo_mutex_unlock(qsim_lock());
    }
    goo_panic(msg);
}

// The mask of qubit q. Unsigned, so that the bit tests below stay unsigned.
static uint64_t qsim_bit(int64_t q) {
    GOO_ASSERT(q >= 0 && q < 63);
    return UINT64_C(1) << (uint32_t)q;
}

// The probability of basis state i: the squared length of its amplitude.
static double qsim_prob_of(const qsim_state_t* st, int64_t i) {
    return st->amp[2 * i] * st->amp[2 * i] + st->amp[2 * i + 1] * st->amp[2 * i + 1];
}

// Looks up a handle with the lock held. A bad handle is a panic.
static qsim_state_t* qsim_get_locked(int64_t h) {
    if (h < 1 || h > GOO_QSIM_MAX_HANDLES || g_table[h - 1] == NULL) {
        qsim_fail(true, "qsim: bad handle %lld", h);
    }
    qsim_state_t* st = g_table[h - 1];
    GOO_ASSERT((uint64_t)st->dim == qsim_bit(st->nqubits));
    return st;
}

static void qsim_hist_clear(qsim_hist_t* hist) {
    goo_free(hist->idx);
    goo_free(hist->cnt);
    hist->idx = NULL;
    hist->cnt = NULL;
    hist->n = 0;
}

int64_t goo_qsim_new(int64_t nqubits) {
    if (nqubits < 1 || nqubits > GOO_QSIM_MAX_QUBITS) {
        qsim_fail(false, "qsim: qubit count %lld is outside 1..20", nqubits);
    }
    goo_mutex_t* lock = qsim_lock();
    goo_mutex_lock(lock);
    int64_t slot = -1;
    for (int64_t i = 0; i < GOO_QSIM_MAX_HANDLES; i++) {
        if (g_table[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        qsim_fail(true, "qsim: no free handle (the table holds %lld states)", GOO_QSIM_MAX_HANDLES);
    }
    qsim_state_t* st = goo_alloc(sizeof *st);
    memset(st, 0, sizeof *st);
    st->nqubits = nqubits;
    st->dim = (int64_t)qsim_bit(nqubits);
    size_t bytes = (size_t)st->dim * 2U * sizeof(double);
    st->amp = goo_alloc(bytes);
    memset(st->amp, 0, bytes);
    st->amp[0] = 1.0;
    g_table[slot] = st;
    goo_mutex_unlock(lock);
    return slot + 1;
}

void goo_qsim_free(int64_t h) {
    goo_mutex_t* lock = qsim_lock();
    goo_mutex_lock(lock);
    qsim_state_t* st = qsim_get_locked(h);
    g_table[h - 1] = NULL;
    goo_mutex_unlock(lock);
    qsim_hist_clear(&st->hist);
    goo_free(st->amp);
    goo_free(st);
}

typedef struct {
    double re[4];   // row-major 2x2 matrix
    double im[4];
} qsim_mat_t;

// Builds the matrix of a one-qubit op. Returns false for an op that is not a
// one-qubit op.
static bool qsim_matrix(int64_t op, double theta, qsim_mat_t* m) {
    const double r = 0.70710678118654752440;
    memset(m, 0, sizeof *m);
    double c = cos(theta / 2.0);
    double s = sin(theta / 2.0);
    switch (op) {
    case GOO_QSIM_OP_H:   m->re[0] = r; m->re[1] = r; m->re[2] = r; m->re[3] = -r; return true;
    case GOO_QSIM_OP_X:   m->re[1] = 1; m->re[2] = 1; return true;
    case GOO_QSIM_OP_Y:   m->im[1] = -1; m->im[2] = 1; return true;
    case GOO_QSIM_OP_Z:   m->re[0] = 1; m->re[3] = -1; return true;
    case GOO_QSIM_OP_S:   m->re[0] = 1; m->im[3] = 1; return true;
    case GOO_QSIM_OP_SDG: m->re[0] = 1; m->im[3] = -1; return true;
    case GOO_QSIM_OP_RX:  m->re[0] = c; m->re[3] = c; m->im[1] = -s; m->im[2] = -s; return true;
    case GOO_QSIM_OP_RY:  m->re[0] = c; m->re[1] = -s; m->re[2] = s; m->re[3] = c; return true;
    case GOO_QSIM_OP_RZ:  m->re[0] = c; m->im[0] = -s; m->re[3] = c; m->im[3] = s; return true;
    default:              return false;
    }
}

static void qsim_apply_1q(qsim_state_t* st, int64_t q, const qsim_mat_t* m) {
    const uint64_t bit = qsim_bit(q);
    const uint64_t dim = (uint64_t)st->dim;
    for (uint64_t i = 0; i < dim; i++) {
        if ((i & bit) != 0U) {
            continue;
        }
        GOO_ASSERT((i | bit) < dim);
        double* a0 = &st->amp[2U * i];
        double* a1 = &st->amp[2U * (i | bit)];
        double r0 = a0[0], i0 = a0[1], r1 = a1[0], i1 = a1[1];
        a0[0] = m->re[0] * r0 - m->im[0] * i0 + m->re[1] * r1 - m->im[1] * i1;
        a0[1] = m->re[0] * i0 + m->im[0] * r0 + m->re[1] * i1 + m->im[1] * r1;
        a1[0] = m->re[2] * r0 - m->im[2] * i0 + m->re[3] * r1 - m->im[3] * i1;
        a1[1] = m->re[2] * i0 + m->im[2] * r0 + m->re[3] * i1 + m->im[3] * r1;
    }
}

static void qsim_apply_cx(qsim_state_t* st, int64_t control, int64_t target) {
    const uint64_t cb = qsim_bit(control);
    const uint64_t tb = qsim_bit(target);
    const uint64_t dim = (uint64_t)st->dim;
    for (uint64_t i = 0; i < dim; i++) {
        if ((i & cb) == 0U || (i & tb) != 0U) {
            continue;
        }
        double* a0 = &st->amp[2U * i];
        double* a1 = &st->amp[2U * (i | tb)];
        double r = a0[0], im = a0[1];
        a0[0] = a1[0];
        a0[1] = a1[1];
        a1[0] = r;
        a1[1] = im;
    }
}

static void qsim_apply_cz(qsim_state_t* st, int64_t a, int64_t b) {
    const uint64_t both = qsim_bit(a) | qsim_bit(b);
    const uint64_t dim = (uint64_t)st->dim;
    for (uint64_t i = 0; i < dim; i++) {
        if ((i & both) == both) {
            st->amp[2U * i] = -st->amp[2U * i];
            st->amp[2U * i + 1U] = -st->amp[2U * i + 1U];
        }
    }
}

#ifdef GOO_DEBUG
// A unitary gate keeps the total probability at 1. Checked in a debug build
// only, because it reads the whole state.
static void qsim_check_norm(const qsim_state_t* st) {
    double sum = 0.0;
    for (int64_t i = 0; i < st->dim; i++) {
        sum += qsim_prob_of(st, i);
    }
    GOO_ASSERT(fabs(sum - 1.0) < 1e-9);
}
#endif

void goo_qsim_gate(int64_t h, int64_t op, int64_t a, int64_t b, double theta) {
    goo_mutex_t* lock = qsim_lock();
    goo_mutex_lock(lock);
    qsim_state_t* st = qsim_get_locked(h);
    if (op < GOO_QSIM_OP_H || op > GOO_QSIM_OP_SDG) {
        qsim_fail(true, "qsim: unknown gate op %lld", op);
    }
    if (a < 0 || a >= st->nqubits) {
        qsim_fail(true, "qsim: qubit %lld is outside the state", a);
    }
    const bool two_qubit = (op == GOO_QSIM_OP_CX || op == GOO_QSIM_OP_CZ);
    if (two_qubit) {
        if (b < 0 || b >= st->nqubits) {
            qsim_fail(true, "qsim: qubit %lld is outside the state", b);
        }
        if (a == b) {
            qsim_fail(true, "qsim: a two-qubit gate needs two different qubits, got qubit %lld twice", a);
        }
        if (op == GOO_QSIM_OP_CX) {
            qsim_apply_cx(st, a, b);
        } else {
            qsim_apply_cz(st, a, b);
        }
    } else {
        qsim_mat_t m;
        bool ok = qsim_matrix(op, theta, &m);
        if (!ok) {
            qsim_fail(true, "qsim: unknown gate op %lld", op);
        }
        qsim_apply_1q(st, a, &m);
    }
#ifdef GOO_DEBUG
    qsim_check_norm(st);
#endif
    goo_mutex_unlock(lock);
}

// Draws every shot of one sample. This is the ONE function that calls
// goo_os_random_u64(). The caller holds the lock. On return, out holds the
// non-empty outcomes in ascending basis order.
static void qsim_sample_into(const qsim_state_t* st, int64_t shots, qsim_hist_t* out) {
    double* cum = goo_alloc((size_t)st->dim * sizeof(double));
    int64_t* dense = goo_alloc((size_t)st->dim * sizeof(int64_t));
    double run = 0.0;
    for (int64_t i = 0; i < st->dim; i++) {
        run += qsim_prob_of(st, i);
        cum[i] = run;
        dense[i] = 0;
    }
    GOO_ASSERT(fabs(run - 1.0) < 1e-9);

    for (int64_t s = 0; s < shots; s++) {
        double u = (double)(goo_os_random_u64() >> 11) * 0x1.0p-53;
        g_draws++;
        // The first index whose cumulative probability exceeds u. The last
        // index takes any u that rounding leaves above the total.
        int64_t lo = 0, hi = st->dim - 1;
        while (lo < hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (cum[mid] > u) {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        GOO_ASSERT(lo >= 0 && lo < st->dim);
        dense[lo]++;
    }

    int64_t distinct = 0;
    for (int64_t i = 0; i < st->dim; i++) {
        if (dense[i] != 0) {
            distinct++;
        }
    }
    out->n = distinct;
    out->idx = goo_alloc((size_t)distinct * sizeof(int64_t));
    out->cnt = goo_alloc((size_t)distinct * sizeof(int64_t));
    int64_t k = 0;
    int64_t total = 0;
    for (int64_t i = 0; i < st->dim; i++) {
        if (dense[i] != 0) {
            out->idx[k] = i;
            out->cnt[k] = dense[i];
            total += dense[i];
            k++;
        }
    }
    GOO_ASSERT(k == distinct && total == shots);
    goo_free(cum);
    goo_free(dense);
}

// FNV-1a 64 over each (index, count) pair, as two little-endian 64-bit words.
static uint64_t qsim_hist_hash(const qsim_hist_t* hist) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int64_t i = 0; i < hist->n; i++) {
        const uint64_t words[2] = {(uint64_t)hist->idx[i], (uint64_t)hist->cnt[i]};
        for (uint32_t w = 0; w < 2U; w++) {
            for (uint32_t byte = 0; byte < 8U; byte++) {
                h ^= (words[w] >> (8U * byte)) & 0xffU;
                h *= 0x100000001b3ULL;
            }
        }
    }
    return h;
}

int64_t goo_qsim_sample(int64_t h, int64_t shots) {
    goo_yield();
    goo_mutex_t* lock = qsim_lock();
    goo_mutex_lock(lock);
    qsim_state_t* st = qsim_get_locked(h);
    if (shots < 1 || shots > GOO_QSIM_MAX_SHOTS) {
        qsim_fail(true, "qsim: shot count %lld is outside 1..10000000", shots);
    }
    // The lock is held during all draws on purpose: g_draws and the draw order
    // must not change under another sample, or a replay would differ.
    uint64_t draws_before = g_draws;
    qsim_hist_clear(&st->hist);
    qsim_sample_into(st, shots, &st->hist);
    int64_t distinct = st->hist.n;
    uint64_t hash = qsim_hist_hash(&st->hist);
    goo_mutex_unlock(lock);
    goo_os_trace_note("qsim.sample", draws_before, hash);
    goo_yield();
    return distinct;
}

// Reads entry i of the last histogram.
static int64_t qsim_hist_entry(int64_t h, int64_t i, bool want_count) {
    goo_mutex_t* lock = qsim_lock();
    goo_mutex_lock(lock);
    qsim_state_t* st = qsim_get_locked(h);
    if (i < 0 || i >= st->hist.n) {
        qsim_fail(true, "qsim: outcome index %lld is outside the last histogram", i);
    }
    int64_t v = want_count ? st->hist.cnt[i] : st->hist.idx[i];
    goo_mutex_unlock(lock);
    return v;
}

int64_t goo_qsim_outcome(int64_t h, int64_t i) { return qsim_hist_entry(h, i, false); }
int64_t goo_qsim_count(int64_t h, int64_t i) { return qsim_hist_entry(h, i, true); }

double goo_qsim_prob(int64_t h, int64_t basis) {
    goo_mutex_t* lock = qsim_lock();
    goo_mutex_lock(lock);
    const qsim_state_t* st = qsim_get_locked(h);
    if (basis < 0 || basis >= st->dim) {
        qsim_fail(true, "qsim: basis state %lld is outside the state", basis);
    }
    double p = qsim_prob_of(st, basis);
    goo_mutex_unlock(lock);
    return p;
}
