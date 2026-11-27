#!/usr/bin/env python3
"""plot_bigset_bars.py OUT.png TITLE:BASELINE_DIR:PRESSURE_DIR ...

One panel per experiment (a pair of bigset.sh runs): for each large SET after
the first, its latency without memory pressure (BASELINE_DIR, no memory limit)
next to its latency with pressure (PRESSURE_DIR, near-zero headroom, Nu
migrating). The first SET of a run is sent before the limit is set and is
left out. Panels share the y axis. "|" in TITLE starts a new line.
"""
import sys

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

SURF, INK, INK2, GRID = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df"
ORANGE, GRAY = "#eb6834", "#8a8984"
plt.rcParams.update({
    "figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID,
    "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6, "axes.axisbelow": True,
    "axes.spines.top": False, "axes.spines.right": False, "font.size": 9,
    "axes.titlesize": 9.5, "axes.titlecolor": INK, "legend.frameon": False})


def set_ms(d):
    """Latency (ms) of each large SET of a run, in send order."""
    raw = open(f"{d}/raw.bin", "rb").read()
    dt = {1: np.dtype([("send_us", "<u4"), ("lat_ns", "<u4"), ("kind", "u1"), ("pad", "u1", 3)]),
          2: np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])}
    rec = np.frombuffer(raw[64:], dtype=dt[int(np.frombuffer(raw[8:12], "<u4")[0])])
    return rec[rec["kind"] == 1]["lat_ns"] / 1e6


out, specs = sys.argv[1], [a.split(":") for a in sys.argv[2:]]
fig, ax = plt.subplots(1, len(specs), figsize=(3.1 * len(specs), 4.2), sharey=True, constrained_layout=True)
for a, (title, base, press) in zip(np.atleast_1d(ax), specs):
    b, p = set_ms(base)[1:], set_ms(press)[1:]
    n = min(len(b), len(p))
    b, p = b[:n], p[:n]
    x, w = np.arange(n), 0.36
    a.bar(x - w / 2 - 0.02, b, w, color=GRAY, label="no memory pressure (no limit)")
    a.bar(x + w / 2 + 0.02, p, w, color=ORANGE, label="memory pressure (~4 MB headroom, Nu migrating)")
    for xi, v in zip(x - w / 2 - 0.02, b):
        a.text(xi, v + 3, f"{v:.0f}", ha="center", va="bottom", fontsize=7, color=INK2)
    for xi, v in zip(x + w / 2 + 0.02, p):
        a.text(xi, v + 3, f"{v:.0f}", ha="center", va="bottom", fontsize=7, color=INK2)
    a.set_xticks(x, [str(i + 2) for i in x])
    a.set_xlabel("SET number in the run")
    a.set_title(f"{title.replace('|', chr(10))}\n+{(p.mean() / b.mean() - 1) * 100:.0f}% on average", loc="left")
    a.grid(axis="x", visible=False)
np.atleast_1d(ax)[0].set_ylabel("latency of one 256 MB allocation (ms)")
fig.get_layout_engine().set(rect=(0, 0.07, 1, 0.93))
fig.legend(*np.atleast_1d(ax)[0].get_legend_handles_labels(), loc="lower center", ncol=2, fontsize=8.5)
fig.savefig(out, dpi=150)
