/* src/runtime/sim/disk_stop.h: a stop of the computer (--fault=power-cut) or of the process
 * (--fault=kill), and the disk that the next start of the program gets.
 *
 * It holds what is safe on the disk, and each change since then. sim_disk.c tells it about
 * each change, and holds what the running program sees. `--fault=sync-error` needs the
 * changes too. Without one of these faults it keeps nothing, and each call does nothing. */
#ifndef GOO_SIM_DISK_STOP_H
#define GOO_SIM_DISK_STOP_H

#include "disk_names.h"

/* Before the program runs. `image` is nullptr when no fault stops it. `start` counts from 0. A start after the first one gets the disk
 * in the file `image`. A stop writes that file and ends the process with SIM_STOPPED. The
 * seed selects the operation before which the first start stops, or `stop_at` when it is
 * not 0: then no later start stops. */
void disk_stop_begin(const char* image, uint32_t start, uint64_t stop_at, uint32_t files);

/* An operation of the disk begins to have an effect: `what` it does, and with which file.
 * The computer can stop before it, and then the call does not return. */
void disk_stop_operation(const char* what, const disk_name_t* file);
/* The program ended with status 0. The computer can stop after its last operation. */
void disk_stop_end(void);

void disk_stop_write(uint32_t file, const void* data, size_t size, int64_t offset);
void disk_stop_truncate(uint32_t file, int64_t size);
void disk_stop_name(uint32_t file, disk_name_t from, disk_name_t to);

/* The number of the last change. A Sync that begins now confirms the changes up to it. */
uint64_t disk_stop_last_change(void);
void     disk_stop_sync_file(uint32_t file, uint64_t last_change);
/* With --fault=sync-error, the seed selects the Sync that fails: true, in place of
 * disk_stop_sync_file. Then the disk does not have all changes, and a later Sync that
 * succeeds does not write them. */
bool     disk_stop_fails_sync(uint32_t file, uint64_t last_change);
void     disk_stop_sync_dir(uint32_t dir, uint64_t last_change);

/* The program has no name and no open file for `file`. False when a power cut can give the
 * file its name again, so its number stays in use. */
bool         disk_stop_release(uint32_t file);
/* What a program that starts now finds. The caller owns the results. */
void         disk_stop_names_now(disk_name_t* names);
disk_bytes_t disk_stop_data_now(uint32_t file);

#endif
