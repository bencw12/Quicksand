#!/usr/bin/env python3
"""Colocated autoscaling run: both apps on one wall-clock axis.

  python3 -I plot.py <logs/run_...>

Top: p99.9 per 10 ms window for app A (load steps) and app B (constant).
Middle: cores each runtime used on sr04 and sr05 (CPU ticks per 200 ms).
Bottom: proclets each app migrated per pressure round, on sr04.
x = seconds since the step in A's load.
"""
import pathlib
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

run = pathlib.Path(sys.argv[1])
start = next(l for l in open(run / "events") if " start " in l)
params = dict(kv.split("=") for kv in start.split()[2:] if "=" in kv and kv.split("=")[1])
step_at = float(params["a_step_at_s"])

SURFACE, INK, INK_2, GRID = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3df"
A, B = "#2a78d6", "#d6762a"


def lat(name):
    rows = [list(map(int, l.split())) for l in open(run / name)]
    return rows


a, b = lat("a_timeseries_999"), lat("b_timeseries_999")
# Step time on the wall clock: A's first window plus the step offset.
t_step = (a[0][0] - a[0][1]) / 1e6 + step_at
rel = lambda us: us / 1e6 - t_step


def cores(name):
    rows = [list(map(int, l.split())) for l in open(run / name) if not l.startswith("#")]
    rows = [r for r in rows if len(r) == 3 and min(r[1:]) >= 0]
    out = []
    for p, c in zip(rows, rows[1:]):
        dt = (c[0] - p[0]) / 1e6
        out.append((rel(c[0]), (c[1] - p[1]) / 100 / dt, (c[2] - p[2]) / 100 / dt))
    return out


def migrations(name):
    out = []
    for l in open(run / name):
        f = l.split()
        if len(f) > 2 and f[1] == "Migrate":
            out.append((rel(int(f[0])), int(f[2])))
    return out


plt.rcParams.update({
    "font.family": "DejaVu Sans", "font.size": 10,
    "axes.edgecolor": GRID, "axes.labelcolor": INK_2,
    "xtick.color": INK_2, "ytick.color": INK_2,
    "axes.spines.top": False, "axes.spines.right": False,
})
fig, axes = plt.subplots(4, 1, sharex=True, figsize=(10, 10),
                         gridspec_kw={"height_ratios": [2, 1.2, 1.2, 1]})
fig.patch.set_facecolor(SURFACE)
for ax in axes:
    ax.set_facecolor(SURFACE)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    ax.axvline(0, color=INK_2, linewidth=1, linestyle=(0, (3, 3)))

ax = axes[0]
ax.plot([rel(r[0]) for r in a], [r[2] for r in a], color=A, linewidth=1,
        label=f"A ({params['a_mops']} → {params['a_step_mops']} MOPS)")
ax.plot([rel(r[0]) for r in b], [r[2] for r in b], color=B, linewidth=1,
        label=f"B ({params['b_mops']} MOPS)")
ax.set_yscale("log")
ax.set_ylabel("p99.9 latency (µs)")
ax.legend(frameon=False, loc="upper left")

for ax, host in ((axes[1], "sr04"), (axes[2], "sr05")):
    f = run / f"cpu_{host}"
    if f.exists():
        c = cores(f.name)
        ax.plot([x[0] for x in c], [x[1] for x in c], color=A, linewidth=1.2, label="A")
        ax.plot([x[0] for x in c], [x[2] for x in c], color=B, linewidth=1.2, label="B")
    ax.set_ylabel(f"{host} cores")
    ax.set_ylim(0, 27)
axes[1].axhline(26, color=INK_2, linewidth=0.8, linestyle=(0, (1, 2)))
axes[1].legend(frameon=False, loc="upper left", ncol=2)

ax = axes[3]
for name, color, label in (("main_a", A, "A"), ("main_b", B, "B")):
    m = migrations(name)
    if m:
        ax.scatter([x[0] for x in m], [x[1] for x in m], s=8, color=color, label=label)
ax.set_ylabel("migrated per round")
ax.set_xlabel(f"seconds since A's load step ({run.name})")
ax.set_xlim(rel(a[0][0]), rel(a[-1][0]))

fig.suptitle("Two Quicksand SocialNetwork apps on sr04, sr05 empty at start",
             color=INK, fontsize=12, x=0.07, ha="left")
fig.tight_layout(rect=(0, 0, 1, 0.97))
out = run / "colocate.png"
fig.savefig(out, dpi=150, facecolor=SURFACE)
print(out)
