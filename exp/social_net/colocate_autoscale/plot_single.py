#!/usr/bin/env python3
"""Timeline of a single.sh run.

  python3 -I plot_single.py <logs/single_...> [<reference logs/single_...>]

Panels, all against seconds into the measured run:
  1. client p99.9 per 100 ms window (10 ms windows faint), offered load
  2. busy and scheduler cores per server runtime (Caladan cycle counters:
     program_cycles running the app's uthreads, sched_cycles in the
     runtime's scheduler loop; the iokernel's cores are not included), the
     busy total over both machines, and the same total for a reference run
     (e.g. the same schedule on one machine)
  3. service shards (compute) present on each server
  4. data shards present on each server
  5. CPU load of the data shards on each server, from Quicksand's own
     per-proclet estimate
  6. each migrated proclet, by kind
Writes <run>/timeline.png.
"""
import pathlib
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

run = pathlib.Path(sys.argv[1])
ref = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else None
SURFACE, INK, INK_2, GRID = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3df"
HOST = {"18.18.1.2": ("sr04", "#2a78d6"), "18.18.1.3": ("sr05", "#d6762a")}
KINDS = "SDMO"

start = next(l for l in open(run / "events") if " start " in l)
p = dict(kv.split("=", 1) for kv in start.split()[2:] if "=" in kv)
steps = [] if p["step_at_s"] == "0" else list(zip(
    map(float, p["step_at_s"].split(",")), map(float, p["step_mops"].split(","))))

lat10 = [list(map(int, l.split())) for l in open(run / "timeseries_999")]
wall0 = lat10[0][0] - lat10[0][1]
rel = lambda wall_us: (wall_us - wall0) / 1e6
f100 = run / "timeseries_999_100ms"
lat100 = [list(map(int, l.split())) for l in open(f100)] if f100.exists() else []
end_s = lat10[-1][1] / 1e6


def rows(f, n):
    out = []
    for l in open(f):
        if l.startswith("#"):
            continue
        r = l.split()
        if len(r) == n:
            out.append(r)
    return out


def core_series(r_dir, ip):
    """(t, busy, sched) per 200 ms sample, t in seconds into r_dir's run."""
    lat = [list(map(int, l.split())) for l in open(r_dir / "timeseries_999")]
    w0 = lat[0][0] - lat[0][1]
    f = r_dir / f"stat_{ip}"
    if not f.exists():
        return []
    r = [list(map(int, x)) for x in rows(f, 9)]
    out = []
    for a, b in zip(r, r[1:]):
        dt = b[1] - a[1]
        out.append(((b[0] - w0) / 1e6, (b[2] - a[2]) / dt, (b[3] - a[3]) / dt))
    return out


def total(series_list, step=0.2):
    """Sum of busy cores over hosts, on a common 200 ms grid."""
    acc = {}
    for s in series_list:
        for t, busy, _ in s:
            k = round(t / step)
            acc[k] = acc.get(k, 0) + busy
    ks = sorted(acc)
    return [k * step for k in ks], [acc[k] for k in ks]


plt.rcParams.update({
    "font.family": "DejaVu Sans", "font.size": 10,
    "axes.edgecolor": GRID, "axes.labelcolor": INK_2,
    "xtick.color": INK_2, "ytick.color": INK_2,
    "axes.spines.top": False, "axes.spines.right": False,
})
fig, axes = plt.subplots(6, 1, sharex=True, figsize=(10, 14),
                         gridspec_kw={"height_ratios": [2, 1.6, 1, 1, 1, 1]})
fig.patch.set_facecolor(SURFACE)
for ax in axes:
    ax.set_facecolor(SURFACE)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    for at, _ in steps:
        ax.axvline(at, color=INK_2, linewidth=1, linestyle=(0, (3, 3)))

# 1. latency and offered load
ax = axes[0]
ax.plot([r[1] / 1e6 for r in lat10], [r[2] for r in lat10], color="#2a78d6",
        linewidth=0.5, alpha=0.25, label="p99.9, 10 ms windows")
if lat100:
    ax.plot([r[1] / 1e6 for r in lat100], [r[2] for r in lat100], color="#2a78d6",
            linewidth=1.5, label="p99.9, 100 ms windows")
ax.set_yscale("log")
ax.set_ylabel("latency (µs)")
ax.legend(frameon=False, loc="upper left")
load = ax.twinx()
xs, ys, cur = [0], [float(p["mops"])], float(p["mops"])
for at, m in steps:
    xs += [at, at]
    ys += [cur, m]
    cur = m
xs.append(end_s)
ys.append(cur)
load.plot(xs, ys, color=INK_2, linewidth=1)
load.set_ylabel("offered MOPS")
load.set_ylim(0, max(ys) * 1.3)
load.spines["top"].set_visible(False)

# 2. cores
ax = axes[1]
series = []
for ip, (host, color) in HOST.items():
    s = core_series(run, ip)
    if not s:
        continue
    series.append(s)
    ax.plot([x[0] for x in s], [x[1] for x in s], color=color, linewidth=1.2,
            label=f"{host} busy")
    ax.plot([x[0] for x in s], [x[2] for x in s], color=color, linewidth=1,
            linestyle=(0, (2, 2)), label=f"{host} scheduler")
tx, ty = total(series)
ax.plot(tx, ty, color=INK, linewidth=1.6, label="busy total, both machines")
ymax = max(ty)
if ref:
    rp = dict(kv.split("=", 1) for kv in next(
        l for l in open(ref / "events") if " start " in l).split()[2:] if "=" in kv)
    rx, ry = total([core_series(ref, ip) for ip in HOST])
    ax.plot(rx, ry, color="#7a3fb0", linewidth=1.6, linestyle=(0, (4, 2)),
            label=f"busy, one machine, k={rp['k']} (reference)")
    ymax = max(ymax, max(ry))
ax.set_ylabel("cores")
ax.set_ylim(0, ymax * 1.25)
ax.legend(frameon=False, loc="upper left", ncol=3, fontsize=8)

# 3, 4, 5. census
for ip, (host, color) in HOST.items():
    f = run / f"census_{ip}"
    if not f.exists():
        continue
    r = rows(f, 13)
    t = [rel(int(x[0])) for x in r]
    axes[2].plot(t, [int(x[1]) for x in r], color=color, linewidth=1.3, label=host)
    axes[3].plot(t, [int(x[4]) for x in r], color=color, linewidth=1.3, label=host)
    axes[4].plot(t, [float(x[6]) for x in r], color=color, linewidth=1.3, label=host)
axes[2].set_ylabel("service shards\n(compute)")
axes[2].legend(frameon=False, loc="upper left", ncol=2)
axes[3].set_ylabel("data shards")
axes[3].set_yscale("symlog", linthresh=10)
axes[4].set_ylabel("data-shard\nCPU load (cores)")

# 6. migrations
ax = axes[5]
for ip, (host, color) in HOST.items():
    f = run / f"srv_{ip}"
    if not f.exists():
        continue
    pts = []
    for l in open(f):
        if " Transmit proclet: kind = " in l:
            fields = l.split()
            kind = l.split("kind = ")[1][0]
            pts.append((rel(int(fields[0])), KINDS.index(kind) if kind in KINDS else 3))
    if pts:
        ax.scatter([x for x, _ in pts], [y for _, y in pts], s=10, color=color,
                   label=f"from {host} ({len(pts)})")
ax.set_yticks(range(4), ["service", "data", "mapping", "other"])
ax.set_ylim(-0.5, 3.5)
ax.set_ylabel("migrated")
ax.legend(frameon=False, loc="upper left", ncol=2)
ax.set_xlabel(f"seconds into the run ({run.name})")
ax.set_xlim(0, end_s)

fig.suptitle(f"Quicksand SocialNetwork, k={p['k']}, main on {p['main_host']}",
             color=INK, fontsize=12, x=0.07, ha="left")
fig.tight_layout(rect=(0, 0, 1, 0.97))
out = run / "timeline.png"
fig.savefig(out, dpi=150, facecolor=SURFACE)
print(out)
