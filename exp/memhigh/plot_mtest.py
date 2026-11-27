#!/usr/bin/env python3
"""plot_mtest.py RUN_DIR OUT.png [BASELINE_DIR] [BIN_MS=100]: timeline of an mtest.sh run.

Panels (shared x = seconds since loadgen's run start):
  1. Redis p50 / p99 latency per BIN_MS bin (by scheduled send time, log scale).
     With BASELINE_DIR (a baseline.sh run: same replay, Redis alone, no memory
     limit), its p99 is overlaid and its Redis dict-rehash windows are shaded.
  2. box / box/be / box/lc memory with memory.high and the low mark.
Violet bands mark Nu proclet transfers (start..end, from the source log).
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
BIN = float(sys.argv[4]) / 1e3 if len(sys.argv) > 4 else 0.1
HIGH = float(open(f"{D}/high_mb").read())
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
    """Return (anchor_s, x bin centers, p50, p99) from a loadgen raw file (v1/v2)."""
    raw = open(f"{d}/raw.bin", "rb").read()
    dt = {1: np.dtype([("send_us", "<u4"), ("lat_ns", "<u4"), ("kind", "u1"), ("pad", "u1", 3)]),
          2: np.dtype([("send_us", "<u4"), ("kind", "u1"), ("pad", "u1", 3), ("lat_ns", "<u8")])}
    rec = np.frombuffer(raw[64:], dtype=dt[int(np.frombuffer(raw[8:12], "<u4")[0])])
    anchor = np.frombuffer(raw[16:24], "<u8")[0] / 1e9
    t = rec["send_us"] / 1e6
    lat_ms = rec["lat_ns"] / 1e6
    nb = int(np.ceil(t.max() / bin_s)) + 1
    b = (t / bin_s).astype(int)
    order = np.argsort(b, kind="stable")
    groups = np.split(lat_ms[order], np.searchsorted(b[order], np.arange(1, nb)))
    pct = lambda q: np.array([np.percentile(g, q) if len(g) else np.nan for g in groups])
    return anchor, (np.arange(nb) + 0.5) * bin_s, pct(50), pct(99)


anchor, xs, p50, p99 = load_raw(D, BIN)
nb = xs[-1] + BIN / 2
cg = np.loadtxt(f"{D}/cg.log")  # unix_s box be lc high_events
ct = cg[:, 0] - anchor
grow = open(f"{D}/grow", errors="replace").read()
SCALE = re.search(r"at (\d+)x:", open(f"{D}/loadgen.log").read()).group(1)
# Each "Transmit proclet" line is logged when that proclet's transfer ends;
# time_us is how long the transfer took, so the window is [end - time_us, end].
xfer = [((int(e) - int(d)) / 1e6 - anchor, int(e) / 1e6 - anchor)
        for e, d in re.findall(r"^(\d+) Transmit proclet:.*time_us = (\d+)", grow, re.M)]
mig = [s for s, _ in xfer]
over = ct[cg[:, 1] > HIGH]
throttle_at = over[over >= 0][0] if (over >= 0).any() else None

fig, ax = plt.subplots(2, 1, figsize=(9.5, 6.6), sharex=True, constrained_layout=True,
                       gridspec_kw={"height_ratios": [1.1, 1]})
a = ax[0]
if BASE:
    b_anchor, bxs, _, bp99 = load_raw(BASE, BIN)
    hs = np.loadtxt(f"{BASE}/htstats.log")  # unix_s keys rehashing table_size
    ht, rh = hs[:, 0] - b_anchor, hs[:, 2] > 0
    edges = np.flatnonzero(np.diff(np.r_[0, rh.astype(int), 0]))
    for i, (s, e) in enumerate(zip(edges[::2], edges[1::2])):
        a.axvspan(ht[s], ht[min(e, len(ht) - 1)], color=GRAY, alpha=0.13, lw=0,
                  label="Redis dict rehash (baseline run)" if i == 0 else None)
    a.plot(bxs, bp99, color=GRAY, lw=1.2, ls=(0, (4, 2)), label="p99, Redis alone (no BE, no limit)")
for i, (s0, e0) in enumerate(xfer):
    a.axvspan(s0, e0, color=VIOLET, alpha=0.6, lw=0.8, ec=VIOLET,
              label="Nu migrates 1 proclet → sr02" if i == 0 else None)
if throttle_at is not None:
    a.axvline(throttle_at, color=INK2, lw=1, ls=(0, (1, 2)), label="box > memory.high")
a.plot(xs, p99, color=ORANGE, lw=1.4, label="p99, with BE + migration")
a.plot(xs, p50, color=BLUE, lw=1.4, label="p50, with BE + migration")
a.set_yscale("log")
a.set_ylabel(f"Redis latency (ms, log), {BIN*1e3:.0f} ms bins")
_ev = open(f"{D}/events").read()
_pm = re.search(r"pr_mode=(\S+)", _ev)
BE_NAME = f"PageRank {_pm.group(1)}" if _pm else "Nu grower"
a.set_title(f"Redis + {BE_NAME} sharing one cgroup, memory.high {HIGH:.0f} MB; Nu migrates when "
            f"headroom < {LOW:.0f} MB\nLoad: {describe(D, anchor, HIGH)}", loc="left")
a.legend(loc="upper left", ncol=2, fontsize=7.5)
a.set_ylim(top=max(np.nanmax(p99), 10) * 30)

a = ax[1]
for s0, e0 in xfer:
    a.axvspan(s0, e0, color=VIOLET, alpha=0.6, lw=0.8, ec=VIOLET)
if throttle_at is not None:
    a.axvline(throttle_at, color=INK2, lw=1, ls=(0, (1, 2)))
a.plot(ct, cg[:, 1], color=INK, lw=1.6, label="box total")
a.plot(ct, cg[:, 2], color=AQUA, label=f"box/be ({BE_NAME})")
a.plot(ct, cg[:, 3], color=ORANGE, label="box/lc (Redis)")
lines = ([(HIGH, f"memory.high {HIGH:.0f} MB", 25, "bottom"),
          (HIGH - LOW, f"Nu trigger: high − low mark {HIGH - LOW:.0f} MB", -25, "top")] if LOW > 0
         else [(HIGH, f"memory.high {HIGH:.0f} MB = Nu trigger (low mark 0)", 25, "bottom")])
for y, txt, dy, va in lines:
    a.axhline(y, color=INK2, lw=1, ls=(0, (1, 2)))
    a.text(nb - 0.5, y + dy, txt, color=INK2, fontsize=8, ha="right", va=va)
a.set_ylabel("memory (MB)")
a.set_ylim(0, HIGH * 1.18)
a.set_xlabel("seconds since loadgen start")
a.legend(loc="lower left", fontsize=8, ncol=3)

ax[-1].set_xlim(-2, nb)
fig.savefig(out, dpi=150)
