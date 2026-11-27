#!/usr/bin/env python3
"""plot_bigset.py RUN_DIR OUT.png [BASELINE_DIR|-] [BIN_MS=50] [T0 T1]: timeline of a bigset.sh run.

Panels (shared x = seconds since loadgen's run start; T0 T1 zoom the x axis):
  1. GET p50 / p99 latency per BIN_MS bin (by scheduled send time, log scale).
     With BASELINE_DIR (the same run with MARGIN_MB=max: no memory limit, so
     no migration), its GET p99 is overlaid.
  2. box / box/be / box/lc memory (1 ms samples) with memory.high from when it was set.
  3. With a PageRank BE: seconds per PageRank iteration, at each iteration's end.
Gray bands are the large SETs in flight (send to reply), labelled with their
latency; violet bands are Nu proclet transfers (from the source log).
"""
import re
import sys

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

D, out = sys.argv[1], sys.argv[2]
BASE = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] != "-" else None
BIN = float(sys.argv[4]) / 1e3 if len(sys.argv) > 4 else 0.05
ZOOM = (float(sys.argv[5]), float(sys.argv[6])) if len(sys.argv) > 6 else None
HIGH = float(open(f"{D}/high_mb").read().replace("max", "inf"))
LOW = float(open(f"{D}/low_mb").read())

SURF, INK, INK2, GRID = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df"
BLUE, ORANGE, AQUA, VIOLET, GRAY = "#2a78d6", "#eb6834", "#1baf7a", "#6250d6", "#8a8984"
plt.rcParams.update({
    "figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID,
    "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6,
    "axes.spines.top": False, "axes.spines.right": False, "font.size": 9,
    "axes.titlesize": 10, "axes.titlecolor": INK, "legend.frameon": False,
    "lines.linewidth": 2})


def load_raw(d, bin_s):
    """Return (anchor_s, x bin centers, GET p50, GET p99, SETs as (send_s, lat_s))."""
    raw = open(f"{d}/raw.bin", "rb").read()
    dt = {1: np.dtype([("send_us", "<u4"), ("lat_ns", "<u4"), ("kind", "u1"), ("pad", "u1", 3)]),
          2: np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])}
    rec = np.frombuffer(raw[64:], dtype=dt[int(np.frombuffer(raw[8:12], "<u4")[0])])
    anchor = np.frombuffer(raw[16:24], "<u8")[0] / 1e9
    sets = [(r["send_us"] / 1e6, r["lat_ns"] / 1e9) for r in rec[rec["kind"] == 1]]
    g = rec[rec["kind"] == 0]
    t, lat_ms = g["send_us"] / 1e6, g["lat_ns"] / 1e6
    nb = int(np.ceil(t.max() / bin_s)) + 1
    b = (t / bin_s).astype(int)
    order = np.argsort(b, kind="stable")
    groups = np.split(lat_ms[order], np.searchsorted(b[order], np.arange(1, nb)))
    pct = lambda q: np.array([np.percentile(g, q) if len(g) else np.nan for g in groups])
    return anchor, (np.arange(nb) + 0.5) * bin_s, pct(50), pct(99), sets


anchor, xs, p50, p99, sets = load_raw(D, BIN)
end = xs[-1] + BIN / 2
cg = np.loadtxt(f"{D}/cg_fast.log")  # unix_us box be lc high_events
ct = cg[:, 0] / 1e6 - anchor
grow = open(f"{D}/grow", errors="replace").read()
log = open(f"{D}/loadgen.log").read()
events = open(f"{D}/events").read()
m = re.search(r"\d+ (SET|SETBIT)s of (\d+) bytes every (\S+) s .*?; \d+ GETs \((\d+) rps\)", log)
CMD, value_mb, interval, rps = m.group(1), int(m.group(2)) >> 20, float(m.group(3)), int(m.group(4))
m = re.search(r"start .*margin_mb=(\S+) n=(\d+) target_mb=(\d+)", events)
margin, n_proclets, be_mb = m.group(1), int(m.group(2)), int(m.group(3))
PR = "be=pagerank" in events
LC_NAME = "Synthetic LC" if "lc=synthlc" in events else "Redis"
DEST_NAME = "sr04 (second runtime)" if "dest=local" in events else "sr02"
_m = re.search(r"pr_mode=(\S+)", events)
_k = re.search(r"be_k=(\d+) be_k_dest=(\d+)", events)
BE_NAME = (f"PageRank {_m.group(1) if _m else 'blocked'}" + (f", {_k.group(1)}+{_k.group(2)} cores" if _k else "")) if PR else "Nu grower"
# Failed waits for threads inside a proclet (start, end), from "Reader wait" lines over 1 ms.
rwait = [(int(t) / 1e6 - anchor - int(us) / 1e6, int(t) / 1e6 - anchor)
         for t, us in re.findall(r"^(\d+) Reader wait:.*?wait_us = (\d+)", grow, re.M) if int(us) > 1000]
# PageRank iterations: (end time, seconds), from T_ITER_START plus the summed iteration times.
iters = []
if PR:
    t = float(re.search(r"T_ITER_START ([\d.]+)", grow).group(1)) - anchor
    for d in re.findall(r"^iter +\d+ .*?time ([\d.]+) s", grow, re.M):
        t += float(d)
        iters.append((t, float(d)))
sizes = [int(x) / 2**20 for x in re.findall(r"Transmit proclet:.*size = (\d+)", grow)]
m = re.search(r"^([\d.]+) memory.high set", events, re.M)
high_at = float(m.group(1)) - anchor if m else None
# Each "Transmit proclet" line is logged when that proclet's transfer ends;
# time_us is how long the transfer took, so the window is [end - time_us, end].
xfer = [((int(e) - int(d)) / 1e6 - anchor, int(e) / 1e6 - anchor)
        for e, d in re.findall(r"^(\d+) Transmit proclet:.*time_us = (\d+)", grow, re.M)]

import os
CPU = PR and os.path.exists(f"{D}/samples_sr04")
fig, ax = plt.subplots(2 + PR + CPU, 1, figsize=(9.5, 6.6 + 1.8 * (PR + CPU)), sharex=True, constrained_layout=True,
                       gridspec_kw={"height_ratios": [1.1, 1] + [0.5] * (PR + CPU)})


def bands(a, label):
    for i, (s0, d) in enumerate(sets):
        a.axvspan(s0, s0 + d, color=GRAY, alpha=0.22, lw=0,
                  label=f"{value_mb} MB {CMD} in flight" if label and i == 0 else None)
    for i, (s0, e0) in enumerate(rwait):
        a.axvspan(s0, e0, color="#d03b3b", alpha=0.45, lw=0,
                  label="Nu waits for threads inside a proclet, then gives up" if label and i == 0 else None)
    for i, (s0, e0) in enumerate(xfer):
        a.axvspan(s0, e0, color=VIOLET, alpha=0.6, lw=0,
                  label=(f"Nu migrates 1 proclet ({min(sizes):.0f}–{max(sizes):.0f} MB) → {DEST_NAME}" if PR else
                         f"Nu migrates 1 proclet ({be_mb / n_proclets:.0f} MB) → {DEST_NAME}") if label and i == 0 else None)


a = ax[0]
bands(a, True)
if BASE:
    _, bxs, bp50, bp99, _ = load_raw(BASE, BIN)
    a.plot(bxs, bp99, color=INK, lw=1.3, ls=(0, (4, 2)), label="GET p99, no memory limit (no migration)")
    a.plot(bxs, bp50, color=GRAY, lw=1.3, ls=(0, (4, 2)), label="GET p50, no memory limit (no migration)")
how = ", with limit + migration" if high_at is not None else ", no memory limit (no migration)"
a.plot(xs, p99, color=ORANGE, lw=1.4, label="GET p99" + how)
a.plot(xs, p50, color=BLUE, lw=1.4, label="GET p50" + how)
a.set_yscale("log")
top = max(np.nanmax(p99), 10) * 100
a.set_ylim(top=top)
for i, (s0, d) in enumerate(sets):
    if ZOOM is None or ZOOM[0] <= s0 <= ZOOM[1]:
        warm = i == 0 and high_at is not None and s0 < high_at
        a.text(s0 + d / 2, top / 28, f"{CMD} {i + 1}\n{d * 1e3:.0f} ms" + ("\nwarm-up,\nno limit yet" if warm else ""),
               color=INK2, fontsize=7.5, ha="center", va="top")
a.set_ylabel(f"{LC_NAME} GET latency (ms, log), {BIN * 1e3:.0f} ms bins")
trig = (f"memory.high set to usage + {margin} MB after the first {CMD}; Nu migrates when headroom < {LOW:.0f} MB"
        if high_at is not None else "no memory limit")
a.set_title(f"{LC_NAME} + {BE_NAME} ({n_proclets} proclets, {be_mb} MB) sharing one cgroup\n{trig}\n"
            f"Load: {rps / 1e3:.0f}k GET/s plus one {value_mb} MB {CMD} every {interval:.0f} s", loc="left")
a.legend(loc="upper left", ncol=2, fontsize=7.5)

a = ax[1]
bands(a, False)
a.plot(ct, cg[:, 1], color=INK, lw=1.6, label="box total")
a.plot(ct, cg[:, 2], color=AQUA, label=f"box/be ({BE_NAME})")
a.plot(ct, cg[:, 3], color=ORANGE, label=f"box/lc ({LC_NAME})")
if high_at is not None:
    a.plot([high_at, end], [HIGH, HIGH], color=INK2, lw=1, ls=(0, (1, 2)))
    x = min(end, ZOOM[1]) if ZOOM else end
    a.text(x, HIGH * 1.015, f"memory.high {HIGH:.0f} MB (set at {high_at:.1f} s) ",
           color=INK2, fontsize=8, ha="right", va="bottom")
a.set_ylabel("memory (MB)")
a.set_ylim(0, cg[:, 1].max() * 1.22)
a.legend(loc="lower left", fontsize=8, ncol=3)
if PR:
    a = ax[2]
    bands(a, False)
    a.plot([t for t, _ in iters], [d for _, d in iters], color=AQUA, lw=1.4, marker="o", ms=3)
    a.set_ylabel("PageRank\ns / iteration")
    a.set_ylim(0, max(d for _, d in iters) * 1.25)
if CPU:
    # Cores used by each PageRank process: process CPU time (includes idle
    # spinning), differenced over 1 s.
    a = ax[3]
    bands(a, False)
    grid = np.arange(-2, end, 0.25)
    tot = 0
    for host, color in (("sr04", AQUA), ("sr02", "#7b5cd6")):
        rows = [l.split() for l in open(f"{D}/samples_{host}") if " pagerank " in l]
        rows = [r for r in rows if len(r) == 5]
        t = np.array([float(r[0]) - anchor for r in rows]); c = np.array([int(r[3]) / 100 for r in rows])
        cores = np.interp(grid + 0.5, t, c) - np.interp(grid - 0.5, t, c)
        tot = tot + cores
        a.plot(grid, cores, color=color, lw=1.4, label=f"PageRank on {host}")
    a.plot(grid, tot, color="#222222", lw=1.4, label="total")
    a.set_ylabel("PageRank\ncores used")
    a.set_ylim(0, None)
    a.legend(loc="center left", fontsize=8, ncol=3)
ax[-1].set_xlabel("seconds since loadgen start")

ax[-1].set_xlim(*(ZOOM or (-2, end)))
fig.savefig(out, dpi=150)
