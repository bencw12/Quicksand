#!/usr/bin/env python3
"""procsample.py PERIOD_US OUT PID [CGDIR]: every PERIOD_US, record for each
thread of PID: state, wchan, utime+stime (ticks); plus the cgroup's
memory.pressure "full avg10/total" and memory.stat pgscan/pgsteal.
Line: unix_us cg_full_total_us pgscan pgsteal | tid:state:wchan:cpu_ticks ...
Runs until killed (SIGTERM flushes)."""
import os
import signal
import sys
import time

signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
period = int(sys.argv[1]) / 1e6
out = open(sys.argv[2], "w", buffering=1 << 20)
pid = sys.argv[3]
cg = sys.argv[4] if len(sys.argv) > 4 else None
tids = sorted(os.listdir(f"/proc/{pid}/task"), key=int)
fstat = {t: os.open(f"/proc/{pid}/task/{t}/stat", os.O_RDONLY) for t in tids}
fwchan = {t: os.open(f"/proc/{pid}/task/{t}/wchan", os.O_RDONLY) for t in tids}
if cg:
    fpsi = os.open(f"{cg}/memory.pressure", os.O_RDONLY)
    fms = os.open(f"{cg}/memory.stat", os.O_RDONLY)


def cgstats():
    if not cg:
        return "0 0 0"
    full = os.pread(fpsi, 256, 0).decode().splitlines()[1].split()[-1].split("=")[1]
    sc = st = "0"
    for line in os.pread(fms, 8192, 0).decode().splitlines():
        k, v = line.split()
        if k == "pgscan":
            sc = v
        elif k == "pgsteal":
            st = v
    return f"{full} {sc} {st}"


nxt = time.time()
try:
    while True:
        now = time.time()
        parts = []
        for t in tids:
            s = os.pread(fstat[t], 1024, 0).decode()
            f = s[s.rindex(")") + 2:].split()
            w = os.pread(fwchan[t], 128, 0).decode() or "0"
            parts.append(f"{t}:{f[0]}:{w}:{int(f[11]) + int(f[12])}")
        out.write(f"{int(now * 1e6)} {cgstats()} | {' '.join(parts)}\n")
        nxt += period
        d = nxt - time.time()
        if d > 0:
            time.sleep(d)
        else:
            nxt = time.time()
finally:
    out.flush()
