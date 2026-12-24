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
#include <string.h>

// Handle table: small, mutex-guarded, index-stable. FAR_MAX_SOCKETS bounds
// sockets per PROCESS: a rank needs at most 2 halo + (world-1 or 1) coll
// sockets, so 64 covers any plausible single-machine world.
#define FAR_MAX_SOCKETS 64

typedef enum {
    FAR_SLOT_FREE = 0,
    FAR_SLOT_OPEN,
    FAR_SLOT_CLOSING,    // nng_close runs, and NNG can still report peers
} FarSlotUse;

typedef struct {
    nng_socket sock;
    FarSlotUse use;
    int        peers;      // connected peers, counted by far_peer_event
    nng_aio*   peer_wait;  // cancelled when `peers` drops to zero, or NULL
    // How many closes this slot had. A handle carries the generation its slot
    // had at the open, so a handle that outlives its close is told apart from
    // the next socket in the same slot (issue #470).
    uint64_t   gen;
} FarSlot;

static FarSlot far_slots[FAR_MAX_SOCKETS];
// Never held across nng_close: that call waits for NNG threads that can be in
// far_peer_event, which takes this lock.
static pthread_mutex_t far_mu = PTHREAD_MUTEX_INITIALIZER;

static void far_lock(void) {
    if (pthread_mutex_lock(&far_mu) != 0) {
        goo_panic("far: cannot lock the socket table");
    }
}

static void far_unlock(void) {
    if (pthread_mutex_unlock(&far_mu) != 0) {
        goo_panic("far: cannot unlock the socket table");
    }
}

// Send/recv buffer depth (messages). Configured explicitly so the
// "sends never block on remote progress" envelope is a property we set,
// not an NNG default we inherited: protocol in-flight max is 1 per halo
// sub-exchange and `count`+1 per collective per rank; 128 bounds any
// probe shape with margin (documented envelope: per-rank lane count for
// far runs stays <= 128).
#define FAR_BUF_DEPTH 128

// The longest time that a close waits for the peer to disconnect. A peer that
// follows the protocol of lanes.RunFar disconnects within milliseconds. On
// cores with much other work the slowest of 12,000 runs took 1.5 s in total.
#define FAR_PEER_LIMIT_MS 10000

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
    far_lock();
    for (int i = 0; i < FAR_MAX_SOCKETS; i++) {
        if (far_slots[i].use == FAR_SLOT_FREE) {
            far_slots[i].use = FAR_SLOT_OPEN;
            far_slots[i].peers = 0;
            *out_gen = far_slots[i].gen;
            far_unlock();
            return i;
        }
    }
    far_unlock();
    return -1;
}

// Give the slot back, after its socket is closed or when its open failed. The
// generation does not change here: far_retire counts the close, and a failed
// open gave no handle.
static void far_slot_free(FarSlot* slot) {
    far_lock();
    slot->use = FAR_SLOT_FREE;
    far_unlock();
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

// Classify `h`, and for an open handle give its slot. The caller holds far_mu,
// so the answer stays true until it unlocks. The slot's generation counts its
// closes, so an older generation is a handle whose close started, and a newer
// one was never given out.
static FarHandleState far_classify(int64_t h, FarSlot** out_slot) {
    if (h < 0) {
        return FAR_HANDLE_INVALID;
    }
    const uint64_t uh = (uint64_t)h;
    FarSlot* slot = &far_slots[uh % (uint64_t)FAR_MAX_SOCKETS];
    const uint64_t gen = uh / (uint64_t)FAR_MAX_SOCKETS;
    if (gen < slot->gen) {
        return FAR_HANDLE_CLOSED;
    }
    if ((gen == slot->gen) && (slot->use == FAR_SLOT_OPEN)) {
        *out_slot = slot;
        return FAR_HANDLE_OPEN;
    }
    // A generation the slot did not reach, or a slot that is free now with no
    // close between: no open gave this handle.
    return FAR_HANDLE_INVALID;
}

// Send and close need an OPEN handle. A closed or an invalid handle is a
// defect of the caller there, so it stops the process. The caller does not
// hold far_mu: a panic runs deferred calls. recv handles a closed handle first,
// because that is an ordinary result there.
static void far_require_open(FarHandleState state) {
    if (state == FAR_HANDLE_CLOSED) {
        goo_panic("far: socket handle is closed");
    }
    if (state != FAR_HANDLE_OPEN) {
        goo_panic("far: invalid socket handle");
    }
}

// CLOSE AGAINST RECV (issue #621). far.Close may run while another thread
// receives on the same handle: that is how RunFar ends its recv pumps. NNG
// alone does not make this safe. Its close wakes the receives that wait at
// that moment, and refuses new ones only some steps later. A receive that
// joins the queue between the two is never woken.
//
// far_mu closes that window. far_recv_start submits a receive under far_mu,
// and far_retire marks the handle closed under far_mu before nng_close starts.
// So each receive finds a closed handle and never reaches NNG, or NNG has it
// before the close starts: it takes a buffered message, or the close wakes it.
//
// A send has no such protection. RunFar waits until its send pumps are done
// before it closes, and a send that races with a close is a defect of the
// caller.

// Submit a receive on an open handle. It does not wait: the caller waits on
// `aio` when the result is FAR_HANDLE_OPEN, and `aio` is unused otherwise.
static FarHandleState far_recv_start(int64_t h, nng_aio* aio) {
    FarSlot* slot = NULL;
    far_lock();
    const FarHandleState state = far_classify(h, &slot);
    if (state == FAR_HANDLE_OPEN) {
        nng_recv_aio(slot->sock, aio);
    }
    far_unlock();
    return state;
}

// Mark an open handle closed, and give its slot. The slot stays in use until
// far_slot_free, because NNG reports the peers of the old socket until
// nng_close returns.
static FarSlot* far_retire(int64_t h) {
    FarSlot* slot = NULL;
    far_lock();
    const FarHandleState state = far_classify(h, &slot);
    if (state == FAR_HANDLE_OPEN) {
        slot->gen++;
        slot->use = FAR_SLOT_CLOSING;
    }
    far_unlock();
    far_require_open(state);
    return slot;
}

// NNG calls this on its own threads, with no NNG lock held: ADD_PRE before a
// peer can send or receive, REM_POST after its connection is gone. ADD_PRE and
// not ADD_POST, because a message of the peer can arrive before ADD_POST.
static void far_peer_event(nng_pipe pipe, nng_pipe_ev ev, void* arg) {
    (void)pipe;
    FarSlot* slot = arg;
    far_lock();
    slot->peers += (ev == NNG_PIPE_EV_ADD_PRE) ? 1 : -1;
    if ((slot->peers == 0) && (slot->peer_wait != NULL)) {
        nng_aio_cancel(slot->peer_wait);
    }
    far_unlock();
}

// Start the wait for the peer of an open handle. False: no peer is connected,
// and `limit` is unused. True: `limit` ends with NNG_ECANCELED when the last
// peer disconnects, or with 0 after FAR_PEER_LIMIT_MS. far_peer_event sees
// `limit` until far_peer_wait_end.
static bool far_peer_wait_start(int64_t h, nng_aio* limit) {
    FarSlot* slot = NULL;
    far_lock();
    const FarHandleState state = far_classify(h, &slot);
    const bool waits = (state == FAR_HANDLE_OPEN) && (slot->peers > 0);
    if (waits) {
        slot->peer_wait = limit;
        nng_sleep_aio(FAR_PEER_LIMIT_MS, limit);
    }
    far_unlock();
    far_require_open(state);
    return waits;
}

static void far_peer_wait_end(int64_t h) {
    FarSlot* slot = NULL;
    far_lock();
    const FarHandleState state = far_classify(h, &slot);
    if (state == FAR_HANDLE_OPEN) {
        slot->peer_wait = NULL;
    }
    far_unlock();
    far_require_open(state);
}

static nng_socket far_send_socket(int64_t h) {
    FarSlot* slot = NULL;
    nng_socket s = NNG_SOCKET_INITIALIZER;
    far_lock();
    const FarHandleState state = far_classify(h, &slot);
    if (state == FAR_HANDLE_OPEN) {
        s = slot->sock;
    }
    far_unlock();
    far_require_open(state);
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
    // from `rv`'s later listen/dial outcome. far_slots[] is a static,
    // slot-recycled array: on a fresh open failure (e.g. NNG_ENOMEM),
    // nng_pair1_open leaves far_slots[slot].sock UNTOUCHED (see NNG's
    // nni_proto_open — *sip is only written on success), so it still holds
    // whatever stale, already-closed socket ID a prior occupant of this
    // slot left behind. Closing on the open-failed path would nng_close()
    // that stale ID, which — since NNG recycles socket IDs — could be a
    // different, currently-live socket elsewhere in the process. Only
    // nng_close on the listen/dial-failed path, where far_slots[slot].sock
    // genuinely holds this call's own freshly opened socket.
    int rv = nng_pair1_open(&far_slots[slot].sock);
    int opened = (rv == 0);
    if (opened) {
        if (nng_socket_set_int(far_slots[slot].sock, NNG_OPT_SENDBUF, FAR_BUF_DEPTH) != 0) {
            goo_panic("far: failed to set NNG_OPT_SENDBUF (buffering envelope not configurable)");
        }
        if (nng_socket_set_int(far_slots[slot].sock, NNG_OPT_RECVBUF, FAR_BUF_DEPTH) != 0) {
            goo_panic("far: failed to set NNG_OPT_RECVBUF (buffering envelope not configurable)");
        }
        // Before listen or dial, so that no peer connects uncounted.
        int watch = nng_pipe_notify(far_slots[slot].sock, NNG_PIPE_EV_ADD_PRE, far_peer_event, &far_slots[slot]);
        if (watch == 0) {
            watch = nng_pipe_notify(far_slots[slot].sock, NNG_PIPE_EV_REM_POST, far_peer_event, &far_slots[slot]);
        }
        if (watch != 0) {
            goo_panic("far: cannot watch the peers of a socket");
        }
        if (is_listen) {
            rv = nng_listen(far_slots[slot].sock, url, NULL, 0);
        } else {
            // NONBLOCK: the dialer starts async and retries until the
            // listener appears — process start order cannot deadlock setup.
            rv = nng_dial(far_slots[slot].sock, url, NULL, NNG_FLAG_NONBLOCK);
        }
    }
    if (rv != 0) {
        if (opened) {
            nng_close(far_slots[slot].sock);
        }
        far_slot_free(&far_slots[slot]);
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
// goroutine that waits for a peer gives its run token to another thread. The
// handle lookup runs BEFORE the enter: it takes and releases far_mu, and no
// runtime lock may be held across the wait. The result is an int from NNG, not
// errno, so it is safe to read after the exit, which can resume the goroutine
// on another OS thread. The panic comes after the exit, so the goroutine never
// leaves the call without its token accounting.
static void nng_far_send_f64(int64_t h, double v) {
    nng_socket s = far_send_socket(h);   // before the enter: it takes far_mu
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
    nng_aio* aio = NULL;
    int rv = nng_aio_alloc(&aio, NULL, NULL);
    if (rv != 0) {
        *out_err = far_errf("recv", NULL, rv);
        return 0;
    }
    // A recv on a handle that is closed gives "far: closed", whether the
    // close came during the recv (NNG_ECLOSED below) or started before it.
    // A recv pump cannot tell these apart: between two receives it does not
    // hold the socket, and its owner may close it then (issue #470).
    const FarHandleState state = far_recv_start(h, aio);
    if (state == FAR_HANDLE_CLOSED) {
        nng_aio_free(aio);
        *out_err = goo_string_new("far: closed");
        return 0;
    }
    far_require_open(state);   // only an invalid handle is left to refuse
    goo_sched_enter_blocking();
    nng_aio_wait(aio);
    goo_sched_exit_blocking();
    double tmp = 0.0;
    size_t sz = 0;
    rv = nng_aio_result(aio);
    if (rv == 0) {
        nng_msg* msg = nng_aio_get_msg(aio);
        sz = nng_msg_len(msg);
        if (sz == sizeof(tmp)) {
            memcpy(&tmp, nng_msg_body(msg), sizeof(tmp));
        }
        nng_msg_free(msg);
    }
    nng_aio_free(aio);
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
    FarSlot* slot = far_retire(h);   // retire first: see CLOSE AGAINST RECV
    nng_close(slot->sock);
    far_slot_free(slot);
}

// NNG drops what is still in the send buffer at a close, and it has no flush.
// A peer that disconnects after it has everything is the proof of delivery, so
// wait for that first. The handle stays open during the wait: the connection
// must still work, and a recv pump can still receive.
static void nng_far_close_after_peer(int64_t h) {
    nng_aio* limit = NULL;
    if (nng_aio_alloc(&limit, NULL, NULL) != 0) {
        goo_panic("far: out of memory");
    }
    if (far_peer_wait_start(h, limit)) {
        goo_sched_enter_blocking();
        nng_aio_wait(limit);
        goo_sched_exit_blocking();
        if (nng_aio_result(limit) == 0) {
            fprintf(stderr, "far: the peer did not disconnect in %d ms, so its last messages can be lost\n",
                    FAR_PEER_LIMIT_MS);
        }
        far_peer_wait_end(h);
    }
    nng_aio_free(limit);
    nng_far_close(h);
}

static const goo_far_transport_ops nng_ops = {
    .listen   = nng_far_listen,
    .dial     = nng_far_dial,
    .send_f64 = nng_far_send_f64,
    .recv_f64 = nng_far_recv_f64,
    .close    = nng_far_close,
    .close_after_peer = nng_far_close_after_peer,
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
void goo_far_close_after_peer(int64_t handle) {
    far_ops->close_after_peer(handle);
}
