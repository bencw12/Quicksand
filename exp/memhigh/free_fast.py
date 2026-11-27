#!/usr/bin/env python3
"""free_fast.py HZ OUT: sample the machine's memory at HZ. Lines:
unix_us MemFree_kB MemAvailable_kB Cached_kB pgscan_direct allocstall oom_kill
(the last three are cumulative counters from /proc/vmstat)."""
import os, signal, sys, time

signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))

hz, out = float(sys.argv[1]), open(sys.argv[2], "w", buffering=1 << 16)
mi, vs = os.open("/proc/meminfo", os.O_RDONLY), os.open("/proc/vmstat", os.O_RDONLY)
period, nxt, n = 1.0 / hz, time.monotonic(), 0
want = (b"pgscan_direct ", b"allocstall_normal ", b"oom_kill ")
vals = [b"0", b"0", b"0"]
while True:
    m = os.pread(mi, 512, 0).split(b"\n")
    if n % 10 == 0:  # the vmstat read is the expensive one
        for line in os.pread(vs, 8192, 0).split(b"\n"):
            for i, w in enumerate(want):
                if line.startswith(w):
                    vals[i] = line.split()[1]
    n += 1
    out.write("%d %s %s %s %s %s %s\n" % (time.time() * 1e6, m[1].split()[1].decode(), m[2].split()[1].decode(),
                                          m[4].split()[1].decode(), vals[0].decode(), vals[1].decode(), vals[2].decode()))
    nxt += period
    d = nxt - time.monotonic()
    if d > 0:
        time.sleep(d)
    else:
        nxt = time.monotonic()
