// The state-vector kernel behind the Goo package qsim.
//
// Exact rows check closed-form probabilities. The seeded row needs a fresh
// process for each seed, because goo_os_random_u64 reads GOO_SEED once. The
// parent never draws, so each forked child sets GOO_SEED before its first
// draw. The refusal rows run in a forked child as well, because goo_panic
// ends the process.

#include "qsim.h"
#include "goo_check.h"
#define GOLDEN_SEED7_C0 525
#define GOLDEN_SEED7_C3 475
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define EPS 1e-12

static int near(double a, double b) { return fabs(a - b) <= EPS; }

typedef void (*child_fn)(void);

// Runs fn in a forked child. Its stdout and stderr go to one pipe, which the
// parent reads into buf. Returns the exit status, or -1 on a failure of the
// harness.
static int run_child(child_fn fn, const char* seed, char* buf, size_t cap) {
    int fds[2];
    if (pipe(fds) != 0) { return -1; }
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], 1) < 0 || dup2(fds[1], 2) < 0) { _exit(120); }
        close(fds[1]);
        if (seed != NULL && setenv("GOO_SEED", seed, 1) != 0) { _exit(121); }
        fn();
        fflush(stdout);
        _exit(0);
    }
    close(fds[1]);
    size_t used = 0;
    for (;;) {
        if (used + 1 >= cap) { break; }
        ssize_t n = read(fds[0], buf + used, cap - 1 - used);
        if (n < 0) {
            close(fds[0]);
            waitpid(pid, NULL, 0);
            return -1;
        }
        if (n == 0) { break; }
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(fds[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) { return -1; }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
}

// Child bodies. Each prints what the parent parses.
static void child_bell_hist(void) {
    int64_t h = goo_qsim_new(2);
    goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
    goo_qsim_gate(h, GOO_QSIM_OP_CX, 0, 1, 0);
    int64_t n = goo_qsim_sample(h, 1000);
    printf("n=%lld", (long long)n);
    for (int64_t i = 0; i < n; i++) {
        printf(" %lld:%lld", (long long)goo_qsim_outcome(h, i), (long long)goo_qsim_count(h, i));
    }
    printf("\n");
}
static void child_new0(void)  { goo_qsim_new(0); }
static void child_new21(void) { goo_qsim_new(21); }
static void child_qubit2(void) { int64_t h = goo_qsim_new(2); goo_qsim_gate(h, GOO_QSIM_OP_X, 2, 0, 0); }
static void child_cx11(void)  { int64_t h = goo_qsim_new(2); goo_qsim_gate(h, GOO_QSIM_OP_CX, 1, 1, 0); }
static void child_op11(void)  { int64_t h = goo_qsim_new(2); goo_qsim_gate(h, 11, 0, 0, 0); }
static void child_shots0(void) { int64_t h = goo_qsim_new(2); goo_qsim_sample(h, 0); }

// Parses "n=2 0:c0 3:c3". Returns the count of outcomes, or -1.
static int parse_hist(const char* s, long long* idx, long long* cnt, int cap) {
    int n = 0;
    if (sscanf(s, "n=%d", &n) != 1 || n < 1 || n > cap) { return -1; }
    const char* p = strchr(s, ' ');
    for (int i = 0; i < n; i++) {
        if (p == NULL || sscanf(p, " %lld:%lld", &idx[i], &cnt[i]) != 2) { return -1; }
        p = strchr(p + 1, ' ');
    }
    return n;
}

static void expect_refusal(child_fn fn, const char* needle, const char* label) {
    char buf[512];
    int rc = run_child(fn, NULL, buf, sizeof buf);
    char msg[160];
    snprintf(msg, sizeof msg, "%s: exit 2 and \"%s\" in the message (exit %d, got: %s)", label, needle, rc, buf);
    goo_check(rc == 2 && strstr(buf, "panic: ") != NULL && strstr(buf, needle) != NULL, msg);
}

int main(void) {
    goo_check_expect(6);

    goo_check_row(0, "bell_exact");
    {
        int64_t h = goo_qsim_new(2);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_CX, 0, 1, 0);
        goo_check(near(goo_qsim_prob(h, 0), 0.5), "prob(0) = 0.5");
        goo_check(near(goo_qsim_prob(h, 3), 0.5), "prob(3) = 0.5");
        goo_check(near(goo_qsim_prob(h, 1), 0.0), "prob(1) = 0");
        goo_check(near(goo_qsim_prob(h, 2), 0.0), "prob(2) = 0");
        goo_qsim_free(h);
    }

    goo_check_row(1, "rotations_match_closed_form");
    {
        const double thetas[] = {0.1, 1.0, 2.5};
        for (size_t i = 0; i < 3; i++) {
            double t = thetas[i];
            double want = sin(t / 2) * sin(t / 2);
            int64_t h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_RY, 0, 0, t);
            goo_check(near(goo_qsim_prob(h, 1), want), "RY prob(1) = sin^2(theta/2)");
            goo_qsim_free(h);
            h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, t);
            goo_check(near(goo_qsim_prob(h, 1), want), "RX prob(1) = sin^2(theta/2)");
            goo_qsim_free(h);
            h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_RZ, 0, 0, t);
            goo_check(near(goo_qsim_prob(h, 0), 1.0) && near(goo_qsim_prob(h, 1), 0.0),
                      "RZ leaves the probabilities of |0> unchanged");
            goo_qsim_free(h);
            h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
            goo_qsim_gate(h, GOO_QSIM_OP_RZ, 0, 0, t);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
            goo_check(near(goo_qsim_prob(h, 1), want), "H RZ H prob(1) = sin^2(theta/2)");
            goo_qsim_free(h);
        }
    }

    goo_check_row(2, "ghz_20_qubits");
    {
        int64_t h = goo_qsim_new(20);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        for (int64_t i = 0; i < 19; i++) { goo_qsim_gate(h, GOO_QSIM_OP_CX, i, i + 1, 0); }
        goo_check(near(goo_qsim_prob(h, 0), 0.5), "prob(0) = 0.5");
        goo_check(near(goo_qsim_prob(h, (1 << 20) - 1), 0.5), "prob(2^20 - 1) = 0.5");
        goo_qsim_free(h);
    }

    goo_check_row(3, "sample_is_seeded");
    {
        char b7a[256], b7b[256], b8[256];
        long long i7[4], c7[4], i7b[4], c7b[4], i8[4], c8[4];
        int rc1 = run_child(child_bell_hist, "7", b7a, sizeof b7a);
        int rc2 = run_child(child_bell_hist, "7", b7b, sizeof b7b);
        int rc3 = run_child(child_bell_hist, "8", b8, sizeof b8);
        goo_check(rc1 == 0 && rc2 == 0 && rc3 == 0, "the three children exit 0");
        goo_check(strcmp(b7a, b7b) == 0, "two fresh processes with GOO_SEED=7 print the same histogram");
        goo_check(strcmp(b7a, b8) != 0, "GOO_SEED=8 prints a different histogram");
        int n7 = parse_hist(b7a, i7, c7, 4);
        int n7b = parse_hist(b7b, i7b, c7b, 4);
        int n8 = parse_hist(b8, i8, c8, 4);
        goo_check(n7 == 2 && n7b == 2 && n8 == 2, "each histogram has two outcomes");
        if (n7 == 2 && n8 == 2) {
            const double tol = 4.0 * sqrt(250.0);
            goo_check(i7[0] == 0 && i7[1] == 3 && i8[0] == 0 && i8[1] == 3, "the outcomes are 0 and 3");
            goo_check(c7[0] + c7[1] == 1000 && c8[0] + c8[1] == 1000, "the counts sum to 1000");
            goo_check(fabs((double)c7[0] - 500.0) <= tol && fabs((double)c8[0] - 500.0) <= tol,
                      "the count of 0 is within 500 +- 4*sqrt(250)");
            // GOLDEN: the counts that seed 7 gives. A change of the draw
            // function shows up here.
            char gold[96];
            snprintf(gold, sizeof gold, "seed 7 golden (got %lld, %lld)", c7[0], c7[1]);
            goo_check(c7[0] == GOLDEN_SEED7_C0 && c7[1] == GOLDEN_SEED7_C3, gold);
        }
    }

    goo_check_row(4, "refusals");
    expect_refusal(child_new0, "qubit count 0", "new(0)");
    expect_refusal(child_new21, "qubit count 21", "new(21)");
    expect_refusal(child_qubit2, "qubit 2 ", "gate on qubit 2 of 2");
    expect_refusal(child_cx11, "qubit 1 twice", "CX(1,1)");
    expect_refusal(child_op11, "op 11", "op 11");
    expect_refusal(child_shots0, "shot count 0", "sample(h, 0)");

    goo_check_row(5, "phases_and_bit_order");
    {
        const double pi = 3.14159265358979323846;
        const double t = 0.7;
        int64_t h;
        // Bit order: qubit 1 is bit 1, so X on qubit 1 of 2 gives index 2.
        h = goo_qsim_new(2);
        goo_qsim_gate(h, GOO_QSIM_OP_X, 1, 0, 0);
        goo_check(near(goo_qsim_prob(h, 2), 1.0), "X on qubit 1 gives basis index 2");
        goo_qsim_free(h);

        // H|0> = |+>. S S = Z sends |+> to |->, and H sends |-> to |1>.
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_S, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_S, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_check(near(goo_qsim_prob(h, 1), 1.0), "H S S H gives |1>");
        goo_qsim_free(h);
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_SDG, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_SDG, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_check(near(goo_qsim_prob(h, 1), 1.0), "H SDG SDG H gives |1>");
        goo_qsim_free(h);
        // S SDG = I, so H S SDG H returns to |0>.
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_S, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_SDG, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_check(near(goo_qsim_prob(h, 0), 1.0), "H S SDG H gives |0>");
        goo_qsim_free(h);

        // Z directly. H gives |+>, Z gives |->, and H gives |1>: prob(1) = 1.
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_Z, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_check(near(goo_qsim_prob(h, 1), 1.0), "H Z H gives |1>");
        goo_qsim_free(h);

        // The sign of RY. RY(t)|0> = (c, s), with c = cos(t/2) and
        // s = sin(t/2). H gives amplitudes (c + s)/sqrt2 and (c - s)/sqrt2, so
        // prob(0) = (1 + sin t)/2 and prob(1) = (1 - sin t)/2. RY(-t) gives
        // (c, -s), and the two values swap.
        for (int k = 0; k < 2; k++) {
            double angle = (k == 0) ? t : -t;
            double p0 = (k == 0) ? (1.0 + sin(t)) / 2.0 : (1.0 - sin(t)) / 2.0;
            h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_RY, 0, 0, angle);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
            goo_check(near(goo_qsim_prob(h, 0), p0) && near(goo_qsim_prob(h, 1), 1.0 - p0),
                      k == 0 ? "RY(+t) sign" : "RY(-t) sign");
            goo_qsim_free(h);
        }

        // The sign of S. H gives (|0> + |1>)/sqrt2. A phase e^{i phi} on |1>
        // and then RX(pi/2) give prob(1) = (1 - sin phi)/2. S has phi = +pi/2
        // so prob(1) = 0, and SDG has phi = -pi/2 so prob(1) = 1.
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_S, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, pi / 2);
        goo_check(near(goo_qsim_prob(h, 1), 0.0), "H S RX(pi/2): prob(1) = 0");
        goo_qsim_free(h);
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_SDG, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, pi / 2);
        goo_check(near(goo_qsim_prob(h, 1), 1.0), "H SDG RX(pi/2): prob(1) = 1");
        goo_qsim_free(h);

        // The sign of RZ. RZ(t) on |+> gives the relative phase e^{i t}, so
        // with RX(pi/2) after it, prob(1) = (1 - sin t)/2. For -t the value
        // is (1 + sin t)/2, which differs for t = 0.7.
        for (int k = 0; k < 2; k++) {
            double angle = (k == 0) ? t : -t;
            double want = (k == 0) ? (1.0 - sin(t)) / 2.0 : (1.0 + sin(t)) / 2.0;
            h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
            goo_qsim_gate(h, GOO_QSIM_OP_RZ, 0, 0, angle);
            goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, pi / 2);
            goo_check(near(goo_qsim_prob(h, 1), want), k == 0 ? "RZ(+t) phase sign" : "RZ(-t) phase sign");
            goo_qsim_free(h);
        }

        // The sign of RX. RX(t)|0> = (c, -i s), with c = cos(t/2) and
        // s = sin(t/2). S gives (c, s). H then gives prob(1) = (c - s)^2 / 2
        // = (1 - sin t)/2. With RX(-t) the state is (c, -s) and the value is
        // (1 + sin t)/2.
        for (int k = 0; k < 2; k++) {
            double angle = (k == 0) ? t : -t;
            double want = (k == 0) ? (1.0 - sin(t)) / 2.0 : (1.0 + sin(t)) / 2.0;
            h = goo_qsim_new(1);
            goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, angle);
            goo_qsim_gate(h, GOO_QSIM_OP_S, 0, 0, 0);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
            goo_check(near(goo_qsim_prob(h, 1), want), k == 0 ? "RX(+t) phase sign" : "RX(-t) phase sign");
            goo_qsim_free(h);
        }

        // Y. A flipped sign of the whole matrix is a global phase that no
        // probability can see, so the test uses a sign error in ONE imaginary
        // part, which makes the matrix -iX. RX(pi/2)|0> = (1, -i)/sqrt2.
        // Y gives (-i * -i, i)/sqrt2 = (-1, i)/sqrt2, and RX(pi/2) gives
        // amp1 = (-i * -1 + i)/2 = i, so prob(1) = 1. The matrix -iX gives
        // (-1, -i)/sqrt2 and amp1 = (i - i)/2 = 0, so prob(1) = 0.
        h = goo_qsim_new(1);
        goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, pi / 2);
        goo_qsim_gate(h, GOO_QSIM_OP_Y, 0, 0, 0);
        goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, pi / 2);
        goo_check(near(goo_qsim_prob(h, 1), 1.0), "RX(pi/2) Y RX(pi/2) gives |1>");
        goo_qsim_free(h);

        // CZ. H on both qubits gives |++>. CZ gives (|00> + |01> + |10> -
        // |11>)/2. H on qubit 1 then leaves (|00> + |11>)/sqrt2, so
        // prob(3) = 0.5. Without CZ, H on qubit 1 returns it to |0>, so
        // prob(3) = 0.
        for (int k = 0; k < 2; k++) {
            h = goo_qsim_new(2);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 0, 0, 0);
            goo_qsim_gate(h, GOO_QSIM_OP_H, 1, 0, 0);
            if (k == 0) {
                goo_qsim_gate(h, GOO_QSIM_OP_CZ, 0, 1, 0);
            }
            goo_qsim_gate(h, GOO_QSIM_OP_H, 1, 0, 0);
            goo_check(near(goo_qsim_prob(h, 3), k == 0 ? 0.5 : 0.0), k == 0 ? "CZ gives prob(3) = 0.5" : "no CZ gives prob(3) = 0");
            goo_qsim_free(h);
        }

        // CX on a state with imaginary parts. RX(pi/2) on the control gives
        // (|0> - i|1>)/sqrt2, and CX(0,1) gives (|00> - i|11>)/sqrt2. The
        // swap must move the imaginary part: prob(3) = 0.5 and prob(1) = 0.
        h = goo_qsim_new(2);
        goo_qsim_gate(h, GOO_QSIM_OP_RX, 0, 0, pi / 2);
        goo_qsim_gate(h, GOO_QSIM_OP_CX, 0, 1, 0);
        goo_check(near(goo_qsim_prob(h, 3), 0.5) && near(goo_qsim_prob(h, 1), 0.0),
                  "CX moves the imaginary part of the control branch");
        goo_qsim_free(h);
    }

    return goo_check_done("qsim");
}
