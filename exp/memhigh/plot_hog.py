#!/usr/bin/env python3
"""plot_hog.py OUT.png LABEL:RUN_DIR:UNCONSTRAINED_GBPS ...
mfill.sh runs with HOG (a fast allocator as the LC), one column per run:
  1. allocation rate (GB/s, 10 ms bins) against Nu's migration rate (GB/s of
     proclet memory whose transfer finished, 50 ms bins), OOM kill marked.
  2. the machine's free memory (log), Nu's low mark, the kernel's min watermark.
  3. allocator and PageRank memory on sr04."""
import re
import sys

import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

out, runs = sys.argv[1], [a.split(":") for a in sys.argv[2:]]
SURF, INK, INK2, GRID = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df"
BLUE, ORANGE, AQUA, VIOLET, RED = "#2a78d6", "#eb6834", "#1baf7a", "#6250d6", "#c8322d"
plt.rcParams.update({"figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID, "axes.labelcolor": INK2,
                     "xtick.color": INK2, "ytick.color": INK2, "font.size": 8.5, "axes.titlesize": 9,
                     "legend.frameon": False, "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6})


def load(d):
    ev = open(f"{d}/events").read()
    t0 = float(re.search(r"^([\d.]+) hog start", ev, re.M).group(1))
    h = np.loadtxt(f"{d}/hog.out")
    ht = np.sort(h[h[:, 0] > 0, 0]) / 1e6 - t0
    grow = open(f"{d}/grow", errors="replace").read()
    tr = np.array([(int(e) / 1e6 - t0, int(s) / 2**30) for e, s in
                   re.findall(r"^(\d+) Transmit proclet:.*size = (\d+)", grow, re.M)]).reshape(-1, 2)
    fr = np.loadtxt(f"{d}/free_fast.log")
    cg = np.loadtxt(f"{d}/cg_fast.log")
    zi = open(f"{d}/zoneinfo").read()
    return dict(ht=ht, tr=tr, ft=fr[:, 0] / 1e6 - t0, free=fr[:, 1] / 1024, ct=cg[:, 0] / 1e6 - t0, be=cg[:, 2], lc=cg[:, 3],
                low=float(open(f"{d}/low_mb").read()), oom=fr[:, 0][np.flatnonzero(np.diff(fr[:, 6]) > 0)] / 1e6 - t0,
                kmin=sum(int(m) for m in re.findall(r"^\s+min\s+(\d+)", zi, re.M)) * 4 / 1024,
                alive=open(f"{d}/be_alive").read().strip() == "alive")


R = [(lab, load(d), float(u)) for lab, d, u in runs]
n = len(R)
fig, ax = plt.subplots(3, n, figsize=(3.9 * n + 0.6, 7.8), sharey="row", sharex="col", constrained_layout=True,
                       gridspec_kw={"height_ratios": [1.1, 1, 0.8]}, squeeze=False)
for j, (lab, r, unc) in enumerate(R):
    end = max(r["ht"][-1] + 0.4, 1.0)
    a = ax[0][j]
    b = np.arange(-0.2, end + 0.01, 0.01)
    a.stairs(np.histogram(r["ht"], b)[0] / 1024 / 0.01, b, color=ORANGE, lw=1.1, label="allocation rate")
    b2 = np.arange(-0.2, end + 0.05, 0.05)
    a.stairs(np.histogram(r["tr"][:, 0], b2, weights=r["tr"][:, 1])[0] / 0.05, b2, color=VIOLET, lw=1.3,
             label="Nu migration rate")
    a.axhline(unc, color=INK2, lw=1, ls=(0, (4, 2)))
    a.text(end, unc, f"unconstrained {unc:.1f} GB/s ", color=INK2, fontsize=7.5, ha="right", va="bottom")
    for row in range(3):
        for i, t in enumerate(r["oom"]):
            ax[row][j].axvline(t, color=RED, lw=1.6, label="kernel OOM-kills PageRank" if i == 0 and row == 0 else None)
    a.set_title(f"{lab}\n" + ("no OOM kill" if r["alive"] else f"PageRank OOM-killed at {r['oom'][0]:.2f} s"), loc="left")
    a.legend(loc="lower right", fontsize=7)
    a = ax[1][j]
    a.plot(r["ft"], np.maximum(r["free"], 0.5), color=INK, lw=1.1, label="MemFree (what Nu watches)")
    a.axhline(r["low"], color=VIOLET, lw=1, ls=(0, (1, 2)))
    a.axhline(r["kmin"], color=RED, lw=1, ls=(0, (1, 2)))
    a.text(end, r["low"], f"Nu low mark {r['low']:.0f} MB ", color=VIOLET, fontsize=7.5, ha="right", va="bottom")
    a.text(end, r["kmin"], f"kernel min watermark {r['kmin']:.0f} MB ", color=RED, fontsize=7.5, ha="right", va="top")
    a.set_yscale("log")
    a.legend(loc="upper right", fontsize=7)
    a = ax[2][j]
    a.plot(r["ct"], r["be"] / 1024, color=AQUA, label="PageRank on sr04")
    a.plot(r["ct"], r["lc"] / 1024, color=ORANGE, label="allocator")
    a.legend(loc="center right", fontsize=7)
    a.set_xlabel("seconds since the allocator started")
    a.set_xlim(-0.2, end)
ax[0][0].set_ylabel("GB/s")
ax[1][0].set_ylabel("machine free memory (MB, log)")
ax[2][0].set_ylabel("memory (GB)")
ax[1][0].set_ylim(0.4, 30000)
fig.suptitle("A fast allocator (4 KB pages, as fast as the kernel allows) + grid PageRank on sr04 with physical memory filled "
             "and kernel reserves lowered", x=0.01, ha="left", fontsize=10)
fig.savefig(out, dpi=140)
