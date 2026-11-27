#!/usr/bin/env python3
"""plot_pstest.py RUN_DIR OUT.png [LOW_MB]: box memory vs memory.high / low mark,
and Nu's detected pressure (mem_mbs to release) from a pstest.sh run."""
import sys, re
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
D, out = sys.argv[1], sys.argv[2]
LOW = float(sys.argv[3]) if len(sys.argv) > 3 else 256
HIGH = float(open(f"{D}/high_mb").read())
SURF, INK, INK2, GRID, S1, S2, S3 = "#fcfcfb", "#1a1a19", "#52514e", "#e4e3df", "#2a78d6", "#eb6834", "#1baf7a"
plt.rcParams.update({"figure.facecolor": SURF, "axes.facecolor": SURF, "axes.edgecolor": GRID,
    "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2, "axes.grid": True,
    "grid.color": GRID, "grid.linewidth": 0.6, "axes.spines.top": False, "axes.spines.right": False,
    "font.size": 9, "axes.titlesize": 10, "axes.titlecolor": INK, "legend.frameon": False, "lines.linewidth": 2})
cg = np.loadtxt(f"{D}/cg.log")
det = np.array([(int(a) / 1e6, int(b)) for a, b in
                re.findall(r"^(\d+) Detect pressure = \{ \.mem_mbs = (\d+)", open(f"{D}/grow").read(), re.M)])
t0 = cg[0, 0]
fig, ax = plt.subplots(2, 1, figsize=(9, 5.6), sharex=True, constrained_layout=True)
a = ax[0]
a.plot(cg[:, 0] - t0, cg[:, 1], color=S1, label="box (total)")
a.plot(cg[:, 0] - t0, cg[:, 2], color=S3, label="box/be (Nu grower)")
a.plot(cg[:, 0] - t0, cg[:, 3], color=S2, label="box/lc (Redis, idle)")
for y, txt in ((HIGH, f"memory.high = {HIGH:.0f} MB"), (HIGH - LOW, f"high − low mark = {HIGH - LOW:.0f} MB")):
    a.axhline(y, color=INK2, lw=1, ls=(0, (4, 3)))
    a.text(a.get_xlim()[1] if False else (cg[-1, 0] - t0), y + 25, txt, color=INK2, fontsize=8, ha="right")
if len(det):
    a.axvline(det[0, 0] - t0, color=INK2, lw=1)
    a.text(det[0, 0] - t0 - 0.3, 200, ha="right", s= "first Nu\n'Detect pressure'", color=INK2, fontsize=8)
a.set_ylabel("memory (MB)"); a.set_ylim(0, HIGH * 1.12); a.legend(loc="center left")
a.set_title(f"Pressure detection, single Nu app, no migration target — low mark {LOW:.0f} MB", loc="left")
a = ax[1]
a.plot(cg[:, 0] - t0, np.maximum(0, LOW - (HIGH - cg[:, 1])), color=INK2, lw=1, ls=(0, (4, 3)),
       label="expected: low mark − (high − box)")
if len(det):
    a.plot(det[:, 0] - t0, det[:, 1], ".", color=S2, ms=3, label="Nu 'Detect pressure' mem_mbs")
a.set_ylabel("to release (MB)"); a.set_xlabel("elapsed (s)"); a.set_ylim(bottom=0); a.legend(loc="upper left")
fig.savefig(out, dpi=150)
