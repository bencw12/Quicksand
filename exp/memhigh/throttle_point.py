#!/usr/bin/env python3
"""throttle_point.py BASELINE_RUN_DIR: for a baseline.sh run with HIGH_MB set,
report when box crossed memory.high, when memory.high events started, and how
far over the limit box was when Redis's latency left normal (last 10 ms bin
with p99 < 1 ms before the first bin with no completions or p99 >= 10 ms)."""
import sys
import numpy as np

d = sys.argv[1]
HIGH = float(open(f"{d}/high_mb").read())
raw = open(f"{d}/raw.bin", "rb").read()
dt = np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])
r = np.frombuffer(raw[64:], dtype=dt)
a = np.frombuffer(raw[16:24], "<u8")[0] / 1e9
t, l = r["send_us"] / 1e6, r["lat_ns"] / 1e6
f = np.loadtxt(f"{d}/cg_fast.log")
ft, box, ev = f[:, 0] / 1e6 - a, f[:, 1], f[:, -1]
c = np.flatnonzero(box > HIGH)[0]
e = np.flatnonzero(ev > ev[0])[0]
at = lambda x: box[min(np.searchsorted(ft, x), len(box) - 1)]
print(f"high={HIGH:.0f} MB; box > high at {ft[c]:.3f} s; first high event at {ft[e]:.3f} s "
      f"(box {box[e]:.1f} MB)")
nb = int(np.ceil(t.max() * 100)) + 100
bad = None
for i in range(int(ft[c] * 100) - 10, nb):
    m = (t >= i / 100) & (t < (i + 1) / 100)
    if not m.any() or np.percentile(l[m], 99) >= 10:
        bad = i / 100
        break
print(f"latency left normal in the 10 ms bin starting {bad:.2f} s: box {at(bad):.1f} MB = "
      f"{at(bad) - HIGH:+.1f} MB ({(at(bad) - HIGH) / HIGH * 100:.2f}% of high) over; "
      f"growth just before {(at(bad) - at(bad - 0.2)) / 0.2:.0f} MB/s")
print(f"last completed request sent at {t.max():.3f} s; peak box {box.max():.0f} MB")
