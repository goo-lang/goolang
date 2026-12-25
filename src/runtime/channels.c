#include "runtime.h"
#include "platform.h"
#include "goo_os.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// External scheduler reference
extern goo_scheduler_t* g_scheduler;

// Channel creation
goo_channel_t* goo_make_chan(size_t elem_size, size_t buffer_size) {
    // The codegen passes a Go int as size_t, so a negative size arrives with
    // the top bit set. Checking the top bit also catches a negative size for
    // a one-byte element, where the product alone cannot overflow.
    if (buffer_size > (SIZE_MAX >> 1)) {
        goo_panic("makechan: size out of range");
    }
    size_t buffer_bytes = 0;
    if (buffer_size > 0U && ckd_mul(&buffer_bytes, elem_size, buffer_size)) {
        goo_panic("makechan: size out of range");
    }

    goo_channel_t* ch = goo_alloc(sizeof(goo_channel_t));
    memset(ch, 0, sizeof(goo_channel_t));
    
    ch->elem_size = elem_size;
    ch->capacity = buffer_size;
    ch->pattern = GOO_CHANNEL_BASIC;
    ch->mutex = goo_mutex_new();
    // send_waiters and recv_waiters are empty: memset gave the zero value.

    if (buffer_size > 0) {
        ch->buffer = goo_alloc(buffer_bytes);
    }
    
    if (g_scheduler) {
        goo_mutex_lock(g_scheduler->scheduler_mutex);
        ch->id = g_scheduler->next_channel_id++;
        g_scheduler->stats.num_channels++;
        goo_mutex_unlock(g_scheduler->scheduler_mutex);
    }
    
    return ch;
}

goo_channel_t* goo_make_pattern_chan(goo_channel_pattern_t pattern, size_t elem_size, const char* endpoint) {
    goo_channel_t* ch = goo_make_chan(elem_size, 0);  // Pattern channels are usually unbuffered
    ch->pattern = pattern;
    
    if (endpoint) {
        size_t len = strlen(endpoint);
        ch->endpoint = goo_alloc(len + 1);
        strcpy(ch->endpoint, endpoint);
    }
    
    // Initialize pattern-specific data
    switch (pattern) {
        case GOO_CHANNEL_PUB:
            ch->pattern_data.pub_data.subscribers = NULL;
            ch->pattern_data.pub_data.subscriber_count = 0;
            break;
        case GOO_CHANNEL_SUB:
            ch->pattern_data.sub_data.publisher = NULL;
            ch->pattern_data.sub_data.sub_node = NULL;
            break;
        case GOO_CHANNEL_REQ:
        case GOO_CHANNEL_REP:
            ch->pattern_data.req_rep_data.paired_channel = NULL;
            ch->pattern_data.req_rep_data.request_id_counter = 0;
            break;
        case GOO_CHANNEL_PUSH:
        case GOO_CHANNEL_PULL:
            ch->pattern_data.push_pull_data.workers = NULL;
            ch->pattern_data.push_pull_data.worker_count = 0;
            ch->pattern_data.push_pull_data.next_worker_index = 0;
            break;
        default:
            break;
    }
    
    return ch;
}

void goo_chan_close(goo_channel_t* ch) {
    // Go parity: close(nil) and a second close() both panic rather than
    // silently no-op — a v1 program that hits either had a real logic bug
    // (double-close race, or closing before the make(chan...) succeeded).
    if (!ch) {
        goo_panic("close of nil channel");
    }

    goo_mutex_lock(ch->mutex);

    if (ch->closed) {
        goo_mutex_unlock(ch->mutex);
        goo_panic("close of closed channel");
    }
    ch->closed = 1;

    // Wake every waiter on both queues. Each parked receiver returns the
    // closed result, and each parked sender panics with "send on closed
    // channel". A goroutine leaves the blocked set as it is woken.
#ifdef GOO_PLATFORM_UNIX
    goo_sched_wake_waiters(&ch->recv_waiters);
    goo_sched_wake_waiters(&ch->send_waiters);
#endif

    goo_mutex_unlock(ch->mutex);
}

void goo_chan_free(goo_channel_t* ch) {
    if (!ch) return;

    // Close only if not already closed: goo_chan_close now panics on a
    // double-close (Go parity, P3.1), but this call is an internal
    // implementation detail (wake any waiters before the channel's memory
    // goes away), not a user-visible close() — a program that already
    // called close(ch) itself must not crash when its channel is freed.
    if (!ch->closed) {
        goo_chan_close(ch);
    }
    
    if (ch->buffer) {
        goo_free(ch->buffer);
    }

    if (ch->rv_slot) {
        goo_free(ch->rv_slot);
    }

    if (ch->endpoint) {
        goo_free(ch->endpoint);
    }
    
    // Clean up pattern-specific data
    switch (ch->pattern) {
        case GOO_CHANNEL_PUB:
            {
                struct goo_subscriber* sub = ch->pattern_data.pub_data.subscribers;
                while (sub) {
                    struct goo_subscriber* next = sub->next;
                    goo_free(sub);
                    sub = next;
                }
            }
            break;
        case GOO_CHANNEL_PUSH:
            if (ch->pattern_data.push_pull_data.workers) {
                goo_free(ch->pattern_data.push_pull_data.workers);
            }
            break;
        default:
            break;
    }
    
    goo_mutex_free(ch->mutex);
    
    if (g_scheduler) {
        goo_mutex_lock(g_scheduler->scheduler_mutex);
        g_scheduler->stats.num_channels--;
        goo_mutex_unlock(g_scheduler->scheduler_mutex);
    }
    
    goo_free(ch);
}

// Go parity: send/receive on a NIL channel blocks forever (Go spec,
// "Channel types" / range clause) — it must never look like a closed
// channel (which reports ready with a zero value). Blocking here routes
// through goo_sched_park_forever, so the main-only shape (`var ch chan
// int; <-ch` with no goroutines) gets Go's "all goroutines are asleep -
// deadlock!" abort from the detector's instant check; with live
// goroutines main sleeps forever, which is the detector's documented
// structural gap (concurrency.c), same as any other blocked-main case.
// select is unaffected: goo_chan_try_send/try_recv keep their own nil
// guard reporting "not ready", matching Go's nil-case-never-fires rule.
static void goo_chan_nil_block(void) {
    // No channel, so no wait queue: nothing can ever wake this. A goroutine
    // that lands here parks, holds no worker, and stays in the blocked set for
    // good. That is the truth about it, and it is what lets the detector call
    // the all-parked state a deadlock.
    goo_sched_park_forever();
}

#ifdef GOO_PLATFORM_UNIX
// The rendezvous slot of an unbuffered channel. The caller of each function holds
// the lock of the channel.
static bool rv_is_full(const goo_channel_t* ch) {
    return ch->rv_sent != ch->rv_taken;
}

// Puts a value in the empty slot and wakes the receivers. The result is the number of
// the value: it arrived when rv_taken is that number or more. The wake is a BROADCAST
// for the accounting reason at the buffered send (ruling 1).
static uint64_t rv_put(goo_channel_t* ch, const void* data) {
    GOO_ASSERT(!rv_is_full(ch));
    if (!ch->rv_slot) {
        ch->rv_slot = goo_alloc(ch->elem_size);
    }
    GOO_ASSERT(ch->rv_slot != NULL);
    memcpy(ch->rv_slot, data, ch->elem_size);
    ch->rv_sent++;
    goo_sched_wake_waiters(&ch->recv_waiters);
    return ch->rv_sent;
}

// Copies the value out of the full slot. The caller wakes the senders.
static void rv_take(goo_channel_t* ch, void* data) {
    GOO_ASSERT(rv_is_full(ch));
    GOO_ASSERT(ch->rv_slot != NULL);
    memcpy(data, ch->rv_slot, ch->elem_size);
    ch->rv_taken++;
}
#endif

// Channel send operation
int goo_chan_send(goo_channel_t* ch, void* data) {
    if (!data) {
        return 0;  // Internal misuse guard; unreachable from generated code.
    }
    if (!ch) {
        goo_chan_nil_block();
    }
    
    goo_mutex_lock(ch->mutex);

    // Check if channel is closed. Go parity: sending on an already-closed
    // channel panics rather than failing silently (P3.1) — every closed
    // check in this function converts to the same panic, not just this one,
    // so a send can't "fail quietly" depending on whether it raced a
    // concurrent close() or found the channel already closed.
    if (ch->closed) {
        goo_mutex_unlock(ch->mutex);
        goo_panic("send on closed channel");
    }
    
    // Handle different channel patterns
    switch (ch->pattern) {
        case GOO_CHANNEL_BASIC:
            break;  // Standard Go-style channel
            
        case GOO_CHANNEL_PUB:
            // Publisher channel - broadcast to all subscribers
            {
                struct goo_subscriber* sub = ch->pattern_data.pub_data.subscribers;
                int sent_count = 0;
                
                while (sub) {
                    if (sub->active && sub->channel && !goo_chan_is_closed(sub->channel)) {
                        // Try to send to this subscriber
                        if (goo_chan_try_send(sub->channel, data)) {
                            sent_count++;
                        }
                    }
                    sub = sub->next;
                }
                
                goo_mutex_unlock(ch->mutex);
                return sent_count > 0 ? 1 : 0;  // Success if at least one subscriber received
            }
            
        case GOO_CHANNEL_REQ:
            // Request channel - paired with reply channel
            {
                goo_channel_t* rep_chan = ch->pattern_data.req_rep_data.paired_channel;
                if (!rep_chan) {
                    goo_mutex_unlock(ch->mutex);
                    return 0;  // No paired reply channel
                }
                
                // For now, just send the request normally
                // TODO: Add request ID correlation for proper req/rep
                goo_mutex_unlock(ch->mutex);
                return goo_chan_send(rep_chan, data);
            }
            
        case GOO_CHANNEL_PUSH:
            // Push channel - load balancing to workers
            {
                if (ch->pattern_data.push_pull_data.worker_count == 0) {
                    goo_mutex_unlock(ch->mutex);
                    return 0;  // No workers available
                }
                
                // Round-robin to next worker
                size_t worker_index = ch->pattern_data.push_pull_data.next_worker_index;
                goo_channel_t* worker = ch->pattern_data.push_pull_data.workers[worker_index];
                
                ch->pattern_data.push_pull_data.next_worker_index = 
                    (worker_index + 1) % ch->pattern_data.push_pull_data.worker_count;
                
                goo_mutex_unlock(ch->mutex);
                
                // Send directly to the selected worker (avoid recursion)
                return goo_chan_try_send(worker, data);
            }
            
        case GOO_CHANNEL_SUB:
        case GOO_CHANNEL_REP:
        case GOO_CHANNEL_PULL:
            // These patterns accept normal sends
            break;
            
        default:
            goo_mutex_unlock(ch->mutex);
            return 0;  // Unsupported pattern
    }
    
    // For buffered channels
    if (ch->capacity > 0) {
        // Wait for space in buffer
        while (ch->length >= ch->capacity && !ch->closed) {
            // Mark the running goroutine as waiting for send. This
            // bookkeeping is diagnostic only: the detector reads the blocked
            // SET that goo_sched_wait_on below maintains, not these two
            // fields. The separate blocked set this note once called a
            // future milestone arrived on 2026-09-02 — see sched_block_begin
            // in concurrency.c.
            goo_goroutine_t* self = goo_current_goroutine();
            if (self) {
                self->waiting_on_channel = ch;
                self->waiting_for_send = 1;
                self->state = GOO_GOROUTINE_BLOCKED;
            }

#ifdef GOO_PLATFORM_UNIX
            goo_sched_wait_on(&ch->send_waiters, ch->mutex);
#endif

            // Clear waiting state when unblocked.
            if (self) {
                self->waiting_on_channel = NULL;
                self->waiting_for_send = 0;
                self->state = GOO_GOROUTINE_RUNNING;
            }
        }

        if (ch->closed) {
            // Closed by another goroutine while this send was blocked
            // waiting for buffer space — Go parity, same panic as the
            // immediate-closed check above.
            goo_mutex_unlock(ch->mutex);
            goo_panic("send on closed channel");
        }

        // Copy data to buffer
        void* dest = (char*)ch->buffer + (ch->tail * ch->elem_size);
        memcpy(dest, data, ch->elem_size);
        
        ch->tail = (ch->tail + 1) % ch->capacity;
        ch->length++;
        
        // Wake receivers. BROADCAST, not signal, since 2026-09-02: the waker
        // must remove from the detector's blocked set exactly the waiters it
        // wakes, and a single-waiter signal never says WHICH one it woke.
        // Clear X's bit, wake Y, and Y runs while still counted — the defect
        // the SPIN model found (tests/models/README.md, "Ruling 1").
#ifdef GOO_PLATFORM_UNIX
        goo_sched_wake_waiters(&ch->recv_waiters);
#endif

        goo_mutex_unlock(ch->mutex);
        return 1;  // Success
    } else {
        // Unbuffered channel: rendezvous handoff. Park the value in the 1-slot
        // buffer, wake a receiver, then block until the receiver consumes it so
        // send returns only after the value has been delivered (Go semantics).
#ifdef GOO_PLATFORM_UNIX
        // Wait until the slot is free (a previous sender's value was consumed).
        while (rv_is_full(ch) && !ch->closed) {
            goo_sched_wait_on(&ch->send_waiters, ch->mutex);
        }
        if (ch->closed) {
            // Closed by another goroutine while this send was blocked
            // waiting for the rendezvous slot to free up — same panic as
            // the buffered-path equivalent above.
            goo_mutex_unlock(ch->mutex);
            goo_panic("send on closed channel");
        }

        const uint64_t number = rv_put(ch, data);

        // Block until a receiver has copied THIS value out. The slot can be full
        // again here with the value of another sender: a receiver that answers on
        // the same channel sends before this sender runs.
        while ((ch->rv_taken < number) && !ch->closed) {
            goo_sched_wait_on(&ch->send_waiters, ch->mutex);
        }

        // If the channel was closed before a receiver took the parked value,
        // the send never completed — Go parity, same panic as the other
        // closed-during-send cases above (a delivery that DID complete
        // still returns success below even if the channel was closed
        // immediately after, since the handoff itself already succeeded).
        if (ch->rv_taken < number) {
            goo_mutex_unlock(ch->mutex);
            goo_panic("send on closed channel");
        }
        goo_mutex_unlock(ch->mutex);
        return 1;
#else
        goo_mutex_unlock(ch->mutex);
        return 0;
#endif
    }
}

// Channel receive operation
int goo_chan_recv(goo_channel_t* ch, void* data) {
    if (!data) {
        return 0;  // Internal misuse guard; unreachable from generated code.
    }
    if (!ch) {
        goo_chan_nil_block();
    }

    goo_mutex_lock(ch->mutex);
    
    // Handle different channel patterns
    switch (ch->pattern) {
        case GOO_CHANNEL_BASIC:
            break;  // Standard Go-style channel
            
        case GOO_CHANNEL_SUB:
            // Subscriber channel - receive from publisher
            // This is handled by the publisher broadcasting to this channel
            // Just do regular channel receive
            break;
            
        case GOO_CHANNEL_REP:
            // Reply channel - paired with request channel
            // This receives requests from the paired REQ channel
            // Just do regular channel receive
            break;
            
        case GOO_CHANNEL_PULL:
            // Pull channel - receive from push
            // This is handled by the push channel sending to this pull channel
            // Just do regular channel receive
            break;
            
        default:
            goo_mutex_unlock(ch->mutex);
            return 0;  // Unsupported pattern
    }
    
    // For buffered channels
    if (ch->capacity > 0) {
        // Wait for data in buffer
        while (ch->length == 0 && !ch->closed) {
            // See the send-wait note above re: deadlock-detector visibility.
            goo_goroutine_t* self = goo_current_goroutine();
            if (self) {
                self->waiting_on_channel = ch;
                self->waiting_for_send = 0;
                self->state = GOO_GOROUTINE_BLOCKED;
            }

#ifdef GOO_PLATFORM_UNIX
            goo_sched_wait_on(&ch->recv_waiters, ch->mutex);
#endif

            // Clear waiting state when unblocked.
            if (self) {
                self->waiting_on_channel = NULL;
                self->waiting_for_send = 0;
                self->state = GOO_GOROUTINE_RUNNING;
            }
        }
        
        if (ch->length == 0 && ch->closed) {
            // Go's comma-ok zero-value contract: `v, ok := <-ch` on a
            // closed+drained channel must deliver ch's element zero value,
            // not whatever garbage happened to be on the caller's stack —
            // the caller (codegen's comma-ok path) always loads this buffer
            // regardless of the returned status.
            memset(data, 0, ch->elem_size);
            goo_mutex_unlock(ch->mutex);
            return 0;  // No more data and channel closed
        }

        // Copy data from buffer
        void* src = (char*)ch->buffer + (ch->head * ch->elem_size);
        memcpy(data, src, ch->elem_size);
        
        ch->head = (ch->head + 1) % ch->capacity;
        ch->length--;
        
        // Wake senders. BROADCAST, not signal: send_waiters holds two
        // distinct predicate classes (a sender waiting for the rendezvous/
        // buffer slot to free, and a rendezvous sender waiting for its
        // parked value to be consumed). A single wake can reach the wrong
        // class and strand the other forever — the 2-sender unbuffered
        // fan-in lost-wakeup found by the 2026-07-10 review (fanin-stress
        // pins it). Buffered channels have one class today, but broadcast
        // keeps every send_waiters wake uniformly safe. Since 2026-09-02 the
        // detector needs the broadcast too, so the set it unregisters equals
        // the set the OS wakes (tests/models/README.md, "Ruling 1").
#ifdef GOO_PLATFORM_UNIX
        goo_sched_wake_waiters(&ch->send_waiters);
#endif
        
        goo_mutex_unlock(ch->mutex);
        return 1;  // Success
    } else {
        // Unbuffered channel: rendezvous handoff. Block until a sender has
        // parked a value, copy it out, clear the slot, and wake the sender.
#ifdef GOO_PLATFORM_UNIX
        while (!rv_is_full(ch) && !ch->closed) {
            goo_sched_wait_on(&ch->recv_waiters, ch->mutex);
        }
        if (!rv_is_full(ch) && ch->closed) {
            // Same zero-value contract as the buffered path above.
            memset(data, 0, ch->elem_size);
            goo_mutex_unlock(ch->mutex);
            return 0;  // Closed with no value parked.
        }

        rv_take(ch, data);

        // Release the sender (its "wait until consumed" loop) AND any sender
        // waiting for the slot to free up — two different wait predicates
        // on the same queue, so this MUST wake every waiter: a single wake
        // could reach the already-satisfied delivery-waiter and strand the
        // slot-waiter forever (the 2-sender unbuffered fan-in lost-wakeup;
        // fanin-stress pins it).
        goo_sched_wake_waiters(&ch->send_waiters);

        goo_mutex_unlock(ch->mutex);
        return 1;
#else
        goo_mutex_unlock(ch->mutex);
        return 0;
#endif
    }
}

// Non-blocking operations. The two chan_poll_* functions return 1 (done),
// 0 (would block), or one of these two, which goo_select must tell apart (#549):
//   CHAN_LOCK_BUSY    another thread holds the channel lock, so this poll did not
//                     look at the channel and proves nothing about it.
//   CHAN_SEND_CLOSED  a send on a closed channel. The caller panics, and a panic
//                     runs the deferred calls, so a select must end first.
enum { CHAN_LOCK_BUSY = -1, CHAN_SEND_CLOSED = -2 };

static int chan_poll_send(goo_channel_t* ch, void* data) {
    if (!ch || !data) {
        return 0;
    }
    
    if (!goo_mutex_try_lock(ch->mutex)) {
        return CHAN_LOCK_BUSY;
    }

    // Go parity: try-send on a closed channel panics, same as blocking
    // send's closed check (goo_chan_send above) — a non-blocking send is
    // still a send.
    if (ch->closed) {
        goo_mutex_unlock(ch->mutex);
        return CHAN_SEND_CLOSED;
    }

    if (ch->capacity > 0 && ch->length < ch->capacity) {
        // Space available in buffer
        void* dest = (char*)ch->buffer + (ch->tail * ch->elem_size);
        memcpy(dest, data, ch->elem_size);

        ch->tail = (ch->tail + 1) % ch->capacity;
        ch->length++;

        // BROADCAST for the accounting reason at goo_chan_send (ruling 1).
#ifdef GOO_PLATFORM_UNIX
        goo_sched_wake_waiters(&ch->recv_waiters);
#endif

        goo_mutex_unlock(ch->mutex);
        return 1;  // Success
    }

#ifdef GOO_PLATFORM_UNIX
    // An UNBUFFERED channel with a parked receiver (ruling 10 of the parking
    // plan). Every node on recv_waiters is a blocking receive that waits for
    // a full slot, so the value goes into the rendezvous slot and the receivers
    // wake (a broadcast, ruling 1): one of them takes it. The send is complete
    // here, because a parked receive cannot withdraw. With no parked receiver
    // the case is not ready. LIMIT until select S2: a select does not park,
    // so a select send never meets a select receive on the same channel.
    if ((ch->capacity == 0U) && (ch->recv_waiters.head != NULL) && !rv_is_full(ch)) {
        (void)rv_put(ch, data);
        GOO_ASSERT(ch->recv_waiters.head == NULL);
        goo_mutex_unlock(ch->mutex);
        return 1;
    }
#endif

    goo_mutex_unlock(ch->mutex);
    return 0;  // Would block
}

static int chan_poll_recv(goo_channel_t* ch, void* data) {
    if (!ch || !data) {
        return 0;
    }
    
    if (!goo_mutex_try_lock(ch->mutex)) {
        return CHAN_LOCK_BUSY;
    }
    
    if (ch->capacity > 0 && ch->length > 0) {
        // Data available in buffer
        void* src = (char*)ch->buffer + (ch->head * ch->elem_size);
        memcpy(data, src, ch->elem_size);

        ch->head = (ch->head + 1) % ch->capacity;
        ch->length--;

#ifdef GOO_PLATFORM_UNIX
        // Broadcast for the same two-predicate-class reason as the blocking
        // recv above (see that comment; fanin-stress).
        goo_sched_wake_waiters(&ch->send_waiters);
#endif

        goo_mutex_unlock(ch->mutex);
        return 1;  // Success
    }

#ifdef GOO_PLATFORM_UNIX
    // An UNBUFFERED channel with a value in the rendezvous slot (ruling 10 of
    // the parking plan). A blocking sender puts its value there and parks
    // under the channel lock until it is taken. A select send puts one
    // there only for a parked receiver, and any receive may take it. Either
    // way the value is delivered once. Take it and wake the senders, as the
    // blocking receive does. Before the closed check, so a parked value is
    // delivered first, as goo_chan_recv does. LIMIT until select S2: a select
    // does not park, so a select receive never meets a select send on the
    // same channel.
    if ((ch->capacity == 0U) && rv_is_full(ch)) {
        rv_take(ch, data);
        goo_sched_wake_waiters(&ch->send_waiters);
        goo_mutex_unlock(ch->mutex);
        return 1;
    }
#endif

    // Go select semantics: a receive on a CLOSED channel is immediately
    // READY and yields the element zero value — checked only after the
    // buffered-data branch above, so pending values drain before the
    // closed state reports ready (Go's order). Without this, goo_select's
    // poll loop treated closed+drained as not-ready and busy-spun forever
    // (unreachable before close() shipped in P3.1, a user-visible hang
    // after). The comma-ok distinction is not lost: select's `v, ok :=`
    // form is rejected at typecheck in v1, and every other consumer goes
    // through goo_chan_recv, which signals closed via its status return.
    if (ch->closed) {
        memset(data, 0, ch->elem_size);
        goo_mutex_unlock(ch->mutex);
        return 1;  // Ready: zero value from a closed channel.
    }

    // Nothing buffered and not closed — a plain would-block. The
    // zero-value memset keeps the out-buffer deterministic for callers
    // that load it regardless of status (see goo_chan_recv above).
    memset(data, 0, ch->elem_size);
    goo_mutex_unlock(ch->mutex);
    return 0;  // Would block
}

int goo_chan_try_send(goo_channel_t* ch, void* data) {
    const int polled = chan_poll_send(ch, data);
    if (polled == CHAN_SEND_CLOSED) {
        goo_panic("send on closed channel");
    }
    return (polled == 1) ? 1 : 0;
}

int goo_chan_try_recv(goo_channel_t* ch, void* data) {
    return (chan_poll_recv(ch, data) == 1) ? 1 : 0;
}

// Channel state queries
int goo_chan_is_closed(goo_channel_t* ch) {
    if (!ch) return 1;
    
    goo_mutex_lock(ch->mutex);
    int closed = ch->closed;
    goo_mutex_unlock(ch->mutex);
    
    return closed;
}

size_t goo_chan_len(goo_channel_t* ch) {
    if (!ch) return 0;
    
    goo_mutex_lock(ch->mutex);
    size_t length = ch->length;
    goo_mutex_unlock(ch->mutex);
    
    return length;
}

size_t goo_chan_cap(goo_channel_t* ch) {
    if (!ch) return 0;
    
    return ch->capacity;
}

// Timeout operations (simplified implementation)
int goo_chan_send_timeout(goo_channel_t* ch, void* data, uint64_t timeout_ns) {
    // For now, just try non-blocking operation
    // TODO: Implement proper timeout with timer
    (void)timeout_ns;
    return goo_chan_try_send(ch, data);
}

int goo_chan_recv_timeout(goo_channel_t* ch, void* data, uint64_t timeout_ns) {
    // For now, just try non-blocking operation
    // TODO: Implement proper timeout with timer
    (void)timeout_ns;
    return goo_chan_try_recv(ch, data);
}

// Select operation.
//
// Scans the cases (skipping inactive slots whose channel is NULL — these are
// placeholders for the `default` case) and returns the index of the first ready
// case, or -1 if none. The timeout_ns argument encodes the blocking policy:
//   timeout_ns == 0  : non-blocking (a `default` case is present) — try once and
//                       return -1 if nothing is ready so the default fires.
//   timeout_ns <  0  : block until some case becomes ready (no default).
//   timeout_ns >  0  : block until a case is ready or the deadline passes (-1).
//
// Blocking is implemented by polling (select S1 of the parking design). A
// goroutine sleeps between polls with goo_sched_sleep_ns, which parks it on
// the timer thread and gives its worker back. Main sleeps on its own thread.
// A select is NOT in the deadlock detector's blocked set: it is live while it
// polls. The simulator proves that polls make no progress with the three
// goo_sched_select_* calls, which do nothing in production (#549). Select S2 (a later series) parks on every case's wait queue.
//
// An unbuffered case meets a parked plain sender or receiver (ruling 10). A
// select against a select on the same unbuffered channel cannot meet until S2,
// because neither side parks on the channel.
int goo_select(goo_select_case_t* cases, size_t num_cases, int64_t timeout_ns) {
    if (num_cases == 0U && timeout_ns < 0) {
        // `select {}`: no case can ever become ready, so block forever (Go).
        // A goroutine parks and gives its worker back.
        goo_sched_park_forever();
    }
    if (!cases || num_cases == 0) {
        return -1;  // Only a default (or nothing) — caller fires the default.
    }

    uint64_t deadline = 0;
    if (timeout_ns > 0) {
        deadline = goo_platform_time_ns() + (uint64_t)timeout_ns;
    }

    goo_select_watch_t watch = {0};   // used only by a select with no deadline
    for (;;) {
        int looked = 1;   // this round read the state of every channel
        if (timeout_ns < 0) {
            goo_sched_select_round(&watch);
        }
        for (size_t i = 0; i < num_cases; i++) {
            goo_select_case_t* case_ptr = &cases[i];
            case_ptr->ready = 0;

            if (!case_ptr->channel) {
                continue;  // Inactive slot (default placeholder).
            }

            const int polled = case_ptr->is_send
                                   ? chan_poll_send(case_ptr->channel, case_ptr->data)
                                   : chan_poll_recv(case_ptr->channel, case_ptr->data);
            if (polled == CHAN_LOCK_BUSY) {
                looked = 0;
            }
            if (polled == CHAN_SEND_CLOSED) {
                goo_sched_select_done(&watch);
                goo_panic("send on closed channel");
            }
            if (polled == 1) {
                case_ptr->ready = 1;
                goo_sched_select_done(&watch);
                return (int)i;
            }
        }

        if (timeout_ns == 0) {
            return -1;  // Non-blocking: nothing ready, fire the default.
        }
        // 0.2 ms between polls, and never past the deadline, so a select with
        // a timeout returns at its deadline and not up to one pause late.
        uint64_t pause_ns = 200000U;
        if (timeout_ns > 0) {
            uint64_t now_ns = goo_platform_time_ns();
            if (now_ns >= deadline) {
                return -1;  // Timed out.
            }
            uint64_t left_ns = deadline - now_ns;
            if (left_ns < pause_ns) {
                pause_ns = left_ns;
            }
        }
        GOO_ASSERT((pause_ns > 0U) && (pause_ns <= 200000U));
        if ((timeout_ns < 0) && (looked != 0)) {
            goo_sched_select_failed(&watch);
        }
        goo_sched_sleep_ns(pause_ns);  // a goroutine parks; main sleeps
    }
}

// Channel pattern management functions

int goo_chan_subscribe(goo_channel_t* publisher, goo_channel_t* subscriber) {
    if (!publisher || !subscriber) return 0;
    if (publisher->pattern != GOO_CHANNEL_PUB || subscriber->pattern != GOO_CHANNEL_SUB) {
        return 0;  // Invalid pattern types
    }
    
    goo_mutex_lock(publisher->mutex);
    
    // Check if already subscribed
    struct goo_subscriber* current = publisher->pattern_data.pub_data.subscribers;
    while (current) {
        if (current->channel == subscriber) {
            current->active = 1;  // Reactivate if was inactive
            goo_mutex_unlock(publisher->mutex);
            return 1;
        }
        current = current->next;
    }
    
    // Add new subscriber
    struct goo_subscriber* new_sub = goo_alloc(sizeof(struct goo_subscriber));
    if (!new_sub) {
        goo_mutex_unlock(publisher->mutex);
        return 0;
    }
    
    new_sub->channel = subscriber;
    new_sub->active = 1;
    new_sub->next = publisher->pattern_data.pub_data.subscribers;
    publisher->pattern_data.pub_data.subscribers = new_sub;
    publisher->pattern_data.pub_data.subscriber_count++;
    
    // Set up back-reference in subscriber
    goo_mutex_lock(subscriber->mutex);
    subscriber->pattern_data.sub_data.publisher = publisher;
    subscriber->pattern_data.sub_data.sub_node = new_sub;
    goo_mutex_unlock(subscriber->mutex);
    
    goo_mutex_unlock(publisher->mutex);
    return 1;
}

int goo_chan_unsubscribe(goo_channel_t* publisher, goo_channel_t* subscriber) {
    if (!publisher || !subscriber) return 0;
    if (publisher->pattern != GOO_CHANNEL_PUB || subscriber->pattern != GOO_CHANNEL_SUB) {
        return 0;  // Invalid pattern types
    }
    
    goo_mutex_lock(publisher->mutex);
    
    struct goo_subscriber** current = &publisher->pattern_data.pub_data.subscribers;
    while (*current) {
        if ((*current)->channel == subscriber) {
            struct goo_subscriber* to_remove = *current;
            *current = (*current)->next;
            publisher->pattern_data.pub_data.subscriber_count--;
            
            // Clear back-reference in subscriber
            goo_mutex_lock(subscriber->mutex);
            subscriber->pattern_data.sub_data.publisher = NULL;
            subscriber->pattern_data.sub_data.sub_node = NULL;
            goo_mutex_unlock(subscriber->mutex);
            
            goo_free(to_remove);
            goo_mutex_unlock(publisher->mutex);
            return 1;
        }
        current = &(*current)->next;
    }
    
    goo_mutex_unlock(publisher->mutex);
    return 0;  // Not found
}

int goo_chan_pair_req_rep(goo_channel_t* req_chan, goo_channel_t* rep_chan) {
    if (!req_chan || !rep_chan) return 0;
    if (req_chan->pattern != GOO_CHANNEL_REQ || rep_chan->pattern != GOO_CHANNEL_REP) {
        return 0;  // Invalid pattern types
    }
    
    goo_mutex_lock(req_chan->mutex);
    goo_mutex_lock(rep_chan->mutex);
    
    req_chan->pattern_data.req_rep_data.paired_channel = rep_chan;
    rep_chan->pattern_data.req_rep_data.paired_channel = req_chan;
    
    req_chan->pattern_data.req_rep_data.request_id_counter = 0;
    rep_chan->pattern_data.req_rep_data.request_id_counter = 0;
    
    goo_mutex_unlock(rep_chan->mutex);
    goo_mutex_unlock(req_chan->mutex);
    return 1;
}

int goo_chan_add_worker(goo_channel_t* push_chan, goo_channel_t* pull_chan) {
    if (!push_chan || !pull_chan) return 0;
    if (push_chan->pattern != GOO_CHANNEL_PUSH || pull_chan->pattern != GOO_CHANNEL_PULL) {
        return 0;  // Invalid pattern types
    }
    
    goo_mutex_lock(push_chan->mutex);
    
    // Resize worker array if needed
    size_t new_count = push_chan->pattern_data.push_pull_data.worker_count + 1;
    goo_channel_t** new_workers = goo_realloc(
        push_chan->pattern_data.push_pull_data.workers,
        new_count * sizeof(goo_channel_t*)
    );
    
    if (!new_workers) {
        goo_mutex_unlock(push_chan->mutex);
        return 0;
    }
    
    new_workers[new_count - 1] = pull_chan;
    push_chan->pattern_data.push_pull_data.workers = new_workers;
    push_chan->pattern_data.push_pull_data.worker_count = new_count;
    
    // Set up back-reference in pull channel
    goo_mutex_lock(pull_chan->mutex);
    pull_chan->pattern_data.push_pull_data.workers = &push_chan;  // Single reference to push channel
    pull_chan->pattern_data.push_pull_data.worker_count = 1;
    goo_mutex_unlock(pull_chan->mutex);
    
    goo_mutex_unlock(push_chan->mutex);
    return 1;
}
