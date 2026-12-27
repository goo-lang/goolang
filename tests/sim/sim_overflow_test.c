/* tests/sim/sim_overflow_test.c — goo_overflow_fail: the report line on
 * stderr, the exit code SIM_OVERFLOW and the verdict in the trace header.
 * Each case runs in a forked child, because a verdict ends the process. */
#include "sim.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STEP_LIMIT = 1000, TEXT_MAX = 4096, DIR_MAX = 200 };
static const uint64_t TIME_LIMIT_NS = 1000ull * 1000 * 1000;

typedef struct {
    const char* leaf;
    const char* where;
    int32_t     op;
    uint64_t    left;
    uint64_t    right;
    const char* type;
    int32_t     is_signed;
    const char* line;    /* the whole of stderr, without the notices of ASan */
    const char* detail;  /* the end of the trace header */
} overflow_case_t;

static const overflow_case_t CASES[] = {
    {"add", "counter.goo:14:9", '+', 2147483647u, 1u, "int32", 1,
     "overflow: counter.goo:14:9: 2147483647 + 1 does not fit int32\n", " verdict=overflow detail=add\n"},
    /* The operands arrive as 64 bits: a signed one prints its sign. */
    {"sub", "a b.goo:2:3", '-', (uint64_t)-128, 1u, "int8", 1,
     "overflow: a b.goo:2:3: -128 - 1 does not fit int8\n", " verdict=overflow detail=sub\n"},
    /* The same bits without a sign. */
    {"mul", "m.goo:1:1", '*', UINT64_MAX, 2u, "uint64", 0,
     "overflow: m.goo:1:1: 18446744073709551615 * 2 does not fit uint64\n", " verdict=overflow detail=mul\n"},
};

static void* fail_thread(void* arg) {
    const overflow_case_t* c = arg;
    goo_overflow_fail(c->where, c->op, c->left, c->right, c->type, c->is_signed);
}

/* Returns the text of `path` in `buf`, or ends the test. */
static void read_text(const char* path, char* buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "sim_overflow_test: open %s: %s\n", path, strerror(errno));
        exit(1);
    }
    ssize_t n = read(fd, buf, size - 1);
    if (n < 0) {
        fprintf(stderr, "sim_overflow_test: read %s: %s\n", path, strerror(errno));
        exit(1);
    }
    buf[n] = '\0';
    close(fd);
}

/* ASan writes a notice to stderr at the first coroutine switch, and a second one
 * when a function that does not return runs on a coroutine stack. This removes
 * only those lines, the same ones as scripts/strip_asan_notice.sh. An error
 * report starts with "==PID==ERROR", so it stays and fails the test. */
static void drop_asan_notices(char* text) {
    static const char* const NOTICES[] = {
        "WARNING: ASan doesn't fully support makecontext/swapcontext functions",
        "WARNING: ASan is ignoring requested __asan_handle_no_return: ",
        "False positive error reports may follow\n",
        "For details see https://github.com/google/sanitizers/issues/189\n",
    };
    char* out = text;
    for (char* line = text; *line != '\0';) {
        size_t length = strcspn(line, "\n");
        if (line[length] == '\n') length++;
        const char* body = line;
        if (strncmp(line, "==", 2) == 0) {
            const char* pid_end = line + 2 + strspn(line + 2, "0123456789");
            if (strncmp(pid_end, "==", 2) == 0) body = pid_end + 2;
        }
        bool notice = false;
        for (size_t i = 0; i < sizeof(NOTICES) / sizeof(NOTICES[0]); i++) {
            notice = notice || strncmp(body, NOTICES[i], strlen(NOTICES[i])) == 0;
        }
        if (!notice) {
            memmove(out, line, length);
            out += length;
        }
        line += length;
    }
    *out = '\0';
}

static int run_case(const char* base, const overflow_case_t* c) {
    char dir[DIR_MAX], err_path[DIR_MAX + 16], trace_path[DIR_MAX + 16];
    if (snprintf(dir, sizeof(dir), "%s/%s", base, c->leaf) >= (int)sizeof(dir) ||
        (mkdir(dir, 0755) != 0 && errno != EEXIST)) {
        fprintf(stderr, "sim_overflow_test: cannot make the directory for %s\n", c->leaf);
        return 1;
    }
    snprintf(err_path, sizeof(err_path), "%s/stderr", dir);
    snprintf(trace_path, sizeof(trace_path), "%s/5.trace", dir);
    fflush(nullptr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "sim_overflow_test: fork: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        int fd = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(99);
        sim_init(5, STEP_LIMIT, TIME_LIMIT_NS, 0, dir);
        sim_thread_spawn(fail_thread, (void*)c);
        sim_run_until_done();
        _exit(98);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        fprintf(stderr, "sim_overflow_test: waitpid: %s\n", strerror(errno));
        return 1;
    }
    static char err[TEXT_MAX], trace[TEXT_MAX];
    read_text(err_path, err, sizeof(err));
    drop_asan_notices(err);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != SIM_OVERFLOW) {
        fprintf(stderr, "sim_overflow_test: %s: status 0x%x, want exit %d; stderr: %s\n",
                c->leaf, status, (int)SIM_OVERFLOW, err);
        return 1;
    }
    if (strcmp(err, c->line) != 0) {
        fprintf(stderr, "sim_overflow_test: %s: stderr is '%s', want '%s'\n", c->leaf, err, c->line);
        return 1;
    }
    read_text(trace_path, trace, sizeof(trace));
    if (strstr(trace, c->detail) == nullptr) {
        fprintf(stderr, "sim_overflow_test: %s: the trace header lacks '%s': %s\n", c->leaf, c->detail, trace);
        return 1;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 2 || (mkdir(argv[1], 0755) != 0 && errno != EEXIST)) {
        fprintf(stderr, "usage: sim_overflow_test <trace-base-dir>\n");
        return 2;
    }
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        if (run_case(argv[1], &CASES[i]) != 0) return 1;
    }
    printf("sim_overflow_test: PASS\n");
    return 0;
}
