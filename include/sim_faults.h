#ifndef GOO_SIM_FAULTS_H
#define GOO_SIM_FAULTS_H

// The faults of --fault. The compiler checks the list of the option with
// this parser, and the simulator reads the same list from GOO_SIM_FAULTS, so the
// two cannot differ on a name.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    SIM_FAULT_DISCONNECT,
    SIM_FAULT_KILL,        // the process stops, and the disk stays as it is
    SIM_FAULT_LATE,
    SIM_FAULT_LOSS,
    SIM_FAULT_POWER_CUT,   // the computer stops, and the disk loses what no Sync confirmed
    SIM_FAULT_REPEAT,
    SIM_FAULT_SPLIT,
    SIM_FAULT_SYNC_ERROR,  // a Sync of a file fails, and its bytes are lost
    SIM_FAULT_TORN_BLOCK,  // a power cut damages a block that the program was writing
    SIM_FAULT_COUNT
} sim_fault_t;

#define SIM_FAULT_NAMES "disconnect, kill, late, loss, power-cut, repeat, split, sync-error, torn-block"

static inline const char* sim_fault_name(sim_fault_t fault) {
    static const char* const names[SIM_FAULT_COUNT] = {
        [SIM_FAULT_DISCONNECT] = "disconnect", [SIM_FAULT_KILL] = "kill",
        [SIM_FAULT_LATE] = "late",             [SIM_FAULT_LOSS] = "loss",
        [SIM_FAULT_POWER_CUT] = "power-cut",   [SIM_FAULT_REPEAT] = "repeat",
        [SIM_FAULT_SPLIT] = "split",           [SIM_FAULT_SYNC_ERROR] = "sync-error",
        [SIM_FAULT_TORN_BLOCK] = "torn-block",
    };
    return names[fault];
}

// The name of its events in a trace, which holds 11 characters.
static inline const char* sim_fault_event(sim_fault_t fault) {
    static const char* const events[SIM_FAULT_COUNT] = {
        [SIM_FAULT_DISCONNECT] = "fault_disc", [SIM_FAULT_KILL] = "fault_kill",
        [SIM_FAULT_LATE] = "fault_late",       [SIM_FAULT_LOSS] = "fault_loss",
        [SIM_FAULT_POWER_CUT] = "fault_cut",   [SIM_FAULT_REPEAT] = "fault_rep",
        [SIM_FAULT_SPLIT] = "fault_split",     [SIM_FAULT_SYNC_ERROR] = "fault_sync",
        [SIM_FAULT_TORN_BLOCK] = "fault_torn",
    };
    return events[fault];
}

// The faults that stop the program and start it again on its disk.
#define SIM_STOP_FAULTS ((1U << (uint32_t)SIM_FAULT_KILL) | (1U << (uint32_t)SIM_FAULT_POWER_CUT))
// The exit code of such a stop.
#define SIM_STOPPED_CODE 16
// A program starts this many times for one seed at most. The last start has no stop.
#define SIM_STARTS_MAX 4U
// The first line of the disk that a stop leaves is a report. It starts with the first text
// after a power cut, and ends with the second one when the cut lost no change.
#define SIM_POWER_CUT_WORDS "power cut"
#define SIM_NO_LOSS_WORDS "lost: nothing"

// The fault with the `length` bytes at `word` as its name, or SIM_FAULT_COUNT.
static inline sim_fault_t sim_fault_named(const char* word, size_t length) {
    sim_fault_t fault = SIM_FAULT_DISCONNECT;
    while ((fault != SIM_FAULT_COUNT) &&
           ((strlen(sim_fault_name(fault)) != length) || (strncmp(word, sim_fault_name(fault), length) != 0))) {
        fault++;
    }
    return fault;
}

// Reads a list of names with a comma between two of them. `*set` gets one bit for
// each fault, 1 << fault. False when the list is empty or has an unknown name.
static inline bool sim_faults_parse(const char* list, uint32_t* set) {
    uint32_t found = 0U;
    const char* word = list;
    for (;;) {
        const size_t length = strcspn(word, ",");
        const sim_fault_t fault = sim_fault_named(word, length);
        if (fault == SIM_FAULT_COUNT) { return false; }
        found |= 1U << (uint32_t)fault;
        word = &word[length];
        if (*word == '\0') { break; }
        word++;
    }
    *set = found;
    return true;
}

#endif
