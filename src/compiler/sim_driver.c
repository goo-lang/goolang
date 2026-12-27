// The driver side of --sim. See include/sim_driver.h.

#include "sim_driver.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "diagnostic.h"
#include "lexer.h"   // Position

static const Position kNoPos = {0};

// Order of the summary line. A name that is in none of the classes below
// (limit-<name>, crash-<n>) takes the class of its prefix.
static const char* const kVerdictOrder[] = {
    "pass", "deadlock", "invariant", "step-limit", "time-limit", "replay-mismatch",
    "overflow",
};
#define VERDICT_ORDER_N (sizeof(kVerdictOrder) / sizeof(kVerdictOrder[0]))
#define RANK_LIMIT   (VERDICT_ORDER_N)
#define RANK_PROGRAM (VERDICT_ORDER_N + 1U)
#define RANK_CRASH   (VERDICT_ORDER_N + 2U)

#define PATH_BYTES 4096U
#define VERDICT_NAME_MAX 48U
#define MAX_KINDS 64U
#define EXIT_STEP_LIMIT 12
#define EXIT_TIME_LIMIT 13
#define EXIT_REPLAY_MISMATCH 14
#define EXIT_DRIVER_FAILURE 2
#define EXIT_SIM_LIMIT 15
#define EXIT_OVERFLOW 16

const char* sim_verdict_name(int code, char* buf, size_t buf_size) {
    switch (code) {
    case 0:  return "pass";
    case SIM_EXIT_DEADLOCK: return "deadlock";
    case 11: return "invariant";
    case EXIT_STEP_LIMIT: return "step-limit";
    case EXIT_TIME_LIMIT: return "time-limit";
    case 14: return "replay-mismatch";
    case 15: return "limit-unnamed";
    case EXIT_OVERFLOW: return "overflow";
    default: break;
    }
    if (code > 128) {
        snprintf(buf, buf_size, "crash-%d", code);
        return buf;
    }
    return "program-exit";
}

bool sim_verdict_is_hang(int code) {
    return (code == SIM_EXIT_DEADLOCK) || (code == EXIT_STEP_LIMIT) || (code == EXIT_TIME_LIMIT);
}

void sim_child_env(uint64_t seed, const char* trace_dir, int workers, const char* faults) {
    char number[32];
    snprintf(number, sizeof(number), "%llu", (unsigned long long)seed);
    setenv("GOO_SIM_SEED", number, 1);
    setenv("GOO_SIM_TRACE_DIR", trace_dir, 1);
    snprintf(number, sizeof(number), "%d", workers);
    setenv("GOO_SIM_WORKERS", number, 1);
    if (faults != NULL) {
        setenv("GOO_SIM_FAULTS", faults, 1);
    } else {
        unsetenv("GOO_SIM_FAULTS");
    }
}

bool sim_ensure_dir(const char* dir, const char** err) {
    // One level only: a deeper path is the user's to create. A directory that
    // exists already is fine, so the test is stat, not the errno of mkdir. The
    // mode 0x1ED is 0755, written in hex because MISRA 7.1 forbids octal.
    if (mkdir(dir, 0x1EDU) == 0) { return true; }
    const int mkdir_errno = errno;
    struct stat existing;
    if ((stat(dir, &existing) == 0) && S_ISDIR(existing.st_mode)) { return true; }
    *err = strerror(mkdir_errno);
    return false;
}

char* sim_argv0(const char* input, bool is_dir) {
    if (is_dir) {
        size_t len = strlen(input);
        while ((len > 0U) && (input[len - 1U] == '/')) { len--; }
        size_t start = len;
        while ((start > 0U) && (input[start - 1U] != '/')) { start--; }
        const size_t n = len - start;
        const bool dots = ((n == 1U) && (input[start] == '.')) ||
                          ((n == 2U) && (input[start] == '.') && (input[start + 1U] == '.'));
        if ((n == 0U) || dots) { return xstrdup("pkg"); }
        char* name = xmalloc(n + 1U);
        memcpy(name, input + start, n);
        name[n] = '\0';
        return name;
    }
    const char* slash = strrchr(input, '/');
    char* name = xstrdup((slash != NULL) && (slash[1] != '\0') ? slash + 1 : input);
    char* dot = strrchr(name, '.');
    if ((dot != NULL) && ((strcmp(dot, ".goo") == 0) || (strcmp(dot, ".go") == 0))) { *dot = '\0'; }
    return name;
}

// ---- shell words and waiting ---------------------------------------------

// The bytes that a POSIX shell reads as part of a plain word.
static const char kShellSafe[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-=,:+@%";

static bool shell_byte_is_safe(char c) {
    return (c != '\0') && (strchr(kShellSafe, c) != NULL);
}

void sim_shell_quote(FILE* out, const char* text) {
    GOO_ASSERT(out != NULL);
    GOO_ASSERT(text != NULL);
    bool bare = (text[0] != '\0');
    for (const char* p = text; bare && (*p != '\0'); p++) {
        bare = shell_byte_is_safe(*p);
    }
    if (bare) {
        fputs(text, out);
        return;
    }
    fputc('\'', out);
    for (const char* p = text; *p != '\0'; p++) {
        if (*p == '\'') {
            fputs("'\\''", out);
        } else {
            fputc(*p, out);
        }
    }
    fputc('\'', out);
}

// One waitpid, with no retry on EINTR: goo installs no signal handler, so a
// signal cannot interrupt the wait and return. A retry needs an EINTR test,
// which adds a cppcheck misra-config finding (EINTR is unknown to its
// configuration) that the baseline does not hold yet; that is an open
// follow-up for the owner, not something to hide behind another test.
pid_t sim_wait_child(pid_t pid, int* status) {
    GOO_ASSERT(status != NULL);
    return waitpid(pid, status, 0);
}

int sim_status_code(int status) {
    if (WIFEXITED(status)) { return WEXITSTATUS(status); }
    if (WIFSIGNALED(status)) { return 128 + WTERMSIG(status); }
    return 127;
}

// ---- one run -------------------------------------------------------------

typedef struct {
    int code;      // the exit code, or 128 + signal
    bool failed;   // a driver failure: fork or waitpid
} RunResult;

static void run_failure(const char* what, const char* binary) {
    diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "%s %s: %s", what, binary, strerror(errno));
}

// Run the binary under one seed. A `quiet` run sends its output to /dev/null
// (the replay of a failed seed, whose output is the first run's again).
static RunResult run_one(const char* binary, char* argv0, uint64_t seed,
                         const char* trace_dir, const SimDriverOptions* opt, bool quiet) {
    RunResult res = {0, false};
    fflush(stdout);
    fflush(stderr);
    const pid_t pid = fork();
    if (pid < 0) {
        run_failure("cannot fork to run", binary);
        res.failed = true;
        return res;
    }
    if (pid == 0) {
        if (quiet && ((freopen("/dev/null", "w", stdout) == NULL) ||
                      (freopen("/dev/null", "w", stderr) == NULL))) {
            _exit(127);
        }
        sim_child_env(seed, trace_dir, opt->workers, opt->faults);
        // The test binary prints its own `ok` and `FAIL`; the driver prints
        // one of them after the summary instead.
        setenv("GOO_TEST_QUIET", "1", 1);
        char* child_argv[2] = {argv0, NULL};
        execv(binary, child_argv);
        _exit(127);
    }
    int status = 0;
    if (sim_wait_child(pid, &status) < 0) {
        run_failure("waitpid failed for", binary);
        res.failed = true;
        return res;
    }
    res.code = sim_status_code(status);
    return res;
}

// ---- traces --------------------------------------------------------------

typedef struct {
    char* data;
    size_t len;
    bool present;
} Trace;

static void trace_path(char* out, size_t size, const char* dir, uint64_t seed) {
    snprintf(out, size, "%s/%llu.trace", dir, (unsigned long long)seed);
}

// Read a whole file. `present` is false when it cannot be opened, which is a
// result and not an error: a seed that crashes early writes no trace.
static bool trace_read(const char* path, Trace* out) {
    out->data = NULL;
    out->len = 0;
    out->present = false;
    FILE* f = fopen(path, "rb");
    if (f == NULL) { return true; }
    size_t cap = 4096;
    char* buf = malloc(cap);
    bool ok = (buf != NULL);
    while (ok) {
        if (out->len == cap) {
            char* grown = realloc(buf, cap * 2U);
            if (grown == NULL) { ok = false; break; }
            buf = grown;
            cap *= 2U;
        }
        const size_t want = cap - out->len;
        const size_t got = fread(buf + out->len, 1, want, f);
        out->len += got;
        if (got < want) {
            ok = (ferror(f) == 0);
            break;
        }
    }
    fclose(f);
    if (!ok) {
        free(buf);
        out->data = NULL;
        out->len = 0;
        return false;
    }
    out->data = buf;
    out->present = true;
    return true;
}

static void trace_free(Trace* t) {
    free(t->data);
    t->data = NULL;
}

// memcmp is for non-character types under MISRA 21.16, so text compares by hand.
static bool bytes_equal(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}

// The name a limit verdict takes from the trace header: verdict=limit-<name>.
static void limit_name(const Trace* t, char* out, size_t size) {
    snprintf(out, size, "limit-unnamed");
    if (!t->present) { return; }
    size_t hdr_len = 0;
    while ((hdr_len < t->len) && (t->data[hdr_len] != '\n')) { hdr_len++; }
    static const char key[] = " verdict=limit-";
    const size_t key_len = sizeof(key) - 1U;
    for (size_t i = 0; (hdr_len >= key_len) && (i <= hdr_len - key_len); i++) {
        if (!bytes_equal(t->data + i, key, key_len)) { continue; }
        size_t j = i + key_len;
        size_t n = 0;
        while ((j < hdr_len) && (t->data[j] != ' ') && (n + 7U < size)) {
            out[6U + n] = t->data[j];
            n++;
            j++;
        }
        if (n > 0U) {
            memcpy(out, "limit-", 6U);
            out[6U + n] = '\0';
        }
        return;
    }
}

// ---- the summary ---------------------------------------------------------

typedef struct {
    char name[VERDICT_NAME_MAX];
    unsigned rank;
    uint64_t count;
} Kind;

typedef struct {
    Kind kinds[MAX_KINDS];
    size_t n;
} Tally;

static unsigned verdict_rank(const char* name) {
    for (size_t i = 0; i < VERDICT_ORDER_N; i++) {
        if (strcmp(name, kVerdictOrder[i]) == 0) { return (unsigned)i; }
    }
    if (strncmp(name, "limit-", 6U) == 0) { return (unsigned)RANK_LIMIT; }
    if (strncmp(name, "crash-", 6U) == 0) { return (unsigned)RANK_CRASH; }
    return (unsigned)RANK_PROGRAM;
}

// False when the table is full, which a driver failure reports.
static bool tally_add(Tally* t, const char* name) {
    for (size_t i = 0; i < t->n; i++) {
        if (strcmp(t->kinds[i].name, name) == 0) {
            t->kinds[i].count++;
            return true;
        }
    }
    if (t->n == MAX_KINDS) { return false; }
    Kind* k = &t->kinds[t->n++];
    snprintf(k->name, sizeof(k->name), "%s", name);
    k->rank = verdict_rank(name);
    k->count = 1;
    return true;
}

static void tally_print(const Tally* t, uint64_t seeds) {
    printf("sim: %llu seeds:", (unsigned long long)seeds);
    bool first = true;
    for (unsigned rank = 0; rank <= (unsigned)RANK_CRASH; rank++) {
        // Names within one rank print in name order, so the line is stable.
        const char* last = "";
        for (;;) {
            const Kind* pick = NULL;
            for (size_t i = 0; i < t->n; i++) {
                const Kind* k = &t->kinds[i];
                if ((k->rank != rank) || (strcmp(k->name, last) <= 0)) { continue; }
                if ((pick == NULL) || (strcmp(k->name, pick->name) < 0)) { pick = k; }
            }
            if (pick == NULL) { break; }
            printf("%s %llu %s", first ? "" : ",", (unsigned long long)pick->count, pick->name);
            first = false;
            last = pick->name;
        }
    }
    printf("\n");
}

// ---- the driver ----------------------------------------------------------

// Replay a failed seed into <trace_dir>/replay/ and decide whether the replay
// agrees with the first run: same exit code, byte-identical trace. `agree`
// is false for a mismatch. False return: the driver failed.
static bool replay_agrees(const char* binary, char* argv0, uint64_t seed,
                          const SimDriverOptions* opt, const char* replay_dir,
                          int first_code, bool* agree) {
    char first_path[PATH_BYTES];
    char again_path[PATH_BYTES];
    trace_path(first_path, sizeof(first_path), opt->trace_dir, seed);
    trace_path(again_path, sizeof(again_path), replay_dir, seed);
    (void)unlink(again_path);

    const RunResult again = run_one(binary, argv0, seed, replay_dir, opt, true);
    if (again.failed) { return false; }

    Trace a;
    Trace b;
    const bool read_a = trace_read(first_path, &a);
    const bool read_b = trace_read(again_path, &b);
    bool ok = read_a && read_b;
    if (ok) {
        *agree = (again.code == first_code) && (a.present == b.present) && (a.len == b.len) &&
                 bytes_equal(a.data, b.data, a.len);
    } else {
        run_failure("cannot read a trace of", binary);
    }
    trace_free(&a);
    trace_free(&b);
    return ok;
}

static void print_failed_seed(uint64_t seed, int code, const char* verdict, const SimDriverOptions* opt) {
    printf("sim: seed %llu %s%s\n", (unsigned long long)seed, verdict,
           opt->expect_deadlock ? ", want deadlock" : "");
    const bool network = sim_verdict_is_hang(code) || ((code != 0) && (opt->faults != NULL));
    sim_print_network_report(stdout, "      ", opt->trace_dir, seed, network);
    printf("      replay: goo test --sim --seeds=1 --first-seed=%llu --sim-workers=%d %s%s%s%s%s",
           (unsigned long long)seed, opt->workers,
           (opt->faults != NULL) ? "--fault=" : "", (opt->faults != NULL) ? opt->faults : "",
           (opt->faults != NULL) ? " " : "",
           opt->check_overflow ? "--check=overflow " : "",
           opt->expect_deadlock ? "--expect=deadlock " : "");
    sim_shell_quote(stdout, opt->replay_hint_dir);
    printf("\n");
}

int sim_driver_run_seeds(const char* binary, const SimDriverOptions* opt) {
    char replay_dir[PATH_BYTES];
    if (snprintf(replay_dir, sizeof(replay_dir), "%s/replay", opt->trace_dir) >=
        (int)sizeof(replay_dir)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--trace-dir: '%s' is too long", opt->trace_dir);
        return EXIT_DRIVER_FAILURE;
    }
    const char* err = NULL;
    if (!sim_ensure_dir(opt->trace_dir, &err) || !sim_ensure_dir(replay_dir, &err)) {
        diag_emit(DIAG_ERROR, kNoPos, NULL, NULL, "--trace-dir: cannot create '%s': %s",
                  opt->trace_dir, err);
        return EXIT_DRIVER_FAILURE;
    }

    char* argv0 = sim_argv0(opt->replay_hint_dir, true);
    Tally tally = {.n = 0};
    bool any_fail = false;
    bool any_mismatch = false;
    int result = 0;

    for (uint64_t i = 0; i < opt->seeds; i++) {
        const uint64_t seed = opt->first_seed + i;
        char path[PATH_BYTES];
        trace_path(path, sizeof(path), opt->trace_dir, seed);
        (void)unlink(path);

        const RunResult run = run_one(binary, argv0, seed, opt->trace_dir, opt, false);
        if (run.failed) { result = EXIT_DRIVER_FAILURE; break; }

        char name_buf[VERDICT_NAME_MAX];
        const char* verdict = sim_verdict_name(run.code, name_buf, sizeof(name_buf));
        bool met = opt->expect_deadlock ? (run.code == SIM_EXIT_DEADLOCK) : (run.code == 0);
        if (run.code != 0) {
            if (run.code == EXIT_SIM_LIMIT) {
                Trace t;
                if (!trace_read(path, &t)) { result = EXIT_DRIVER_FAILURE; break; }
                limit_name(&t, name_buf, sizeof(name_buf));
                trace_free(&t);
                verdict = name_buf;
            }
            bool agree = true;
            if (!replay_agrees(binary, argv0, seed, opt, replay_dir, run.code, &agree)) {
                result = EXIT_DRIVER_FAILURE;
                break;
            }
            if (!agree) {
                verdict = "replay-mismatch";
                any_mismatch = true;
                met = false;
            }
        }
        if (!met) {
            any_fail = true;
            print_failed_seed(seed, run.code, verdict, opt);
        }
        if (!tally_add(&tally, verdict)) { result = EXIT_DRIVER_FAILURE; break; }
    }
    free(argv0);
    if (result != 0) {
        fflush(stdout);
        return result;
    }

    tally_print(&tally, opt->seeds);
    printf(any_fail ? "FAIL\n" : "ok\n");
    fflush(stdout);
    return any_mismatch ? EXIT_REPLAY_MISMATCH : any_fail ? 1 : 0;
}
