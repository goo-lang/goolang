/* src/runtime/sim/disk_names.h: the names of the simulated disk, and what a power cut
 * leaves of them. A file is a number, and it has one name at most. */
#ifndef GOO_SIM_DISK_NAMES_H
#define GOO_SIM_DISK_NAMES_H

#include <stdint.h>

#include "disk_data.h"

typedef struct {
    char*    name;   /* nullptr: the file has no name */
    uint32_t dir;    /* the directory that has the name */
} disk_name_t;

typedef struct disk_naming disk_naming_t;

/* The names that a Sync of their directory made safe, and each change since then in its
 * order. A directory is the number of a file, below `files`. */
typedef struct {
    disk_name_t*   confirmed;   /* one for each file */
    bool*          marks;       /* one for each directory, for the loops of a call */
    uint32_t       files;
    disk_naming_t* oldest;
    disk_naming_t* newest;
} disk_names_t;

/* The names of an empty disk that can have `files` files. */
disk_names_t disk_names_new(uint32_t files);
void         disk_names_free(disk_names_t* names);

/* The file `file` gets the name `to`. It had `from`, or no name. A file with the name `to`
 * loses it. The `number` of a change is greater than that of each earlier one. */
void disk_names_change(disk_names_t* names, uint64_t number, uint32_t file, disk_name_t from, disk_name_t to);

/* A Sync of the directory `dir` that began after the change `number` and is done now. */
void disk_names_confirm(disk_names_t* names, uint32_t dir, uint64_t number);

/* True if a power cut can give the file a name. Its data must stay until then. */
bool disk_names_can_return(const disk_names_t* names, uint32_t file);

/* The disk has the names `after`, and all of them are safe. */
void disk_names_set(disk_names_t* names, const disk_name_t* after);

void disk_names_save(const disk_names_t* names, FILE* image);
void disk_names_load(disk_names_t* names, FILE* image);

/* One state that a power cut can leave: `after` gets a name, which the caller owns, for each
 * file. For each directory, a prefix of its changes survives. A change of two directories
 * survives in both or in none. */
void disk_names_cut(const disk_names_t* names, disk_name_t* after, disk_choose_t* choose, void* context);

#endif
