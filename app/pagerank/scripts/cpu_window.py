#!/usr/bin/env python3
"""cpu_window.py <run_dir>...: CPU used by each process during the iteration
window (T_ITER_START..T_ITER_END in main), from the pr_sampler logs."""
import glob, os, re, sys

def interp(series, t):
    # series: sorted [(time, ticks)]; linear interpolation, clamped
    if t <= series[0][0]: return series[0][1]
    for (t0, c0), (t1, c1) in zip(series, series[1:]):
        if t0 <= t <= t1:
            return c0 + (c1 - c0) * (t - t0) / (t1 - t0) if t1 > t0 else c1
    return series[-1][1]

for d in sys.argv[1:]:
    main = open(os.path.join(d, 'main')).read()
    t0 = float(re.search(r'T_ITER_START (\S+)', main).group(1))
    t1 = float(re.search(r'T_ITER_END (\S+)', main).group(1))
    m = re.search(r'DONE mode=(\S+) iters=(\d+) total=(\S+) s per_iter=(\S+)', main)
    iters = int(m.group(2))
    rows, tot = [], {}
    for f in sorted(glob.glob(os.path.join(d, 'samples_*'))):
        host = f.rsplit('_', 1)[1]
        procs, rss = {}, {}
        for line in open(f):
            p = line.split()
            if len(p) != 5: continue
            t, pid, comm, ticks, kb = float(p[0]), p[1], p[2], int(p[3]), int(p[4])
            procs.setdefault((pid, comm), []).append((t, ticks))
            if t0 <= t <= t1: rss[(pid, comm)] = max(rss.get((pid, comm), 0), kb)
        for (pid, comm), s in procs.items():
            cpu = (interp(s, t1) - interp(s, t0)) / 100.0
            rows.append((host, comm, pid, cpu / (t1 - t0), cpu / iters, rss.get((pid, comm), 0) / 1048576))
            tot[comm] = tot.get(comm, 0) + cpu / iters
    print(f"== {os.path.basename(d)}  iters={iters} per_iter={m.group(4)} s window={t1-t0:.1f} s")
    for h, c, pid, cores, cps, gb in rows:
        print(f"   {h} {c:9s} pid {pid:>8s}  cores {cores:5.2f}  cpu-s/iter {cps:6.3f}  rss {gb:5.2f} GB")
    print("   total cpu-s/iter: " + ", ".join(f"{k} {v:.3f}" for k, v in tot.items()))
