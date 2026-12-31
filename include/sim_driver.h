#ifndef GOO_SIM_DRIVER_H
#define GOO_SIM_DRIVER_H

// The driver side of --sim: running a linked binary under one seed, naming the
// verdict, and `goo test --sim --seeds N`. The runtime side is
// src/runtime/sim/sim_main.c, which reads the GOO_SIM_* variables set here.

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <stdint.h>

typedef struct {
    uint64_t seeds;            // how many seeds, from first_seed up
    uint64_t first_seed;
    const char* trace_dir;     // the traces go to <trace_dir>/<seed>.trace
    int workers;
    const char* replay_hint_dir;  // the package argument, as given, for the replay line
    const char* faults;        // the value of --fault, or NULL
    bool expect_deadlock;      // a seed succeeds when it ends `deadlock`, not `pass`
    const char* const* tests;  // the names of the tests, in the order in which they run
    size_t test_count;
    uint64_t stop_at;          // the value of --power-cut-at, or 0
    bool allow_extern;         // the binary needed --sim-allow-extern: for the replay line
} SimDriverOptions;

// The exit code of the `deadlock` verdict (SIM_DEADLOCK in src/runtime/sim/sim.h).
#define SIM_EXIT_DEADLOCK 10

// The name of a simulator verdict code. 0 is "pass". A code above 128 is a
// signal and reads "crash-<n>". Any other code is the program's own exit: 2 is
// a panic or os.Exit(2), never a deadlock.
// `buf` holds the name of a code that has no static string.
const char* sim_verdict_name(int code, char* buf, size_t buf_size);

// Set the simulator's variables in the CURRENT process, for a child before exec. It is
// the only start of the program, so the variables of the starts are removed.
// `faults` is the value of --fault. NULL removes a GOO_SIM_FAULTS of the shell,
// because the replay line would not have it.
void sim_child_env(uint64_t seed, const char* trace_dir, int workers, const char* faults);

// Write `text` to `out` so that a POSIX shell reads it back as ONE word with
// the same bytes: bare when every byte is safe, else in single quotes with each
// embedded ' written as '\''. An empty text is ''. The replay lines of
// `goo run --sim` and `goo test --sim` use it, so a pasted line runs the same
// program (a path with a space, an argument with a quote).
void sim_shell_quote(FILE* out, const char* text);

// waitpid(pid, status, 0), called once: goo installs no signal handler, so
// no signal interrupts it. Returns the pid, or -1 with the errno of
// waitpid for any other error.
pid_t sim_wait_child(pid_t pid, int* status);

// The exit code of a waitpid status: the exit status, or 128 plus the signal,
// or 127 for any other status. `goo run` uses the same rule.
int sim_status_code(int status);

// Make `dir` (one level). True when it exists afterwards. On false, `err` is
// the message for a `goo: error:` line.
bool sim_ensure_dir(const char* dir, const char** err);

// The argv[0] of a simulated program, the same on every machine. The caller
// frees it. A directory gives its last path element, or "pkg" for ".".
char* sim_argv0(const char* input, bool is_dir);

// Write what the simulated network did in the run of the trace file: the faults of
// --fault, the messages that were lost, and the sockets that wait at the end. Each line starts with
// `prefix`. A run with neither writes nothing. For a verdict that says that the
// program did not end (sim_verdict_is_hang), and for each failure under --fault.
void sim_print_network_report(FILE* out, const char* prefix, const char* trace_path);

// The trace file of a run with one start: `<trace_dir>/<seed>.trace`.
void sim_trace_path(char* out, size_t size, const char* trace_dir, uint64_t seed);

// deadlock, step-limit or time-limit: the program did not end by itself.
bool sim_verdict_is_hang(int code);

// Run the binary once for every seed. Returns goo's exit code: 0 all pass,
// 1 a seed failed, 14 a replay differed, 2 the driver failed.
int sim_driver_run_seeds(const char* binary, const SimDriverOptions* opt);

#endif
