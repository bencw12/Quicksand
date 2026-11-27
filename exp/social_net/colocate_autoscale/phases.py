#!/usr/bin/env python3
"""Per-phase summary of a single.sh run.

  python3 -I phases.py <logs/single_...> [<logs/single_...> ...]

For each server runtime (stat_<ip>, Caladan's summed counters): busy cores
(program_cycles / elapsed cycles: running uthreads), scheduler cores
(sched_cycles: polling, stealing, spinning before parking), and packets per
second. Also process CPU from cpu_<host> (kernel's utime + stime) and the
client's p99.9 per 10 ms window (median over windows). Phases are relative
to the load step; a run without a step has one phase.
"""
import pathlib
import statistics
import sys


def params(run):
    start = next(l for l in open(run / "events") if " start " in l)
    return dict(kv.split("=", 1) for kv in start.split()[2:] if "=" in kv)


def stat_rows(f):
    rows, cpu_us = [], None
    for l in open(f):
        if l.startswith("#"):
            cpu_us = int(l.split()[-1])
            continue
        r = list(map(int, l.split()))
        if len(r) == 9:
            rows.append(r)
    return cpu_us, rows


def window(rows, lo_us, hi_us, key):
    sel = [r for r in rows if lo_us <= key(r) < hi_us]
    return (sel[0], sel[-1]) if len(sel) >= 2 else None


def summarize(run):
    p = params(run)
    lat = [list(map(int, l.split())) for l in open(run / "timeseries_999")]
    wall0 = lat[0][0] - lat[0][1]  # wall-clock us at the start of the run
    end_s = lat[-1][1] / 1e6
    steps = [] if p["step_at_s"] == "0" else [float(x) for x in p["step_at_s"].split(",")]
    if steps:
        phases = [("before step", 2, steps[0])]
        for i, at in enumerate(steps):
            nxt = steps[i + 1] if i + 1 < len(steps) else end_s
            phases += [(f"step{i + 1} +0-2 s", at, at + 2),
                       (f"step{i + 1} +2-5 s", at + 2, at + 5),
                       (f"step{i + 1} +5 s-", at + 5, nxt)]
    else:
        phases = [("steady", 5, end_s)]

    print(f"== {run.name}: main={p['main_host']} k={p['k']} "
          f"{p['mops']}->{p['step_mops']} MOPS @ {p['step_at_s']} s")
    print(f"   {grep_client(run)}")
    stats = {}
    for f in sorted(run.glob("stat_*")):
        cpu_us, rows = stat_rows(f)
        if rows:
            stats[f.name[5:]] = (cpu_us, rows)
    for name, lo, hi in phases:
        v = [r[2] for r in lat if lo * 1e6 <= r[1] < hi * 1e6]
        print(f"   {name:15s} p99.9 median {int(statistics.median(v)):5d} us "
              f"(windows {len(v)})")
        for ip, (cpu_us, rows) in stats.items():
            w = window(rows, wall0 + lo * 1e6, wall0 + hi * 1e6, lambda r: r[0])
            if not w:
                continue
            a, b = w
            dt = b[1] - a[1]
            secs = (b[0] - a[0]) / 1e6
            print(f"      {ip:12s} busy {(b[2]-a[2])/dt:5.1f}  sched {(b[3]-a[3])/dt:5.1f}  "
                  f"rx {(b[5]-a[5])/secs/1e6:5.2f} Mpps  tx {(b[6]-a[6])/secs/1e6:5.2f} Mpps")


def grep_client(run):
    lines = open(run / "client").read().splitlines()
    i = next((i for i, l in enumerate(lines) if l.startswith("real_mops")), None)
    return ("client: real_mops avg p50 p90 p95 p99 p99.9 = " + lines[i + 1]
            if i is not None else "client: no result")


for r in sys.argv[1:]:
    summarize(pathlib.Path(r))
