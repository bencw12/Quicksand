#!/usr/bin/env python3
"""pr_table.py RUN_DIR...: one row per bigset.sh run with a PageRank BE.

Columns: PageRank mode, partitions (= proclets = threads), kthreads on
sr04+sr02, BE memory, proclets moved and their size, PageRank s/iteration,
cores used (sr04+sr02) and CPU-s/iteration before any migration and after the
last burst (process CPU time: includes idle spinning), then the migration
path: reader waits (attempts where threads were inside the proclet: number,
how many gave up, median/max ms), transfer ms per proclet, the longest wait
before a migrated proclet's memory was freed, and Redis SET latency (SETs
2-6; first is warm-up). Markdown output.
"""
import re
import sys

import numpy as np

import pr_cpu


def med(x):
    return float(np.median(x)) if len(x) else float("nan")


rows = []
for d in sys.argv[1:]:
    ev = open(f"{d}/events").read()
    grow = open(f"{d}/grow", errors="replace").read()
    g = lambda k, default="?": (re.search(rf"{k}=(\S+)", ev) or [0, default])[1]
    iters, cpu, bursts, ends, left = pr_cpu.load(d)
    t0 = max(cpu["sr04"][0][0], iters[0][0])
    edges = [t0] + bursts + [min(cpu["sr04"][0][-1], iters[-1][1])]
    ph = []
    for a, b in zip(edges, edges[1:]):
        its = [(s, e) for s, e in iters if s >= a + 0.2 and e <= b]
        if its:
            s, e = its[0][0], its[-1][1]
            u = pr_cpu.used(cpu, s, e)
            ph.append(((e - s) / len(its), u["sr04"] / (e - s), u["sr02"] / (e - s), (u["sr04"] + u["sr02"]) / len(its)))
    sizes = [int(x) / 2**20 for x in re.findall(r"Transmit proclet:.*size = (\d+)", grow)]
    xfer = [int(x) / 1e3 for x in re.findall(r"Transmit proclet:.*time_us = (\d+)", grow)]
    waits = [(int(ok), int(us) / 1e3) for ok, us in re.findall(r"Reader wait:.*ok = (\d), wait_us = (\d+)", grow)]
    slow = [w for w in waits if w[1] > 1]
    clean = [int(x) / 1e3 for x in re.findall(r"Cleanup proclet:.*wait_us = (\d+)", grow)]
    raw = open(f"{d}/raw.bin", "rb").read()
    rec = np.frombuffer(raw[64:], dtype=[("s", "<u4"), ("k", "u1"), ("p", "u1", 3), ("l", "<u8")])
    sets = rec[rec["k"] == 1]["l"][1:] / 1e6
    b, a = ph[0], ph[-1]
    rows.append([
        d.rstrip("/").split("-")[-1], g("pr_mode", "blocked"), g(" n"), f'{g("be_k")}+{g("be_k_dest")}',
        f'{int(g("target_mb")) / 1024:.1f}', f"{len(sizes)}", f"{med(sizes):.0f}",
        f"{b[0]:.2f} → {a[0]:.2f}", f"{b[1]:.1f}+{b[2]:.1f} → {a[1]:.1f}+{a[2]:.1f}", f"{b[3]:.1f} → {a[3]:.1f} ({(a[3] / b[3] - 1) * 100:+.0f}%)",
        f"{len(slow)}/{len(waits)}", f"{sum(1 for ok, _ in waits if not ok)}",
        f"{med([w for _, w in slow]):.0f} / {max([w for _, w in slow], default=float('nan')):.0f}",
        f"{med(xfer):.0f}", f"{max(clean, default=float('nan')):.0f}",
        f"{med(sets):.0f} / {sets.max():.0f}" if len(sets) else "hung",
    ])
head = ["run", "mode", "P", "kthreads sr04+sr02", "BE GB", "moved", "proclet MB", "s/iter", "cores sr04+sr02", "CPU-s/iter",
        "waits >1 ms / attempts", "gave up", "wait ms med / max", "transfer ms", "max free delay ms", "SET ms med / max"]
print("| " + " | ".join(head) + " |")
print("|" + "---|" * len(head))
for r in rows:
    print("| " + " | ".join(r) + " |")
