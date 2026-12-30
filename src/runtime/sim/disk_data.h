/* src/runtime/sim/disk_data.h: the bytes of one file of the simulated disk, and what a
 * power cut leaves of them. It does not know names, open files or time. */
#ifndef GOO_SIM_DISK_DATA_H
#define GOO_SIM_DISK_DATA_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define DISK_SECTOR_BYTES 512   /* a disk writes this much at once, or nothing of it */
#define DISK_BLOCK_BYTES  4096  /* a file system gives this much to a file */

/* A run that needs more than DISK_BYTES_MAX for all files ends with the verdict SIM_LIMIT. */
#define DISK_BYTES_MAX    268435456u   /* 256 MiB */

typedef struct {
    unsigned char* bytes;
    int64_t        size;
    size_t         room;   /* the bytes that `bytes` can hold */
} disk_bytes_t;

/* New bytes are zeros. */
void   disk_bytes_resize(disk_bytes_t* file, int64_t size);
void   disk_bytes_put(disk_bytes_t* file, const void* data, size_t size, int64_t offset);
size_t disk_bytes_get(const disk_bytes_t* file, void* data, size_t size, int64_t offset);
void   disk_bytes_free(disk_bytes_t* file);

/* Gives a number below `bound`. The simulator asks the seed. A test counts through all
 * answers, so it sees each state that a power cut can leave. */
typedef uint32_t disk_choose_t(void* context, uint32_t bound);

/* The answers with which each change survives. */
uint32_t disk_keep_all(void* context, uint32_t bound);

typedef struct disk_change disk_change_t;

/* The bytes that a Sync made safe, and each change since then in its order. The `number`
 * of a change is greater than that of each earlier one. */
typedef struct {
    disk_bytes_t   confirmed;
    disk_change_t* oldest;
    disk_change_t* newest;
} disk_history_t;

void disk_history_write(disk_history_t* history, uint64_t number, const void* data, size_t size, int64_t offset);
void disk_history_truncate(disk_history_t* history, uint64_t number, int64_t size);
/* A Sync that began after the change `number` and is done now. */
void disk_history_confirm(disk_history_t* history, uint64_t number);
/* True when a Sync that began after the change `number` has something to write. */
bool disk_history_waits(const disk_history_t* history, uint64_t number);
/* A Sync that began after the change `number` failed. The changes up to it leave a state that
 * a power cut could leave, and no later Sync brings back what is absent. */
void disk_history_fail(disk_history_t* history, uint64_t number, disk_choose_t* choose, void* context);
void disk_history_free(disk_history_t* history);

/* The start of one block that a change since the last Sync wrote, or -1. */
int64_t disk_history_block(const disk_history_t* history, disk_choose_t* choose, void* context);

/* A disk goes from one process to the next one in a file of the computer. Only the same
 * binary reads it, so it has no version. */
void disk_history_save(const disk_history_t* history, FILE* image);
void disk_history_load(disk_history_t* history, FILE* image);
void disk_image_put(FILE* image, const void* data, size_t size);
void disk_image_get(FILE* image, void* data, size_t size);

/* One state that a power cut can leave. The caller owns it.
 *
 *   SIZE. A prefix of the changes of the size survives. A write that makes the file longer
 *         does so block by block.
 *   DATA. For each sector, a prefix of its changes survives. The sectors are independent.
 *   BOTH. What a surviving truncate removed does not come back.
 *
 * A truncate also writes zeros over the rest of its last block. These zeros can survive
 * when the new size does not. */
disk_bytes_t disk_history_cut(const disk_history_t* history, disk_choose_t* choose, void* context);

#endif
