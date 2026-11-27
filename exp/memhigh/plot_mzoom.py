#!/usr/bin/env python3
"""plot_mzoom.py RUN_DIR OUT.png [BASELINE_DIR] [BIN_MS=10] [HALF_S=1.5]:
Redis latency in fine bins in a window around each Nu migration of an mtest.sh
run (one panel per migration). Shows p50, p99 and max per bin, plus the
baseline run's p99 over the same seconds-since-loadgen-start window.
"""
import re
import sys

import numpy as np
import matplotlib

from runinfo import describe

matplotlib.use("Agg")
import matplotlib.pyplot as plt

D, out = sys.argv[1], sys.argv[2]
BASE = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] != "-" else None
BIN = float(sys.argv[4]) / 1e3 if len(sys.argv) > 4 else 0.01
HALF = float(sys.argv[5]) if len(sys.argv) > 5 else 1.5

SURF, INK, INK2, GRID = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df"
BLUE, ORANGE, VIOLET, GRAY = "#2a78d6", "#eb6834", "#6250d6", "#8a8984"
plt.rcParams.update({
    "figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID,
    "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6,
    "axes.spines.top": False, "axes.spines.right": False, "font.size": 9,
    "axes.titlesize": 9.5, "axes.titlecolor": INK, "legend.frameon": False,
    "lines.linewidth": 1.4})


def load(d):
    raw = open(f"{d}/raw.bin", "rb").read()
    dt = {1: np.dtype([("send_us", "<u4"), ("lat_ns", "<u4"), ("kind", "u1"), ("pad", "u1", 3)]),
          2: np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])}
    rec = np.frombuffer(raw[64:], dtype=dt[int(np.frombuffer(raw[8:12], "<u4")[0])])
    return np.frombuffer(raw[16:24], "<u8")[0] / 1e9, rec["send_us"] / 1e6, rec["lat_ns"] / 1e6


def binned(t, lat, lo, hi):
    m = (t >= lo) & (t < hi)
    t, lat = t[m], lat[m]
    nb = int(round((hi - lo) / BIN))
    b = np.minimum(((t - lo) / BIN).astype(int), nb - 1)
    o = np.argsort(b, kind="stable")
    g = np.split(lat[o], np.searchsorted(b[o], np.arange(1, nb)))
    f = lambda fn: np.array([fn(x) if len(x) else np.nan for x in g])
    return (lo + (np.arange(nb) + 0.5) * BIN, f(lambda x: np.percentile(x, 50)),
            f(lambda x: np.percentile(x, 99)), f(np.max), np.array([len(x) for x in g]))


anchor, t, lat = load(D)
HIGH = float(open(f"{D}/high_mb").read())
LOW = float(open(f"{D}/low_mb").read())
grow = open(f"{D}/grow", errors="replace").read()
# Each "Transmit proclet" line is logged when that proclet's transfer ends;
# time_us is how long the transfer took, so the window is [end - time_us, end].
xfer = [((int(e) - int(d)) / 1e6 - anchor, int(e) / 1e6 - anchor)
        for e, d in re.findall(r"^(\d+) Transmit proclet:.*time_us = (\d+)", grow, re.M)]
mig = [s for s, _ in xfer]
if BASE:
    _, bt, blat = load(BASE)

fig, axs = plt.subplots(len(mig), 1, figsize=(9.5, 2.5 * len(mig)), constrained_layout=True,
                        squeeze=False)
for a, (m, e) in zip(axs[:, 0], xfer):
    x, p50, p99, mx, n = binned(t, lat, m - HALF, m + HALF)
    if BASE:
        _, bp50, bp99, _, _ = binned(bt, blat, m - HALF, m + HALF)
        a.plot(x - m, bp99, color=GRAY, lw=1.1, ls=(0, (4, 2)), label="p99, Redis alone")
        a.plot(x - m, bp50, color=GRAY, lw=1.1, ls=(0, (1, 1.5)), label="p50, Redis alone")
    a.axvspan(0, e - m, color=VIOLET, alpha=0.18, lw=0, label="proclet transfer")
    a.plot(x - m, mx, color=INK2, lw=0.9, alpha=0.7, label="max")
    a.plot(x - m, p99, color=ORANGE, label="p99")
    a.plot(x - m, p50, color=BLUE, label="p50")
    a.set_yscale("log")
    a.set_xlim(-HALF, HALF)
    a.set_title(f"transfer {m:.2f}–{e:.2f} s ({(e-m)*1e3:.0f} ms)  ({BIN*1e3:.0f} ms bins, ~{int(np.median(n))} req/bin)",
                loc="left")
    a.set_ylabel("latency (ms)")
axs[0, 0].legend(loc="upper left", ncol=6, fontsize=7.5)
axs[-1, 0].set_xlabel("seconds relative to transfer start")
fig.suptitle(f"Redis latency around each Nu proclet transfer — memory.high {HIGH:.0f} MB, Nu migrates "
             f"when headroom < {LOW:.0f} MB\nLoad: {describe(D, anchor, HIGH)}", x=0.01, ha="left",
             fontsize=10, color=INK)
fig.savefig(out, dpi=150)
