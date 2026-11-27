#!/usr/bin/env python3
"""bigset_summary.py RUN_DIR: per-SET latency of a bigset.sh run, the GET
latency while each SET was in flight and outside all of them, and how many
proclets Nu migrated during each SET (from the grower's log)."""
import re
import sys

import numpy as np

D = sys.argv[1]
raw = open(f"{D}/raw.bin", "rb").read()
dt = {1: np.dtype([("send_us", "<u4"), ("lat_ns", "<u4"), ("kind", "u1"), ("pad", "u1", 3)]),
      2: np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])}
rec = np.frombuffer(raw[64:], dtype=dt[int(np.frombuffer(raw[8:12], "<u4")[0])])
anchor = np.frombuffer(raw[16:24], "<u8")[0] / 1e9
sets, gets = rec[rec["kind"] == 1], rec[rec["kind"] == 0]
t, lat = gets["send_us"] / 1e6, gets["lat_ns"] / 1e6
mig = np.array([(int(us) / 1e6 - anchor, int(n))
                for us, n in re.findall(r"^(\d+) Migrate (\d+) proclets", open(f"{D}/grow").read(), re.M)]
               ).reshape(-1, 2)
high = open(f"{D}/high_mb").read().strip()
print(f"memory.high {high} MB")
m = re.search(r"^([\d.]+) memory.high set to (\d+) bytes", open(f"{D}/events").read(), re.M)
if m:
    cg = np.loadtxt(f"{D}/cg_fast.log")  # unix_us box be lc high_events
    after = cg[cg[:, 0] / 1e6 > float(m.group(1)) + 0.5]
    print(f"least headroom after the limit was set: {int(m.group(2)) / 2**20 - after[:, 1].max():.1f} MB; "
          f"memory.high events {int(after[-1, 4] - after[0, 4])}")
outside = np.ones(len(t), bool)
for i, s in enumerate(sets):
    t0, d = s["send_us"] / 1e6, s["lat_ns"] / 1e9
    m = (t >= t0) & (t <= t0 + d)
    outside &= ~((t >= t0) & (t <= t0 + d + 0.05))
    moved = int(mig[(mig[:, 0] >= t0) & (mig[:, 0] <= t0 + d + 0.05), 1].sum())
    print(f"SET {i + 1} at {t0:5.1f} s: {d * 1e3:7.1f} ms, {moved:3d} proclets migrated; GETs meanwhile "
          f"p50 {np.percentile(lat[m], 50):.3f} p99 {np.percentile(lat[m], 99):.2f} max {lat[m].max():.2f} ms"
          + ("  (warm-up)" if i == 0 else ""))
o = lat[outside]
print(f"GETs outside SETs: p50 {np.percentile(o, 50):.3f} p99 {np.percentile(o, 99):.3f} "
      f"p99.9 {np.percentile(o, 99.9):.3f} max {o.max():.2f} ms")
