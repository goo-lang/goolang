/* src/runtime/sim/sim_overflow.c — the failure path of --check=overflow.
 *
 * Compiled code tests each integer + - * and calls here when the result does
 * not fit its type. It is a file of its own, in the sim archive only: the
 * option needs --sim, so no production binary can name the function. */
#include "sim.h"

#include <inttypes.h>
#include <stdio.h>

/* For the trace header, which names the operation as a word. */
static const char* op_name(int32_t op) {
    switch (op) {
    case '+': return "add";
    case '-': return "sub";
    case '*': return "mul";
    default:  break;
    }
    return "unknown";
}

void goo_overflow_fail(const char* where, int32_t op, uint64_t left, uint64_t right,
                       const char* type, int32_t is_signed) {
    GOO_ASSERT(where != nullptr);
    GOO_ASSERT(type != nullptr);
    /* The program's output comes first when both streams go to one file. A
     * failed flush is reported by sim_exit_with, which flushes again. */
    (void)fflush(stdout);
    /* The operands arrive extended to 64 bits by their own sign, so the two
     * forms print the value that the program held.
     * A lost line must not change the verdict, so the results are ignored:
     * the exit code and the trace header still name the overflow. */
    if (is_signed != 0) {
        (void)fprintf(stderr, "overflow: %s: %" PRId64 " %c %" PRId64 " does not fit %s\n",
                      where, (int64_t)left, (int)op, (int64_t)right, type);
    } else {
        (void)fprintf(stderr, "overflow: %s: %" PRIu64 " %c %" PRIu64 " does not fit %s\n",
                      where, left, (int)op, right, type);
    }
    sim_exit_with(SIM_OVERFLOW, op_name(op));
}
