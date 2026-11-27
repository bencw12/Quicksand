#!/usr/bin/env python3
"""plot_cpu_table.py OUT.png: the 2026-11-13 PageRank results in
results/cpu_table.md as bars: seconds per iteration and app CPU-seconds per
iteration for each configuration (mode, partitions x threads per partition),
8 worker cores in total, Twitter graph. Values are copied from that table."""
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

# config: {where: (s/iter, app CPU-s/iter)}
ONE, LOOP, TWO = "one server on sr04 (8 cores)", "two servers on sr04 (4+4 cores)", "sr04 + sr05 (4+4 cores)"
DATA = [
    ("original GAP (OpenMP, 8 threads)", {ONE: (0.87, 6.99)}),
    ("blocked, 8 partitions x 1 thread\n(1 server: all 8; 2 servers: 4 each)", {ONE: (0.65, 4.82), LOOP: (0.82, 5.86), TWO: (0.779, 5.51)}),
    ("blocked, 4 partitions x 2 threads\n(2 per server)", {LOOP: (0.66, 4.81), TWO: (0.647, 4.59)}),
    ("blocked, 2 partitions x 4 threads\n(1 per server)", {ONE: (0.538, 3.99), LOOP: (0.61, 4.29), TWO: (0.594, 4.08)}),
    ("replicated, 2 partitions x 4 threads\n(1 per server)", {LOOP: (1.06, 8.00), TWO: (1.021, 7.58)}),
    ("remote, 8 partitions x 1 thread\n(4 per server)", {LOOP: (2.96, 18.92), TWO: (2.697, 17.52)}),
    ("remote, 2 partitions x 4 threads\n(1 per server)", {LOOP: (2.65, 16.14), TWO: (2.392, 14.81)}),
]
COL = {ONE: "#8a8984", LOOP: "#2a78d6", TWO: "#eb6834"}
SURF, INK2, GRID = "#fcfcfb", "#52514e", "#e4e3df"
plt.rcParams.update({"figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID, "axes.labelcolor": INK2,
                     "xtick.color": INK2, "ytick.color": INK2, "font.size": 9})
fig, ax = plt.subplots(1, 2, figsize=(11, 6.2), sharey=True, constrained_layout=True)
H = 0.26
for k, (a, name) in enumerate(zip(ax, ["seconds per iteration", "app CPU-seconds per iteration"])):
    for i, (_, vals) in enumerate(DATA):
        for j, w in enumerate(w for w in (ONE, LOOP, TWO) if w in vals):
            n = len(vals)
            y = i + (j - (n - 1) / 2) * H
            v = vals[w][k]
            a.barh(y, v, height=H * 0.86, color=COL[w])
            a.text(v, y, f" {v:.2f}", va="center", fontsize=8, color=INK2)
    a.set_xlabel(name)
    a.grid(axis="x", color=GRID, lw=0.6)
    a.set_axisbelow(True)
    a.margins(x=0.12)
    for s in ("top", "right", "left"):
        a.spines[s].set_visible(False)
ax[0].set_yticks(range(len(DATA)), [c for c, _ in DATA])
ax[0].invert_yaxis()
ax[0].tick_params(axis="y", length=0)
ax[1].tick_params(axis="y", length=0)
fig.suptitle("PageRank on Quicksand, Twitter graph, 8 worker cores in total (runs of 2026-11-13)", x=0.01, ha="left", fontsize=11)
fig.legend(handles=[plt.Rectangle((0, 0), 1, 1, color=COL[w]) for w in (ONE, LOOP, TWO)], labels=[ONE, LOOP, TWO],
           loc="lower center", ncol=3, frameon=False, fontsize=9)
fig.get_layout_engine().set(rect=(0, 0.05, 1, 0.95))
fig.savefig(sys.argv[1], dpi=150)
