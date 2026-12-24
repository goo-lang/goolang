// far_transport unit test (M2-B1 T2). Pins the shim ABI, FIFO ordering,
// the buffering envelope (sends never block on remote progress for the
// protocol's in-flight counts), and the "far: closed" vs hard-failure
// error split the lanes.go pumps compare against.
// Every check below is an assert(), so a build with NDEBUG would pass
// without checking anything. Refuse that build.
#ifdef NDEBUG
#error "far_transport_test.c must be built without NDEBUG: its checks are assert()s"
#endif
#include "far_transport.h"
#include "runtime.h"
#include <nng/nng.h>
#include <nng/protocol/pair1/pair.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char url[256];

// A Unix-domain socket path must fit sun_path (108 bytes). A longer path makes
// nng_listen fail with an error that does not name the cause, so the test
// refuses it first with a clear message.
#define SOCK_PATH_LIMIT 100

static char g_made_dir[64];

// Runs only for a directory that this test made itself. A directory given
// by tools/with_short_tmpdir.sh is removed by that script.
static void remove_made_dir(void) {
    char path[96];
    snprintf(path, sizeof(path), "%s/sock", g_made_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sock2", g_made_dir);
    unlink(path);
    rmdir(g_made_dir);
}

static int str_eq(goo_string_t s, const char* want) {
    return s.length == strlen(want) && memcmp(s.data, want, s.length) == 0;
}
static int str_starts(goo_string_t s, const char* pre) {
    return s.length >= strlen(pre) && memcmp(s.data, pre, strlen(pre)) == 0;
}

static void* closer_thread(void* arg) {
    int64_t h = *(int64_t*)arg;
    usleep(200 * 1000);
    goo_far_close(h);
    return NULL;
}

// THE ORDER OF CLOSE AND RECV (issue #621). NNG's close wakes the receives
// that wait at that moment, and refuses new ones only some steps later. A
// receive that joined the queue in between slept for ever. Two rules of
// far_transport.c prevent it, and one check below holds each of them:
//   1. a handle is closed before nng_close starts, so a recv that starts later
//      never reaches NNG;
//   2. a close cannot start between the lookup of a recv and its submission.
// The link uses --wrap for nng_close and nng_recv_aio, so the checks run the
// bad order on every run. A random race found it too rarely on busy cores.
// Without --wrap the __real_ names do not link, so the checks cannot be lost.
#define ORDER_CHECK_LIMIT_S 30
#define RECV_PAUSE_US (200 * 1000)

int __real_nng_close(nng_socket s);
void __real_nng_recv_aio(nng_socket s, nng_aio* aio);
int __wrap_nng_close(nng_socket s);
void __wrap_nng_recv_aio(nng_socket s, nng_aio* aio);

static int64_t g_recv_in_close = -1;   // rule 1: nng_close receives on this handle
static bool g_recv_was_refused;
static atomic_bool g_in_close;
static atomic_bool g_pause_recv;       // rule 2: the next recv stops before NNG
static atomic_bool g_recv_paused;
static atomic_int g_closes;

static void order_fail(const char* what) {
    printf("far_transport_test: FAIL: %s\n", what);
    exit(1);
}

int __wrap_nng_close(nng_socket s) {
    atomic_fetch_add(&g_closes, 1);
    if (g_recv_in_close >= 0) {
        double v = 0.0;
        goo_string_t err;
        atomic_store(&g_in_close, true);
        g_recv_was_refused =
            goo_far_recv_f64(g_recv_in_close, &v, &err) == 0 && str_eq(err, "far: closed");
        atomic_store(&g_in_close, false);
        g_recv_in_close = -1;
    }
    return __real_nng_close(s);
}

void __wrap_nng_recv_aio(nng_socket s, nng_aio* aio) {
    if (atomic_load(&g_in_close)) {
        order_fail("a recv reached NNG after the close of its handle started");
    }
    if (atomic_exchange(&g_pause_recv, false)) {
        const int before = atomic_load(&g_closes);
        atomic_store(&g_recv_paused, true);
        usleep(RECV_PAUSE_US);
        if (atomic_load(&g_closes) != before) {
            order_fail("a close started between the lookup of a recv and its submission");
        }
    }
    __real_nng_recv_aio(s, aio);
}

static void* close_paused_recv_thread(void* arg) {
    while (!atomic_load(&g_recv_paused)) {
        usleep(1000);
    }
    goo_far_close(*(int64_t*)arg);
    return NULL;
}

static int64_t open_order_socket(void) {
    static const char order_url[] = "inproc://far-close-order";
    int64_t h = -1;
    goo_string_t err;
    assert(goo_far_listen(order_url, (int64_t)strlen(order_url), &h, &err) == 1);
    return h;
}

static void check_close_and_recv_order(void) {
    alarm(ORDER_CHECK_LIMIT_S);   // a recv that sleeps for ever ends here

    int64_t h = open_order_socket();
    g_recv_in_close = h;
    goo_far_close(h);
    assert(g_recv_was_refused);

    h = open_order_socket();
    double v = 0.0;
    goo_string_t err;
    pthread_t t;
    atomic_store(&g_pause_recv, true);
    assert(pthread_create(&t, NULL, close_paused_recv_thread, &h) == 0);
    assert(goo_far_recv_f64(h, &v, &err) == 0);
    assert(str_eq(err, "far: closed"));
    assert(pthread_join(t, NULL) == 0);
    assert(atomic_load(&g_recv_paused));

    alarm(0);
}

// CLOSE AFTER THE PEER (issue #621). A plain close drops what is still in the
// send buffer. goo_far_close_after_peer waits until the peer disconnects, so
// the peer decides when it has everything. The wait has a limit, and --wrap
// checks that limit and makes it short.
#define LATE_VALUES 100
#define PEER_LIMIT_MS 10000

void __real_nng_sleep_aio(nng_duration ms, nng_aio* aio);
void __wrap_nng_sleep_aio(nng_duration ms, nng_aio* aio);

static bool g_shorten_limit;
static atomic_bool g_peer_closes;

void __wrap_nng_sleep_aio(nng_duration ms, nng_aio* aio) {
    assert(ms == PEER_LIMIT_MS);
    __real_nng_sleep_aio(g_shorten_limit ? 100 : ms, aio);
}

static void* read_late_and_close_thread(void* arg) {
    const int64_t h = *(int64_t*)arg;
    goo_string_t err;
    usleep(RECV_PAUSE_US);
    for (int i = 0; i < LATE_VALUES; i++) {
        double v = -1.0;
        assert(goo_far_recv_f64(h, &v, &err) == 1);
        assert(v == (double)i);
    }
    atomic_store(&g_peer_closes, true);
    goo_far_close(h);
    return NULL;
}

static void* pump_until_closed_thread(void* arg) {
    double v = 0.0;
    goo_string_t err;
    assert(goo_far_recv_f64(*(int64_t*)arg, &v, &err) == 0);
    assert(str_eq(err, "far: closed"));
    return NULL;
}

// A connected pair: the listener has a message of the dialer.
static void open_pair(int64_t* listener, int64_t* dialer) {
    static const char order_url[] = "inproc://far-close-order";
    goo_string_t err;
    double v = 0.0;
    *listener = open_order_socket();
    assert(goo_far_dial(order_url, (int64_t)strlen(order_url), dialer, &err) == 1);
    goo_far_send_f64(*dialer, 1.0);
    assert(goo_far_recv_f64(*listener, &v, &err) == 1);
}

static void check_close_after_peer(void) {
    int64_t a = -1;
    int64_t b = -1;
    pthread_t reader;
    pthread_t pump;
    alarm(ORDER_CHECK_LIMIT_S);

    // The peer reads late, and it gets each value. A pump that receives on the
    // closed side ends with "far: closed".
    open_pair(&a, &b);
    assert(pthread_create(&reader, NULL, read_late_and_close_thread, &b) == 0);
    assert(pthread_create(&pump, NULL, pump_until_closed_thread, &a) == 0);
    for (int i = 0; i < LATE_VALUES; i++) {
        goo_far_send_f64(a, (double)i);
    }
    goo_far_close_after_peer(a);
    assert(atomic_load(&g_peer_closes));
    assert(pthread_join(reader, NULL) == 0);
    assert(pthread_join(pump, NULL) == 0);

    // The peer is gone already, and no peer ever came: no wait. The full limit
    // would be longer than the test takes, and the alarm bounds both.
    open_pair(&a, &b);
    goo_far_close(b);
    goo_far_close_after_peer(a);
    goo_far_close_after_peer(open_order_socket());

    // The peer stays: the limit ends the wait, and the handle is closed.
    open_pair(&a, &b);
    g_shorten_limit = true;
    goo_far_close_after_peer(a);
    g_shorten_limit = false;
    pump_until_closed_thread(&a);
    goo_far_close(b);

    alarm(0);
}

int main(void) {
    // GOO_SHORT_TMPDIR comes from tools/with_short_tmpdir.sh (a `mktemp -d
    // /tmp/goo.XXXXXX` directory, removed by the script). Without it, make
    // the same kind of directory here and remove it at exit.
    const char* dir = getenv("GOO_SHORT_TMPDIR");
    if (!dir || !*dir) {
        snprintf(g_made_dir, sizeof(g_made_dir), "/tmp/goo.XXXXXX");
        if (!mkdtemp(g_made_dir)) {
            fprintf(stderr, "far_transport_test: FAIL: mkdtemp /tmp/goo.XXXXXX failed\n");
            return 1;
        }
        atexit(remove_made_dir);
        dir = g_made_dir;
    }
    if (strlen(dir) + strlen("/sock2") >= SOCK_PATH_LIMIT) {
        fprintf(stderr,
                "far_transport_test: FAIL: socket path %s/sock2 is %zu bytes, the limit is %d (sun_path is 108)\n",
                dir, strlen(dir) + strlen("/sock2"), SOCK_PATH_LIMIT);
        return 1;
    }
    snprintf(url, sizeof(url), "ipc://%s/sock", dir);

    goo_string_t err;
    int64_t a = -1, b = -1;

    // listen/dial roundtrip
    assert(goo_far_listen(url, (int64_t)strlen(url), &a, &err) == 1);
    assert(goo_far_dial(url, (int64_t)strlen(url), &b, &err) == 1);

    // Buffering envelope pin: 8 sends complete with NO receiver progress.
    // (Protocol in-flight max is per-sub-exchange 1 for halos and `count`
    // partials + 1 broadcast for collectives; 8 covers the probe shapes
    // with margin. far_transport.c sets SENDBUF/RECVBUF=128 to make this
    // a configured property, not a default-dependent accident.)
    for (int i = 0; i < 8; i++) goo_far_send_f64(a, 1.5 * i);

    // FIFO pin: values arrive in send order.
    for (int i = 0; i < 8; i++) {
        double v = -1.0;
        assert(goo_far_recv_f64(b, &v, &err) == 1);
        assert(v == 1.5 * i);
    }

    // Bidirectional (pair socket): b -> a works too.
    goo_far_send_f64(b, 42.0);
    double v = 0.0;
    assert(goo_far_recv_f64(a, &v, &err) == 1);
    assert(v == 42.0);

    // "far: closed": recv blocked on b unblocks when b is closed locally.
    pthread_t t;
    pthread_create(&t, NULL, closer_thread, &b);
    assert(goo_far_recv_f64(b, &v, &err) == 0);
    assert(str_eq(err, "far: closed"));
    pthread_join(t, NULL);

    // Issue #470: a recv that STARTS after the close ended is "far: closed"
    // too, not a panic. A recv pump that is between two receives when its
    // socket is closed makes exactly this call (lanes.RunFar's teardown).
    assert(goo_far_recv_f64(b, &v, &err) == 0);
    assert(str_eq(err, "far: closed"));

    // Hard failure branch: malformed URL.
    int64_t c = -1;
    assert(goo_far_listen("bogus://nope", 12, &c, &err) == 0);
    assert(str_starts(err, "far: listen failed: "));

    // M5: a peer that sends a 9-byte message is a recoverable error, not a
    // panic, and the socket stays usable for the next (valid) message.
    char url2[256];
    snprintf(url2, sizeof(url2), "ipc://%s/sock2", dir);
    int64_t l = -1;
    assert(goo_far_listen(url2, (int64_t)strlen(url2), &l, &err) == 1);
    // The table gives the slot of the closed b to l. The old handle must stay
    // closed: it must not read the new socket in that slot.
    assert(l != b);
    assert(goo_far_recv_f64(b, &v, &err) == 0);
    assert(str_eq(err, "far: closed"));
    nng_socket raw;
    assert(nng_pair1_open(&raw) == 0);
    assert(nng_dial(raw, url2, NULL, 0) == 0);
    unsigned char nine[9] = {0};
    assert(nng_send(raw, nine, sizeof(nine), 0) == 0);
    double good = 7.25;
    assert(nng_send(raw, &good, sizeof(good), 0) == 0);
    double bv = 0.0;
    assert(goo_far_recv_f64(l, &bv, &err) == 0);
    assert(str_starts(err, "far: recv failed: "));
    assert(goo_far_recv_f64(l, &bv, &err) == 1);
    assert(bv == 7.25);
    nng_close(raw);
    goo_far_close(l);

    goo_far_close(a);

    check_close_and_recv_order();
    check_close_after_peer();
    printf("far_transport_test: PASS\n");
    return 0;
}
