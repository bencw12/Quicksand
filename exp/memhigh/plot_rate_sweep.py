#!/usr/bin/env python3
"""plot_rate_sweep.py OUT.png TITLE LABEL:BASELINE_DIR:PRESSURE_DIR ...   (env XLABEL names the swept quantity)
GET-rate sweep of bigset.sh runs: for each rate a pair of bars (no memory
limit / near-zero headroom) of SET latency, GET p99 while a SET is in flight,
the worst GET while a SET is in flight, and GET p99 outside SETs. SET 1 is
left out (warm-up, before the limit is set)."""
import os
import sys

import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt


def stats(d):
    raw = open(f"{d}/raw.bin", "rb").read()
    rec = np.frombuffer(raw[64:64 + (len(raw) - 64) // 16 * 16],
                        dtype=[("s", "<u4"), ("k", "u1"), ("p", "u1", 3), ("l", "<u8")])
    t, l = rec["s"] / 1e6, rec["l"] / 1e6
    sets = rec[rec["k"] == 1]
    g = rec["k"] == 0
    inset = np.zeros(len(rec), bool)
    for s in sets[1:]:
        inset |= (t >= s["s"] / 1e6) & (t <= s["s"] / 1e6 + s["l"] / 1e9)
    first_end = sets[0]["s"] / 1e6 + sets[0]["l"] / 1e9
    during, outside = l[g & inset], l[g & ~inset & (t > first_end)]
    return (np.median(sets["l"][1:]) / 1e6, np.percentile(during, 99), during.max(), np.percentile(outside, 99))


out, title = sys.argv[1], sys.argv[2].replace("|", "\n")
rows = [a.split(":") for a in sys.argv[3:]]
data = [(r[0], stats(r[1]), stats(r[2])) for r in rows]
SURF, INK2, GRID, GRAY, ORANGE = "#fcfcfb", "#52514e", "#e4e3df", "#8a8984", "#eb6834"
plt.rcParams.update({"figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID, "axes.labelcolor": INK2,
                     "xtick.color": INK2, "ytick.color": INK2, "font.size": 9, "axes.titlesize": 9.5})
names = ["median SET latency (ms)", "GET p99 while a SET is in flight (ms)", "worst GET while a SET is in flight (ms)",
         "GET p99 outside SETs (ms)"]
fig, ax = plt.subplots(1, 4, figsize=(13, 3.9), constrained_layout=True)
x = np.arange(len(data))
for k, a in enumerate(ax):
    for j, (lab, col) in enumerate([("no memory limit", GRAY), ("near-zero headroom, migration", ORANGE)]):
        v = [d[1 + j][k] for d in data]
        b = a.bar(x + (j - 0.5) * 0.38, v, 0.34, color=col, label=lab if k == 0 else None)
        for xi, vi in zip(x, v):
            a.text(xi + (j - 0.5) * 0.38, vi, f"{vi:.3g}", ha="center", va="bottom", fontsize=7.5, color=INK2)
    a.set_xticks(x, [d[0] for d in data])
    a.set_xlabel(os.environ.get("XLABEL", "GETs per second"))
    a.set_title(names[k], loc="left")
    a.grid(axis="y", color=GRID, lw=0.6)
    a.set_axisbelow(True)
    a.margins(y=0.15)
    for s in ("top", "right"):
        a.spines[s].set_visible(False)
fig.suptitle(title, x=0.01, ha="left", fontsize=10.5)
fig.legend(loc="lower center", ncol=2, frameon=False)
fig.get_layout_engine().set(rect=(0, 0.07, 1, 0.93))
fig.savefig(out, dpi=150)
for d in data:
    print(d[0], ["%.3g" % v for v in d[1]], ["%.3g" % v for v in d[2]])
