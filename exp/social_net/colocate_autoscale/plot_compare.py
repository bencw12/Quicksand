#!/usr/bin/env python3
"""Overlay several single.sh runs.

  python3 -I plot_compare.py <out.png> <label>=<logs/single_...> ...

Panels against seconds into the run: client p99.9 per 100 ms window, busy
cores summed over both machines, and proclets migrated so far, annotated with
the bytes those proclets transmitted (the "size" of each Transmit proclet line).
"""
import pathlib
import os
import re
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

SURFACE, INK, INK_2, GRID = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3df"
COLORS = ["#2a78d6", "#d6762a", "#3a9a5b", "#7a3fb0", "#b0413e"]
out = sys.argv[1]
runs = [(a.split("=", 1)[0], pathlib.Path(a.split("=", 1)[1])) for a in sys.argv[2:]]

plt.rcParams.update({
    "font.family": "DejaVu Sans", "font.size": 10,
    "axes.edgecolor": GRID, "axes.labelcolor": INK_2,
    "xtick.color": INK_2, "ytick.color": INK_2,
    "axes.spines.top": False, "axes.spines.right": False,
})
fig, axes = plt.subplots(3, 1, sharex=True, figsize=(10, 9),
                         gridspec_kw={"height_ratios": [2, 1.4, 1.2]})
fig.patch.set_facecolor(SURFACE)
for ax in axes:
    ax.set_facecolor(SURFACE)
    ax.grid(axis="y", color=GRID, linewidth=0.8)

end_s = 0
moved_notes = []
for (label, run), color in zip(runs, COLORS):
    lat10 = [list(map(int, l.split())) for l in open(run / "timeseries_999")]
    w0 = lat10[0][0] - lat10[0][1]
    end_s = max(end_s, lat10[-1][1] / 1e6)
    lat = [list(map(int, l.split())) for l in open(run / "timeseries_999_100ms")]
    axes[0].plot([r[1] / 1e6 for r in lat], [r[2] for r in lat], color=color,
                 linewidth=1.3, label=label)

    acc = {}
    for ip in ("18.18.1.2", "18.18.1.3"):
        f = run / f"stat_{ip}"
        if not f.exists():
            continue
        r = [list(map(int, l.split())) for l in open(f)
             if not l.startswith("#") and len(l.split()) == 9]
        for a, b in zip(r, r[1:]):
            k = round((b[0] - w0) / 1e6 / 0.2)
            acc[k] = acc.get(k, 0) + (b[2] - a[2]) / (b[1] - a[1])
    ks = sorted(acc)
    axes[1].plot([k * 0.2 for k in ks], [acc[k] for k in ks], color=color, linewidth=1.3)

    tx = [l for l in open(run / "srv_18.18.1.2", errors="replace")
          if " Transmit proclet: " in l]
    ts = [(int(l.split()[0]) - w0) / 1e6 for l in tx]
    # Moves between go and the client's time zero aren't migration under load.
    during = [(t, l) for t, l in zip(ts, tx) if t >= 0]
    moved = sum(int(re.search(r"size = (\d+)", l).group(1)) for _, l in during)
    span = f" in {during[-1][0] - during[0][0]:.1f} s" if during else ""
    pre = len(tx) - len(during)
    pre_note = f" (+{pre} before client start)" if pre else ""
    moved_notes.append((f"{label}: {moved / 2**30:.2f} GB, {len(during)} proclets{span}{pre_note}", color))
    if ts:
        axes[2].step([0] + ts + [end_s], [0] + list(range(1, len(ts) + 1)) + [len(ts)],
                     where="post", color=color, linewidth=1.3)

axes[0].set_yscale("log")
axes[0].set_ylabel("p99.9 latency (µs),\n100 ms windows")
axes[0].legend(frameon=False, loc="upper right", fontsize=9)
axes[1].set_ylabel("busy cores,\nboth machines")
# both machines hold at most 4 + 3 + 22 kthreads; a first-sample glitch can't
axes[1].set_ylim(0, float(os.environ.get("CORES_MAX", 30)))
axes[2].set_ylabel("proclets migrated\nso far")
axes[2].set_xlabel(os.environ.get("XLABEL", "seconds into the run (load steps 0.2 → 0.9 MOPS at 15 s)"))
axes[2].set_xlim(0, end_s)
for i, (note, color) in enumerate(moved_notes):
    axes[2].text(0.01, 0.92 - i * 0.14, note, transform=axes[2].transAxes,
                 color=color, fontsize=9, va="top")
for ax in axes:
    for x in os.environ.get("STEPS", "15").split(","):
        ax.axvline(float(x), color=INK_2, linewidth=1, linestyle=(0, (3, 3)))
fig.suptitle(os.environ.get("TITLE", "Read-only SocialNetwork: sr04 at 4 kthreads, sr05 at 22, by migration threads"),
             color=INK, fontsize=12, x=0.07, ha="left")
fig.tight_layout(rect=(0, 0, 1, 0.97))
fig.savefig(out, dpi=150, facecolor=SURFACE)
print(out)
