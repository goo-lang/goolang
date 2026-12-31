/* src/runtime/sim/disk_stop.c: see disk_stop.h. */
#include "disk_stop.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"
#include "src/runtime/confirmed.h"

/* The seed stops the program before one of its first 2^e operations, with e below this. So
 * a short program stops often, and a long one also stops late. */
#define STOP_EXPONENTS 10u
#define LOSSES_NAMED   3u

static bool            g_keeps;      /* a fault needs the changes */
static const char*     g_image;      /* nullptr: no fault stops the program */
static uint64_t        g_stop_at;    /* 0: this start has no stop */
static uint64_t        g_operation;
static uint64_t        g_change;
static uint64_t        g_syncs;      /* of files, when they had something to write */
static uint64_t        g_failed_syncs;
static disk_names_t    g_names;
static disk_history_t* g_data;       /* one for each file */

static uint32_t choose_from_seed(void* context, uint32_t bound) {
    (void)context;
    return sim_random_below(bound);
}

/* ---- changes ---- */

void disk_stop_write(uint32_t file, const void* data, size_t size, int64_t offset) {
    if (g_keeps) disk_history_write(&g_data[file], ++g_change, data, size, offset);
}

void disk_stop_truncate(uint32_t file, int64_t size) {
    if (g_keeps) disk_history_truncate(&g_data[file], ++g_change, size);
}

void disk_stop_name(uint32_t file, disk_name_t from, disk_name_t to) {
    if (g_keeps) disk_names_change(&g_names, ++g_change, file, from, to);
}

uint64_t disk_stop_last_change(void) { return g_change; }

void disk_stop_sync_file(uint32_t file, uint64_t last_change) {
    if (g_keeps) disk_history_confirm(&g_data[file], last_change);
}

bool disk_stop_fails_sync(uint32_t file, uint64_t last_change) {
    if (!g_keeps || !disk_history_waits(&g_data[file], last_change)) return false;
    g_syncs++;
    if (!sim_fault_draw(SIM_FAULT_SYNC_ERROR)) return false;
    g_failed_syncs++;
    disk_history_fail(&g_data[file], last_change, choose_from_seed, nullptr);
    sim_trace_event(sim_fault_event(SIM_FAULT_SYNC_ERROR), file, g_syncs);
    return true;
}

void disk_stop_sync_dir(uint32_t dir, uint64_t last_change) {
    if (g_keeps) disk_names_confirm(&g_names, dir, last_change);
}

bool disk_stop_release(uint32_t file) {
    if (!g_keeps) return true;
    if (disk_names_can_return(&g_names, file)) return false;
    disk_history_free(&g_data[file]);
    return true;
}

void disk_stop_names_now(disk_name_t* names) {
    if (g_keeps) disk_names_cut(&g_names, names, disk_keep_all, nullptr);
}

disk_bytes_t disk_stop_data_now(uint32_t file) {
    return disk_history_cut(&g_data[file], disk_keep_all, nullptr);
}

/* ---- what a power cut lost ---- */

/* The first line of the image says it, for the person who reads the report of the driver. */
typedef struct {
    FILE*    image;
    uint32_t losses;
} report_t;

static void put_name(FILE* out, const disk_name_t* name) {
    if (name->name == nullptr) {
        fputs("a file with no name", out);
        return;
    }
    static const char* const dirs[] = { "/", "/tmp/", "" };   /* the directories of sim_disk.c */
    fputs(dirs[name->dir], out);
    for (const char* c = name->name; *c != '\0'; c++) fputc(isprint((unsigned char)*c) ? *c : '?', out);
}

static void put_loss(report_t* report, const char* what, const disk_name_t* name) {
    report->losses++;
    if (report->losses > LOSSES_NAMED) return;
    fprintf(report->image, "%s%s", report->losses == 1 ? "lost: " : ", ", what);
    put_name(report->image, name);
}

/* The file with that name, or `files`. */
static uint32_t file_with(const disk_name_t* names, uint32_t files, const disk_name_t* name) {
    uint32_t i = 0;
    while (i < files && (names[i].name == nullptr || names[i].dir != name->dir || strcmp(names[i].name, name->name) != 0)) i++;
    return i;
}

static void compare_data(report_t* report, const disk_name_t* name, const disk_bytes_t* before, const disk_bytes_t* after) {
    const int64_t size = before->size > after->size ? before->size : after->size;
    uint32_t sectors = 0;
    uint32_t lost = 0;
    for (int64_t at = 0; at < size; at += DISK_SECTOR_BYTES, sectors++) {
        unsigned char old[DISK_SECTOR_BYTES];
        unsigned char new[DISK_SECTOR_BYTES];
        const size_t n = disk_bytes_get(before, old, sizeof old, at);
        if (disk_bytes_get(after, new, sizeof new, at) != n || memcmp(old, new, n) != 0) lost++;
    }
    if (lost == 0) return;
    char what[64];
    (void)snprintf(what, sizeof what, "%u of %u sectors of ", lost, sectors);
    put_loss(report, what, name);
}

/* A disk with blocks of 4 KiB can damage a full block when the power stops during a write. */
static void tear(report_t* report, uint32_t file, const disk_name_t* name, disk_bytes_t* data) {
    if (!sim_fault_on(SIM_FAULT_TORN_BLOCK) || sim_random_below(2) == 0) return;
    const int64_t start = disk_history_block(&g_data[file], choose_from_seed, nullptr);
    if (start < 0 || start >= data->size) return;
    const int64_t left = data->size - start;
    const int64_t end = start + (left < DISK_BLOCK_BYTES ? left : DISK_BLOCK_BYTES);
    for (int64_t at = start; at < end; at++) data->bytes[at] = (unsigned char)sim_random_below(256);
    sim_trace_event(sim_fault_event(SIM_FAULT_TORN_BLOCK), file, (uint64_t)start);
    put_loss(report, "a damaged block of ", name);
}

/* Gives the disk the state of a power cut. */
static void cut(report_t* report) {
    disk_name_t* const before = xcalloc(g_names.files, sizeof *before);
    disk_name_t* const after = xcalloc(g_names.files, sizeof *after);
    disk_names_cut(&g_names, before, disk_keep_all, nullptr);
    disk_names_cut(&g_names, after, choose_from_seed, nullptr);
    for (uint32_t i = 0; i < g_names.files; i++) {
        disk_bytes_t old = disk_history_cut(&g_data[i], disk_keep_all, nullptr);
        disk_bytes_t new = disk_history_cut(&g_data[i], choose_from_seed, nullptr);
        if (before[i].name != nullptr) {
            const uint32_t now = file_with(after, g_names.files, &before[i]);
            if (now == i) compare_data(report, &before[i], &old, &new);
            else put_loss(report, now == g_names.files ? "the file " : "the new version of ", &before[i]);
        }
        if (after[i].name != nullptr) tear(report, i, &after[i], &new);
        disk_history_free(&g_data[i]);
        if (after[i].name != nullptr) g_data[i].confirmed = new;
        else disk_bytes_free(&new);
        disk_bytes_free(&old);
    }
    disk_names_set(&g_names, after);
    for (uint32_t i = 0; i < g_names.files; i++) {
        free(before[i].name);
        free(after[i].name);
    }
    free(before);
    free(after);
}

/* ---- the values of crash.Confirm, which no stop loses ---- */

static void save_confirmed(FILE* image) {
    const size_t count = goo_crash_count();
    disk_image_put(image, &count, sizeof count);
    for (size_t i = 0; i < count; i++) {
        int64_t value = 0;
        const goo_string_t name = goo_crash_at(i, &value);
        disk_image_put(image, &value, sizeof value);
        disk_image_put(image, &name.length, sizeof name.length);
        disk_image_put(image, name.data, name.length);
    }
}

static void load_confirmed(FILE* image) {
    size_t count = 0;
    disk_image_get(image, &count, sizeof count);
    for (size_t i = 0; i < count; i++) {
        int64_t value = 0;
        size_t size = 0;
        disk_image_get(image, &value, sizeof value);
        disk_image_get(image, &size, sizeof size);
        char* const name = xmalloc(size + 1);
        disk_image_get(image, name, size);
        goo_crash_restore(name, (int64_t)size, value);
        free(name);
    }
}

/* ---- the stop ---- */

/* `when` is a sentence without its end, and `file` can be nullptr. */
[[noreturn]] static void stop(const char* when, const disk_name_t* file) {
    const bool cuts = !sim_fault_on(SIM_FAULT_KILL) || (sim_fault_on(SIM_FAULT_POWER_CUT) && sim_random_below(2) == 0);
    report_t report = { .image = fopen(g_image, "wb") };
    if (report.image == nullptr) sim_exit_with(SIM_INVARIANT, "disk-image-open");
    fprintf(report.image, "%s %s", cuts ? SIM_POWER_CUT_WORDS : "process stop", when);
    if (file != nullptr) {
        put_name(report.image, file);
        fputc(')', report.image);
    }
    if (g_failed_syncs > 0) {
        fprintf(report.image, " after %llu failed Sync%s", (unsigned long long)g_failed_syncs, g_failed_syncs == 1 ? "" : "s");
    }
    if (cuts) {
        fputs(", ", report.image);
        cut(&report);
        if (report.losses == 0) fputs(SIM_NO_LOSS_WORDS, report.image);
        if (report.losses > LOSSES_NAMED) fprintf(report.image, " and %u more", report.losses - LOSSES_NAMED);
    }
    fputc('\n', report.image);
    fprintf(report.image, "%zu\n", goo_crash_count());
    disk_image_put(report.image, &g_change, sizeof g_change);
    disk_names_save(&g_names, report.image);
    for (uint32_t i = 0; i < g_names.files; i++) disk_history_save(&g_data[i], report.image);
    save_confirmed(report.image);
    if (fclose(report.image) != 0) sim_exit_with(SIM_INVARIANT, "disk-image-write");
    sim_trace_event(sim_fault_event(cuts ? SIM_FAULT_POWER_CUT : SIM_FAULT_KILL), g_operation, report.losses);
    sim_exit_with(SIM_STOPPED, cuts ? "power-cut" : "kill");
}

void disk_stop_operation(const char* what, const disk_name_t* file) {
    if (g_image == nullptr) return;
    g_operation++;
    if (g_operation != g_stop_at) return;
    char when[64];
    (void)snprintf(when, sizeof when, "before disk operation %llu (%s ", (unsigned long long)g_operation, what);
    stop(when, file);
}

void disk_stop_end(void) {
    if (g_image != nullptr && g_stop_at == g_operation + 1) stop("at the end of the program", nullptr);
}

static void load(void) {
    FILE* const image = fopen(g_image, "rb");
    if (image == nullptr) sim_exit_with(SIM_INVARIANT, "disk-image-open");
    // Two lines are for the driver: the report, and the number of confirmed values.
    for (int lines = 0, c = fgetc(image); c != EOF; c = fgetc(image)) {
        if (c == '\n' && ++lines == 2) break;
    }
    disk_image_get(image, &g_change, sizeof g_change);
    disk_names_load(&g_names, image);
    for (uint32_t i = 0; i < g_names.files; i++) disk_history_load(&g_data[i], image);
    load_confirmed(image);
    if (fclose(image) != 0) sim_exit_with(SIM_INVARIANT, "disk-image-read");
}

void disk_stop_begin(const char* image, uint32_t start, uint64_t stop_at, uint32_t files) {
    GOO_ASSERT(start < SIM_STARTS_MAX);
    g_image = image;
    g_keeps = image != nullptr || sim_fault_on(SIM_FAULT_SYNC_ERROR);
    g_names = disk_names_new(files);
    g_data = xcalloc(files, sizeof *g_data);
    if (g_image == nullptr) return;
    if (start > 0) load();
    if (stop_at != 0) g_stop_at = start == 0 ? stop_at : 0;
    else if (start + 1 < SIM_STARTS_MAX) g_stop_at = 1 + sim_random_below(1u << sim_random_below(STOP_EXPONENTS));
}
