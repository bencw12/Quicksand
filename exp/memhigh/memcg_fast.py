#!/usr/bin/env python3
"""memcg_fast.py PERIOD_US OUT CGDIR...: sample memory.current of each cgroup
every PERIOD_US (busy-ish loop, keeps the files open and preads them).
Output lines: unix_us mb_cg1 mb_cg2 ... high_events_cg1 (float MB; the last
column is the "high" count from the first cgroup's memory.events). Runs until killed."""
import os
import signal
import sys
import time

signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))

period = int(sys.argv[1]) / 1e6
out = open(sys.argv[2], "w", buffering=1 << 20)
fds = [os.open(f"{d}/memory.current", os.O_RDONLY) for d in sys.argv[3:]]
ev = os.open(f"{sys.argv[3]}/memory.events", os.O_RDONLY)


def high_events():
    for line in os.pread(ev, 256, 0).decode().splitlines():
        if line.startswith("high "):
            return line.split()[1]
    return "0"

nxt = time.time()
try:
    while True:
        now = time.time()
        vals = " ".join(f"{int(os.pread(fd, 32, 0)) / 1048576:.1f}" for fd in fds)
        out.write(f"{int(now * 1e6)} {vals} {high_events()}\n")
        nxt += period
        d = nxt - time.time()
        if d > 0:
            time.sleep(d)
        else:
            nxt = time.time()
finally:
    out.flush()
