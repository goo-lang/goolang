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
    printf("far_transport_test: PASS\n");
    return 0;
}
