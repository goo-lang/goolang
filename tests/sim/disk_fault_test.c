/* A failed Sync and a damaged block in the history of a file (src/runtime/sim/disk_data.c).
 * disk_crash_test has the states of a power cut. */
#include "src/runtime/sim/disk_data.h"
#include "tests/unit/goo_check.h"

#include <string.h>

enum { BLOCK = DISK_BLOCK_BYTES, SECTOR = DISK_SECTOR_BYTES };

/* Gives each number in its turn, so a loop over `turn` sees many combinations. */
static uint32_t in_turn(void* context, uint32_t bound) {
    uint32_t* const turn = context;
    const uint32_t answer = *turn % bound;
    *turn /= bound;
    return answer;
}

static uint32_t first(void* context, uint32_t bound) {
    (void)context;
    (void)bound;
    return 0;
}

static void write_sectors(disk_history_t* history, uint64_t number, char letter, size_t sectors, int64_t at) {
    unsigned char data[2 * SECTOR];
    memset(data, letter, sizeof data);
    disk_history_write(history, number, data, sectors * SECTOR, at * SECTOR);
}

/* The first letter of each sector after a Sync that succeeds. */
static void letters_after_sync(disk_history_t* history, char* letters) {
    disk_history_confirm(history, UINT64_MAX);
    int64_t n = 0;
    for (; n * SECTOR < history->confirmed.size; n++) letters[n] = (char)history->confirmed.bytes[n * SECTOR];
    letters[n] = '\0';
}

static disk_history_t two_sectors(void) {
    disk_history_t history = { 0 };
    write_sectors(&history, 1, 'A', 2, 0);
    disk_history_confirm(&history, 1);
    return history;
}

static void failed_sync(void) {
    goo_check_row(1, "a Sync after a failed one does not bring the bytes back");
    bool saw_old = false;
    bool saw_part = false;
    bool saw_other = false;
    for (uint32_t turns = 0; turns < 256; turns++) {
        disk_history_t history = two_sectors();
        write_sectors(&history, 2, 'B', 2, 0);
        uint32_t turn = turns;
        disk_history_fail(&history, 2, in_turn, &turn);
        char letters[8];
        letters_after_sync(&history, letters);
        saw_old = saw_old || strcmp(letters, "AA") == 0;
        saw_part = saw_part || strcmp(letters, "AB") == 0;
        saw_other = saw_other || strspn(letters, "AB") != 2;
        disk_history_free(&history);
    }
    goo_check(saw_old, "the disk can have the old bytes");
    goo_check(saw_part, "the disk can have a part of the new bytes");
    goo_check(!saw_other, "the disk has no other bytes");
}

static void later_write(void) {
    goo_check_row(2, "a write after the start of the failed Sync is not lost");
    disk_history_t history = two_sectors();
    write_sectors(&history, 2, 'B', 2, 0);
    write_sectors(&history, 3, 'C', 1, 1);
    goo_check(disk_history_waits(&history, 2) && !disk_history_waits(&history, 1), "the Sync has one write to do");
    disk_history_fail(&history, 2, first, nullptr);
    write_sectors(&history, 4, 'D', 1, 2);
    char letters[8];
    letters_after_sync(&history, letters);
    goo_check(strcmp(letters, "ACD") == 0, "the later writes are there");
    disk_history_free(&history);
}

static void block_in_progress(void) {
    goo_check_row(3, "only a block with a write that no Sync confirmed can be damaged");
    disk_history_t history = two_sectors();
    goo_check(disk_history_block(&history, first, nullptr) == -1, "a safe file has no such block");
    disk_history_truncate(&history, 2, SECTOR);
    goo_check(disk_history_block(&history, first, nullptr) == -1, "a truncate writes no data");
    write_sectors(&history, 3, 'B', 2, 5 * BLOCK / SECTOR - 1);
    write_sectors(&history, 4, 'C', 1, 9 * BLOCK / SECTOR);
    bool blocks[12] = { false };
    for (uint32_t turns = 0; turns < 16; turns++) {
        uint32_t turn = turns;
        const int64_t block = disk_history_block(&history, in_turn, &turn);
        goo_check(block >= 0 && block % BLOCK == 0 && block / BLOCK < 12, "the start of a block");
        if (block >= 0 && block / BLOCK < 12) blocks[block / BLOCK] = true;
    }
    goo_check(blocks[4] && blocks[5] && blocks[9], "each block of each write");
    blocks[4] = blocks[5] = blocks[9] = false;
    goo_check(memchr(blocks, true, sizeof blocks) == nullptr, "no other block");
    disk_history_free(&history);
}

int main(void) {
    goo_check_expect(3);
    failed_sync();
    later_write();
    block_in_progress();
    return goo_check_done("disk_fault_test");
}
