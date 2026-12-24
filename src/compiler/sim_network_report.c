// What the simulated network did in a failed run. See include/sim_driver.h.
//
// The trace of a run holds the events of src/runtime/sim/sim_far.c, one in a
// line: `<step> <time> <thread> far_close a=<socket> b=<messages lost>`. This
// file reads them and names two facts that explain most hangs: which messages
// were lost, and which sockets still wait, and for whom.

#include "sim_driver.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "goo_assert.h"

#define PATH_BYTES 4096U
#define LINE_BYTES 256U
#define SOCKETS 64U          // FAR_SOCKETS of sim_far.c: a handle is generation * 64 + slot
#define LINES_MAX 4U         // of each kind

typedef struct {
    bool used;
    uint64_t handle;
    bool has_peer;           // `peer` is connected
    uint64_t peer;
    bool lost_peer;          // `gone` is the last peer that closed
    uint64_t gone;
    uint64_t gone_step;      // when it closed, or 0: the trace dropped the record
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
} Loss;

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
    Loss losses[LINES_MAX];   // the last ones
    uint64_t loss_count;
    Wait waits[LINES_MAX];    // the first ones
    uint64_t wait_count;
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

static void add_loss(Network* net, const Event* ev, LossKind kind, bool has_other, uint64_t other) {
    net->losses[net->loss_count % LINES_MAX] = (Loss){
        .kind = kind, .step = ev->step, .socket = ev->a, .number = ev->b,
        .has_other = has_other, .other = other,
    };
    net->loss_count++;
}

static void set_peer(Network* net, uint64_t handle, uint64_t peer) {
    Socket* s = socket_of(net, handle);
    s->has_peer = true;
    s->peer = peer;
}

// The peer of `handle` closed at `step`.
static void set_gone(Network* net, uint64_t handle, uint64_t peer, uint64_t step) {
    Socket* s = socket_of(net, handle);
    if (s->lost_peer && (s->gone == peer)) { return; }   // far_close gave the step
    s->has_peer = false;
    s->lost_peer = true;
    s->gone = peer;
    s->gone_step = step;
}

static void apply_event(Network* net, const Event* ev) {
    if (strncmp(ev->what, "far_", 4U) != 0) { return; }
    const char* what = ev->what + 4;
    const Socket* s = socket_of(net, ev->a);
    if (strcmp(what, "connect") == 0) {
        set_peer(net, ev->a, ev->b);
        set_peer(net, ev->b, ev->a);
    } else if (strcmp(what, "close") == 0) {
        if (ev->b > 0U) { add_loss(net, ev, LOST_IN_BUFFER, s->has_peer, s->peer); }
        if (s->has_peer) { set_gone(net, s->peer, ev->a, ev->step); }
    } else if (strcmp(what, "unread") == 0) {
        add_loss(net, ev, LOST_UNREAD, s->has_peer, s->peer);
    } else if (strcmp(what, "lost") == 0) {
        add_loss(net, ev, LOST_ON_WAY, s->lost_peer, s->gone);
    } else if (strcmp(what, "peer") == 0) {
        set_peer(net, ev->a, ev->b);
    } else if (strcmp(what, "gone") == 0) {
        set_gone(net, ev->a, ev->b, 0U);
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
        if (loss->has_other) {
            fprintf(out, "socket %llu closed", other);
        } else {
            fputs("its peer closed", out);
        }
        break;
    }
    fputc('\n', out);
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
        fprintf(out, " %s socket %llu, which closed", words[1], (unsigned long long)s->gone);
        if (s->gone_step > 0U) { fprintf(out, " at step %llu", (unsigned long long)s->gone_step); }
    } else {
        fputs(", and it never had a peer", out);
    }
    fputc('\n', out);
}

void sim_print_network_report(FILE* out, const char* prefix, const char* trace_dir, uint64_t seed) {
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

    const uint64_t first = (net.loss_count > LINES_MAX) ? (net.loss_count - LINES_MAX) : 0U;
    if (first > 0U) {
        fprintf(out, "%s%llu earlier losses are in the trace\n", prefix, (unsigned long long)first);
    }
    for (uint64_t i = first; i < net.loss_count; i++) {
        print_loss(out, prefix, &net.losses[i % LINES_MAX]);
    }
    for (uint64_t i = 0; (i < net.wait_count) && (i < LINES_MAX); i++) {
        print_wait(out, prefix, &net, &net.waits[i]);
    }
    if (net.wait_count > LINES_MAX) {
        fprintf(out, "%s%llu more waits are in the trace\n", prefix,
                (unsigned long long)(net.wait_count - LINES_MAX));
    }
}
