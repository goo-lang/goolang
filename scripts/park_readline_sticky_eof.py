#!/usr/bin/env python3
"""park_readline_sticky_eof.py <binary> <timeout-seconds>

Drives examples/park_readline_eof.goo (park-handoff-probe, Task B8 fix round)
with a stdin that behaves as a terminal does at Ctrl-D: read(2) returns the
line "abc", then 0 ONE time, and then it blocks. The program must print L1=abc,
E2 and E3 within the timeout: the third os.ReadLine call must return EOF at
once, as Go's bufio.Reader does, and must not read again.

Stdin is one end of a datagram socket pair, and an empty datagram is the read
of 0 bytes. It is not a pty, because the hermetic Bazel sandbox has no
/dev/pts. A pipe cannot do it: every read after the last writer closes is 0.

Exit 0: the three markers arrived. Exit 1: they did not (the reason is on
stdout). Exit 3: the socket or the start of the program failed, which is a
FAIL, never a silent pass.
"""
import os
import socket
import subprocess
import sys

binary = sys.argv[1]
limit = float(sys.argv[2])

try:
    ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    child = subprocess.Popen(
        [binary],
        stdin=theirs,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        env=dict(os.environ, GOMAXPROCS="1"),
    )
except OSError as exc:
    print("cannot start the program with a socket as stdin: %s" % exc)
    sys.exit(3)
theirs.close()

ours.send(b"abc\n")
ours.send(b"")   # the Ctrl-D: one read(2) of 0 bytes
# `ours` stays open, so a later read(2) blocks and does not see a hang-up.
try:
    out, _ = child.communicate(timeout=limit)
except subprocess.TimeoutExpired:
    child.kill()
    out, _ = child.communicate()
    print("readline-sticky-eof timed out after %g s; output so far %r" % (limit, out))
    sys.exit(1)

want = (b"L1=abc", b"E2", b"E3")
if child.returncode == 0 and all(w in out for w in want):
    sys.exit(0)
print("readline-sticky-eof: exit %d, output %r" % (child.returncode, out))
sys.exit(1)
