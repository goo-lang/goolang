// The runtime's file I/O backing: goo_os_write_file, goo_sys_read_byte,
// goo_sys_file_size, goo_os_read_file, goo_os_read_line, goo_os_file_write,
// and the two os.File globals (goo_os_stdout_file / goo_os_stderr_file).
//
// A path is passed as (pointer, length), because a substring has no NUL byte
// after it (issue #529). The calls below pass strlen(path) for a whole string.
//
// WHAT goo_os_file_write IS GIVEN. struct goo_os_file is forward-declared
// only ("struct goo_os_file;") -- io.c's own comment says the real struct is
// "one opaque machine word holding the file descriptor" with "the fd sits at
// offset 0". goo_os_file_write's first parameter is `void* file`, though, so
// this suite never needs the real struct: an int64_t holding a file
// descriptor, passed by address, satisfies the same layout by construction.
// goo_os_stdout_file and goo_os_stderr_file are exercised through their own
// extern declarations instead, since those already have the right (opaque)
// type.
//
// WHAT THIS SUITE CANNOT REACH. Every read(2)/write(2) call in io.c is
// direct, not routed through a replaceable table, so nothing here can force
// EINTR on the retry path or a short write from a full disk. That needs a
// seam io.c does not have (see the report handed back with this suite).
//
// Every fixture lives under TEST_TMPDIR (or /tmp if that variable is unset)
// and is removed again before the process moves on. Nothing here depends on
// the current working directory.

#include "runtime.h"
#include "../goo_check.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Fixture helpers. None of these is the code under test.

static const char* tmp_dir(void) {
    const char* d = getenv("TEST_TMPDIR");
    return (d && *d) ? d : "/tmp";
}

static void tmp_path(char* buf, size_t bufsz, const char* name) {
    snprintf(buf, bufsz, "%s/io_test_%d_%s", tmp_dir(), (int)getpid(), name);
}

// Writes exactly `len` bytes, embedded NULs included. A plain fopen/fwrite
// builds each fixture, so no row depends on the write function under test.
static int write_fixture(const char* path, const void* data, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    int ok = (len == 0) || (fwrite(data, 1, len, f) == len);
    fclose(f);
    return ok;
}

static int redirect_stdin_from(const char* path) {
    return freopen(path, "r", stdin) != NULL;
}

// Builds one row's FAIL label in a reusable buffer, observed value included
// (goo_check() prints `label` only on failure, and only once -- it has to
// carry the number that was actually returned, not just what was wanted).
static char g_label[320];
static const char* label(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_label, sizeof g_label, fmt, ap);
    va_end(ap);
    return g_label;
}

int main(void) {
    goo_check_expect(23);

    // -----------------------------------------------------------------
    goo_check_row(0, "goo_os_write_file refuses a NULL path or NULL data with an error");
    {
        goo_slice_t data = { (void*)"hello", 5, 5 };
        goo_error_t* e1 = goo_os_write_file(NULL, 0, &data, 0644);
        goo_check(e1 != NULL && e1->message != NULL,
                  label("write_file(NULL, data) returned %p, want an error", (void*)e1));
        if (e1) goo_error_free(e1);

        char p[512];
        tmp_path(p, sizeof p, "row0.txt");
        goo_error_t* e2 = goo_os_write_file(p, (int64_t)strlen(p), NULL, 0644);
        goo_check(e2 != NULL, label("write_file(path, NULL) returned %p, want an error", (void*)e2));
        if (e2) goo_error_free(e2);
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(1, "goo_os_write_file writes every byte, NULs included, with the given perm");
    {
        char p[512];
        tmp_path(p, sizeof p, "row1.txt");
        static const char content[] = "goolang\0runtime io test";
        const size_t len = sizeof content - 1;    // the NUL in the middle counts
        goo_slice_t data = { (void*)content, len, len };
        mode_t old_mask = umask(022);
        goo_error_t* e = goo_os_write_file(p, (int64_t)strlen(p), &data, 0640);
        umask(old_mask);
        goo_check(e == NULL, label("write_file returned the error \"%s\", want nil",
                                   (e && e->message) ? e->message : "?"));
        if (e) goo_error_free(e);

        char rbuf[128] = {0};
        FILE* rf = fopen(p, "rb");
        size_t got = rf ? fread(rbuf, 1, sizeof rbuf, rf) : 0;
        if (rf) fclose(rf);
        goo_check(got == len && memcmp(rbuf, content, len) == 0,
                  label("file on disk held %zu bytes, want %zu with the NUL kept", got, len));

        struct stat st;
        int src = stat(p, &st);
        goo_check(src == 0 && (st.st_mode & 0777) == 0640,
                  label("the new file's mode is %o, want 640",
                        src == 0 ? (unsigned)(st.st_mode & 0777) : 0U));
        unlink(p);

        char pe[512];
        tmp_path(pe, sizeof pe, "row1_empty.txt");
        goo_slice_t empty = { NULL, 0, 0 };
        goo_error_t* ee = goo_os_write_file(pe, (int64_t)strlen(pe), &empty, 0644);
        goo_check(ee == NULL, label("an empty write returned an error"));
        if (ee) goo_error_free(ee);
        int esrc = stat(pe, &st);
        goo_check(esrc == 0 && st.st_size == 0,
                  label("an empty write left a file of %lld bytes, want 0",
                        esrc == 0 ? (long long)st.st_size : -1));
        unlink(pe);
    }

    // -----------------------------------------------------------------
    goo_check_row(2, "goo_os_write_file truncates a file that already held more data");
    {
        char p[512];
        tmp_path(p, sizeof p, "row2.txt");
        goo_slice_t first = { (void*)"a longer string written first", 29, 29 };
        goo_slice_t second = { (void*)"short", 5, 5 };
        goo_error_t* e1 = goo_os_write_file(p, (int64_t)strlen(p), &first, 0644);
        goo_error_t* e2 = goo_os_write_file(p, (int64_t)strlen(p), &second, 0644);
        goo_check(e1 == NULL && e2 == NULL, label("a write returned an error"));
        if (e1) goo_error_free(e1);
        if (e2) goo_error_free(e2);

        char rbuf[64] = {0};
        FILE* rf = fopen(p, "rb");
        size_t got = rf ? fread(rbuf, 1, sizeof rbuf - 1, rf) : 0;
        if (rf) fclose(rf);
        goo_check(got == 5 && memcmp(rbuf, "short", 5) == 0,
                  label("file content after the truncating write is \"%s\"", rbuf));
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(3, "goo_os_write_file names the op and the path when the directory is missing");
    {
        char p[512];
        tmp_path(p, sizeof p, "row3_missing_dir/file.txt");
        goo_slice_t data = { (void*)"data", 4, 4 };
        goo_error_t* e = goo_os_write_file(p, (int64_t)strlen(p), &data, 0644);
        char want[600];
        snprintf(want, sizeof want, "open %s: ", p);
        goo_check(e != NULL && e->message != NULL && strncmp(e->message, want, strlen(want)) == 0,
                  label("the error is \"%s\", want it to begin \"%s\"",
                        (e && e->message) ? e->message : "(none)", want));
        if (e) goo_error_free(e);
    }

    // -----------------------------------------------------------------
    goo_check_row(4, "goo_sys_read_byte rejects a NULL path and a negative offset");
    {
        int r1 = goo_sys_read_byte(NULL, 0, 0);
        goo_check(r1 == -EINVAL, label("read_byte(NULL, 0) = %d, want %d", r1, -EINVAL));

        char p[512];
        tmp_path(p, sizeof p, "row4.txt");
        write_fixture(p, "x", 1);
        int r2 = goo_sys_read_byte(p, (int64_t)strlen(p), -1);
        goo_check(r2 == -EINVAL, label("read_byte(path, -1) = %d, want %d", r2, -EINVAL));
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(5, "goo_sys_read_byte reads in-range bytes and reports end-of-file and a missing file");
    {
        char p[512];
        tmp_path(p, sizeof p, "row5.txt");
        const char* content = "ABCDE";
        write_fixture(p, content, strlen(content));

        int first = goo_sys_read_byte(p, (int64_t)strlen(p), 0);
        goo_check(first == 'A', label("read_byte(offset 0) = %d, want %d ('A')", first, (int)'A'));
        int mid = goo_sys_read_byte(p, (int64_t)strlen(p), 2);
        goo_check(mid == 'C', label("read_byte(offset 2) = %d, want %d ('C')", mid, (int)'C'));
        int last = goo_sys_read_byte(p, (int64_t)strlen(p), 4);
        goo_check(last == 'E', label("read_byte(offset 4) = %d, want %d ('E')", last, (int)'E'));
        int at_len = goo_sys_read_byte(p, (int64_t)strlen(p), (int64_t)strlen(content));
        goo_check(at_len == -1,
                  label("read_byte(offset == length) = %d, want -1 (past end of file)", at_len));
        int far = goo_sys_read_byte(p, (int64_t)strlen(p), 999);
        goo_check(far == -1, label("read_byte(offset 999) = %d, want -1", far));
        unlink(p);

        char pm[512];
        tmp_path(pm, sizeof pm, "row5_missing.txt");
        int miss = goo_sys_read_byte(pm, (int64_t)strlen(pm), 0);
        goo_check(miss == -ENOENT, label("read_byte(missing file) = %d, want %d", miss, -ENOENT));
    }

    // -----------------------------------------------------------------
    goo_check_row(6, "goo_sys_file_size reports the byte count, 0 for an empty file, and an error for NULL or missing paths");
    {
        int64_t null_sz = goo_sys_file_size(NULL, 0);
        goo_check(null_sz == -EINVAL, label("file_size(NULL) = %lld, want %d", (long long)null_sz, -EINVAL));

        char pm[512];
        tmp_path(pm, sizeof pm, "row6_missing.txt");
        int64_t miss_sz = goo_sys_file_size(pm, (int64_t)strlen(pm));
        goo_check(miss_sz == -ENOENT, label("file_size(missing) = %lld, want %d", (long long)miss_sz, -ENOENT));

        char pe[512];
        tmp_path(pe, sizeof pe, "row6_empty.txt");
        write_fixture(pe, "", 0);
        int64_t empty_sz = goo_sys_file_size(pe, (int64_t)strlen(pe));
        goo_check(empty_sz == 0, label("file_size(empty file) = %lld, want 0", (long long)empty_sz));
        unlink(pe);

        char p[512];
        tmp_path(p, sizeof p, "row6.txt");
        const char* content = "twelve bytes";
        write_fixture(p, content, strlen(content));
        int64_t sz = goo_sys_file_size(p, (int64_t)strlen(p));
        goo_check((size_t)sz == strlen(content), label("file_size = %lld, want %zu", (long long)sz, strlen(content)));
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(7, "goo_os_read_file tolerates a NULL out-param and reports a NULL path as an error");
    {
        int rc = goo_os_read_file("/anything", (int64_t)strlen("/anything"), NULL);
        goo_check(rc == 0, label("read_file(path, NULL) = %d, want 0", rc));

        goo_string_t err;
        int rc2 = goo_os_read_file(NULL, 0, &err);
        goo_check(rc2 == 0, label("read_file(NULL, out) = %d, want 0", rc2));
        goo_check(err.data != NULL && strstr(err.data, "os.ReadFile") != NULL,
                  label("error message = \"%s\", want it to name os.ReadFile",
                        err.data ? err.data : "(null)"));
        goo_check(err.data != NULL && strstr(err.data, strerror(EINVAL)) != NULL,
                  label("error message = \"%s\", want it to contain \"%s\"",
                        err.data ? err.data : "(null)", strerror(EINVAL)));
        // goo_free, NOT free. io.c now allocates every returned string with
        // goo_alloc, so the buffer carries an ARC object header and the
        // payload pointer is 16 bytes past the block base. This line was
        // free(err.data) for exactly as long as io.c used plain malloc; the
        // two must always agree, and io.c's header says which one it is.
        goo_free(err.data);
    }

    // -----------------------------------------------------------------
    goo_check_row(8, "goo_os_read_file reports a missing file with the path and strerror in the message");
    {
        char p[512];
        tmp_path(p, sizeof p, "row8_missing.txt");
        goo_string_t out;
        int rc = goo_os_read_file(p, (int64_t)strlen(p), &out);
        goo_check(rc == 0, label("read_file(missing) ok=%d, want 0", rc));
        goo_check(out.data != NULL && strstr(out.data, p) != NULL,
                  label("error message = \"%s\", want it to contain the path \"%s\"",
                        out.data ? out.data : "(null)", p));
        goo_check(out.data != NULL && strstr(out.data, strerror(ENOENT)) != NULL,
                  label("error message = \"%s\", want it to contain \"%s\"",
                        out.data ? out.data : "(null)", strerror(ENOENT)));
        goo_free(out.data);   // ARC header present. See row 7.
    }

    // -----------------------------------------------------------------
    goo_check_row(9, "goo_os_read_file returns the exact content, byte count, and a NUL-terminated buffer");
    {
        char p[512];
        tmp_path(p, sizeof p, "row9.txt");
        const char* content = "the quick brown fox";
        write_fixture(p, content, strlen(content));

        goo_string_t out;
        int rc = goo_os_read_file(p, (int64_t)strlen(p), &out);
        goo_check(rc == 1, label("read_file ok=%d, want 1", rc));
        goo_check(out.length == strlen(content),
                  label("length = %zu, want %zu", out.length, strlen(content)));
        goo_check(out.data != NULL && memcmp(out.data, content, out.length) == 0,
                  label("content = \"%.*s\", want \"%s\"",
                        (int)out.length, out.data ? out.data : "", content));
        goo_check(out.data != NULL && out.data[out.length] == '\0',
                  "the buffer carries a defensive NUL terminator after the last byte");
        goo_free(out.data);
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(10, "goo_os_read_file succeeds on an empty file with length 0 and a non-NULL buffer");
    {
        char p[512];
        tmp_path(p, sizeof p, "row10_empty.txt");
        write_fixture(p, "", 0);

        goo_string_t out;
        int rc = goo_os_read_file(p, (int64_t)strlen(p), &out);
        goo_check(rc == 1, label("read_file(empty) ok=%d, want 1", rc));
        goo_check(out.length == 0, label("length = %zu, want 0", out.length));
        goo_check(out.data != NULL, "the buffer for an empty file is still non-NULL");
        goo_free(out.data);
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(11, "goo_os_read_file keeps an embedded NUL and reports the true byte length, not strlen");
    {
        char p[512];
        tmp_path(p, sizeof p, "row11_nul.txt");
        const char raw[5] = {'A', 'B', '\0', 'C', 'D'};
        write_fixture(p, raw, sizeof raw);

        goo_string_t out;
        int rc = goo_os_read_file(p, (int64_t)strlen(p), &out);
        goo_check(rc == 1, label("read_file(embedded NUL) ok=%d, want 1", rc));
        goo_check(out.length == sizeof raw,
                  label("length = %zu, want %zu (strlen would stop at 2)", out.length, sizeof raw));
        goo_check(out.data != NULL && memcmp(out.data, raw, sizeof raw) == 0,
                  "the 5 bytes read back match the 5 bytes written, embedded NUL included");
        goo_free(out.data);
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(12, "goo_os_read_line tolerates a NULL out-param");
    {
        // Reaches its guard before touching stdin at all, so no redirection
        // is needed for this row.
        int rc = goo_os_read_line(NULL);
        goo_check(rc == 0, label("read_line(NULL) = %d, want 0", rc));
    }

    // -----------------------------------------------------------------
    // Rows 13 to 16 read ONE stream in order, as a program does. The runtime
    // reads descriptor 0 ahead into its own buffer, and end of file is sticky,
    // so a new file on descriptor 0 between two rows would not be a new stream.
    const char* const last_line = "no newline at eof";
    goo_check_row(13, "goo_os_read_line returns one line without its trailing newline");
    {
        char p[512];
        tmp_path(p, sizeof p, "row13_stdin.txt");
        const char* fixture = "first line\nwindows style\r\nno newline at eof";
        write_fixture(p, fixture, strlen(fixture));
        goo_check(redirect_stdin_from(p), "stdin was redirected to the fixture of rows 13 to 16");

        goo_string_t out;
        int rc = goo_os_read_line(&out);
        goo_check(rc == 1, label("read_line ok=%d, want 1", rc));
        goo_check(out.data != NULL && out.length == strlen("first line") &&
                      memcmp(out.data, "first line", out.length) == 0,
                  label("line = \"%.*s\", want \"first line\"",
                        (int)out.length, out.data ? out.data : ""));
        goo_free(out.data);
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(14, "goo_os_read_line strips a trailing \\r from a CRLF line");
    {
        goo_string_t out;
        int rc = goo_os_read_line(&out);
        goo_check(rc == 1, label("read_line ok=%d, want 1", rc));
        goo_check(out.data != NULL && out.length == strlen("windows style") &&
                      memcmp(out.data, "windows style", out.length) == 0,
                  label("line = \"%.*s\", want \"windows style\" with the \\r stripped",
                        (int)out.length, out.data ? out.data : ""));
        goo_free(out.data);
    }

    // -----------------------------------------------------------------
    goo_check_row(15, "a final line with no trailing newline is still a successful read");
    {
        goo_string_t out;
        int rc = goo_os_read_line(&out);
        goo_check(rc == 1, label("read_line ok=%d, want 1 (EOF-terminated read is still success)", rc));
        goo_check(out.data != NULL && out.length == strlen(last_line) &&
                      memcmp(out.data, last_line, out.length) == 0,
                  label("line = \"%.*s\", want \"%s\"",
                        (int)out.length, out.data ? out.data : "", last_line));
        goo_free(out.data);
    }

    // -----------------------------------------------------------------
    goo_check_row(16, "a stream with no bytes left reports EOF and ok=0");
    {
        goo_string_t out;
        int rc = goo_os_read_line(&out);
        goo_check(rc == 0, label("read_line(at end of file) ok=%d, want 0", rc));
        // The EOF branch hands back a STATIC message (io.c's eof_msg), not a
        // heap one -- this row must not free(out.data).
        goo_check(out.data != NULL && strstr(out.data, "EOF") != NULL,
                  label("message = \"%s\", want it to mention EOF", out.data ? out.data : "(null)"));
    }

    // -----------------------------------------------------------------
    goo_check_row(17, "goo_os_stdout_file and goo_os_stderr_file hold file descriptors 1 and 2");
    {
        char pout[512], perr[512];
        tmp_path(pout, sizeof pout, "row17_stdout.txt");
        tmp_path(perr, sizeof perr, "row17_stderr.txt");

        int saved_out = dup(1);
        int saved_err = dup(2);
        goo_check(saved_out >= 0 && saved_err >= 0, "the real fd 1 and fd 2 were saved for restoration");

        int fout = open(pout, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int ferr = open(perr, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        goo_check(fout >= 0 && ferr >= 0, "the two redirection targets were opened");

        dup2(fout, 1);
        dup2(ferr, 2);
        close(fout);
        close(ferr);

        const char* msg_out = "to stdout";
        const char* msg_err = "to stderr";
        int64_t wout = goo_os_file_write(&goo_os_stdout_file, msg_out, (int64_t)strlen(msg_out));
        int64_t werr = goo_os_file_write(&goo_os_stderr_file, msg_err, (int64_t)strlen(msg_err));

        // Restore the real descriptors before any further goo_check() call,
        // since a FAIL line prints to (real) stdout.
        if (saved_out >= 0) { dup2(saved_out, 1); close(saved_out); }
        if (saved_err >= 0) { dup2(saved_err, 2); close(saved_err); }

        goo_check(wout == (int64_t)strlen(msg_out),
                  label("write to goo_os_stdout_file returned %lld, want %zu",
                        (long long)wout, strlen(msg_out)));
        goo_check(werr == (int64_t)strlen(msg_err),
                  label("write to goo_os_stderr_file returned %lld, want %zu",
                        (long long)werr, strlen(msg_err)));

        char rout[64] = {0}, rerr[64] = {0};
        FILE* fo = fopen(pout, "rb");
        size_t go = fo ? fread(rout, 1, sizeof rout - 1, fo) : 0;
        if (fo) fclose(fo);
        FILE* fe = fopen(perr, "rb");
        size_t ge = fe ? fread(rerr, 1, sizeof rerr - 1, fe) : 0;
        if (fe) fclose(fe);

        goo_check(go == strlen(msg_out) && memcmp(rout, msg_out, go) == 0,
                  label("the file behind fd 1 holds \"%s\", proving goo_os_stdout_file's fd is 1", rout));
        goo_check(ge == strlen(msg_err) && memcmp(rerr, msg_err, ge) == 0,
                  label("the file behind fd 2 holds \"%s\", proving goo_os_stderr_file's fd is 2", rerr));

        unlink(pout);
        unlink(perr);
    }

    // -----------------------------------------------------------------
    goo_check_row(18, "goo_os_file_write rejects a NULL file, rejects NULL data only when n > 0, and accepts NULL data when n == 0");
    {
        int64_t w1 = goo_os_file_write(NULL, "x", 1);
        goo_check(w1 == -EINVAL, label("write(NULL file, \"x\", 1) = %lld, want %d", (long long)w1, -EINVAL));

        // Never dereferenced by either guard branch below: n > 0 with a NULL
        // buffer returns before any read of *file, and n == 0 never reaches
        // the write loop at all.
        int64_t unused_file = 1;
        int64_t w2 = goo_os_file_write(&unused_file, NULL, 1);
        goo_check(w2 == -EINVAL, label("write(file, NULL, 1) = %lld, want %d", (long long)w2, -EINVAL));

        int64_t w3 = goo_os_file_write(&unused_file, NULL, 0);
        goo_check(w3 == 0, label("write(file, NULL, 0) = %lld, want 0 (nothing to write)", (long long)w3));
    }

    // -----------------------------------------------------------------
    goo_check_row(19, "goo_os_file_write writes the exact byte count to a real fd, and reports -EBADF for an invalid one");
    {
        char p[512];
        tmp_path(p, sizeof p, "row19.txt");
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        goo_check(fd >= 0, label("a temp file was opened, fd = %d", fd));

        // struct goo_os_file is one int64_t (the fd) at offset 0 -- see the
        // file header comment. Built by hand since the real struct is
        // opaque outside io.c.
        int64_t file = fd;
        const char* content = "written through goo_os_file_write";
        int64_t w = goo_os_file_write(&file, content, (int64_t)strlen(content));
        close(fd);
        goo_check(w == (int64_t)strlen(content),
                  label("write returned %lld, want %zu", (long long)w, strlen(content)));

        char rbuf[64] = {0};
        FILE* rf = fopen(p, "rb");
        size_t got = rf ? fread(rbuf, 1, sizeof rbuf - 1, rf) : 0;
        if (rf) fclose(rf);
        goo_check(got == strlen(content) && memcmp(rbuf, content, got) == 0,
                  label("file on disk holds \"%s\", want \"%s\"", rbuf, content));
        unlink(p);

        int64_t bad_fd = -1;
        int64_t w_bad = goo_os_file_write(&bad_fd, "x", 1);
        goo_check(w_bad == -EBADF,
                  label("write to fd -1 returned %lld, want %d (-EBADF)", (long long)w_bad, -EBADF));
    }

    // -----------------------------------------------------------------
    goo_check_row(20, "a path of fewer bytes than its buffer names the shorter file, and a path with a NUL byte is EINVAL (issue #529)");
    {
        char p[512];
        tmp_path(p, sizeof p, "row20.txt");
        write_fixture(p, "abc", 3);
        // A substring of a longer path: the buffer continues past the length.
        char longer[600];
        (void)snprintf(longer, sizeof longer, "%s-not-this-file", p);
        int64_t sz = goo_sys_file_size(longer, (int64_t)strlen(p));
        goo_check(sz == 3, label("file_size of a path prefix = %lld, want 3", (long long)sz));
        int b = goo_sys_read_byte(longer, (int64_t)strlen(p), 1);
        goo_check(b == 'b', label("read_byte of a path prefix = %d, want %d", b, 'b'));

        // The same bytes with an embedded NUL name no file.
        char with_nul[600];
        memcpy(with_nul, p, strlen(p));
        with_nul[strlen(p)] = '\0';
        with_nul[strlen(p) + 1] = 'x';
        int64_t nul_sz = goo_sys_file_size(with_nul, (int64_t)strlen(p) + 2);
        goo_check(nul_sz == -EINVAL, label("file_size with a NUL byte = %lld, want %d", (long long)nul_sz, -EINVAL));
        goo_string_t out;
        int rc = goo_os_read_file(with_nul, (int64_t)strlen(p) + 2, &out);
        goo_check(rc == 0, label("read_file with a NUL byte = %d, want 0", rc));
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(21, "a file of 2 GiB or more keeps its size, and an offset above 2 GiB reads its own byte (issue #708)");
    {
        char p[512];
        tmp_path(p, sizeof p, "row21.bin");
        const int64_t len = (int64_t)strlen(p);
        write_fixture(p, "", 0);
        // Sparse, so the file uses almost no disk space.
        static const int64_t sizes[] = { 2147483647LL, 2147483648LL, 3000000000LL, 4294967296LL, 5000000000LL };
        for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
            goo_check(truncate(p, sizes[i]) == 0, label("truncate to %lld failed", (long long)sizes[i]));
            const int64_t got = goo_sys_file_size(p, len);
            goo_check(got == sizes[i], label("file_size = %lld, want %lld", (long long)got, (long long)sizes[i]));
        }

        // A different byte at each offset, so a read at an incorrect offset shows.
        static const int64_t offsets[] = { 5, 2147483648LL, 3000000000LL, 4294967301LL };
        const char marks[] = "ABCD";
        const int fd = open(p, O_WRONLY);
        for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
            goo_check(pwrite(fd, &marks[i], 1, offsets[i]) == 1, label("pwrite at %lld failed", (long long)offsets[i]));
        }
        close(fd);
        for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
            const int got = goo_sys_read_byte(p, len, offsets[i]);
            goo_check(got == marks[i], label("read_byte(%lld) = %d, want %d", (long long)offsets[i], got, marks[i]));
        }
        const int negative = goo_sys_read_byte(p, len, -4294967291LL);
        goo_check(negative == -EINVAL, label("read_byte(-4294967291) = %d, want %d", negative, -EINVAL));
        unlink(p);
    }

    // -----------------------------------------------------------------
    goo_check_row(22, "io.EOF is one immortal object: retain, release and free leave it and its message as they are");
    {
        // The release code takes a pointer that is not const. A write through it
        // would stop the test, because the object is in read-only memory.
        goo_error_t* const eof = (goo_error_t*)(uintptr_t)&goo_io_eof.error;
        goo_check(goo_obj_refcount(eof) == GOO_RC_IMMORTAL, "the error is immortal");
        goo_check(goo_obj_refcount(eof->message) == GOO_RC_IMMORTAL, "its message is immortal");
        goo_retain(eof);
        goo_release(eof);
        goo_release(eof);
        const goo_string_t text = goo_error_message(eof);
        goo_release(text.data);
        goo_error_free(eof);
        goo_check(goo_obj_refcount(eof) == GOO_RC_IMMORTAL, "the error is still immortal");
        goo_check(text.length == 3 && memcmp(text.data, "EOF", 3) == 0, "the message is still EOF");

        goo_error_t* const same_text = goo_new_error("EOF");
        goo_check(goo_error_is(eof, eof) == 1, "io.EOF is io.EOF");
        goo_check(goo_error_is(same_text, eof) == 0, "a new error with the same text is another error");
        goo_error_free(same_text);
    }

    return goo_check_done("io");
}
