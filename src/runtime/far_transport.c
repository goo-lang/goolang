// M2-B1 far transport, NNG implementation. See far_transport.h for the
// interface contract and docs/superpowers/specs/2026-07-24-p6-lanes-m2-b1-design.md
// for the milestone design. Wire format: one message per value — 8-byte
// little-endian IEEE-754 float64 (native on every supported target today;
// documented for future cross-machine transports).
#include "far_transport.h"
#include <nng/nng.h>
#include <nng/protocol/pair1/pair.h>
#include <pthread.h>
#include <stdio.h>

// Handle table: small, mutex-guarded, index-stable. FAR_MAX_SOCKETS bounds
// sockets per PROCESS: a rank needs at most 2 halo + (world-1 or 1) coll
// sockets, so 64 covers any plausible single-machine world.
#define FAR_MAX_SOCKETS 64

static nng_socket     far_socks[FAR_MAX_SOCKETS];
static int            far_used[FAR_MAX_SOCKETS];
// How many times each slot was freed. A handle carries the generation its
// slot had at the open, so a handle that outlives its close is told apart
// from the next socket in the same slot (issue #470).
static uint64_t       far_gens[FAR_MAX_SOCKETS];
static pthread_mutex_t far_mu = PTHREAD_MUTEX_INITIALIZER;

// Send/recv buffer depth (messages). Configured explicitly so the
// "sends never block on remote progress" envelope is a property we set,
// not an NNG default we inherited: protocol in-flight max is 1 per halo
// sub-exchange and `count`+1 per collective per rank; 128 bounds any
// probe shape with margin (documented envelope: per-rank lane count for
// far runs stays <= 128).
#define FAR_BUF_DEPTH 128

static goo_string_t far_errf(const char* op, const char* url, int rv) {
    char buf[512];
    if (url) {
        snprintf(buf, sizeof(buf), "far: %s failed: %s: %s", op, url, nng_strerror(rv));
    } else {
        snprintf(buf, sizeof(buf), "far: %s failed: %s", op, nng_strerror(rv));
    }
    return goo_string_new(buf);
}

// Take a free slot. *out_gen is the generation the slot has for this open.
static int far_slot_alloc(uint64_t* out_gen) {
    pthread_mutex_lock(&far_mu);
    for (int i = 0; i < FAR_MAX_SOCKETS; i++) {
        if (!far_used[i]) {
            far_used[i] = 1;
            *out_gen = far_gens[i];
            pthread_mutex_unlock(&far_mu);
            return i;
        }
    }
    pthread_mutex_unlock(&far_mu);
    return -1;
}

static void far_slot_free(int i) {
    pthread_mutex_lock(&far_mu);
    far_used[i] = 0;
    far_gens[i]++;
    pthread_mutex_unlock(&far_mu);
}

// A handle is `generation * FAR_MAX_SOCKETS + slot`: the slot is the
// remainder, and the generation of the slot at the open is the quotient.
static int64_t far_handle_make(int slot, uint64_t gen) {
    // The lookup takes the slot back as the remainder, so a slot outside the
    // table would name a different slot. A generation past this limit would
    // make a negative handle, which the lookup refuses as never opened.
    GOO_ASSERT((slot >= 0) && (slot < FAR_MAX_SOCKETS));
    GOO_ASSERT(gen <= ((uint64_t)INT64_MAX / (uint64_t)FAR_MAX_SOCKETS));
    const uint64_t uh = (gen * (uint64_t)FAR_MAX_SOCKETS) + (uint64_t)slot;
    return (int64_t)uh;
}

typedef enum {
    FAR_HANDLE_OPEN,     // the handle names the socket in its slot
    FAR_HANDLE_CLOSED,   // the handle was open once, and its socket is closed
    FAR_HANDLE_INVALID,  // no open ever gave this handle
} FarHandleState;

// Classify `h`, and for an open handle give its slot and socket. The slot's
// generation counts its frees, so an older generation is a handle whose
// socket was closed, and a newer one was never given out.
static FarHandleState far_lookup(int64_t h, int* out_slot, nng_socket* out_sock) {
    if (h < 0) {
        return FAR_HANDLE_INVALID;
    }
    const uint64_t uh = (uint64_t)h;
    const uint64_t slot = uh % (uint64_t)FAR_MAX_SOCKETS;
    const uint64_t gen = uh / (uint64_t)FAR_MAX_SOCKETS;
    FarHandleState state = FAR_HANDLE_INVALID;
    pthread_mutex_lock(&far_mu);
    const uint64_t now = far_gens[slot];
    if (gen < now) {
        state = FAR_HANDLE_CLOSED;
    } else if ((gen == now) && (far_used[slot] != 0)) {
        state = FAR_HANDLE_OPEN;
        *out_slot = (int)slot;
        *out_sock = far_socks[slot];
    } else {
        // A generation the slot did not reach, or a slot that is free now
        // with no close between: no open gave this handle.
    }
    pthread_mutex_unlock(&far_mu);
    return state;
}

// Safety envelope this lookup relies on (review-mandated, T2 round 2):
// handles are closed only at teardown, after every caller that might still
// be using them has stopped — quit pumps, then close, then join — with one
// sanctioned exception: far.Close may run concurrently with a thread
// already blocked inside this same handle's nng_recv/nng_send, to unblock
// it (that's the whole point of the "far: closed" path). That specific
// close-while-blocked race is safe because NNG's sockets are internally
// thread-safe — nng_close is documented to wake blocked callers with
// NNG_ECLOSED rather than racing their in-flight I/O. What this table
// lock protects is different and narrower: our own slot bookkeeping
// (far_used[]/far_socks[]), so a *new* far_sock(h) lookup never races a
// concurrent far_slot_alloc/far_slot_free touching the same index.
//
// far_sock is for the callers that need an OPEN handle (send, close). A
// closed or an invalid handle is a defect of the caller there, so it stops
// the process. recv does not use it: see nng_far_recv_f64.
static nng_socket far_sock(int64_t h, int* out_slot) {
    nng_socket s = NNG_SOCKET_INITIALIZER;
    const FarHandleState state = far_lookup(h, out_slot, &s);
    if (state == FAR_HANDLE_CLOSED) {
        goo_panic("far: socket handle is closed");
    }
    if (state != FAR_HANDLE_OPEN) {
        goo_panic("far: invalid socket handle");
    }
    return s;
}

static int far_open_common(const char* op, const char* url,
                           int64_t* out_handle, goo_string_t* out_err,
                           int is_listen) {
    uint64_t gen = 0;
    int slot = far_slot_alloc(&gen);
    if (slot < 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "far: %s failed: %s: socket table full", op, url);
        *out_err = goo_string_new(buf);
        return 0;
    }
    // `opened` tracks whether nng_pair1_open itself succeeded, separately
    // from `rv`'s later listen/dial outcome. far_socks[] is a static,
    // slot-recycled array: on a fresh open failure (e.g. NNG_ENOMEM),
    // nng_pair1_open leaves far_socks[slot] UNTOUCHED (see NNG's
    // nni_proto_open — *sip is only written on success), so it still holds
    // whatever stale, already-closed socket ID a prior occupant of this
    // slot left behind. Closing on the open-failed path would nng_close()
    // that stale ID, which — since NNG recycles socket IDs — could be a
    // different, currently-live socket elsewhere in the process. Only
    // nng_close on the listen/dial-failed path, where far_socks[slot]
    // genuinely holds this call's own freshly opened socket.
    int rv = nng_pair1_open(&far_socks[slot]);
    int opened = (rv == 0);
    if (opened) {
        if (nng_socket_set_int(far_socks[slot], NNG_OPT_SENDBUF, FAR_BUF_DEPTH) != 0) {
            goo_panic("far: failed to set NNG_OPT_SENDBUF (buffering envelope not configurable)");
        }
        if (nng_socket_set_int(far_socks[slot], NNG_OPT_RECVBUF, FAR_BUF_DEPTH) != 0) {
            goo_panic("far: failed to set NNG_OPT_RECVBUF (buffering envelope not configurable)");
        }
        if (is_listen) {
            rv = nng_listen(far_socks[slot], url, NULL, 0);
        } else {
            // NONBLOCK: the dialer starts async and retries until the
            // listener appears — process start order cannot deadlock setup.
            rv = nng_dial(far_socks[slot], url, NULL, NNG_FLAG_NONBLOCK);
        }
    }
    if (rv != 0) {
        if (opened) {
            nng_close(far_socks[slot]);
        }
        far_slot_free(slot);
        *out_err = far_errf(op, url, rv);
        return 0;
    }
    *out_handle = far_handle_make(slot, gen);
    return 1;
}

static int nng_far_listen(const char* url, int64_t* out_handle, goo_string_t* out_err) {
    return far_open_common("listen", url, out_handle, out_err, 1);
}

static int nng_far_dial(const char* url, int64_t* out_handle, goo_string_t* out_err) {
    return far_open_common("dial", url, out_handle, out_err, 0);
}

// THE HANDOFF (goroutine parking design 4c, Task B8). Each NNG call sits
// between one goo_sched_enter_blocking and one goo_sched_exit_blocking, so a
// goroutine that waits for a peer gives its run token to another thread.
// far_sock(h) runs BEFORE the enter: it takes and releases far_mu, and no
// runtime lock may be held across the call. The result is an int from NNG, not
// errno, so it is safe to read after the exit, which can resume the goroutine
// on another OS thread. The panic comes after the exit, so the goroutine never
// leaves the call without its token accounting.
static void nng_far_send_f64(int64_t h, double v) {
    int slot = 0;
    nng_socket s = far_sock(h, &slot);   // before the enter: it takes far_mu
    goo_sched_enter_blocking();
    int rv = nng_send(s, &v, sizeof(v), 0);
    goo_sched_exit_blocking();
    if (rv != 0) {
        char buf[256];
        snprintf(buf, sizeof(buf), "far: send failed: %s", nng_strerror(rv));
        goo_panic(buf);
    }
}

static int nng_far_recv_f64(int64_t h, double* out_v, goo_string_t* out_err) {
    double tmp = 0.0;
    size_t sz = sizeof(tmp);
    // A recv on a handle that is closed gives "far: closed", whether the
    // close came during the recv (NNG_ECLOSED below) or ended before it
    // started. A recv pump cannot tell these apart: between two receives it
    // does not hold the socket, and its owner may close it then. Before
    // issue #470 the second case stopped the process with "invalid socket
    // handle", about one run in some hundreds under load.
    int slot = 0;
    nng_socket s = NNG_SOCKET_INITIALIZER;
    FarHandleState state = far_lookup(h, &slot, &s);
    if (state == FAR_HANDLE_CLOSED) {
        *out_err = goo_string_new("far: closed");
        return 0;
    }
    if (state == FAR_HANDLE_INVALID) {
        goo_panic("far: invalid socket handle");
    }
    goo_sched_enter_blocking();
    int rv = nng_recv(s, &tmp, &sz, 0);
    goo_sched_exit_blocking();
    if (rv == NNG_ECLOSED) {
        *out_err = goo_string_new("far: closed");
        return 0;
    }
    if (rv != 0) {
        *out_err = far_errf("recv", NULL, rv);
        return 0;
    }
    if (sz != sizeof(tmp)) {
        // A remote peer controls the size, so a bad message must not stop
        // this process. The socket stays open and the next recv proceeds.
        char buf[128];
        snprintf(buf, sizeof(buf), "far: recv failed: message size %zu, want %zu", sz, sizeof(tmp));
        *out_err = goo_string_new(buf);
        return 0;
    }
    *out_v = tmp;
    return 1;
}

static void nng_far_close(int64_t h) {
    int slot = 0;
    nng_close(far_sock(h, &slot));
    far_slot_free(slot);
}

static const goo_far_transport_ops nng_ops = {
    .listen   = nng_far_listen,
    .dial     = nng_far_dial,
    .send_f64 = nng_far_send_f64,
    .recv_f64 = nng_far_recv_f64,
    .close    = nng_far_close,
};

// The active transport. Static for M2-B1 (NNG is the only impl); a future
// transport milestone swaps this pointer, nothing else.
static const goo_far_transport_ops* far_ops = &nng_ops;

// The url arrives as (pointer, length) because a substring has no NUL byte
// after it (issue #529), and the transport needs a C string. The copy lives
// only for the call: nng_listen/nng_dial parse it and keep no pointer to it.
// A url that cannot be a C string (NULL, a NUL byte inside, a negative
// length) is refused with the transport's own invalid-argument error.
// `dial` selects the operation. The transport function is not a parameter:
// the cppcheck of CI reads that argument as a cast that removes const.
static int far_open_url(bool dial, const char* url, int64_t url_len, int64_t* out_handle,
                        goo_string_t* out_err) {
    char* copy = goo_os_name_copy(url, url_len);
    if (!copy) {
        *out_err = far_errf(dial ? "dial" : "listen", NULL, NNG_EINVAL);
        return 0;
    }
    int ok = dial ? far_ops->dial(copy, out_handle, out_err)
                  : far_ops->listen(copy, out_handle, out_err);
    goo_free(copy);
    return ok;
}

int goo_far_listen(const char* url, int64_t url_len, int64_t* out_handle, goo_string_t* out_err) {
    return far_open_url(false, url, url_len, out_handle, out_err);
}
int goo_far_dial(const char* url, int64_t url_len, int64_t* out_handle, goo_string_t* out_err) {
    return far_open_url(true, url, url_len, out_handle, out_err);
}
void goo_far_send_f64(int64_t handle, double v) {
    far_ops->send_f64(handle, v);
}
int goo_far_recv_f64(int64_t handle, double* out_v, goo_string_t* out_err) {
    return far_ops->recv_f64(handle, out_v, out_err);
}
void goo_far_close(int64_t handle) {
    far_ops->close(handle);
}
