/* src/runtime/sim/disk_data.c: see disk_data.h. */
#include "disk_data.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"

#define FIRST_ROOM 4096u

struct disk_change {
    disk_change_t* next;
    uint64_t       number;
    int64_t        offset;      /* of a write; the new size of a truncate */
    size_t         size;        /* of a write */
    bool           truncates;
    unsigned char  bytes[];     /* of a write */
};

/* ---- bytes ---- */

static size_t g_room;   /* of all files and changes */

static void take_room(size_t room) {
    if (room > DISK_BYTES_MAX - g_room) sim_exit_with(SIM_LIMIT, "limit-disk-bytes");
    g_room += room;
}

void disk_bytes_free(disk_bytes_t* file) {
    g_room -= file->room;
    free(file->bytes);
    *file = (disk_bytes_t){ 0 };
}

void disk_bytes_resize(disk_bytes_t* file, int64_t size) {
    GOO_ASSERT(size >= 0);
    if ((uint64_t)size > file->room) {
        size_t room = file->room == 0 ? FIRST_ROOM : file->room;
        while (room < (uint64_t)size) room *= 2;
        take_room(room - file->room);
        file->bytes = xrealloc(file->bytes, room);
        file->room = room;
    }
    if (size > file->size) {
        GOO_ASSERT(file->bytes != nullptr);
        memset(&file->bytes[file->size], 0, (size_t)(size - file->size));
    }
    file->size = size;
}

void disk_bytes_put(disk_bytes_t* file, const void* data, size_t size, int64_t offset) {
    GOO_ASSERT(offset >= 0);
    if (size == 0) return;
    const int64_t end = offset + (int64_t)size;
    if (end > file->size) disk_bytes_resize(file, end);
    GOO_ASSERT(file->bytes != nullptr);
    memcpy(&file->bytes[offset], data, size);
}

size_t disk_bytes_get(const disk_bytes_t* file, void* data, size_t size, int64_t offset) {
    if (offset >= file->size) return 0;
    const size_t left = (size_t)(file->size - offset);
    const size_t n = size < left ? size : left;
    if (n > 0) memcpy(data, &file->bytes[offset], n);
    return n;
}

/* ---- the history of a file ---- */

static disk_change_t* add_change(disk_history_t* history, uint64_t number, size_t size) {
    GOO_ASSERT(history->newest == nullptr || history->newest->number < number);
    take_room(sizeof(disk_change_t) + size);
    disk_change_t* const change = xmalloc(sizeof *change + size);
    *change = (disk_change_t){ .number = number, .size = size };
    if (history->newest == nullptr) history->oldest = change;
    else history->newest->next = change;
    history->newest = change;
    return change;
}

void disk_history_write(disk_history_t* history, uint64_t number, const void* data, size_t size, int64_t offset) {
    if (size == 0) return;
    disk_change_t* const change = add_change(history, number, size);
    change->offset = offset;
    memcpy(change->bytes, data, size);
}

void disk_history_truncate(disk_history_t* history, uint64_t number, int64_t size) {
    disk_change_t* const change = add_change(history, number, 0);
    change->truncates = true;
    change->offset = size;
}

static void drop_oldest(disk_history_t* history) {
    disk_change_t* const change = history->oldest;
    history->oldest = change->next;
    if (history->oldest == nullptr) history->newest = nullptr;
    g_room -= sizeof *change + change->size;
    free(change);
}

bool disk_history_waits(const disk_history_t* history, uint64_t number) {
    return history->oldest != nullptr && history->oldest->number <= number;
}

void disk_history_confirm(disk_history_t* history, uint64_t number) {
    while (disk_history_waits(history, number)) {
        const disk_change_t* const change = history->oldest;
        if (change->truncates) disk_bytes_resize(&history->confirmed, change->offset);
        else disk_bytes_put(&history->confirmed, change->bytes, change->size, change->offset);
        drop_oldest(history);
    }
}

void disk_history_free(disk_history_t* history) {
    while (history->oldest != nullptr) drop_oldest(history);
    disk_bytes_free(&history->confirmed);
}

void disk_history_fail(disk_history_t* history, uint64_t number, disk_choose_t* choose, void* context) {
    disk_history_t failed = { .confirmed = history->confirmed };
    disk_change_t** end = &failed.oldest;
    while (disk_history_waits(history, number)) {
        failed.newest = history->oldest;
        history->oldest = failed.newest->next;
        failed.newest->next = nullptr;
        *end = failed.newest;
        end = &failed.newest->next;
    }
    if (history->oldest == nullptr) history->newest = nullptr;
    history->confirmed = disk_history_cut(&failed, choose, context);
    disk_history_free(&failed);
}

int64_t disk_history_block(const disk_history_t* history, disk_choose_t* choose, void* context) {
    uint32_t writes = 0;
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) writes += c->truncates ? 0 : 1;
    if (writes == 0) return -1;
    uint32_t skip = choose(context, writes);
    const disk_change_t* c = history->oldest;
    while (c->truncates || skip > 0) {
        skip -= c->truncates ? 0 : 1;
        c = c->next;
    }
    const int64_t first = c->offset / DISK_BLOCK_BYTES;
    const int64_t last = (c->offset + (int64_t)c->size - 1) / DISK_BLOCK_BYTES;
    return (first + choose(context, (uint32_t)(last - first) + 1)) * DISK_BLOCK_BYTES;
}

/* ---- the disk between two processes ---- */

void disk_image_put(FILE* image, const void* data, size_t size) {
    if (size > 0 && fwrite(data, size, 1, image) != 1) sim_exit_with(SIM_INVARIANT, "disk-image-write");
}

void disk_image_get(FILE* image, void* data, size_t size) {
    if (size > 0 && fread(data, size, 1, image) != 1) sim_exit_with(SIM_INVARIANT, "disk-image-read");
}

void disk_history_save(const disk_history_t* history, FILE* image) {
    disk_image_put(image, &history->confirmed.size, sizeof history->confirmed.size);
    disk_image_put(image, history->confirmed.bytes, (size_t)history->confirmed.size);
    uint32_t changes = 0;
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) changes++;
    disk_image_put(image, &changes, sizeof changes);
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) {
        disk_image_put(image, c, offsetof(disk_change_t, bytes));
        disk_image_put(image, c->bytes, c->size);
    }
}

void disk_history_load(disk_history_t* history, FILE* image) {
    GOO_ASSERT(history->oldest == nullptr && history->confirmed.bytes == nullptr);
    int64_t size = 0;
    disk_image_get(image, &size, sizeof size);
    disk_bytes_resize(&history->confirmed, size);
    disk_image_get(image, history->confirmed.bytes, (size_t)size);
    uint32_t changes = 0;
    disk_image_get(image, &changes, sizeof changes);
    for (uint32_t i = 0; i < changes; i++) {
        disk_change_t saved;
        disk_image_get(image, &saved, offsetof(disk_change_t, bytes));
        disk_change_t* const change = add_change(history, saved.number, saved.size);
        change->truncates = saved.truncates;
        change->offset = saved.offset;
        disk_image_get(image, change->bytes, saved.size);
    }
}

/* ---- a power cut ---- */

uint32_t disk_keep_all(void* context, uint32_t bound) {
    (void)context;
    return bound - 1;
}

/* The size after `change`, for a file of `size` bytes. */
static int64_t size_after(const disk_change_t* change, int64_t size) {
    if (change->truncates) return change->offset;
    const int64_t end = change->offset + (int64_t)change->size;
    return end > size ? end : size;
}

/* The part [from, to) of a sector that a change writes. A truncate writes zeros. */
typedef struct {
    int64_t from;
    int64_t to;
} part_t;

static part_t part_of(const disk_change_t* change, int64_t old_size, int64_t sector) {
    const int64_t from = change->offset > sector ? change->offset : sector;
    const int64_t end = change->truncates ? old_size : change->offset + (int64_t)change->size;
    const int64_t sector_end = sector + DISK_SECTOR_BYTES;
    return (part_t){ .from = from, .to = end < sector_end ? end : sector_end };
}

/* The zeros of a truncate go to the disk with the last block that the file keeps. */
static bool zeros_reach(const disk_change_t* truncate, int64_t sector) {
    return truncate->offset % DISK_BLOCK_BYTES != 0
        && sector / DISK_BLOCK_BYTES == truncate->offset / DISK_BLOCK_BYTES;
}

/* A large file has many sectors, so a free choice for each one almost never loses all data,
 * and almost never keeps it all. A real cut often does. */
typedef enum { ALL_DATA_LOST, ALL_DATA_KEPT, EACH_SECTOR_ALONE, DATA_KINDS = 4 } data_kind_t;

static uint32_t writes_kept(uint32_t writes, uint32_t kind, disk_choose_t* choose, void* context) {
    if (writes == 0 || kind == ALL_DATA_LOST) return 0;
    return kind == ALL_DATA_KEPT ? writes : choose(context, writes + 1);
}

/* Puts one sector into `after`: the changes of the size up to the change `last_size`
 * survived. */
static void cut_sector(const disk_history_t* history, uint64_t last_size, int64_t sector, disk_bytes_t* after,
                       uint32_t kind, disk_choose_t* choose, void* context) {
    uint32_t writes = 0;
    int64_t size = history->confirmed.size;
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) {
        const part_t part = part_of(c, size, sector);
        if (part.from < part.to && (!c->truncates || zeros_reach(c, sector))) writes++;
        size = size_after(c, size);
    }
    uint32_t survive = writes_kept(writes, kind, choose, context);

    unsigned char data[DISK_SECTOR_BYTES] = { 0 };
    (void)disk_bytes_get(&history->confirmed, data, sizeof data, sector);
    size = history->confirmed.size;
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) {
        const part_t part = part_of(c, size, sector);
        size = size_after(c, size);
        if (part.from >= part.to) continue;
        const bool written = survive > 0 && (!c->truncates || zeros_reach(c, sector));
        if (written) survive--;
        const size_t n = (size_t)(part.to - part.from);
        if (c->truncates && (written || c->number <= last_size)) memset(&data[part.from - sector], 0, n);
        if (!c->truncates && written) memcpy(&data[part.from - sector], &c->bytes[part.from - c->offset], n);
    }
    const int64_t left = after->size - sector;
    disk_bytes_put(after, data, (size_t)(left < DISK_SECTOR_BYTES ? left : DISK_SECTOR_BYTES), sector);
}

/* The first size that `change` can leave on a file of `size` bytes, or `size` when it does
 * not change it. A write that makes the file longer does so block by block. */
static int64_t next_size(const disk_change_t* change, int64_t size) {
    const int64_t end = size_after(change, size);
    if (change->truncates || end == size) return end;
    const int64_t start = change->offset > size ? change->offset : size;
    const int64_t border = (start / DISK_BLOCK_BYTES + 1) * DISK_BLOCK_BYTES;
    return border < end ? border : end;
}

disk_bytes_t disk_history_cut(const disk_history_t* history, disk_choose_t* choose, void* context) {
    uint32_t sizes = 0;
    int64_t size = history->confirmed.size;
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) {
        for (int64_t next = next_size(c, size); next != size; next = next_size(c, size)) {
            size = next;
            sizes++;
        }
    }
    uint32_t survive = sizes == 0 ? 0 : choose(context, sizes + 1);

    uint64_t last_size = 0;
    size = history->confirmed.size;
    for (const disk_change_t* c = history->oldest; c != nullptr; c = c->next) {
        for (int64_t next = next_size(c, size); next != size && survive > 0; next = next_size(c, size)) {
            size = next;
            last_size = c->number;
            survive--;
        }
    }
    const uint32_t kind = history->oldest == nullptr ? ALL_DATA_LOST : choose(context, DATA_KINDS);
    disk_bytes_t after = { 0 };
    disk_bytes_resize(&after, size);
    for (int64_t sector = 0; sector < size; sector += DISK_SECTOR_BYTES) {
        cut_sector(history, last_size, sector, &after, kind, choose, context);
    }
    return after;
}
