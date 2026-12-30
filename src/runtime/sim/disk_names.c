/* src/runtime/sim/disk_names.c: see disk_names.h. */
#include "disk_names.h"

#include <stdlib.h>
#include <string.h>

struct disk_naming {
    disk_naming_t* next;
    disk_naming_t* previous;
    uint64_t       number;
    uint32_t       file;
    uint32_t       from_dir;   /* of the earlier name; `to.dir` when there was none */
    disk_name_t    to;
    bool           is_safe;    /* the Sync that is in progress confirms it */
};

disk_names_t disk_names_new(uint32_t files) {
    return (disk_names_t){
        .confirmed = xcalloc(files, sizeof(disk_name_t)),
        .marks = xcalloc(files, sizeof(bool)),
        .files = files,
    };
}

static void drop_change(disk_names_t* names, disk_naming_t* change) {
    if (change->previous == nullptr) names->oldest = change->next;
    else change->previous->next = change->next;
    if (change->next == nullptr) names->newest = change->previous;
    else change->next->previous = change->previous;
    free(change->to.name);
    free(change);
}

void disk_names_free(disk_names_t* names) {
    while (names->oldest != nullptr) drop_change(names, names->oldest);
    for (uint32_t i = 0; i < names->files; i++) free(names->confirmed[i].name);
    free(names->confirmed);
    free(names->marks);
    *names = (disk_names_t){ 0 };
}

void disk_names_change(disk_names_t* names, uint64_t number, uint32_t file, disk_name_t from, disk_name_t to) {
    GOO_ASSERT(file < names->files && to.dir < names->files);
    GOO_ASSERT(names->newest == nullptr || names->newest->number < number);
    disk_naming_t* const change = xmalloc(sizeof *change);
    *change = (disk_naming_t){
        .previous = names->newest,
        .number = number,
        .file = file,
        .from_dir = from.name == nullptr ? to.dir : from.dir,
        .to = { .name = xstrdup(to.name), .dir = to.dir },
    };
    if (names->newest == nullptr) names->oldest = change;
    else names->newest->next = change;
    names->newest = change;
}

static void set_name(disk_name_t* names, uint32_t files, const disk_naming_t* change) {
    for (uint32_t i = 0; i < files; i++) {
        if (names[i].name != nullptr && names[i].dir == change->to.dir && strcmp(names[i].name, change->to.name) == 0) {
            free(names[i].name);
            names[i].name = nullptr;
        }
    }
    free(names[change->file].name);
    names[change->file] = (disk_name_t){ .name = xstrdup(change->to.name), .dir = change->to.dir };
}

static void clear_marks(const disk_names_t* names) { memset(names->marks, 0, names->files * sizeof(bool)); }

/* From new to old: a change of two directories is safe in both, so the earlier changes of
 * the other directory are safe too. */
static void mark_safe_changes(const disk_names_t* names, uint32_t dir, uint64_t number) {
    bool* const safe_dirs = names->marks;
    clear_marks(names);
    safe_dirs[dir] = true;
    for (disk_naming_t* c = names->newest; c != nullptr; c = c->previous) {
        c->is_safe = c->number <= number && (safe_dirs[c->from_dir] || safe_dirs[c->to.dir]);
        if (!c->is_safe) continue;
        safe_dirs[c->from_dir] = true;
        safe_dirs[c->to.dir] = true;
    }
}

void disk_names_confirm(disk_names_t* names, uint32_t dir, uint64_t number) {
    mark_safe_changes(names, dir, number);
    disk_naming_t* next = nullptr;
    for (disk_naming_t* c = names->oldest; c != nullptr; c = next) {
        next = c->next;
        if (!c->is_safe) continue;
        set_name(names->confirmed, names->files, c);
        drop_change(names, c);
    }
}

bool disk_names_can_return(const disk_names_t* names, uint32_t file) {
    const disk_naming_t* c = names->oldest;
    while (c != nullptr && c->file != file) c = c->next;
    return c != nullptr || names->confirmed[file].name != nullptr;
}

void disk_names_set(disk_names_t* names, const disk_name_t* after) {
    while (names->oldest != nullptr) drop_change(names, names->oldest);
    for (uint32_t i = 0; i < names->files; i++) {
        free(names->confirmed[i].name);
        names->confirmed[i] = (disk_name_t){ .dir = after[i].dir };
        if (after[i].name != nullptr) names->confirmed[i].name = xstrdup(after[i].name);
    }
}

/* ---- the disk between two processes ---- */

static void save_name(const disk_name_t* name, FILE* image) {
    const size_t bytes = name->name == nullptr ? 0 : strlen(name->name) + 1;
    disk_image_put(image, &name->dir, sizeof name->dir);
    disk_image_put(image, &bytes, sizeof bytes);
    disk_image_put(image, name->name, bytes);
}

static disk_name_t load_name(FILE* image) {
    disk_name_t name = { 0 };
    size_t bytes = 0;
    disk_image_get(image, &name.dir, sizeof name.dir);
    disk_image_get(image, &bytes, sizeof bytes);
    if (bytes == 0) return name;
    name.name = xmalloc(bytes);
    disk_image_get(image, name.name, bytes);
    return name;
}

void disk_names_save(const disk_names_t* names, FILE* image) {
    for (uint32_t i = 0; i < names->files; i++) save_name(&names->confirmed[i], image);
    uint32_t changes = 0;
    for (const disk_naming_t* c = names->oldest; c != nullptr; c = c->next) changes++;
    disk_image_put(image, &changes, sizeof changes);
    for (const disk_naming_t* c = names->oldest; c != nullptr; c = c->next) {
        disk_image_put(image, c, sizeof *c);
        save_name(&c->to, image);
    }
}

void disk_names_load(disk_names_t* names, FILE* image) {
    for (uint32_t i = 0; i < names->files; i++) {
        free(names->confirmed[i].name);
        names->confirmed[i] = load_name(image);
    }
    uint32_t changes = 0;
    disk_image_get(image, &changes, sizeof changes);
    for (uint32_t i = 0; i < changes; i++) {
        disk_naming_t saved;
        disk_image_get(image, &saved, sizeof saved);
        disk_name_t to = load_name(image);
        /* disk_names_change reads only the directory of the earlier name. */
        disk_names_change(names, saved.number, saved.file, (disk_name_t){ .name = to.name, .dir = saved.from_dir }, to);
        free(to.name);
    }
}

void disk_names_cut(const disk_names_t* names, disk_name_t* after, disk_choose_t* choose, void* context) {
    for (uint32_t i = 0; i < names->files; i++) {
        const char* const name = names->confirmed[i].name;
        after[i] = (disk_name_t){ .name = name == nullptr ? nullptr : xstrdup(name), .dir = names->confirmed[i].dir };
    }
    uint32_t left = 0;
    for (const disk_naming_t* c = names->oldest; c != nullptr; c = c->next) left++;
    /* The first change of a directory that is lost loses each later one of it. */
    bool* const lost_dirs = names->marks;
    clear_marks(names);
    for (const disk_naming_t* c = names->oldest; c != nullptr; c = c->next, left--) {
        const bool survives = !lost_dirs[c->from_dir] && !lost_dirs[c->to.dir] && choose(context, left + 1) != 0;
        if (survives) {
            set_name(after, names->files, c);
        } else {
            lost_dirs[c->from_dir] = true;
            lost_dirs[c->to.dir] = true;
        }
    }
}
