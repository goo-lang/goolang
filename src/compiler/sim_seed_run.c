// The processes of one seed. See include/sim_seed_run.h.

#include "sim_seed_run.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "diagnostic.h"
#include "sim_faults.h"

static const Position kNoPos = {0};

#define NUMBER_BYTES 32U
#define NAME_BYTES 64U

// The variables of a program that a stop ends and that starts again. sim_main.c and
// testing.c read them.
typedef struct {
    char disk[SIM_PATH_BYTES];
    char name[NAME_BYTES];     // the part of the name of the trace file
    size_t test;               // from 1
    unsigned start;            // from 1
    uint64_t stop_at;
} Start;

bool sim_faults_stop(const char* faults) {
    uint32_t set = 0;
    return (faults != NULL) && sim_faults_parse(faults, &set) && ((set & SIM_STOP_FAULTS) != 0U);
}

void sim_trace_path(char* out, size_t size, const char* trace_dir, uint64_t seed) {
    snprintf(out, size, "%s/%llu.trace", trace_dir, (unsigned long long)seed);
}

static void set_number(const char* name, uint64_t value) {
    char number[NUMBER_BYTES];
    snprintf(number, sizeof(number), "%llu", (unsigned long long)value);
    setenv(name, number, 1);
}

void sim_child_env(uint64_t seed, const char* trace_dir, int workers, const char* faults) {
    set_number("GOO_SIM_SEED", seed);
    setenv("GOO_SIM_TRACE_DIR", trace_dir, 1);
    set_number("GOO_SIM_WORKERS", (uint64_t)workers);
    if (faults != NULL) {
        setenv("GOO_SIM_FAULTS", faults, 1);
    } else {
        unsetenv("GOO_SIM_FAULTS");
    }
    static const char* const of_a_start[] = {
        "GOO_SIM_DISK", "GOO_SIM_START", "GOO_SIM_START_NAME", "GOO_SIM_STOP_AT", "GOO_SIM_TEST",
    };
    for (size_t i = 0; i < (sizeof(of_a_start) / sizeof(of_a_start[0])); i++) { unsetenv(of_a_start[i]); }
}

static void set_start(const Start* start) {
    setenv("GOO_SIM_DISK", start->disk, 1);
    setenv("GOO_SIM_START_NAME", start->name, 1);
    set_number("GOO_SIM_START", (uint64_t)start->start - 1U);
    set_number("GOO_SIM_STOP_AT", start->stop_at);
    set_number("GOO_SIM_TEST", start->test);
}

static bool run_failure(const char* what, const char* binary) {
    diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s %s: %s", what, binary, strerror(errno));
    return false;
}

// Runs the binary one time. A `quiet` run sends its output to /dev/null (the replay of a
// failed seed, whose output is the first run's again). False: the driver failed.
static bool run_process(const char* binary, char* argv0, uint64_t seed, const char* trace_dir,
                        const SimDriverOptions* opt, bool quiet, const Start* start, int* code) {
    fflush(stdout);
    fflush(stderr);
    const pid_t pid = fork();
    if (pid < 0) { return run_failure("cannot fork to run", binary); }
    if (pid == 0) {
        if (quiet && ((freopen("/dev/null", "w", stdout) == NULL) ||
                      (freopen("/dev/null", "w", stderr) == NULL))) {
            _exit(127);
        }
        sim_child_env(seed, trace_dir, opt->workers, opt->faults);
        if (start != NULL) { set_start(start); }
        // The test binary prints its own `ok` and `FAIL`; the driver prints
        // one of them after the summary instead.
        setenv("GOO_TEST_QUIET", "1", 1);
        char* child_argv[2] = {argv0, NULL};
        execv(binary, child_argv);
        _exit(127);
    }
    int status = 0;
    if (sim_wait_child(pid, &status) < 0) { return run_failure("waitpid failed for", binary); }
    *code = sim_status_code(status);
    return true;
}

// ---- a test that a stop ends, and its next start ---------------------------

static bool ends_with(const char* text, const char* end) {
    const size_t n = strlen(text);
    const size_t m = strlen(end);
    return (n >= m) && (strcmp(&text[n - m], end) == 0);
}

// Takes the report of a stop from the disk that it left. False when there is none: the
// program itself ended with that code.
static bool take_report(SimSeedRun* run, const char* disk) {
    FILE* f = fopen(disk, "rb");
    if (f == NULL) { return false; }
    char line[1024];
    char confirmed[NUMBER_BYTES];
    const bool read = (fgets(line, (int)sizeof(line), f) != NULL) && (fgets(confirmed, (int)sizeof(confirmed), f) != NULL);
    fclose(f);
    if (!read) { return false; }
    char* const end = strchr(line, '\n');
    if (end != NULL) { *end = '\0'; }
    if (strncmp(line, SIM_POWER_CUT_WORDS, sizeof(SIM_POWER_CUT_WORDS) - 1U) != 0) {
        run->kills++;
    } else {
        run->power_cuts++;
        if (!ends_with(line, SIM_NO_LOSS_WORDS)) { run->cuts_with_loss++; }
        if (strcmp(confirmed, "0\n") != 0) { run->cuts_confirmed++; }
    }
    const size_t used = strlen(run->stops);
    snprintf(&run->stops[used], sizeof(run->stops) - used, "      %s\n", line);
    return true;
}

// Runs one test until no stop ends it. False: the driver failed.
static bool run_starts(SimSeedRun* run, const char* binary, char* argv0, uint64_t seed,
                       const char* trace_dir, const SimDriverOptions* opt, bool quiet, size_t test) {
    static Start start;
    start.test = test;
    start.stop_at = opt->stop_at;
    snprintf(start.disk, sizeof(start.disk), "%s/%llu.disk", trace_dir, (unsigned long long)seed);
    run->stops[0] = '\0';
    for (start.start = 1; start.start <= SIM_STARTS_MAX; start.start++) {
        run->start = start.start;
        snprintf(start.name, sizeof(start.name), "test%zu.start%u", start.test, start.start);
        snprintf(run->trace, sizeof(run->trace), "%s/%llu.%s.trace", trace_dir, (unsigned long long)seed, start.name);
        (void)unlink(run->trace);
        if (!run_process(binary, argv0, seed, trace_dir, opt, quiet, &start, &run->code)) { return false; }
        if ((run->code != SIM_STOPPED_CODE) || !take_report(run, start.disk)) { break; }
    }
    (void)unlink(start.disk);
    return true;
}

void sim_seed_run(SimSeedRun* run, const char* binary, char* argv0, uint64_t seed,
                  const char* trace_dir, const SimDriverOptions* opt, bool quiet) {
    memset(run, 0, sizeof(*run));
    if (!sim_faults_stop(opt->faults)) {
        sim_trace_path(run->trace, sizeof(run->trace), trace_dir, seed);
        (void)unlink(run->trace);
        run->failed = !run_process(binary, argv0, seed, trace_dir, opt, quiet, NULL, &run->code);
        return;
    }
    for (size_t i = 0; (i < opt->test_count) && (run->code == 0) && !run->failed; i++) {
        run->test = opt->tests[i];
        run->failed = !run_starts(run, binary, argv0, seed, trace_dir, opt, quiet, i + 1U);
    }
}
