/* src/runtime/sim/sim_disk.c: the files of a program under --sim, on a simulated disk.
 *
 * It defines the functions of include/goo_file.h, as file_posix.c does on a real
 * computer. The disk is empty at the start of a run, and no call reaches a file of the
 * computer. So a seed gives one run on each computer, and seeds can run in parallel.
 * tests/sim_cli/disk_contract.goo runs on both bodies and holds the rules.
 *
 * NAMES. The directories are `/`, `/tmp` and the working directory. Goo has no call that
 * makes another one. A file has one name at most: it keeps its bytes without a name while
 * it is open, as on Linux. There are no links, no permissions and no devices. A flag that
 * the simulator does not know is -EINVAL, so a program cannot trust it in silence.
 *
 * TIME. The seed decides how long a call takes, and if the bytes of a read are in memory.
 * The bytes of a call move in one step, at the end of its time. So a read never sees half
 * of a write that is in progress. On Linux it can.
 *
 * The standard output and error are the real ones, and they are no files of the disk.
 *
 * A STOP. disk_stop.c hears of each change, and can end the program before one. The changes
 * of a file with O_SYNC are safe when the write returns, with all earlier changes of the file.
 * On Linux the earlier ones can still be lost.
 *
 * NO LOCK, for the reason that sim_far.c gives. */
#include "goo_file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "disk_stop.h"
#include "goo_os.h"
#include "sim.h"
#include "src/runtime/file_wait.h"

/* A run that needs more files ends with the verdict SIM_LIMIT. DISK_BYTES_MAX is the other
 * limit of the simulator. */
#define DISK_FILES_MAX  4096u
/* The limits of a real computer, which give an error: ulimit -n, and ext4. */
#define DISK_OPENS_MAX  1024u
#define FILE_SIZE_MAX   ((int64_t)1 << 44)

#define PAGE_BYTES      4096
#define FIRST_TRY_MAX   65536u                /* as in file_posix.c */

/* Log-uniform times, from 2^min to 2^(max + 1) ns. */
#define CALL_EXPONENT_MIN 10u                 /* 1 us to 16 us: memory and names */
#define CALL_EXPONENT_MAX 13u
#define READ_EXPONENT_MIN 14u                 /* 16 us to 262 us: the disk */
#define READ_EXPONENT_MAX 17u
#define SYNC_EXPONENT_MIN 16u                 /* 66 us to 4 ms: the flush of the disk */
#define SYNC_EXPONENT_MAX 21u

typedef struct {
    char*        name;     /* nullptr: no name, and the data goes with the last close */
    uint32_t     dir;      /* the directory that has the name; of `/`, itself */
    bool         is_dir;
    bool         differs;  /* a Sync failed, so `data` can have bytes that the disk lost */
    uint32_t     opens;
    disk_bytes_t data;
} disk_file_t;

typedef struct {
    bool     used;
    bool     can_read;
    bool     can_write;
    bool     appends;
    bool     syncs;     /* O_SYNC */
    uint32_t file;
    int64_t  position;
} disk_open_t;

enum { ROOT = 0, TMP = 1, WORKING_DIR = 2, FIRST_FILE = 3 };

static disk_file_t g_files[DISK_FILES_MAX] = {
    [ROOT]        = { .name = (char[]){""}, .dir = ROOT, .is_dir = true },
    [TMP]         = { .name = (char[]){"tmp"}, .dir = ROOT, .is_dir = true },
    [WORKING_DIR] = { .name = (char[]){"sim"}, .dir = ROOT, .is_dir = true },
};
static uint32_t    g_files_used = FIRST_FILE;   /* no file from here on */
static disk_open_t g_opens[DISK_OPENS_MAX];

static void take_time(uint32_t exponent_min, uint32_t exponent_max) {
    sim_sleep_until(sim_now_ns() + sim_random_ns(exponent_min, exponent_max));
}

/* The name of a file for the report of a stop. */
static disk_name_t name_of(uint32_t file) {
    static char here[] = ".";
    if (file == WORKING_DIR) return (disk_name_t){ .name = here, .dir = WORKING_DIR };
    return (disk_name_t){ .name = g_files[file].name, .dir = g_files[file].dir };
}

/* The end of a Sync that began after the change `last_change`: 0, or -EIO. As on Linux, a
 * second Sync after an error succeeds and repairs nothing. The kernel can also forget the
 * pages, and then a read gives the bytes of the disk. */
static int64_t end_sync(uint32_t i, uint64_t last_change) {
    disk_file_t* const file = &g_files[i];
    if (file->is_dir) {
        disk_stop_sync_dir(i, last_change);
        return 0;
    }
    if (!disk_stop_fails_sync(i, last_change)) {
        disk_stop_sync_file(i, last_change);
        return 0;
    }
    file->differs = true;
    if (sim_random_below(2) == 0) {
        const int64_t size = file->data.size;
        disk_bytes_free(&file->data);
        file->data = disk_stop_data_now(i);
        disk_bytes_resize(&file->data, size);
    }
    return -EIO;
}

/* The kernel writes full pages. That shows only when a page has bytes that the disk lost. */
static void note_write(uint32_t i, int64_t from, int64_t to) {
    const disk_bytes_t* const data = &g_files[i].data;
    if (g_files[i].differs) {
        from -= from % DISK_BLOCK_BYTES;
        to += DISK_BLOCK_BYTES - 1 - (to - 1) % DISK_BLOCK_BYTES;
        if (to > data->size) to = data->size;
    }
    disk_stop_write(i, &data->bytes[from], (size_t)(to - from), from);
}

static int64_t put_bytes(const disk_open_t* open, const void* data, size_t size, int64_t offset) {
    if (size == 0) return 0;
    if (offset >= FILE_SIZE_MAX || size > (size_t)(FILE_SIZE_MAX - offset)) return -EFBIG;
    const disk_name_t name = name_of(open->file);
    disk_stop_operation("Write", &name);
    disk_bytes_put(&g_files[open->file].data, data, size, offset);
    note_write(open->file, offset, offset + (int64_t)size);
    const int64_t error = open->syncs ? end_sync(open->file, disk_stop_last_change()) : 0;
    return error < 0 ? error : (int64_t)size;
}

static void set_size(uint32_t file, int64_t size) {
    const disk_name_t name = name_of(file);
    disk_stop_operation("Truncate", &name);
    disk_bytes_resize(&g_files[file].data, size);
    disk_stop_truncate(file, size);
}

/* ---- names ---- */

/* What a path leads to. */
typedef struct {
    int64_t     file;     /* or -ENOENT: the directory exists, and the name is free */
    uint32_t    dir;
    const char* name;     /* the last name, not terminated */
    size_t      length;   /* 0: the path ends with `/`, `.` or `..`, so it has no last name */
    bool        slash;    /* a slash follows the last name, which then must be a directory */
} place_t;

static int64_t find(uint32_t dir, const char* name, size_t length) {
    for (uint32_t i = TMP; i < g_files_used; i++) {
        const disk_file_t* const file = &g_files[i];
        if (file->name != nullptr && file->dir == dir && strlen(file->name) == length
            && memcmp(file->name, name, length) == 0) {
            return i;
        }
    }
    return -ENOENT;
}

static bool is_dir(int64_t file) { return file >= 0 && g_files[file].is_dir; }

/* One step of `walk`, from the directory `from`. */
static place_t step(uint32_t from, const char* name, size_t length) {
    if (length == 1 && name[0] == '.') return (place_t){ .file = from, .dir = from };
    if (length == 2 && name[0] == '.' && name[1] == '.') {
        return (place_t){ .file = g_files[from].dir, .dir = g_files[from].dir };
    }
    return (place_t){ .file = find(from, name, length), .dir = from, .name = name, .length = length };
}

/* Gives 0, or why the path leads to no place. */
static int64_t walk(const char* path, place_t* place) {
    *place = (place_t){ .file = -ENOENT };
    const size_t size = strnlen(path, PATH_MAX);
    if (size == 0) return -ENOENT;
    if (size == PATH_MAX) return -ENAMETOOLONG;
    const uint32_t start = path[0] == '/' ? ROOT : WORKING_DIR;
    *place = (place_t){ .file = start, .dir = start };
    size_t i = strspn(path, "/");
    while (i < size) {
        if (place->file < 0) return -ENOENT;
        if (!is_dir(place->file)) return -ENOTDIR;
        const size_t length = strcspn(&path[i], "/");
        if (length > NAME_MAX) return -ENAMETOOLONG;
        *place = step((uint32_t)place->file, &path[i], length);
        i += length;
        const size_t slashes = strspn(&path[i], "/");
        place->slash = slashes > 0 && place->length > 0;
        i += slashes;
    }
    return 0;
}

/* The file that a path names, or why there is none. */
static int64_t file_at(const char* path) {
    place_t place;
    const int64_t code = walk(path, &place);
    if (code < 0) return code;
    return place.slash && place.file >= 0 && !is_dir(place.file) ? -ENOTDIR : place.file;
}

static void drop_if_unused(disk_file_t* file) {
    if (file->name == nullptr && file->opens == 0) disk_bytes_free(&file->data);
}

/* The caller owns the name. */
static disk_name_t name_at(const place_t* place) {
    char* const name = xmalloc(place->length + 1);
    memcpy(name, place->name, place->length);
    name[place->length] = '\0';
    return (disk_name_t){ .name = name, .dir = place->dir };
}

/* The file takes the name `to` over. */
static void set_name(uint32_t i, disk_name_t to) {
    disk_file_t* const file = &g_files[i];
    disk_stop_name(i, (disk_name_t){ .name = file->name, .dir = file->dir }, to);
    free(file->name);
    file->name = to.name;
    file->dir = to.dir;
}

static bool is_free(uint32_t i) {
    return g_files[i].name == nullptr && g_files[i].opens == 0 && disk_stop_release(i);
}

static uint32_t new_file(const place_t* place) {
    const disk_name_t name = name_at(place);
    disk_stop_operation("Create", &name);
    uint32_t i = FIRST_FILE;
    while (i < g_files_used && !is_free(i)) i++;
    if (i == g_files_used) {
        if (g_files_used == DISK_FILES_MAX) sim_exit_with(SIM_LIMIT, "limit-disk-files");
        g_files_used++;
    }
    g_files[i].differs = false;
    set_name(i, name);
    return i;
}

/* ---- open files ---- */

/* 0 to 2 are the files of the process. The next number is that of g_opens[0]. */
static bool is_standard(int64_t file) { return file <= STDERR_FILENO; }

static disk_open_t* open_of(int64_t file) {
    const int64_t i = file - (STDERR_FILENO + 1);
    GOO_ASSERT(i >= 0 && i < DISK_OPENS_MAX);
    GOO_ASSERT(g_opens[i].used);
    return &g_opens[i];
}

/* The order of the checks is that of Linux. */
static int64_t file_to_open(const char* path, int flags) {
    const bool creates = (flags & O_CREAT) != 0;
    place_t place;
    const int64_t code = walk(path, &place);
    if (code < 0) return code;
    if (creates && place.slash) return -EISDIR;
    if (place.file < 0) return creates ? new_file(&place) : place.file;
    if (creates && (flags & O_EXCL) != 0) return -EEXIST;
    if (!is_dir(place.file)) {
        if (place.slash) return -ENOTDIR;
        if ((flags & O_TRUNC) != 0) set_size((uint32_t)place.file, 0);
        return place.file;
    }
    const bool only_reads = (flags & (O_ACCMODE | O_TRUNC)) == O_RDONLY;
    return creates || !only_reads ? -EISDIR : place.file;
}

static int64_t open_now(const char* path, int flags) {
    const int access = flags & O_ACCMODE;
    if ((flags & ~(O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_SYNC | O_CLOEXEC)) != 0
        || (access != O_RDONLY && access != O_WRONLY && access != O_RDWR)) {
        return -EINVAL;
    }
    uint32_t i = 0;
    while (i < DISK_OPENS_MAX && g_opens[i].used) i++;
    if (i == DISK_OPENS_MAX) return -EMFILE;
    const int64_t file = file_to_open(path, flags);
    if (file < 0) return file;
    g_files[file].opens++;
    g_opens[i] = (disk_open_t){
        .used = true,
        .can_read = access != O_WRONLY,
        .can_write = access != O_RDONLY,
        .appends = (flags & O_APPEND) != 0,
        .syncs = (flags & O_SYNC) == O_SYNC,
        .file = (uint32_t)file,
    };
    return (int64_t)i + STDERR_FILENO + 1;
}

int64_t goo_file_open(const char* path, int flags, uint32_t perm) {
    (void)perm;
    goo_file_wait_begin(true);
    take_time(CALL_EXPONENT_MIN, CALL_EXPONENT_MAX);
    const int64_t file = open_now(path, flags);
    sim_trace_note("disk_open", (uint64_t)file, (uint64_t)flags);
    goo_file_wait_end(true);
    return file;
}

int64_t goo_file_close(int64_t file) {
    if (is_standard(file)) return close((int)file) == 0 ? 0 : -(int64_t)errno;
    disk_open_t* const open = open_of(file);
    disk_file_t* const on_disk = &g_files[open->file];
    open->used = false;
    on_disk->opens--;
    drop_if_unused(on_disk);
    return 0;
}

/* ---- reads and writes ---- */

/* The bytes of a read that are in memory: none, the pages at its start, or all. */
static size_t bytes_in_memory(size_t size, int64_t offset) {
    enum { NONE, FIRST_PAGES, KINDS = 4 };
    if (size == 0 || size > FIRST_TRY_MAX) return 0;
    const uint32_t kind = sim_random_below(KINDS);
    if (kind == NONE) return 0;
    const int64_t first = offset / PAGE_BYTES;
    const uint32_t borders = (uint32_t)(((offset + (int64_t)size - 1) / PAGE_BYTES) - first);
    if (kind != FIRST_PAGES || borders == 0) return size;
    return (size_t)(((first + 1 + sim_random_below(borders)) * PAGE_BYTES) - offset);
}

static int64_t read_at(const disk_open_t* open, void* data, size_t size, int64_t offset) {
    const disk_file_t* const file = &g_files[open->file];
    if (!open->can_read) return -EBADF;
    if (file->is_dir) return -EISDIR;
    if (offset > FILE_SIZE_MAX) return 0;
    const size_t in_memory = bytes_in_memory(size, offset);
    if (in_memory > 0) {
        const int64_t n = (int64_t)disk_bytes_get(&file->data, data, in_memory, offset);
        sim_trace_note("disk_cached", open->file, (uint64_t)n);
        goo_sched_kept_token();
        return n;
    }
    goo_file_wait_begin(true);
    take_time(READ_EXPONENT_MIN, READ_EXPONENT_MAX);
    const int64_t n = (int64_t)disk_bytes_get(&file->data, data, size, offset);
    sim_trace_note("disk_read", open->file, (uint64_t)n);
    goo_file_wait_end(true);
    return n;
}

int64_t goo_file_read(int64_t file, void* data, size_t size) {
    if (is_standard(file)) return -EINVAL;   /* os.ReadLine has its own read */
    disk_open_t* const open = open_of(file);
    const int64_t n = read_at(open, data, size, open->position);
    if (n > 0) open->position += n;
    return n;
}

int64_t goo_file_pread(int64_t file, void* data, size_t size, int64_t offset) {
    if (offset < 0) return -EINVAL;
    return is_standard(file) ? -ESPIPE : read_at(open_of(file), data, size, offset);
}

/* As in file_posix.c: a signal or a full pipe is no error. */
static int64_t standard_write(int fd, const void* data, size_t size) {
    goo_file_wait_begin(false);
    ssize_t n = write(fd, data, size);
    while (n < 0 && (errno == EINTR || errno == EAGAIN)) {
        struct pollfd full = { .fd = fd, .events = POLLOUT };
        if (errno == EAGAIN) (void)poll(&full, 1, -1);
        n = write(fd, data, size);
    }
    const int64_t code = n < 0 ? -(int64_t)errno : n;
    goo_file_wait_end(false);
    return code;
}

/* A null `offset` is the position of the file. */
static int64_t write_at(disk_open_t* open, const void* data, size_t size, const int64_t* offset) {
    if (!open->can_write) return -EBADF;
    goo_file_wait_begin(true);
    if (open->syncs) take_time(SYNC_EXPONENT_MIN, SYNC_EXPONENT_MAX);
    else take_time(CALL_EXPONENT_MIN, CALL_EXPONENT_MAX);
    const disk_file_t* const file = &g_files[open->file];
    const int64_t position = offset != nullptr ? *offset : open->position;
    const int64_t at = open->appends ? file->data.size : position;
    const int64_t n = put_bytes(open, data, size, at);
    if (offset == nullptr && n > 0) open->position = at + n;
    sim_trace_note("disk_write", open->file, (uint64_t)at);
    goo_file_wait_end(true);
    return n;
}

int64_t goo_file_write(int64_t file, const void* data, size_t size) {
    return is_standard(file) ? standard_write((int)file, data, size) : write_at(open_of(file), data, size, nullptr);
}

int64_t goo_file_pwrite(int64_t file, const void* data, size_t size, int64_t offset) {
    if (offset < 0) return -EINVAL;
    return is_standard(file) ? -ESPIPE : write_at(open_of(file), data, size, &offset);
}

int64_t goo_file_truncate(int64_t file, int64_t size) {
    if (size < 0 || is_standard(file) || !open_of(file)->can_write) return -EINVAL;
    if (size > FILE_SIZE_MAX) return -EFBIG;
    const uint32_t on_disk = open_of(file)->file;
    goo_file_wait_begin(true);
    take_time(CALL_EXPONENT_MIN, CALL_EXPONENT_MAX);
    set_size(on_disk, size);
    sim_trace_note("disk_trunc", on_disk, (uint64_t)size);
    goo_file_wait_end(true);
    return 0;
}

int64_t goo_file_sync(int64_t file) {
    if (is_standard(file)) return -EINVAL;   /* as for a pipe */
    const uint32_t on_disk = open_of(file)->file;
    const uint64_t last_change = disk_stop_last_change();
    goo_file_wait_begin(true);
    take_time(SYNC_EXPONENT_MIN, SYNC_EXPONENT_MAX);
    const disk_name_t name = name_of(on_disk);
    disk_stop_operation("Sync", &name);
    const int64_t error = end_sync(on_disk, last_change);
    sim_trace_note("disk_sync", on_disk, 0);
    goo_file_wait_end(true);
    return error;
}

/* ---- calls on names ---- */

/* The rule of Go for a directory `to`, then the checks of rename(2) in their order. */
static int64_t rename_now(const char* from, const char* to) {
    place_t old;
    place_t new;
    const int64_t old_code = walk(from, &old);
    const int64_t new_code = walk(to, &new);
    if (new_code == 0 && is_dir(new.file)) {
        const int64_t file = file_at(from);
        if (file < 0) return file;
        if (file != new.file || strcmp(from, to) == 0) return -EEXIST;
    }
    if (old_code < 0) return old_code;
    if (new_code < 0) return new_code;
    if (old.length == 0 || new.length == 0) return -EBUSY;
    if (old.file < 0) return old.file;
    if (old.file == new.file) return 0;
    if (is_dir(old.file)) return -EBUSY;
    if (old.slash || new.slash) return -ENOTDIR;
    const disk_name_t name = name_at(&new);
    disk_stop_operation("Rename to", &name);
    set_name((uint32_t)old.file, name);
    if (new.file >= 0) {
        disk_file_t* const replaced = &g_files[new.file];
        free(replaced->name);
        replaced->name = nullptr;
        drop_if_unused(replaced);
    }
    return 0;
}

int64_t goo_file_rename(const char* from, const char* to) {
    goo_file_wait_begin(true);
    take_time(CALL_EXPONENT_MIN, CALL_EXPONENT_MAX);
    const int64_t code = rename_now(from, to);
    sim_trace_note("disk_rename", (uint64_t)-code, 0);
    goo_file_wait_end(true);
    return code;
}

static int64_t size_of(int64_t file) {
    return g_files[file].is_dir ? PAGE_BYTES : g_files[file].data.size;
}

int64_t goo_file_path_size(const char* path) {
    goo_file_wait_begin(true);
    take_time(CALL_EXPONENT_MIN, CALL_EXPONENT_MAX);
    const int64_t file = file_at(path);
    const int64_t size = file < 0 ? file : size_of(file);
    goo_file_wait_end(true);
    return size;
}

int64_t goo_file_size(int64_t file) {
    return is_standard(file) ? 0 : size_of(open_of(file)->file);
}

/* ---- the start of the program ---- */

void sim_disk_begin(const char* image, uint32_t start, uint64_t stop_at) {
    disk_stop_begin(image, start, stop_at, DISK_FILES_MAX);
    sim_at_success(disk_stop_end);
    disk_name_t* const names = xcalloc(DISK_FILES_MAX, sizeof *names);
    disk_stop_names_now(names);
    for (uint32_t i = FIRST_FILE; i < DISK_FILES_MAX; i++) {
        if (names[i].name == nullptr && disk_stop_release(i)) continue;
        g_files_used = i + 1;
        g_files[i].name = names[i].name;
        g_files[i].dir = names[i].dir;
        if (names[i].name != nullptr) g_files[i].data = disk_stop_data_now(i);
    }
    free(names);
}
