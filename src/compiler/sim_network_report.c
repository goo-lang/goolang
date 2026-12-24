// What the simulated network did in a failed run. See include/sim_driver.h.
//
// The trace of a run holds the events of src/runtime/sim/sim_far.c, one in a
// line: `<step> <time> <thread> far_close a=<socket> b=<messages lost>`. This
// file reads them and names two facts that explain most hangs: which messages
// were lost, and which sockets still wait, and for whom.

#include "sim_driver.h"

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
    bool has_peer;       // `peer` is the last one
    uint64_t peer;
    bool closed;
    uint64_t closed_step;
} Socket;

typedef struct {
    uint64_t socket;
    uint64_t kind;       // far_wait_kind_t of sim_far.c
} Wait;

typedef struct {
    uint64_t step;
    uint64_t socket;
    uint64_t number;     // the messages that a close lost, or the number of one message
    bool at_close;
    bool has_peer;
    uint64_t peer;
} Loss;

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

// Split one line into an event. False for every line that is not a note.
static bool parse_event(char* line, Event* ev) {
    char* rest = NULL;
    ev->step = strtoull(line, &rest, 10);
    if ((rest == line) || (*rest != ' ')) { return false; }
    (void)strtok_r(rest, " ", &rest);   // the time
    (void)strtok_r(NULL, " ", &rest);   // the thread
    ev->what = strtok_r(NULL, " ", &rest);
    const char* a = strtok_r(NULL, " ", &rest);
    const char* b = strtok_r(NULL, " ", &rest);
    if ((b == NULL) || (strncmp(a, "a=", 2U) != 0) || (strncmp(b, "b=", 2U) != 0)) { return false; }
    ev->a = strtoull(a + 2, NULL, 10);
    ev->b = strtoull(b + 2, NULL, 10);
    return true;
}

// The entry of a handle. A new socket takes the entry of the closed one that had
// its slot before.
static Socket* socket_of(Network* net, uint64_t handle) {
    Socket* s = &net->sockets[handle % SOCKETS];
    if (!s->used || (s->handle != handle)) {
        *s = (Socket){.used = true, .handle = handle};
    }
    return s;
}

static void add_loss(Network* net, const Event* ev, const Socket* s, bool at_close) {
    net->losses[net->loss_count % LINES_MAX] = (Loss){
        .step = ev->step, .socket = ev->a, .number = ev->b, .at_close = at_close,
        .has_peer = s->has_peer, .peer = s->peer,
    };
    net->loss_count++;
}

static void apply_event(Network* net, const Event* ev) {
    if (strncmp(ev->what, "far_", 4U) != 0) { return; }
    Socket* s = socket_of(net, ev->a);
    if (strcmp(ev->what, "far_connect") == 0) {
        Socket* p = socket_of(net, ev->b);
        s->has_peer = true;
        s->peer = ev->b;
        p->has_peer = true;
        p->peer = ev->a;
    } else if (strcmp(ev->what, "far_close") == 0) {
        s->closed = true;
        s->closed_step = ev->step;
        if (ev->b > 0U) { add_loss(net, ev, s, true); }
    } else if (strcmp(ev->what, "far_lost") == 0) {
        add_loss(net, ev, s, false);
    } else if (strcmp(ev->what, "far_waiting") == 0) {
        if (net->wait_count < LINES_MAX) {
            net->waits[net->wait_count] = (Wait){.socket = ev->a, .kind = ev->b};
        }
        net->wait_count++;
    } else {
        // The other records explain nothing here.
    }
}

static void print_loss(FILE* out, const char* prefix, const Loss* loss) {
    fprintf(out, "%sstep %llu: socket %llu ", prefix, (unsigned long long)loss->step,
            (unsigned long long)loss->socket);
    if (loss->at_close) {
        fprintf(out, "closed and lost %llu message%s", (unsigned long long)loss->number,
                (loss->number == 1U) ? "" : "s");
    } else {
        fprintf(out, "lost message %llu, because its peer closed", (unsigned long long)loss->number);
    }
    if (loss->has_peer) {
        fprintf(out, " for socket %llu", (unsigned long long)loss->peer);
    }
    fputc('\n', out);
}

static void print_wait(FILE* out, const char* prefix, Network* net, const Wait* wait) {
    // What it waits for, and the words before the number of the peer.
    static const char* const what[][2] = {
        {"for a message", " from"}, {"to send", " to"}, {"for a close", " of"},
    };
    GOO_ASSERT(wait->kind < (sizeof(what) / sizeof(what[0])));
    const Socket* s = socket_of(net, wait->socket);
    fprintf(out, "%sat the end: socket %llu waits %s", prefix, (unsigned long long)wait->socket,
            what[wait->kind][0]);
    if (s->has_peer) {
        const Socket* p = &net->sockets[s->peer % SOCKETS];
        fprintf(out, "%s socket %llu", what[wait->kind][1], (unsigned long long)s->peer);
        if ((p->handle == s->peer) && p->closed) {
            fprintf(out, ", which closed at step %llu", (unsigned long long)p->closed_step);
        }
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
