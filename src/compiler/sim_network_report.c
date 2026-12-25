// What the simulated network and testing/fault did in a failed run. See
// include/sim_driver.h.
//
// The trace of a run holds the events of src/runtime/sim/sim_far.c, one in a
// line: `<step> <time> <thread> far_close a=<socket> b=<messages lost>`. This
// file reads them and names two facts that explain most hangs: which messages
// were lost, and which sockets still wait, and for whom. It also gives the last
// values that fault.Int of sim_fault.c returned.

#include "sim_driver.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "goo_assert.h"
#include "sim_faults.h"

#define PATH_BYTES 4096U
#define LINE_BYTES 256U
#define SOCKETS 64U          // FAR_SOCKETS of sim_far.c: a handle is generation * 64 + slot
#define NS_PER_MS 1000000ULL
#define LINES_MAX 4U         // of each kind

typedef struct {
    bool used;
    uint64_t handle;
    bool has_peer;           // `peer` is connected
    uint64_t peer;
    bool lost_peer;          // `gone` is the last peer whose connection ended
    uint64_t gone;
    bool broke;              // a fault ended it, and `gone` did not close
    uint64_t gone_step;      // when it ended, or 0: the trace dropped the record
} Socket;

typedef enum {
    LOST_IN_BUFFER,          // the socket closed with messages that never left
    LOST_ON_WAY,             // a message left after its peer closed
    LOST_UNREAD,             // the socket closed with messages that it did not read
} LossKind;

typedef struct {
    LossKind kind;
    uint64_t step;
    uint64_t socket;
    uint64_t number;         // how many messages, or for LOST_ON_WAY which one
    bool has_other;          // `other` is the other end
    uint64_t other;
    bool broke;              // LOST_ON_WAY: the connection broke
} Loss;

typedef struct {
    sim_fault_t fault;
    uint64_t step;
    uint64_t a;
    uint64_t b;
} Fault;

typedef struct {
    uint64_t step;
    int64_t value;
    uint64_t number;         // of the draw in the run, from 1
} Draw;

// far_wait_kind_t of sim_far.c: what the socket waits for, and the word before
// the number of its peer.
static const char* const WAITS[][2] = {
    {"for a message", "from"}, {"to send", "to"}, {"for a close", "of"},
};
#define WAIT_KINDS (sizeof(WAITS) / sizeof(WAITS[0]))

typedef struct {
    uint64_t socket;
    size_t kind;
} Wait;

typedef struct {
    Socket sockets[SOCKETS];
    Fault faults[LINES_MAX];  // the last ones
    uint64_t fault_count;
    Loss losses[LINES_MAX];   // the last ones
    uint64_t loss_count;
    Wait waits[LINES_MAX];    // the first ones
    uint64_t wait_count;
    Draw draws[LINES_MAX];    // the last ones
    uint64_t draw_count;      // the draws that the trace holds
} Network;

typedef struct {
    uint64_t step;
    const char* what;
    uint64_t a;
    uint64_t b;
} Event;

// A whole word that is a decimal uint64.
static bool parse_u64(const char* word, uint64_t* value) {
    if ((word == NULL) || (*word < '0') || (*word > '9')) { return false; }
    char* rest = NULL;
    errno = 0;
    const unsigned long long parsed = strtoull(word, &rest, 10);
    if ((errno != 0) || (*rest != '\0')) { return false; }
    *value = parsed;
    return true;
}

// `<name>=<decimal uint64>`, with a name of one letter.
static bool parse_field(const char* word, char name, uint64_t* value) {
    return (word != NULL) && (word[0] == name) && (word[1] == '=') && parse_u64(word + 2, value);
}

// Split one line into an event. False for every line that is not a note, and for
// a line that is cut.
static bool parse_event(char* line, Event* ev) {
    enum { STEP, TIME, THREAD, WHAT, A, B, WORDS };
    const char* word[WORDS];
    char* rest = line;
    for (size_t i = 0; i < WORDS; i++) {
        word[i] = strtok_r(rest, " \n", &rest);
        if (word[i] == NULL) { return false; }
    }
    ev->what = word[WHAT];
    return parse_u64(word[STEP], &ev->step) && parse_field(word[A], 'a', &ev->a) &&
           parse_field(word[B], 'b', &ev->b);
}

// The entry of a handle, or NULL.
static const Socket* find_socket(const Network* net, uint64_t handle) {
    const Socket* s = &net->sockets[handle % SOCKETS];
    return (s->used && (s->handle == handle)) ? s : NULL;
}

// The entry of a handle. A new socket takes the entry of the closed one that had
// its slot before.
static Socket* socket_of(Network* net, uint64_t handle) {
    Socket* s = &net->sockets[handle % SOCKETS];
    if (find_socket(net, handle) == NULL) {
        *s = (Socket){.used = true, .handle = handle};
    }
    return s;
}

static Loss* add_loss(Network* net, const Event* ev, LossKind kind, bool has_other, uint64_t other) {
    Loss* loss = &net->losses[net->loss_count % LINES_MAX];
    *loss = (Loss){
        .kind = kind, .step = ev->step, .socket = ev->a, .number = ev->b,
        .has_other = has_other, .other = other,
    };
    net->loss_count++;
    return loss;
}

// True when the event is a fault.
static bool add_fault(Network* net, const Event* ev) {
    sim_fault_t fault = SIM_FAULT_DISCONNECT;
    while ((fault != SIM_FAULT_COUNT) && (strcmp(ev->what, sim_fault_event(fault)) != 0)) { fault++; }
    if (fault == SIM_FAULT_COUNT) { return false; }
    net->faults[net->fault_count % LINES_MAX] =
        (Fault){.fault = fault, .step = ev->step, .a = ev->a, .b = ev->b};
    net->fault_count++;
    return true;
}

static void set_peer(Network* net, uint64_t handle, uint64_t peer) {
    Socket* s = socket_of(net, handle);
    s->has_peer = true;
    s->peer = peer;
}

// The connection of `handle` and `peer` ended at `step`. 0 is a record of the
// verdict, which has no step: the one that came before it can have the step.
static void set_gone(Network* net, uint64_t handle, uint64_t peer, uint64_t step, bool broke) {
    Socket* s = socket_of(net, handle);
    s->has_peer = false;
    if ((step == 0U) && s->lost_peer && (s->gone == peer) && (s->broke == broke)) { return; }
    s->lost_peer = true;
    s->gone = peer;
    s->broke = broke;
    s->gone_step = step;
}

// True when the event is a value of fault.Int.
static bool add_draw(Network* net, const Event* ev) {
    if (strcmp(ev->what, "fault_int") != 0) { return false; }
    // The trace holds the int64 as a uint64 with the same bits.
    net->draws[net->draw_count % LINES_MAX] =
        (Draw){.step = ev->step, .value = (int64_t)ev->a, .number = ev->b};
    net->draw_count++;
    return true;
}

static void apply_event(Network* net, const Event* ev) {
    if (add_fault(net, ev) || add_draw(net, ev) || (strncmp(ev->what, "far_", 4U) != 0)) { return; }
    const char* what = ev->what + 4;
    const Socket* s = socket_of(net, ev->a);
    if (strcmp(what, "connect") == 0) {
        set_peer(net, ev->a, ev->b);
        set_peer(net, ev->b, ev->a);
    } else if (strcmp(what, "close") == 0) {
        if (ev->b > 0U) { (void)add_loss(net, ev, LOST_IN_BUFFER, s->has_peer, s->peer); }
        if (s->has_peer) { set_gone(net, s->peer, ev->a, ev->step, false); }
    } else if (strcmp(what, "break") == 0) {
        set_gone(net, ev->a, ev->b, ev->step, true);
        set_gone(net, ev->b, ev->a, ev->step, true);
    } else if (strcmp(what, "unread") == 0) {
        (void)add_loss(net, ev, LOST_UNREAD, s->has_peer, s->peer);
    } else if (strcmp(what, "lost") == 0) {
        add_loss(net, ev, LOST_ON_WAY, s->lost_peer, s->gone)->broke = s->broke;
    } else if (strcmp(what, "peer") == 0) {
        set_peer(net, ev->a, ev->b);
    } else if (strcmp(what, "gone") == 0) {
        set_gone(net, ev->a, ev->b, 0U, false);
    } else if (strcmp(what, "cut") == 0) {
        set_gone(net, ev->a, ev->b, 0U, true);
    } else if ((strcmp(what, "waiting") == 0) && (ev->b < WAIT_KINDS)) {
        if (net->wait_count < LINES_MAX) {
            net->waits[net->wait_count] = (Wait){.socket = ev->a, .kind = (size_t)ev->b};
        }
        net->wait_count++;
    } else {
        // The other records explain nothing here.
    }
}

static void print_loss(FILE* out, const char* prefix, const Loss* loss) {
    const unsigned long long number = loss->number;
    const unsigned long long other = loss->other;
    const char* plural = (number == 1U) ? "" : "s";
    fprintf(out, "%sstep %llu: socket %llu ", prefix, (unsigned long long)loss->step,
            (unsigned long long)loss->socket);
    switch (loss->kind) {
    case LOST_IN_BUFFER:
        fprintf(out, "closed and lost %llu message%s", number, plural);
        if (loss->has_other) { fprintf(out, " for socket %llu", other); }
        break;
    case LOST_UNREAD:
        fprintf(out, "closed and did not read %llu message%s", number, plural);
        if (loss->has_other) { fprintf(out, " of socket %llu", other); }
        break;
    case LOST_ON_WAY:
    default:
        fprintf(out, "lost message %llu, because ", number);
        if (loss->has_other && loss->broke) {
            fprintf(out, "its connection to socket %llu broke", other);
        } else if (loss->has_other) {
            fprintf(out, "socket %llu closed", other);
        } else {
            fputs("its peer closed", out);
        }
        break;
    }
    fputc('\n', out);
}

static void print_fault(FILE* out, const char* prefix, const Fault* f) {
    const unsigned long long a = f->a;
    const unsigned long long b = f->b;
    fprintf(out, "%sstep %llu: fault %s: ", prefix, (unsigned long long)f->step, sim_fault_name(f->fault));
    if (f->fault == SIM_FAULT_DISCONNECT) {
        fprintf(out, "sockets %llu and %llu\n", a, b);
    } else if (f->fault == SIM_FAULT_SPLIT) {
        fprintf(out, "the ranks are in two groups for %llu ms, and %llu connection%s broke\n", b / NS_PER_MS, a,
                (a == 1U) ? "" : "s");
    } else {
        fprintf(out, "message %llu of socket %llu\n", b, a);
    }
}

static void print_wait(FILE* out, const char* prefix, const Network* net, const Wait* wait) {
    GOO_ASSERT(wait->kind < WAIT_KINDS);
    const char* const* words = WAITS[wait->kind];
    const Socket* s = find_socket(net, wait->socket);
    GOO_ASSERT(s != NULL);   // apply_event made it
    fprintf(out, "%sat the end: socket %llu waits %s", prefix, (unsigned long long)wait->socket, words[0]);
    if (s->has_peer) {
        fprintf(out, " %s socket %llu", words[1], (unsigned long long)s->peer);
    } else if (s->lost_peer) {
        fprintf(out, " %s socket %llu, %s", words[1], (unsigned long long)s->gone,
                s->broke ? "whose connection broke" : "which closed");
        if (s->gone_step > 0U) { fprintf(out, " at step %llu", (unsigned long long)s->gone_step); }
    } else {
        fputs(", and it never had a peer", out);
    }
    fputc('\n', out);
}

static void print_draws(FILE* out, const char* prefix, const Network* net) {
    if (net->draw_count == 0U) { return; }
    const uint64_t first = (net->draw_count > LINES_MAX) ? (net->draw_count - LINES_MAX) : 0U;
    // The number of the oldest line counts the earlier values. The count of the
    // records cannot: the ring drops the old ones.
    const uint64_t earlier = net->draws[first % LINES_MAX].number - 1U;
    if (earlier > 0U) {
        fprintf(out, "%s%llu earlier values of fault.Int are not here\n", prefix, (unsigned long long)earlier);
    }
    for (uint64_t i = first; i < net->draw_count; i++) {
        const Draw* d = &net->draws[i % LINES_MAX];
        fprintf(out, "%sstep %llu: fault.Int draw %llu: %lld\n", prefix, (unsigned long long)d->step,
                (unsigned long long)d->number, (long long)d->value);
    }
}

static void print_network(FILE* out, const char* prefix, const Network* net) {
    const uint64_t first_fault = (net->fault_count > LINES_MAX) ? (net->fault_count - LINES_MAX) : 0U;
    if (first_fault > 0U) {
        fprintf(out, "%s%llu earlier faults are in the trace\n", prefix, (unsigned long long)first_fault);
    }
    for (uint64_t i = first_fault; i < net->fault_count; i++) {
        print_fault(out, prefix, &net->faults[i % LINES_MAX]);
    }
    const uint64_t first = (net->loss_count > LINES_MAX) ? (net->loss_count - LINES_MAX) : 0U;
    if (first > 0U) {
        fprintf(out, "%s%llu earlier losses are in the trace\n", prefix, (unsigned long long)first);
    }
    for (uint64_t i = first; i < net->loss_count; i++) {
        print_loss(out, prefix, &net->losses[i % LINES_MAX]);
    }
    for (uint64_t i = 0; (i < net->wait_count) && (i < LINES_MAX); i++) {
        print_wait(out, prefix, net, &net->waits[i]);
    }
    if (net->wait_count > LINES_MAX) {
        fprintf(out, "%s%llu more waits are in the trace\n", prefix,
                (unsigned long long)(net->wait_count - LINES_MAX));
    }
}

void sim_print_network_report(FILE* out, const char* prefix, const char* trace_dir, uint64_t seed, bool network) {
    GOO_ASSERT(out != NULL);
    GOO_ASSERT(prefix != NULL);
    char path[PATH_BYTES];
    snprintf(path, sizeof(path), "%s/%llu.trace", trace_dir, (unsigned long long)seed);
    FILE* f = fopen(path, "r");
    if (f == NULL) { return; }   // a run that crashed early has no trace

    static Network net;
    memset(&net, 0, sizeof(net));
    char line[LINE_BYTES];
    while (fgets(line, (int)sizeof(line), f) != NULL) {
        Event ev;
        if (parse_event(line, &ev)) { apply_event(&net, &ev); }
    }
    fclose(f);

    if (network) { print_network(out, prefix, &net); }
    print_draws(out, prefix, &net);
}
