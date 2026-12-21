#!/usr/bin/env python3
"""park_readline_tty.py <binary> <timeout-seconds>

Drives examples/park_readline_eof.goo through a pty (park-handoff-probe,
Task B8 fix round). It types "abc", a newline and Ctrl-D, and then types
nothing more. The program must print L1=abc, E2 and E3 within the timeout:
the third os.ReadLine call must return EOF at once after Ctrl-D, as Go's
bufio.Reader does.

Exit 0: the three markers arrived. Exit 1: they did not (the reason is on
stdout). Exit 3: the pty module or the fork is unavailable. A missing pty is
a FAIL, never a silent pass.
"""
import os
import select
import signal
import sys
import time

try:
    import pty
except ImportError as exc:
    print("pty module unavailable: %s" % exc)
    sys.exit(3)

binary = sys.argv[1]
limit = float(sys.argv[2])

try:
    pid, fd = pty.fork()
except OSError as exc:
    print("pty.fork failed: %s" % exc)
    sys.exit(3)
if pid == 0:
    os.environ["GOMAXPROCS"] = "1"
    os.execv(binary, [binary])

time.sleep(0.3)
os.write(fd, b"abc\n")
time.sleep(0.3)
os.write(fd, b"\x04")   # Ctrl-D on an empty line is EOF on a terminal

out = b""
deadline = time.time() + limit
want = (b"L1=abc", b"E2", b"E3")
done = False
while time.time() < deadline and not done:
    if select.select([fd], [], [], 0.1)[0]:
        try:
            data = os.read(fd, 1000)
        except OSError:
            break
        if not data:
            break
        out += data
    done = all(w in out for w in want)

os.kill(pid, signal.SIGKILL)
os.waitpid(pid, 0)
if done:
    sys.exit(0)
print("readline-tty timed out after %g s; output so far %r" % (limit, out))
sys.exit(1)
