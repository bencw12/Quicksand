#!/usr/bin/env python3
"""plot_mfill.py OUT.png LABEL:RUN_DIR ...  [env XLIM="a,b" BIN_MS=100]
Whole-machine fill runs (mfill.sh), one column per run:
  1. Redis p50 / p99 latency per bin, Nu's proclet transfers as bands, OOM kill.
  2. The machine's free memory (log), Nu's low mark, the kernel's min watermark.
  3. Redis and PageRank memory on sr04."""
import os
import re
import sys

import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

out, runs = sys.argv[1], [a.split(":", 1) for a in sys.argv[2:]]
BIN = float(os.environ.get("BIN_MS", 100)) / 1e3
XLIM = [float(v) for v in os.environ["XLIM"].split(",")] if "XLIM" in os.environ else None
SURF, INK, INK2, GRID = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df"
BLUE, ORANGE, AQUA, VIOLET, RED = "#2a78d6", "#eb6834", "#1baf7a", "#6250d6", "#c8322d"
plt.rcParams.update({"figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID, "axes.labelcolor": INK2,
                     "xtick.color": INK2, "ytick.color": INK2, "font.size": 8.5, "axes.titlesize": 9,
                     "legend.frameon": False, "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6})


def load(d):
    raw = open(f"{d}/raw.bin", "rb").read()
    rec = np.frombuffer(raw[64:64 + (len(raw) - 64) // 16 * 16],
                        dtype=[("s", "<u4"), ("k", "u1"), ("p", "u1", 3), ("l", "<u8")])
    anchor = np.frombuffer(raw[16:24], "<u8")[0] / 1e9
    t, lat = rec["s"] / 1e6, rec["l"] / 1e6
    nb = int(np.ceil(t.max() / BIN)) + 1
    b = (t / BIN).astype(int)
    o = np.argsort(b, kind="stable")
    g = np.split(lat[o], np.searchsorted(b[o], np.arange(1, nb)))
    pct = lambda q: np.array([np.percentile(x, q) if len(x) else np.nan for x in g])
    grow = open(f"{d}/grow", errors="replace").read()
    xfer = [((int(e) - int(u)) / 1e6 - anchor, int(e) / 1e6 - anchor)
            for e, u in re.findall(r"^(\d+) Transmit proclet:.*time_us = (\d+)", grow, re.M)]
    fr = np.loadtxt(f"{d}/free_fast.log")
    cg = np.loadtxt(f"{d}/cg_fast.log")
    ev = open(f"{d}/events").read()
    zi = open(f"{d}/zoneinfo").read()
    kmin = sum(int(m) for m in re.findall(r"^\s+min\s+(\d+)", zi, re.M)) * 4 / 1024
    oom = fr[:, 0][np.flatnonzero(np.diff(fr[:, 6]) > 0)] / 1e6 - anchor
    return dict(x=(np.arange(nb) + 0.5) * BIN, p50=pct(50), p99=pct(99), xfer=xfer, ft=fr[:, 0] / 1e6 - anchor,
                free=fr[:, 1] / 1024, avail=fr[:, 2] / 1024, ct=cg[:, 0] / 1e6 - anchor, be=cg[:, 2], lc=cg[:, 3],
                low=float(open(f"{d}/low_mb").read()), kmin=kmin, oom=oom, tune="tune=1" in ev,
                over=100 * np.mean(lat > 10), end=t.max())


R = [(lab, load(d)) for lab, d in runs]
n = len(R)
fig, ax = plt.subplots(3, n, figsize=(4.6 * n + 0.6, 8.2), sharex="col", sharey="row", constrained_layout=True,
                       gridspec_kw={"height_ratios": [1.15, 1, 0.8]}, squeeze=False)
for j, (lab, r) in enumerate(R):
    a = ax[0][j]
    for i, (s, e) in enumerate(r["xfer"]):
        for row in range(3):
            ax[row][j].axvspan(s, e, color=VIOLET, alpha=0.45, lw=0,
                               label="Nu migrates 1 proclet → sr02" if i == 0 and row == 0 else None)
    for i, t in enumerate(r["oom"]):
        for row in range(3):
            ax[row][j].axvline(t, color=RED, lw=1.6, label="kernel OOM-kills PageRank" if i == 0 and row == 0 else None)
    a.plot(r["x"], r["p99"], color=ORANGE, lw=1.3, label="Redis p99")
    a.plot(r["x"], r["p50"], color=BLUE, lw=1.3, label="Redis p50")
    a.set_yscale("log")
    a.set_title(f"{lab}\n{len(r['xfer'])} proclets moved; {r['over']:.2f}% of requests > 10 ms", loc="left")
    a.legend(loc="upper left", fontsize=7, ncol=2)
    a = ax[1][j]
    a.plot(r["ft"], r["free"], color=INK, lw=1.1, label="MemFree (what Nu watches)")
    a.plot(r["ft"], np.maximum(r["avail"], 0.5), color=AQUA, lw=1.0, ls=(0, (4, 2)), label="MemAvailable (kernel's estimate)")
    a.axhline(r["low"], color=VIOLET, lw=1, ls=(0, (1, 2)))
    a.axhline(r["kmin"], color=RED, lw=1, ls=(0, (1, 2)))
    x1 = XLIM[1] if XLIM else r["end"]
    a.text(x1, r["low"], f"Nu low mark {r['low']:.0f} MB ", color=VIOLET, fontsize=7.5, ha="right", va="bottom")
    a.text(x1, r["kmin"], f"kernel min watermark {r['kmin']:.0f} MB ", color=RED, fontsize=7.5, ha="right", va="top")
    a.set_yscale("log")
    a.legend(loc="upper left", fontsize=7)
    a = ax[2][j]
    a.plot(r["ct"], r["be"] / 1024, color=AQUA, label="PageRank on sr04")
    a.plot(r["ct"], r["lc"] / 1024, color=ORANGE, label="Redis")
    a.legend(loc="center left", fontsize=7)
    a.set_xlabel("seconds since loadgen start")
    a.set_xlim(*(XLIM or (-2, r["end"] + 1)))
ax[0][0].set_ylabel(f"Redis latency (ms, log), {BIN * 1e3:.0f} ms bins")
ax[1][0].set_ylabel("machine free memory (MB, log)")
ax[2][0].set_ylabel("memory (GB)")
ax[1][0].set_ylim(3, 30000)
fig.suptitle("Redis (Twitter trace, 94k req/s, grows 91 MB/s) + grid PageRank on sr04 with physical memory filled; "
             "Nu migrates when the machine's free RAM < its low mark", x=0.01, ha="left", fontsize=10)
fig.savefig(out, dpi=140)
