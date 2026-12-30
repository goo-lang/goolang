#ifndef GOO_SIM_SEED_RUN_H
#define GOO_SIM_SEED_RUN_H

// One seed of `goo test --sim`. Without --fault=kill and --fault=power-cut it is one
// process for all tests. With one of them, each test gets its own disk and its own
// process, and the test starts again on the disk that a stop leaves.

#include "sim_driver.h"

#define SIM_REPORT_BYTES 4096U
#define SIM_PATH_BYTES 4096U

typedef struct {
    bool failed;               // the driver could not run it, and it said so
    int code;                  // of the last process: the exit code, or 128 + signal
    char trace[SIM_PATH_BYTES];// of the last process
    const char* test;          // the test of the last process, or NULL: all tests
    unsigned start;            // of that test, from 1
    char stops[SIM_REPORT_BYTES];   // a line for each stop of that test
    uint64_t power_cuts;       // of all tests
    uint64_t cuts_with_loss;   // the power cuts that lost a change
    uint64_t cuts_confirmed;   // the power cuts after a crash.Confirm of the test
    uint64_t kills;
} SimSeedRun;

// `faults` is the value of --fault, or NULL. True when it has `kill` or `power-cut`.
bool sim_faults_stop(const char* faults);

// The traces and the disks go to `trace_dir`. A `quiet` run writes no output.
void sim_seed_run(SimSeedRun* run, const char* binary, char* argv0, uint64_t seed,
                  const char* trace_dir, const SimDriverOptions* opt, bool quiet);

#endif
