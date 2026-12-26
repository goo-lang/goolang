/* src/runtime/sim/sim_fault.c: package testing/fault. A test asks for a value,
 * and the seed of the run selects it. Only libgoo_runtime_sim.a has this file,
 * and the compiler refuses the import without --sim. */

#include <stdint.h>
#include <stdio.h>

#include "runtime.h"
#include "sim.h"

#define PANIC_BYTES 96U

/* The values of this run so far. */
static uint64_t g_draws;

/* A value from low to high, the two included. In one of two calls it is low,
 * low+1, high-1 or high, because a defect is more frequent at a limit. */
int64_t goo_fault_int(int64_t low, int64_t high) {
    if (low > high) {
        char message[PANIC_BYTES];
        (void)snprintf(message, sizeof(message), "fault.Int: low %lld is greater than high %lld",
                       (long long)low, (long long)high);
        goo_panic(message);
    }
    /* Two draws in each call, so the schedule of a seed does not depend on the
     * limits. The unsigned difference holds the full 64-bit range. */
    const uint64_t kind = sim_random_u64();
    const uint64_t pick = sim_random_u64();
    const uint64_t span = (uint64_t)high - (uint64_t)low;
    uint64_t offset;
    if ((kind >> 63) != 0U) {
        const uint64_t next = (span == 0U) ? 0U : 1U;
        const uint64_t at_limit[4] = {0U, next, span - next, span};
        offset = at_limit[pick >> 62];
    } else if (span == UINT64_MAX) {
        offset = pick;
    } else {
        /* The remainder favours the low values of a range near 2^63 wide. A test
         * needs variety here and not a uniform distribution. */
        offset = pick % (span + 1U);
    }
    const int64_t value = (int64_t)((uint64_t)low + offset);
    g_draws++;
    /* The report of a failed seed reads the value and its number. */
    sim_trace_event("fault_int", (uint64_t)value, g_draws);
    return value;
}
