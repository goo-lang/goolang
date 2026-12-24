/* src/runtime/sim/sim_far.c: package far under --sim, a model of the network
 * (docs/superpowers/specs/2026-12-24-simulated-network-design.md).
 *
 * It defines the functions of include/far_transport.h, as far_transport.c does
 * with NNG in production. All ranks of a program run in one simulated process,
 * and the seed decides how long each message takes.
 *
 * THE MODEL. Each socket has a send buffer (`out`) and a receive buffer (`in`).
 * A message goes through three moments:
 *   send     it goes into `out` of its socket;
 *   depart   it goes into `in` of the peer, with the time of its arrival;
 *   arrive   a receive can take it.
 * Only the front message of `out` has a time to depart, and only while a
 * connection can carry it. So messages never pass each other.
 *
 * What the model takes from NNG, because programs depend on it:
 *   - a close drops `out`. NNG has no flush, and issue #621 was this loss;
 *   - a close by the peer ends no receive, and what arrived stays readable;
 *   - a socket sees that its peer closed only after some time. What departs
 *     before that is lost. What is still in `out` goes to the next peer;
 *   - a dial succeeds at once and connects when a listener exists.
 * An ipc or tcp connection that lives loses no message, so neither does this.
 * tests/sim_cli/far_contract.goo runs on both transports and holds the rules.
 *
 * NO LOCK. The simulator has one real thread, and only a seam call or a block
 * moves to another coroutine. So a function here reads and changes the sockets
 * between two such calls with no lock. A wait checks its condition again after
 * each wake.
 *
 * All storage is static except the URLs. Every loop is bounded by a table size
 * or ends with a wait. */
#include "far_transport.h"

#include <stdio.h>
#include <string.h>

#include "goo_os.h"
#include "runtime.h"
#include "sim.h"

/* The limits of far_transport.c. */
#define FAR_SOCKETS        64u
#define FAR_BUFFER         128u
#define FAR_PEER_LIMIT_MS  10000

#define FAR_NEVER          UINT64_MAX
#define FAR_NO_PEER        (-1)
#define NS_PER_MS          1000000ull

/* A delay is log-uniform, from 2^10 ns (1 us) to 2^24 ns (16.8 ms), as a seeded
 * preemption is (sim.h): short ones and long ones are both common. */
#define FAR_DELAY_EXPONENT_MIN 10u
#define FAR_DELAY_EXPONENT_MAX 23u

typedef struct {
    double   value;
    uint64_t number;        /* 1 for the first message of the sending socket */
    uint64_t arrives_ns;    /* used in `in` only */
} far_message_t;

typedef struct {
    far_message_t slot[FAR_BUFFER];
    uint32_t      head;
    uint32_t      count;
} far_queue_t;

/* What a thread waits for. The values are in the trace: b of far_waiting. */
typedef enum { FAR_WAIT_MESSAGE = 0, FAR_WAIT_ROOM = 1, FAR_WAIT_CLOSE = 2, FAR_WAIT_KINDS } far_wait_kind_t;

typedef struct {
    bool        open;
    bool        dialer;
    char*       url;
    uint64_t    generation;     /* opens of this slot that ended; see far_handle */
    far_queue_t out;
    far_queue_t in;
    uint64_t    sent;           /* the number of the last message sent */
    uint64_t    last_arrival_ns;
    uint64_t    departs_ns;     /* of the front of `out`, or FAR_NEVER */
    int         peer;           /* a slot, or FAR_NO_PEER */
    uint64_t    up_ns;          /* when the connection to `peer` works */
    uint64_t    sees_close_ns;  /* when this end sees that its last peer closed; 0 = no such peer */
    uint32_t    waits[FAR_WAIT_KINDS];   /* the threads in wait_on */
    bool        had_peer;
    uint64_t    last_peer;      /* the handle of `peer`, or of the last one */
} far_socket_t;

static far_socket_t g_sockets[FAR_SOCKETS];

/* ---- queues and delays ---- */

static far_message_t* queue_front(far_queue_t* q) {
    GOO_ASSERT(q->count > 0);
    return &q->slot[q->head];
}

static void queue_push(far_queue_t* q, far_message_t m) {
    GOO_ASSERT(q->count < FAR_BUFFER);
    q->slot[(q->head + q->count) % FAR_BUFFER] = m;
    q->count++;
}

static void queue_pop(far_queue_t* q) {
    GOO_ASSERT(q->count > 0);
    q->head = (q->head + 1u) % FAR_BUFFER;
    q->count--;
}

static uint64_t max_ns(uint64_t a, uint64_t b) { return a > b ? a : b; }

static uint64_t delay_ns(void) {
    const uint32_t exponent = FAR_DELAY_EXPONENT_MIN
        + sim_random_below(FAR_DELAY_EXPONENT_MAX - FAR_DELAY_EXPONENT_MIN + 1u);
    const uint32_t base_ns = 1u << exponent;
    return (uint64_t)base_ns + sim_random_below(base_ns);
}

/* ---- handles, as in far_transport.c ---- */

typedef enum { FAR_HANDLE_OPEN, FAR_HANDLE_CLOSED, FAR_HANDLE_INVALID } far_handle_state_t;

/* `generation * FAR_SOCKETS + slot`, so a handle of a closed socket never names
 * the next socket of its slot. */
static int64_t far_handle(const far_socket_t* s) {
    const uint64_t slot = (uint64_t)(s - g_sockets);
    GOO_ASSERT(slot < FAR_SOCKETS);
    return (int64_t)((s->generation * FAR_SOCKETS) + slot);
}

static far_handle_state_t far_classify(int64_t h, far_socket_t** out) {
    *out = nullptr;
    if (h < 0) return FAR_HANDLE_INVALID;
    far_socket_t* s = &g_sockets[(uint64_t)h % FAR_SOCKETS];
    const uint64_t generation = (uint64_t)h / FAR_SOCKETS;
    if (generation < s->generation) return FAR_HANDLE_CLOSED;
    if (generation > s->generation || !s->open) return FAR_HANDLE_INVALID;
    *out = s;
    return FAR_HANDLE_OPEN;
}

static far_socket_t* far_require_open(int64_t h) {
    far_socket_t* s = nullptr;
    const far_handle_state_t state = far_classify(h, &s);
    if (state == FAR_HANDLE_CLOSED) goo_panic("far: socket handle is closed");
    if (state != FAR_HANDLE_OPEN) goo_panic("far: invalid socket handle");
    return s;
}

static far_socket_t* peer_of(const far_socket_t* s) {
    if (s->peer == FAR_NO_PEER) return nullptr;
    far_socket_t* p = &g_sockets[s->peer];
    GOO_ASSERT(p->open);
    return p;
}

/* ---- messages on their way ---- */

/* Gives the front of `out` its time to depart, counted from `from_ns`. With no
 * connection, or no room at the peer, it has none, and the event that changes
 * that calls this function again. */
static void schedule_departure(far_socket_t* s, uint64_t from_ns) {
    s->departs_ns = FAR_NEVER;
    if (s->out.count == 0) return;
    if (from_ns < s->sees_close_ns) {
        /* The last peer closed, and this end does not know it yet. */
        const uint64_t departs_ns = from_ns + delay_ns();
        if (departs_ns < s->sees_close_ns) {
            s->departs_ns = departs_ns;
            return;
        }
        from_ns = s->sees_close_ns;
    }
    const far_socket_t* p = peer_of(s);
    if (p == nullptr || p->in.count == FAR_BUFFER) return;
    s->departs_ns = max_ns(from_ns, s->up_ns) + delay_ns();
}

/* Moves each message of `s` whose time to depart came. Every function calls it
 * before it reads the buffers of `s` or of its peer. */
static void settle_until(far_socket_t* s, uint64_t until_ns) {
    while (s->departs_ns <= until_ns) {
        const uint64_t departed_ns = s->departs_ns;
        far_message_t m = *queue_front(&s->out);
        queue_pop(&s->out);
        far_socket_t* p = peer_of(s);
        if (departed_ns < s->sees_close_ns) {
            sim_trace_event("far_lost", (uint64_t)far_handle(s), m.number);
        } else {
            GOO_ASSERT(p != nullptr);
            m.arrives_ns = max_ns(departed_ns + delay_ns(), p->last_arrival_ns);
            p->last_arrival_ns = m.arrives_ns;
            queue_push(&p->in, m);
        }
        schedule_departure(s, departed_ns);
    }
}

static void settle(far_socket_t* s) { settle_until(s, sim_now_ns()); }

/* Everyone who waits on `s` checks again: a message can come, room can be
 * free, or a socket closed. */
static void wake_waiters(const far_socket_t* s) {
    (void)sim_wake_all(s, SIM_WAIT_PEER);
}

/* A send and a receive start here. The deadlock check of the runtime must know
 * that the caller changes no channel until far_wait_leave. */
static void far_wait_enter(void) {
    goo_sched_foreign_wait_begin();
    goo_sched_enter_blocking();
}

static void far_wait_leave(void) { goo_sched_exit_blocking(); }

/* Waits on `s` until a wake or `until_ns`. With FAR_NEVER only another thread
 * can end the wait, and goo_os_quiet_waits counts it. */
static void wait_on(far_socket_t* s, far_wait_kind_t kind, uint64_t until_ns) {
    const uint64_t generation = s->generation;
    s->waits[kind]++;
    if (until_ns == FAR_NEVER) {
        sim_trace_note("far_wait", (uint64_t)far_handle(s), kind);
        sim_block(SIM_WAIT_PEER, s);
    } else {
        (void)sim_block_until(SIM_WAIT_PEER, s, until_ns);
    }
    if (s->generation != generation) return;   /* closed: the counts are of another socket */
    GOO_ASSERT(s->waits[kind] > 0);
    s->waits[kind]--;
}

/* The run has its verdict. Records what is certain now: the messages that leave
 * for a peer that closed, and each socket that a thread waits on, with its peer.
 * The record of that connection can be gone from the trace. It does not ask for
 * the time, because the clock is past its limit when the verdict is time-limit. */
static void trace_at_verdict(void) {
    for (uint32_t i = 0; i < FAR_SOCKETS; i++) {
        far_socket_t* s = &g_sockets[i];
        if (!s->open) continue;
        if (s->sees_close_ns > 0) settle_until(s, s->sees_close_ns - 1u);
        if (s->had_peer) {
            sim_trace_event(s->peer != FAR_NO_PEER ? "far_peer" : "far_gone", (uint64_t)far_handle(s), s->last_peer);
        }
        for (uint32_t kind = 0; kind < FAR_WAIT_KINDS; kind++) {
            if (s->waits[kind] > 0) sim_trace_event("far_waiting", (uint64_t)far_handle(s), kind);
        }
    }
}

/* ---- connections ---- */

/* Connects `s` with an open socket of the other kind that has the same URL and
 * no peer, if one exists. A pair socket has one peer at a time. */
static void find_peer(far_socket_t* s) {
    GOO_ASSERT(s->open && s->peer == FAR_NO_PEER);
    far_socket_t* found = nullptr;
    uint32_t candidates = 0;
    for (uint32_t i = 0; i < FAR_SOCKETS; i++) {
        far_socket_t* o = &g_sockets[i];
        if (!o->open || o->peer != FAR_NO_PEER || o->dialer == s->dialer || strcmp(o->url, s->url) != 0) continue;
        candidates++;
        if (sim_random_below(candidates) == 0) found = o;   /* each candidate with the same probability */
    }
    if (found == nullptr) return;
    const uint64_t up_ns = max_ns(sim_now_ns(), max_ns(s->sees_close_ns, found->sees_close_ns)) + delay_ns();
    s->peer = (int)(found - g_sockets);
    found->peer = (int)(s - g_sockets);
    s->had_peer = found->had_peer = true;
    s->last_peer = (uint64_t)far_handle(found);
    found->last_peer = (uint64_t)far_handle(s);
    s->up_ns = up_ns;
    found->up_ns = up_ns;
    if (s->departs_ns == FAR_NEVER) schedule_departure(s, up_ns);
    if (found->departs_ns == FAR_NEVER) schedule_departure(found, up_ns);
    sim_trace_event("far_connect", (uint64_t)far_handle(s), (uint64_t)far_handle(found));
    wake_waiters(found);
}

static bool is_connected(const far_socket_t* s) {
    const uint64_t now_ns = sim_now_ns();
    return now_ns < s->sees_close_ns || (s->peer != FAR_NO_PEER && s->up_ns <= now_ns);
}

/* The peer of `p` closed. `p` sees that after what is on its way to it arrived. */
static void lose_peer(far_socket_t* p) {
    const uint64_t now_ns = sim_now_ns();
    p->peer = FAR_NO_PEER;
    if (p->up_ns <= now_ns) p->sees_close_ns = max_ns(now_ns, p->last_arrival_ns) + delay_ns();
    /* What departs before that is lost, and the rest waits for the next peer. */
    if (p->departs_ns >= p->sees_close_ns) p->departs_ns = FAR_NEVER;
    find_peer(p);
    wake_waiters(p);
}

/* ---- open ---- */

static goo_string_t open_error(bool dialer, const char* url, const char* reason) {
    char text[512];
    (void)snprintf(text, sizeof text, "far: %s failed: %s%s%s", dialer ? "dial" : "listen",
                   url != nullptr ? url : "", url != nullptr ? ": " : "", reason);
    return goo_string_new(text);
}

/* The transports that the NNG build of the runtime contains. */
static const char* url_error(const char* url) {
    static const char* const schemes[] = {
        "ipc", "unix", "abstract", "inproc", "tcp", "tcp4", "tcp6", "tls+tcp", "tls+tcp4", "tls+tcp6",
        "ws", "ws4", "ws6", "wss", "wss4", "wss6",
    };
    const char* end = strstr(url, "://");
    if (end == nullptr) return "Invalid argument";
    const size_t length = (size_t)(end - url);
    for (size_t i = 0; i < sizeof schemes / sizeof schemes[0]; i++) {
        if (strlen(schemes[i]) == length && strncmp(url, schemes[i], length) == 0) return nullptr;
    }
    return "Not supported";
}

static bool url_in_use(const char* url) {
    for (uint32_t i = 0; i < FAR_SOCKETS; i++) {
        const far_socket_t* s = &g_sockets[i];
        if (s->open && !s->dialer && strcmp(s->url, url) == 0) return true;
    }
    return false;
}

static far_socket_t* free_slot(void) {
    for (uint32_t i = 0; i < FAR_SOCKETS; i++) {
        if (!g_sockets[i].open) return &g_sockets[i];
    }
    return nullptr;
}

static int far_open(bool dialer, const char* url, int64_t url_len, int64_t* out_handle, goo_string_t* out_err) {
    char* copy = goo_os_name_copy(url, url_len);
    if (copy == nullptr) {
        *out_err = open_error(dialer, nullptr, "Invalid argument");
        return 0;
    }
    far_socket_t* s = free_slot();
    const char* refused = (s == nullptr) ? "socket table full" : url_error(copy);
    if (refused == nullptr && !dialer && url_in_use(copy)) refused = "Address in use";
    if (refused != nullptr) {
        *out_err = open_error(dialer, copy, refused);
        goo_free(copy);
        return 0;
    }
    const uint64_t generation = s->generation;
    memset(s, 0, sizeof *s);
    s->open = true;
    s->dialer = dialer;
    s->url = copy;
    s->generation = generation;
    s->departs_ns = FAR_NEVER;
    s->peer = FAR_NO_PEER;
    sim_at_verdict(trace_at_verdict);
    *out_handle = far_handle(s);
    sim_trace_event(dialer ? "far_dial" : "far_listen", (uint64_t)*out_handle, 0);
    find_peer(s);
    sim_yield_point("far_open");
    return 1;
}

int goo_far_listen(const char* url, int64_t url_len, int64_t* out_handle, goo_string_t* out_err) {
    return far_open(false, url, url_len, out_handle, out_err);
}

int goo_far_dial(const char* url, int64_t url_len, int64_t* out_handle, goo_string_t* out_err) {
    return far_open(true, url, url_len, out_handle, out_err);
}

/* ---- send, receive, close ---- */

/* A full buffer makes a send wait, as in NNG. */
void goo_far_send_f64(int64_t h, double v) {
    far_socket_t* s = far_require_open(h);
    far_wait_enter();
    far_handle_state_t state = far_classify(h, &s);
    while (state == FAR_HANDLE_OPEN) {
        settle(s);
        if (s->out.count < FAR_BUFFER) break;
        wait_on(s, FAR_WAIT_ROOM, s->departs_ns);
        state = far_classify(h, &s);
    }
    if (state == FAR_HANDLE_OPEN) {
        s->sent++;
        queue_push(&s->out, (far_message_t){ .value = v, .number = s->sent });
        if (s->out.count == 1) schedule_departure(s, sim_now_ns());
        sim_trace_note("far_send", (uint64_t)h, s->sent);
        const far_socket_t* p = peer_of(s);
        if (p != nullptr) wake_waiters(p);
        sim_yield_point("far_send");
    }
    far_wait_leave();
    if (state != FAR_HANDLE_OPEN) goo_panic("far: send failed: Object closed");
}

/* When the next message for `s` can move: its arrival, or its departure. */
static uint64_t next_message_ns(far_socket_t* s) {
    if (s->in.count > 0) return queue_front(&s->in)->arrives_ns;
    const far_socket_t* p = peer_of(s);
    return p != nullptr ? p->departs_ns : FAR_NEVER;
}

/* Takes the front of `in`, which makes room for the next message of the peer. */
static double take_message(far_socket_t* s) {
    const far_message_t m = *queue_front(&s->in);
    queue_pop(&s->in);
    sim_trace_note("far_recv", (uint64_t)far_handle(s), m.number);
    far_socket_t* p = peer_of(s);
    if (p != nullptr && p->departs_ns == FAR_NEVER && p->out.count > 0) {
        schedule_departure(p, sim_now_ns());
        wake_waiters(p);
    }
    return m.value;
}

int goo_far_recv_f64(int64_t h, double* out_v, goo_string_t* out_err) {
    far_socket_t* s = nullptr;
    far_handle_state_t state = far_classify(h, &s);
    if (state == FAR_HANDLE_INVALID) (void)far_require_open(h);   /* panics */
    if (state == FAR_HANDLE_OPEN) {
        far_wait_enter();
        state = far_classify(h, &s);
        while (state == FAR_HANDLE_OPEN) {
            far_socket_t* p = peer_of(s);
            if (p != nullptr) settle(p);
            if (s->in.count > 0 && queue_front(&s->in)->arrives_ns <= sim_now_ns()) {
                *out_v = take_message(s);
                break;
            }
            wait_on(s, FAR_WAIT_MESSAGE, next_message_ns(s));
            state = far_classify(h, &s);
        }
        far_wait_leave();
    }
    if (state != FAR_HANDLE_OPEN) {
        *out_err = goo_string_new("far: closed");
        return 0;
    }
    return 1;
}

void goo_far_close(int64_t h) {
    far_socket_t* s = far_require_open(h);
    far_socket_t* p = peer_of(s);
    settle(s);
    if (p != nullptr) settle(p);
    sim_trace_event("far_close", (uint64_t)h, s->out.count);
    if (s->in.count > 0) sim_trace_event("far_unread", (uint64_t)h, s->in.count);
    s->open = false;   /* first, so that the peer does not connect to `s` again */
    if (p != nullptr) lose_peer(p);
    s->generation++;
    goo_free(s->url);
    s->url = nullptr;
    wake_waiters(s);
    sim_yield_point("far_close");
}

void goo_far_close_after_peer(int64_t h) {
    far_socket_t* s = far_require_open(h);
    if (is_connected(s)) {
        const uint64_t start_ns = sim_now_ns();
        const uint64_t limit_ns = start_ns + (FAR_PEER_LIMIT_MS * NS_PER_MS);
        bool gone = false;   /* the first disconnect counts, also when a next peer connects */
        goo_sched_enter_blocking();
        while (far_classify(h, &s) == FAR_HANDLE_OPEN) {
            const uint64_t now_ns = sim_now_ns();
            const uint64_t sees_ns = s->sees_close_ns;
            gone = sees_ns > start_ns && sees_ns <= now_ns;
            if (gone || now_ns >= limit_ns) break;
            wait_on(s, FAR_WAIT_CLOSE, (sees_ns > now_ns && sees_ns < limit_ns) ? sees_ns : limit_ns);
        }
        goo_sched_exit_blocking();
        s = far_require_open(h);
        if (!gone) {
            (void)fprintf(stderr, "far: the peer did not disconnect in %d ms, so its last messages can be lost\n",
                          FAR_PEER_LIMIT_MS);
        }
    }
    goo_far_close(h);
}
