// Runs the program that the compiler made, also in the simulator.

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "diagnostic.h"
#include "sim_driver.h"
#include "src/compiler/goo_internal.h"

#define SIM_DEFAULT_TRACE_DIR "./goo-sim-traces"

// P5.1: run the compiled program via fork/execv — no shell, so paths with
// spaces/metacharacters are safe, and execv resolves the path against the
// cwd directly (absolute and relative both work, no "./" prefix needed).
// Returns the child's exit code; 128+signal if it was killed (the shell
// convention, so `goo -r` composes with scripts); 127 if it could not be
// executed at all (reported on stderr — never a silent success).
int driver_run_program(const char* path, char** args, int arg_count, bool verbose) {
    if (verbose) {
        printf("\nRunning %s...\n", path);
        printf("================\n");
    }

    // argv[0] is the binary path (Go's `go run` does the same with its temp
    // binary); the forwarded args follow.
    char** child_argv = malloc(((size_t)arg_count + 2) * sizeof(char*));
    if (!child_argv) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Out of memory");
        return 127;
    }
    child_argv[0] = (char*)path;
    for (int i = 0; i < arg_count; i++) {
        child_argv[i + 1] = args[i];
    }
    child_argv[arg_count + 1] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot fork to run %s: %s", path, strerror(errno));
        free(child_argv);
        return 127;
    }
    if (pid == 0) {
        execv(path, child_argv);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot execute %s: %s", path, strerror(errno));
        _exit(127);
    }
    free(child_argv);

    int status = 0;
    if (sim_wait_child(pid, &status) < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "waitpid failed for %s: %s", path, strerror(errno));
        return 127;
    }

    const int exit_code = sim_status_code(status);

    if (verbose) {
        printf("================\n");
        printf("Exit code: %d\n", exit_code);
    }
    return exit_code;
}

// The replay line of a failed `goo run --sim`. Pasted into a shell it runs the
// same program: it keeps the trace directory the user set and the program
// arguments, and sim_shell_quote protects a path or an argument that a shell
// would split. The default trace directory is left out, as the default is what
// a replay uses.
static void print_sim_replay_line(const CompilerOptions* options, const char* verdict) {
    fprintf(stderr, "goo: sim: seed %llu ended %s%s; replay: goo run --sim --seed=%llu --sim-workers=%d",
            (unsigned long long)options->sim_seed, verdict,
            options->sim_expect_deadlock ? ", want deadlock" : "",
            (unsigned long long)options->sim_seed, options->sim_workers);
    if (options->sim_faults != NULL) {
        fprintf(stderr, " --fault=%s", options->sim_faults);
    }
    if (options->sim_expect_deadlock) {
        fputs(" --expect=deadlock", stderr);
    }
    if (options->sim_allow_extern) {
        fputs(" --sim-allow-extern", stderr);
    }
    if (options->sim_trace_dir != NULL) {
        fputs(" --trace-dir=", stderr);
        sim_shell_quote(stderr, options->sim_trace_dir);
    }
    fputc(' ', stderr);
    sim_shell_quote(stderr, options->input_file);
    if (options->run_arg_count > 0) {
        fputs(" --", stderr);
        for (int i = 0; i < options->run_arg_count; i++) {
            fputc(' ', stderr);
            sim_shell_quote(stderr, options->run_args[i]);
        }
    }
    fputc('\n', stderr);
}

// `goo run --sim`: run the linked binary once with the seed in the CHILD's
// environment only. goo's exit code is the program's, which is the simulator's
// verdict code (0 is a pass). A non-pass adds one stderr line, after the
// program's output, that holds the command which replays the run. With
// --expect=deadlock a deadlock returns 0, and a pass returns 1.
int run_sim_program(const CompilerOptions* options) {
    const char* trace_dir = options->sim_trace_dir ? options->sim_trace_dir : SIM_DEFAULT_TRACE_DIR;
    const char* mkdir_err = NULL;
    if (!sim_ensure_dir(trace_dir, &mkdir_err)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--trace-dir: cannot create '%s': %s",
                  trace_dir, mkdir_err);
        return 1;
    }

    // argv[0] is the name `goo build` gives the binary, not the random name of
    // the temporary file, so that a seed means the same run on every machine.
    char* name = sim_argv0(options->input_file, options->input_is_dir);
    char** child_argv = calloc((size_t)options->run_arg_count + 2U, sizeof(char*));
    if (child_argv == NULL) {
        free(name);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "Out of memory");
        return 127;
    }
    child_argv[0] = name;
    for (int i = 0; i < options->run_arg_count; i++) {
        child_argv[i + 1] = options->run_args[i];
    }

    // The compiler's own buffered output goes first, as in driver_run_program.
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot fork to run %s: %s",
                  options->output_file, strerror(errno));
        free(child_argv);
        free(name);
        return 127;
    }
    if (pid == 0) {
        sim_child_env(options->sim_seed, trace_dir, options->sim_workers, options->sim_faults);
        execv(options->output_file, child_argv);
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "cannot execute %s: %s",
                  options->output_file, strerror(errno));
        _exit(127);
    }
    free(child_argv);
    free(name);

    int status = 0;
    if (sim_wait_child(pid, &status) < 0) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "waitpid failed for %s: %s",
                  options->output_file, strerror(errno));
        return 127;
    }
    const int code = sim_status_code(status);
    if (options->sim_expect_deadlock && (code == SIM_EXIT_DEADLOCK)) {
        fprintf(stderr, "goo: sim: seed %llu ended deadlock, as expected\n",
                (unsigned long long)options->sim_seed);
        return 0;
    }
    if (sim_verdict_is_hang(code) || ((code != 0) && (options->sim_faults != NULL))) {
        char trace[SIM_TRACE_DIR_MAX + 32U];
        sim_trace_path(trace, sizeof(trace), trace_dir, options->sim_seed);
        sim_print_network_report(stderr, "goo: sim: ", trace);
    }
    if ((code != 0) || options->sim_expect_deadlock) {
        char name_buf[32];
        print_sim_replay_line(options, sim_verdict_name(code, name_buf, sizeof(name_buf)));
    }
    return ((code == 0) && options->sim_expect_deadlock) ? 1 : code;
}

// `goo test --sim`: run the linked test binary once for every seed.
int run_sim_tests(const CompilerOptions* options) {
    const SimDriverOptions driver = {
        .seeds = options->sim_seeds,
        .first_seed = options->sim_first_seed,
        .trace_dir = options->sim_trace_dir ? options->sim_trace_dir : SIM_DEFAULT_TRACE_DIR,
        .workers = options->sim_workers,
        .replay_hint_dir = options->input_file,
        .faults = options->sim_faults,
        .expect_deadlock = options->sim_expect_deadlock,
        .tests = (const char* const*)options->tests.names,
        .test_count = options->tests.count,
        .stop_at = options->sim_stop_at,
        .allow_extern = options->sim_allow_extern,
    };
    return sim_driver_run_seeds(options->output_file, &driver);
}
