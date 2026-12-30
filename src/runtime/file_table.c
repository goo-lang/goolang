#include "src/runtime/file_table.h"

#include "goo_file.h"
#include "goo_os.h"
#include "runtime.h"

#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The state of a slot is one word, so a call needs no lock:
// generation (31 bits) | open (1 bit) | calls in progress (32 bits).
// Nobody can begin a call on a slot that is not open, so zeros are a free slot.
#define OPEN              ((uint64_t)1 << 32)
#define CALLS(state)      ((uint32_t)(state))
#define GENERATION(state) ((state) >> 33)
// file_generation_test sets a small maximum.
#ifndef GENERATION_MAX
#define GENERATION_MAX    (((uint64_t)1 << 31) - 1U)
#endif

#define CACHE_LINE 64

// Each slot has its own cache line, because calls on different files must not slow
// each other. A slot never moves: another thread can read it at each moment.
struct file_slot {
    __attribute__((aligned(CACHE_LINE))) _Atomic uint64_t state;
    int64_t file;
    _Atomic(goo_gmutex_t*) write_lock;   // made by the first write, and then of the slot
    uint32_t next_free;
};

// 1,048,576 files are the most that Linux permits a process.
enum { BLOCK_SLOTS = 64, BLOCKS = 1048576 / BLOCK_SLOTS, FIRST_FREE = 3 };

static struct file_slot g_first_block[BLOCK_SLOTS] = {
    [1] = { .state = OPEN, .file = STDOUT_FILENO },
    [2] = { .state = OPEN, .file = STDERR_FILENO },
};
static _Atomic(struct file_slot*) g_blocks[BLOCKS];   // the first one stays NULL

// The lock of goo_mutex_once protects the free slots. Only an add and a close take it.
static _Atomic(goo_mutex_t*) g_lock;
static uint32_t g_used = FIRST_FREE;   // no slot from here on was in use
static uint32_t g_free;                // the first slot of the free list, or 0

// The slot of a handle, or NULL. A handle can have any value, because it is a field
// of a Goo value.
static struct file_slot* slot_of(int64_t handle) {
    const uint32_t index = (uint32_t)handle;
    if ((handle < 0) || ((index / BLOCK_SLOTS) >= BLOCKS)) {
        return NULL;
    }
    struct file_slot* const block =
        (index < BLOCK_SLOTS) ? g_first_block
                              : atomic_load_explicit(&g_blocks[index / BLOCK_SLOTS], memory_order_acquire);
    return (block != NULL) ? &block[index % BLOCK_SLOTS] : NULL;
}

// The slot of an index that this table gave.
static struct file_slot* own_slot(uint32_t index) {
    struct file_slot* const slot = slot_of(index);
    GOO_ASSERT(slot != NULL);
    return slot;
}

static bool is_open(uint64_t state, int64_t handle) {
    return (GENERATION(state) == ((uint64_t)handle >> 32)) && ((state & OPEN) != 0U);
}

// Takes a free slot, or 0 when the table is full.
static uint32_t slot_take_locked(void) {
    if (g_free != 0U) {
        const uint32_t index = g_free;
        g_free = own_slot(index)->next_free;
        return index;
    }
    if (g_used == ((uint32_t)BLOCKS * BLOCK_SLOTS)) {
        return 0;
    }
    if ((g_used % BLOCK_SLOTS) == 0U) {
        struct file_slot* const block = aligned_alloc(CACHE_LINE, sizeof g_first_block);
        if (block == NULL) {
            return 0;
        }
        memset(block, 0, sizeof g_first_block);
        atomic_store_explicit(&g_blocks[g_used / BLOCK_SLOTS], block, memory_order_release);
    }
    return g_used++;
}

int64_t goo_file_table_add(int64_t file) {
    goo_mutex_t* const lock = goo_mutex_once(&g_lock);
    goo_mutex_lock(lock);
    const uint32_t index = slot_take_locked();
    goo_mutex_unlock(lock);
    if (index == 0U) {
        return -EMFILE;
    }
    struct file_slot* const slot = own_slot(index);
    const uint64_t state = atomic_load_explicit(&slot->state, memory_order_relaxed);
    slot->file = file;
    atomic_store_explicit(&slot->state, state | OPEN, memory_order_release);
    const uint64_t handle = (GENERATION(state) << 32) | index;
    return (int64_t)handle;
}

// Nobody holds the slot now, and nobody can begin a call on it.
static int64_t slot_retire(uint32_t index, struct file_slot* slot) {
    const int64_t result = goo_file_close(slot->file);
    const uint64_t generation = GENERATION(atomic_load_explicit(&slot->state, memory_order_relaxed));
    // After the last generation the slot stays closed, so no handle can come back.
    if (generation < GENERATION_MAX) {
        atomic_store_explicit(&slot->state, (generation + 1U) << 33, memory_order_relaxed);
        goo_mutex_t* const lock = goo_mutex_once(&g_lock);
        goo_mutex_lock(lock);
        slot->next_free = g_free;
        g_free = index;
        goo_mutex_unlock(lock);
    }
    return result;
}

bool goo_file_table_acquire(int64_t handle, int64_t* file) {
    struct file_slot* const slot = slot_of(handle);
    if (slot == NULL) {
        return false;
    }
    uint64_t state = atomic_load_explicit(&slot->state, memory_order_relaxed);
    bool taken = false;
    do {
        if (!is_open(state, handle)) {
            return false;
        }
        GOO_ASSERT(CALLS(state) < UINT32_MAX);
        taken = atomic_compare_exchange_weak_explicit(&slot->state, &state, state + 1U,
                                                      memory_order_acquire, memory_order_relaxed);
    } while (!taken);
    *file = slot->file;
    return true;
}

goo_gmutex_t* goo_file_table_write_lock(int64_t handle) {
    struct file_slot* const slot = slot_of(handle);
    GOO_ASSERT(slot != NULL);
    return goo_gmutex_once(&slot->write_lock);
}

void goo_file_table_release(int64_t handle) {
    struct file_slot* const slot = own_slot((uint32_t)handle);
    const uint64_t before = atomic_fetch_sub_explicit(&slot->state, 1U, memory_order_acq_rel);
    GOO_ASSERT(CALLS(before) > 0U);
    if (((before & OPEN) == 0U) && (CALLS(before) == 1U)) {
        // Close returned before this call ended, so its error has no reader, as in Go.
        (void)slot_retire((uint32_t)handle, slot);
    }
}

bool goo_file_table_close(int64_t handle, int64_t* result) {
    struct file_slot* const slot = slot_of(handle);
    if (slot == NULL) {
        return false;
    }
    uint64_t state = atomic_load_explicit(&slot->state, memory_order_relaxed);
    bool closed = false;
    do {
        if (!is_open(state, handle)) {
            return false;
        }
        closed = atomic_compare_exchange_weak_explicit(&slot->state, &state, state & ~OPEN,
                                                       memory_order_acq_rel, memory_order_relaxed);
    } while (!closed);
    *result = (CALLS(state) == 0U) ? slot_retire((uint32_t)handle, slot) : 0;
    return true;
}
