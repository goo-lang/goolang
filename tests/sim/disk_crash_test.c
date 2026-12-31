/* tests/sim/disk_crash_test.c: what a power cut can leave on the simulated disk.
 *
 * Each case is a list of steps. After each step the test counts through all choices of a
 * power cut, with the code that the simulator runs (disk_data.c and disk_names.c in
 * src/runtime/sim), and compares the list of states with WANT. A state that is extra or
 * absent fails the test. Then the test does the steps with system calls in a directory:
 * what a real disk shows with no power cut must be one of the states too.
 *
 * With arguments the program helps to check the model on a computer that loses its power
 * (docs/reference/disk-crash-check.md):
 *
 *   disk_crash_test model            print the states of each step
 *   disk_crash_test run CASE DIR     do the steps in DIR, print each step that is done, and
 *                                    wait for a line of input (not after its end)
 *   disk_crash_test look CASE DIR    print the state of DIR
 *
 * One letter is 256 bytes, half a sector. `.` is zeros and `?` is a mix. A file that is
 * absent is not in the state. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "disk_data.h"
#include "disk_names.h"
#include "tests/unit/goo_check.h"

enum { UNIT = DISK_SECTOR_BYTES / 2, STEPS_MAX = 12, UNITS_MAX = 32, FILES = 6, FIRST_FILE = 2, STATES_MAX = 64, STATE_BYTES = 80,
       LIST_BYTES = (STATES_MAX + 1) * STATE_BYTES };

/* ---- the cases ---- */

typedef enum {
    END,
    WRITE,
    TRUNCATE,
    SYNC,
    SYNC_BEFORE,   /* a Sync that began before the last step, and ends now */
    SYNC_DIR,
    RENAME,
} step_kind_t;

typedef struct {
    step_kind_t kind;
    const char* name;     /* of the file, or of the directory of SYNC_DIR */
    const char* to;       /* of a RENAME */
    int         from;     /* of a WRITE; the size of a TRUNCATE; in units */
    const char* letters;  /* of a WRITE: one letter for each unit */
} step_t;

typedef struct {
    const char* name;
    int         setup;    /* the first steps, which end before a cut can come */
    step_t      steps[STEPS_MAX];
} case_t;

#define PUT(name, from, letters) { WRITE, name, nullptr, from, letters }
#define CUT_TO(name, size)       { TRUNCATE, name, nullptr, size, nullptr }
#define SAFE(name)               { SYNC, name, nullptr, 0, nullptr }
#define SAFE_BEFORE(name)        { SYNC_BEFORE, name, nullptr, 0, nullptr }
#define SAFE_DIR(dir)            { SYNC_DIR, dir, nullptr, 0, nullptr }
#define MOVE(name, to)           { RENAME, name, to, 0, nullptr }
#define OLD(letters)             PUT("a", 0, letters), SAFE("a"), SAFE_DIR(".")   /* three steps */

/* A name with "d/" is in the second directory. */
static const case_t CASES[] = {
    { "overwrite", 3, { OLD("AAAA"), PUT("a", 0, "BBBB"), SAFE("a") } },
    { "twice", 3, { OLD("AA"), PUT("a", 0, "BB"), PUT("a", 0, "CC"), SAFE("a") } },
    { "during", 3, { OLD("AA"), PUT("a", 0, "BB"), PUT("a", 0, "CC"), SAFE_BEFORE("a") } },
    { "append", 3, { OLD("AA"), PUT("a", 2, "BB"), PUT("a", 4, "CC"), SAFE("a") } },
    { "blocks", 3, { OLD("AAAAAAAAAAAAAA"), PUT("a", 14, "BBBB"), SAFE("a") } },   /* 4 KiB are 16 letters */
    { "part", 3, { OLD("AA"), PUT("a", 1, "BB"), SAFE("a") } },
    { "shorter", 3, { OLD("AAAA"), PUT("a", 0, "BB"), CUT_TO("a", 2), SAFE("a") } },
    { "tail", 3, { OLD("AAAA"), CUT_TO("a", 1), CUT_TO("a", 4), SAFE("a") } },
    { "again", 3, { OLD("AA"), CUT_TO("a", 0), PUT("a", 0, "BB"), SAFE("a") } },
    { "new", 0, { OLD("AA") } },
    { "replace", 3, { OLD("AA"), PUT("b", 0, "BB"), SAFE("b"), MOVE("b", "a"), SAFE_DIR(".") } },
    { "hasty", 3, { OLD("AA"), PUT("b", 0, "BB"), MOVE("b", "a"), SAFE_DIR("."), SAFE("a") } },
    { "move", 3, { OLD("AA"), MOVE("a", "d/a"), PUT("b", 0, "BB"), SAFE("b"), SAFE_DIR("d") } },
};

/* The states after each step from `setup` on. */
static const char* const WANT[] = {
    "overwrite 3: a=AAAA",
    "overwrite 4: a=AAAA, a=AABB, a=BBAA, a=BBBB",
    "overwrite 5: a=BBBB",
    "twice 3: a=AA",
    "twice 4: a=AA, a=BB",
    "twice 5: a=AA, a=BB, a=CC",
    "twice 6: a=CC",
    "during 3: a=AA",
    "during 4: a=AA, a=BB",
    "during 5: a=AA, a=BB, a=CC",
    "during 6: a=BB, a=CC",
    "append 3: a=AA",
    "append 4: a=AA, a=AA.., a=AABB",
    "append 5: a=AA, a=AA.., a=AA...., a=AA..CC, a=AABB, a=AABB.., a=AABBCC",
    "append 6: a=AABBCC",
    "blocks 3: a=AAAAAAAAAAAAAA",
    "blocks 4: a=AAAAAAAAAAAAAA, a=AAAAAAAAAAAAAA.., a=AAAAAAAAAAAAAA...., a=AAAAAAAAAAAAAA..BB, a=AAAAAAAAAAAAAABB, a=AAAAAAAAAAAAAABB.., a=AAAAAAAAAAAAAABBBB",
    "blocks 5: a=AAAAAAAAAAAAAABBBB",
    "part 3: a=AA",
    "part 4: a=AA, a=AA., a=AAB, a=AB, a=AB., a=ABB",
    "part 5: a=ABB",
    "shorter 3: a=AAAA",
    "shorter 4: a=AAAA, a=BBAA",
    "shorter 5: a=AA, a=AA.., a=AAAA, a=BB, a=BB.., a=BBAA",
    "shorter 6: a=BB",
    "tail 3: a=AAAA",
    "tail 4: a=A, a=A..., a=A.AA, a=AA.., a=AAAA",
    "tail 5: a=A, a=A..., a=A.AA, a=AA.., a=AAAA",
    "tail 6: a=A...",
    "again 3: a=AA",
    "again 4: a=, a=AA",
    "again 5: a=, a=.., a=AA, a=BB",
    "again 6: a=BB",
    "new 0: nothing",
    "new 1: a=, a=.., a=AA, nothing",
    "new 2: a=AA, nothing",
    "new 3: a=AA",
    "replace 3: a=AA",
    "replace 4: a=AA, a=AA b=, a=AA b=.., a=AA b=BB",
    "replace 5: a=AA, a=AA b=BB",
    "replace 6: a=AA, a=AA b=BB, a=BB",
    "replace 7: a=BB",
    "hasty 3: a=AA",
    "hasty 4: a=AA, a=AA b=, a=AA b=.., a=AA b=BB",
    "hasty 5: a=, a=.., a=AA, a=AA b=, a=AA b=.., a=AA b=BB, a=BB",
    "hasty 6: a=, a=.., a=BB",
    "hasty 7: a=BB",
    "move 3: a=AA",
    "move 4: a=AA, d/a=AA",
    "move 5: a=AA, b= d/a=AA, b=.. d/a=AA, b=BB d/a=AA, d/a=AA",
    "move 6: a=AA, b=BB d/a=AA, d/a=AA",
    "move 7: b=BB d/a=AA, d/a=AA",
};

static const char* const NAMES[] = { "a", "b", "d/a" };
enum { CASE_COUNT = sizeof CASES / sizeof CASES[0], WANT_COUNT = sizeof WANT / sizeof WANT[0],
       NAME_COUNT = sizeof NAMES / sizeof NAMES[0] };

static int step_count(const case_t* c) {
    int n = 0;
    while (n < STEPS_MAX && c->steps[n].kind != END) n++;
    return n;
}

static _Noreturn void fail(const char* what, const char* name) {
    fprintf(stderr, "disk_crash_test: %s %s: %s\n", what, name, strerror(errno));
    exit(2);
}

/* The bytes of a WRITE step. */
static size_t fill(unsigned char* data, const step_t* step) {
    const size_t units = strlen(step->letters);
    for (size_t i = 0; i < units; i++) memset(&data[i * UNIT], step->letters[i], UNIT);
    return units * UNIT;
}

/* Adds "name=letters" for a file of `size` bytes. */
static void add_file(char* state, const char* name, const unsigned char* bytes, int64_t size) {
    size_t n = strlen(state);
    n += (size_t)snprintf(&state[n], STATE_BYTES - n, n == 0 ? "%s=" : " %s=", name);
    for (int64_t at = 0; at < size && n + 1 < STATE_BYTES; at += UNIT) {
        const int64_t end = at + UNIT < size ? at + UNIT : size;
        char letter = bytes[at] == 0 ? '.' : (char)bytes[at];
        for (int64_t i = at; i < end; i++) {
            if (bytes[i] != bytes[at]) letter = '?';
        }
        state[n++] = letter;
    }
    state[n] = '\0';
}

static void end_state(char* state) {
    if (state[0] == '\0') strcpy(state, "nothing");
}

/* ---- the model ---- */

typedef struct {
    disk_history_t data[FILES];
    disk_names_t   names;
    disk_name_t    now[FILES];    /* the names that the program sees */
    int64_t        size[FILES];
    uint32_t       files;
    uint64_t       number;
} disk_t;

static disk_name_t place_of(const char* path) {
    const bool below = strncmp(path, "d/", 2) == 0;
    return (disk_name_t){ .name = (char*)(below ? path + 2 : path), .dir = below ? 1 : 0 };
}

static uint32_t file_of(const disk_name_t* names, const char* path) {
    const disk_name_t place = place_of(path);
    for (uint32_t i = FIRST_FILE; i < FILES; i++) {
        if (names[i].name != nullptr && names[i].dir == place.dir && strcmp(names[i].name, place.name) == 0) return i;
    }
    return FILES;
}

static void name_file(disk_t* disk, uint32_t file, const char* path) {
    const disk_name_t to = place_of(path);
    const uint32_t replaced = file_of(disk->now, path);
    disk_names_change(&disk->names, ++disk->number, file, disk->now[file], to);
    if (replaced < FILES) disk->now[replaced].name = nullptr;
    disk->now[file] = to;
}

static void model_step(disk_t* disk, const step_t* step) {
    static unsigned char data[UNITS_MAX * UNIT];
    if (step->kind == SYNC_DIR) {
        disk_names_confirm(&disk->names, step->name[0] == 'd' ? 1 : 0, disk->number);
        return;
    }
    uint32_t file = file_of(disk->now, step->name);
    if (file == FILES) {
        file = disk->files++;
        name_file(disk, file, step->name);
    }
    if (step->kind == WRITE) {
        const size_t n = fill(data, step);
        disk_history_write(&disk->data[file], ++disk->number, data, n, (int64_t)step->from * UNIT);
    } else if (step->kind == TRUNCATE) {
        disk_history_truncate(&disk->data[file], ++disk->number, (int64_t)step->from * UNIT);
    } else if (step->kind == SYNC) {
        disk_history_confirm(&disk->data[file], disk->number);
    } else if (step->kind == SYNC_BEFORE) {
        disk_history_confirm(&disk->data[file], disk->number - 1);
    } else {
        name_file(disk, file, step->to);
    }
}

/* Counts through all choices: the digits of a number, each with its own base. */
typedef struct {
    uint32_t digit[64];
    uint32_t base[64];
    uint32_t used;
} counter_t;

static uint32_t next_digit(void* context, uint32_t bound) {
    counter_t* const counter = context;
    const uint32_t i = counter->used++;
    if (i >= 64) fail("too many choices in", "a case");
    counter->base[i] = bound;
    return counter->digit[i];
}

/* Moves to the next list of choices. False after the last one. */
static bool count_on(counter_t* counter) {
    uint32_t i = counter->used;
    counter->used = 0;
    while (i > 0) {
        i--;
        if (++counter->digit[i] < counter->base[i]) return true;
        counter->digit[i] = 0;
    }
    return false;
}

typedef struct {
    char   state[STATES_MAX][STATE_BYTES];
    size_t count;
    bool   has_more;   /* a defect of the model can give more states than fit */
} states_t;

static void add_state(states_t* states, const char* state) {
    size_t i = 0;
    while (i < states->count && strcmp(states->state[i], state) != 0) i++;
    if (i < states->count) return;
    if (i == STATES_MAX) {
        states->has_more = true;
        return;
    }
    strcpy(states->state[states->count++], state);
}

static void cut(const disk_t* disk, counter_t* counter, states_t* states) {
    char state[STATE_BYTES] = "";
    disk_name_t names[FILES] = { 0 };
    disk_names_cut(&disk->names, names, next_digit, counter);
    for (size_t i = 0; i < NAME_COUNT; i++) {
        const uint32_t file = file_of(names, NAMES[i]);
        if (file == FILES) continue;
        disk_bytes_t bytes = disk_history_cut(&disk->data[file], next_digit, counter);
        add_file(state, NAMES[i], bytes.bytes, bytes.size);
        disk_bytes_free(&bytes);
    }
    for (uint32_t i = 0; i < FILES; i++) free(names[i].name);
    end_state(state);
    add_state(states, state);
}

static int by_text(const void* a, const void* b) { return strcmp(a, b); }

/* The disk goes into a file and comes back, as it does from one start of a program to the
 * next one. */
static disk_t saved_and_loaded(const disk_t* disk) {
    disk_t copy = { .names = disk_names_new(FILES), .files = disk->files, .number = disk->number };
    FILE* const image = tmpfile();
    if (image == nullptr) fail("open", "a temporary file");
    disk_names_save(&disk->names, image);
    for (uint32_t i = 0; i < FILES; i++) disk_history_save(&disk->data[i], image);
    rewind(image);
    disk_names_load(&copy.names, image);
    for (uint32_t i = 0; i < FILES; i++) disk_history_load(&copy.data[i], image);
    if (fgetc(image) != EOF || fclose(image) != 0) fail("read", "all of the temporary file");
    return copy;
}

static void free_disk(disk_t* disk) {
    for (uint32_t i = 0; i < FILES; i++) disk_history_free(&disk->data[i]);
    disk_names_free(&disk->names);
}

/* Writes "case step: state, state" to `list`. */
static void list_states(const disk_t* disk, const case_t* c, int done, char* list) {
    static states_t states;
    states.count = 0;
    states.has_more = false;
    counter_t counter = { 0 };
    do cut(disk, &counter, &states); while (count_on(&counter));
    qsort(states.state, states.count, STATE_BYTES, by_text);
    int n = snprintf(list, LIST_BYTES, "%s %d:", c->name, done);
    for (size_t i = 0; i < states.count; i++) {
        n += snprintf(&list[n], LIST_BYTES - (size_t)n, "%s %s", i == 0 ? "" : ",", states.state[i]);
    }
    if (states.has_more) snprintf(&list[n], LIST_BYTES - (size_t)n, ", more");
}

/* Calls `see` for each step that a cut can follow. */
static void model_case(const case_t* c, void (*see)(const char* list)) {
    static char list[LIST_BYTES];
    disk_t disk = { .names = disk_names_new(FILES), .files = FIRST_FILE };
    const int steps = step_count(c);
    for (int done = 0; done <= steps; done++) {
        if (done > 0) model_step(&disk, &c->steps[done - 1]);
        if (done < c->setup) continue;
        disk_t copy = saved_and_loaded(&disk);
        list_states(&copy, c, done, list);
        free_disk(&copy);
        see(list);
    }
    free_disk(&disk);
}

/* ---- a real disk ---- */

static void sync_path(const char* path, int flags) {
    const int fd = open(path, flags);
    if (fd < 0 || fsync(fd) != 0 || close(fd) != 0) fail("sync", path);
}

static void real_step(const step_t* step) {
    static unsigned char data[UNITS_MAX * UNIT];
    if (step->kind == SYNC_DIR) {
        sync_path(step->name, O_RDONLY | O_DIRECTORY);
    } else if (step->kind == SYNC || step->kind == SYNC_BEFORE) {
        sync_path(step->name, O_RDWR);
    } else if (step->kind == TRUNCATE) {
        if (truncate(step->name, (off_t)step->from * UNIT) != 0) fail("truncate", step->name);
    } else if (step->kind == RENAME) {
        if (rename(step->name, step->to) != 0) fail("rename", step->name);
    } else {
        const size_t n = fill(data, step);
        const int fd = open(step->name, O_WRONLY | O_CREAT, 0600);
        if (fd < 0 || pwrite(fd, data, n, (off_t)step->from * UNIT) != (ssize_t)n || close(fd) != 0) fail("write", step->name);
    }
}

static void look(char* state) {
    static unsigned char data[UNITS_MAX * UNIT];
    state[0] = '\0';
    for (size_t i = 0; i < NAME_COUNT; i++) {
        const int fd = open(NAMES[i], O_RDONLY);
        if (fd < 0 && errno != ENOENT) fail("open", NAMES[i]);
        if (fd < 0) continue;
        const ssize_t n = read(fd, data, sizeof data);
        if (n < 0 || close(fd) != 0) fail("read", NAMES[i]);
        add_file(state, NAMES[i], data, n);
    }
    end_state(state);
}

/* ---- the test ---- */

static size_t g_seen;   /* the lines of WANT that the model gave */

static void compare(const char* list) {
    const char* const want = g_seen < WANT_COUNT ? WANT[g_seen] : "no more steps";
    g_seen++;
    if (strcmp(list, want) != 0) printf("  want %s\n  have %s\n", want, list);
    char label[STATE_BYTES] = "the states of ";
    strncat(label, want, strcspn(want, ":"));
    goo_check(strcmp(list, want) == 0, label);
}

/* True if the list of the step in WANT has the state. */
static bool permits(const case_t* c, int done, const char* state) {
    char step[STATE_BYTES];
    snprintf(step, sizeof step, "%s %d: ", c->name, done);
    const char* list = "";
    for (size_t i = 0; i < WANT_COUNT; i++) {
        if (strncmp(WANT[i], step, strlen(step)) == 0) list = WANT[i] + strlen(step);
    }
    const size_t n = strlen(state);
    while (*list != '\0') {
        const size_t length = strcspn(list, ",");
        if (length == n && strncmp(list, state, n) == 0) return true;
        list += length;
        list += strspn(list, ", ");
    }
    return false;
}

static void real_case(const case_t* c) {
    char state[STATE_BYTES];
    const int steps = step_count(c);
    for (int done = 1; done <= steps; done++) {
        real_step(&c->steps[done - 1]);
        if (done < c->setup) continue;
        look(state);
        if (!permits(c, done, state)) printf("  %s %d shows %s\n", c->name, done, state);
        goo_check(permits(c, done, state), "the model permits what a real disk shows");
    }
    for (size_t i = 0; i < NAME_COUNT; i++) (void)unlink(NAMES[i]);
}

static int test(void) {
    goo_check_expect(2);
    goo_check_row(1, "each state that a power cut can leave, and no other one");
    for (size_t i = 0; i < CASE_COUNT; i++) model_case(&CASES[i], compare);
    goo_check(g_seen == WANT_COUNT, "the model has each step of the table");

    goo_check_row(2, "a real disk without a power cut");
    const char* const base = getenv("TEST_TMPDIR");
    if (chdir(base == nullptr ? "/tmp" : base) != 0) fail("enter", "the temporary directory");
    char dir[] = "disk_crash.XXXXXX";
    if (mkdtemp(dir) == nullptr || chdir(dir) != 0 || mkdir("d", 0700) != 0) fail("make", dir);
    for (size_t i = 0; i < CASE_COUNT; i++) real_case(&CASES[i]);
    if (rmdir("d") != 0 || chdir("..") != 0 || rmdir(dir) != 0) fail("remove", dir);
    return goo_check_done("disk_crash_test");
}

static void print_list(const char* list) { puts(list); }

static const case_t* case_named(const char* name) {
    for (size_t i = 0; i < CASE_COUNT; i++) {
        if (strcmp(CASES[i].name, name) == 0) return &CASES[i];
    }
    fail("no case has the name", name);
}

int main(int argc, char** argv) {
    if (argc == 1) return test();
    if (argc == 2 && strcmp(argv[1], "model") == 0) {
        for (size_t i = 0; i < CASE_COUNT; i++) model_case(&CASES[i], print_list);
        return 0;
    }
    if (argc != 4) {
        fputs("usage: disk_crash_test [model | run CASE DIR | look CASE DIR]\n", stderr);
        return 2;
    }
    const case_t* const c = case_named(argv[2]);
    if (chdir(argv[3]) != 0) fail("enter", argv[3]);
    if (strcmp(argv[1], "look") == 0) {
        char state[STATE_BYTES];
        look(state);
        puts(state);
        return 0;
    }
    for (int done = 1; done <= step_count(c); done++) {
        real_step(&c->steps[done - 1]);
        printf("%s %d\n", c->name, done);
        fflush(stdout);
        int letter = getchar();
        while (letter != '\n' && letter != EOF) letter = getchar();
    }
    return 0;
}
