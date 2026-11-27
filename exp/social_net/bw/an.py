#!/usr/bin/env python3
"""an.py LOGDIR: per antagonist phase, client latency (us), memory bandwidth (GiB/s) and cores."""
import sys, numpy as np
d = sys.argv[1]
a = np.loadtxt(d + '/timeseries'); b = np.loadtxt(d + '/timeseries_999_100ms'); cpu = np.loadtxt(d + '/cpu')
t0 = float(open(d + '/membw-start.txt').read()); bw = {}
for l in open(d + '/membw.csv'):
    p = l.strip().split(',')
    try: t = round(float(p[0]), 1); v = float(p[1])
    except (ValueError, IndexError): continue
    bw[t] = bw.get(t, 0) + v
T = np.array(sorted(bw)); B = np.array([bw[t] for t in T]) * 10 / 1024; T = (T + t0) * 1e6
ev = [(int(l.split()[0]), l.split(None, 1)[1].strip()) for l in open(d + '/events')]
print(open(d + '/events').readline().split(None, 2)[2].strip())
print(f"{'phase':6s} {'p99 med':>8} {'p99 max':>8} {'p99.9 med':>9} {'bw GiB/s':>9} {'srv cores':>9} {'be cores':>8}")
st = None
for t, e in ev:
    if e.startswith('phase') and e.endswith('start'): st = t
    if e.startswith('phase') and e.endswith('end'):
        lo, hi = st + 7e6, t - 0.5e6
        m = (a[:, 0] >= lo) & (a[:, 0] < hi); m2 = (b[:, 0] >= lo) & (b[:, 0] < hi); c = cpu[(cpu[:, 0] >= lo) & (cpu[:, 0] < hi)]
        dt = (c[-1, 0] - c[0, 0]) / 1e6; x = B[(T >= lo) & (T < hi)]
        be = (c[-1, 2] - c[0, 2]) / 100 / dt if c[0, 2] > 0 else 0
        print(f"{e.split()[1]:6s} {np.median(a[m, 2]):8.0f} {a[m, 2].max():8.0f} {np.median(b[m2, 2]):9.0f} {x.mean():9.1f} {(c[-1, 1] - c[0, 1]) / 100 / dt:9.1f} {be:8.1f}")
