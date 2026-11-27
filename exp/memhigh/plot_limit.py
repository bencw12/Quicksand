#!/usr/bin/env python3
"""plot_limit.py OUT.png RUN_DIR...: where Redis actually gets throttled.
Each RUN_DIR is a baseline.sh run with HIGH_MB set (Redis alone in the box).
Top: Redis p50/p99 per 10 ms bin vs time since box first exceeded memory.high.
Bottom: how far box is over memory.high (1 ms samples) on the same time axis.
Bins with no completed request (all requests in them took > 2 s and were
dropped by loadgen) are drawn as a marker at the top of the latency panel.
"""
import sys

import numpy as np
import matplotlib

from runinfo import describe, redis_mem_rate

matplotlib.use("Agg")
import matplotlib.pyplot as plt

out, runs = sys.argv[1], sys.argv[2:]
SURF, INK, INK2, GRID = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df"
COLORS = ["#2a78d6", "#eb6834", "#1baf7a"]
plt.rcParams.update({
    "figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID,
    "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6,
    "axes.spines.top": False, "axes.spines.right": False, "font.size": 9,
    "axes.titlesize": 10, "axes.titlecolor": INK, "legend.frameon": False,
    "lines.linewidth": 1.6})
BIN, PRE, POST = 0.01, 0.3, 0.6
TOP = 3000  # ms, where "no completions" markers go

fig, ax = plt.subplots(2, 1, figsize=(9.5, 6.4), sharex=True, constrained_layout=True,
                       gridspec_kw={"height_ratios": [1.2, 1]})
for d, col in zip(runs, COLORS):
    high = float(open(f"{d}/high_mb").read())
    raw = open(f"{d}/raw.bin", "rb").read()
    dt = np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])
    r = np.frombuffer(raw[64:], dtype=dt)
    a = np.frombuffer(raw[16:24], "<u8")[0] / 1e9
    t, l = r["send_us"] / 1e6, r["lat_ns"] / 1e6
    f = np.loadtxt(f"{d}/cg_fast.log")
    ft, box = f[:, 0] / 1e6 - a, f[:, 1]
    t0 = ft[np.flatnonzero(box > high)[0]]
    edges = np.arange(t0 - PRE, t0 + POST, BIN)
    x, p50, p99, empty = [], [], [], []
    for lo in edges:
        m = (t >= lo) & (t < lo + BIN)
        if m.any():
            x.append(lo + BIN / 2 - t0); p50.append(np.percentile(l[m], 50)); p99.append(np.percentile(l[m], 99))
        else:
            empty.append(lo + BIN / 2 - t0)
    stall = empty[0] if empty else None
    k = np.searchsorted(ft, t0 + stall) if stall is not None else None
    over = box[k] - high if k is not None else None
    rate = redis_mem_rate(d, a, high)
    lab = f"memory.high {high:.0f} MB"
    desc = describe(d, a, high)
    ax[0].plot(x, p99, color=col, label=f"{lab}: p99")
    ax[0].plot(x, p50, color=col, lw=1, ls=(0, (1, 1.5)), label=f"{lab}: p50")
    ax[0].plot(empty, [TOP] * len(empty), "|", color=col, ms=8, mew=1.5,
               label=f"{lab}: no completions (> 2 s, dropped)")
    w = (ft >= t0 - PRE) & (ft < t0 + POST)
    ax[1].plot(ft[w] - t0, box[w] - high, color=col, label=f"{lab} (Redis +{rate:.0f} MB/s)")
    if stall is not None:
        for a_ in ax:
            a_.axvline(stall - BIN / 2, color=col, lw=1, ls=(0, (3, 2)))
        ax[1].annotate(f"stall at +{over:.0f} MB\n({over / high * 100:.1f}% of high)",
                       (stall - BIN / 2, over), xytext=(8, -4), textcoords="offset points",
                       color=INK, fontsize=8, va="top")
        ax[1].plot([stall - BIN / 2], [over], "o", color=col, ms=6, mec=SURF, mew=1.5)

ax[0].set_yscale("log")
ax[0].set_ylim(0.02, TOP * 2.5)
ax[0].set_ylabel("Redis latency (ms, log), 10 ms bins")
ax[0].set_title(f"Redis alone in a cgroup with memory.high — how far past the limit before it stalls"
                f"\nLoad: {desc.split(';')[0]}", loc="left")
ax[0].legend(loc="center left", fontsize=7.5, ncol=1)
ax[1].axhline(0, color=INK2, lw=1, ls=(0, (1, 2)))
ax[1].text(-PRE + 0.01, 1.5, "memory.high", color=INK2, fontsize=8)
ax[1].set_ylabel("box − memory.high (MB)")
ax[1].set_xlabel("seconds since box first exceeded memory.high")
ax[1].legend(loc="upper left", fontsize=8)
ax[1].set_xlim(-PRE, POST)
fig.savefig(out, dpi=150)
