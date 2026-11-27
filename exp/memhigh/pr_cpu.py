#!/usr/bin/env python3
"""pr_cpu.py RUN_DIR: CPU used by the PageRank BE of a bigset.sh run, per
PageRank iteration, on the source (sr04) and the destination (sr02), from the
pr_sampler logs (process CPU time, so it includes any idle spinning by the
runtime's kthreads). Prints the average over the iterations between
consecutive migration bursts: cores used per host, seconds per iteration, and
CPU-seconds per iteration (the cost of one iteration's fixed amount of work).
"""
import re
import sys

import numpy as np


def load(d):
    """Return iterations [(start, end)] (unix s), {host: (t, cpu_s)}, burst times."""
    grow = open(f"{d}/grow").read()
    t = float(re.search(r"T_ITER_START ([\d.]+)", grow).group(1))
    iters = []
    for dt in re.findall(r"^iter +\d+ .*?time ([\d.]+) s", grow, re.M):
        iters.append((t, t + float(dt)))
        t += float(dt)
    cpu = {}
    for host in ("sr04", "sr02"):
        rows = [l.split() for l in open(f"{d}/samples_{host}") if " pagerank " in l]
        rows = [(float(r[0]), int(r[3]) / 100) for r in rows if len(r) == 5]
        cpu[host] = (np.array([r[0] for r in rows]), np.array([r[1] for r in rows]))
    ends = sorted(int(e) / 1e6 for e in re.findall(r"^(\d+) Transmit proclet:", grow, re.M))
    bursts = [e for i, e in enumerate(ends) if i == 0 or e - ends[i - 1] > 2]
    left = [int(x) for x in re.findall(r"num proclets left = (\d+)", grow)]
    return iters, cpu, bursts, ends, left


def used(cpu, a, b):
    """CPU-seconds each host's process used in [a, b]."""
    return {h: (np.interp(b, t, c) - np.interp(a, t, c)) if len(t) else 0.0 for h, (t, c) in cpu.items()}


if __name__ == "__main__":
    d = sys.argv[1]
    iters, cpu, bursts, ends, left = load(d)
    t0 = max(cpu["sr04"][0][0], iters[0][0])
    edges = [t0] + bursts + [min(cpu["sr04"][0][-1], iters[-1][1])]
    print("phase (proclets on sr02)        iters  s/iter  cores sr04  cores sr02  total  CPU-s/iter")
    for i, (a, b) in enumerate(zip(edges, edges[1:])):
        # whole iterations inside the phase, skipping the one a burst lands in
        its = [(s, e) for s, e in iters if s >= a + 0.2 and e <= b]
        if not its:
            continue
        s, e = its[0][0], its[-1][1]
        u = used(cpu, s, e)
        moved = sum(1 for x in ends if x <= a)
        n = len(its)
        print(f"{'before migration' if i == 0 else f'after burst {i}':18s} ({moved:2d} moved)   {n:5d}  {(e - s) / n:6.3f}  "
              f"{u['sr04'] / (e - s):10.2f}  {u['sr02'] / (e - s):10.2f}  {(u['sr04'] + u['sr02']) / (e - s):5.2f}  "
              f"{(u['sr04'] + u['sr02']) / n:10.2f}")
