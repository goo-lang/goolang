#ifndef GOO_SIM_FAULTS_H
#define GOO_SIM_FAULTS_H

// The network faults of --fault. The compiler checks the list of the option with
// this parser, and the simulator reads the same list from GOO_SIM_FAULTS, so the
// two cannot differ on a name.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    SIM_FAULT_DISCONNECT,
    SIM_FAULT_LATE,
    SIM_FAULT_LOSS,
    SIM_FAULT_REPEAT,
    SIM_FAULT_SPLIT,
    SIM_FAULT_COUNT
} sim_fault_t;

#define SIM_FAULT_NAMES "disconnect, late, loss, repeat, split"

static inline const char* sim_fault_name(sim_fault_t fault) {
    static const char* const names[SIM_FAULT_COUNT] = {
        [SIM_FAULT_DISCONNECT] = "disconnect", [SIM_FAULT_LATE] = "late",   [SIM_FAULT_LOSS] = "loss",
        [SIM_FAULT_REPEAT] = "repeat",         [SIM_FAULT_SPLIT] = "split",
    };
    return names[fault];
}

// The name of its events in a trace, which holds 11 characters.
static inline const char* sim_fault_event(sim_fault_t fault) {
    static const char* const events[SIM_FAULT_COUNT] = {
        [SIM_FAULT_DISCONNECT] = "fault_disc", [SIM_FAULT_LATE] = "fault_late",   [SIM_FAULT_LOSS] = "fault_loss",
        [SIM_FAULT_REPEAT] = "fault_rep",      [SIM_FAULT_SPLIT] = "fault_split",
    };
    return events[fault];
}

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
