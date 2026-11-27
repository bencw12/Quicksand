#!/usr/bin/env python3
"""plot.py TAG [TAG ...]: latency over time for every application of a run (logs/TAG/plot.png).

One column per application, three rows sharing the time axis:
  latency   p50 / p99 / p99.9 per 100 ms window, log scale
  load      offered (schedule) and, where the client reports it, achieved; percent of capacity
  cores     cores the server runtime used on sr04
"""
import csv, json, os, sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter

HERE = os.path.dirname(os.path.abspath(__file__))
SURFACE, INK, MUTED, GRID = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3df"
# Percentiles are ordered, so one hue, light to dark.
PCT = [("p50_us", "p50", "#86b6ef"), ("p99_us", "p99", "#2a78d6"), ("p999_us", "p99.9", "#104281")]
OFFERED, ACHIEVED, CORES, BUSY = "#8a8985", "#2a78d6", "#2a78d6", "#b9d3f3"


def fmt_us(v, _):
    if v >= 1e6:
        return f"{v / 1e6:g} s"
    if v >= 1e3:
        return f"{v / 1e3:g} ms"
    return f"{v:g} µs"


def stat_cores(path):
    """(unix_us, cores held, cores busy) per interval from a CALADAN_STAT_LOG file.

    held = time the runtime's kthreads were awake (running application code or in the scheduler
    loop: polling, stealing, spinning before parking); busy = time running application threads."""
    rows = []
    try:
        for line in open(path):
            if not line.startswith("#"):
                f = line.split()
                if len(f) >= 4:
                    rows.append([int(x) for x in f[:4]])
    except OSError:
        return []
    out = []
    for a, b in zip(rows, rows[1:]):
        dt = b[1] - a[1]
        if dt > 0:
            out.append((b[0], (b[2] - a[2] + b[3] - a[3]) / dt, (b[2] - a[2]) / dt))
    return out


def load(tag):
    d = f"{HERE}/logs/{tag}"
    meta = json.load(open(d + "/meta.json"))
    apps = {}
    for name, a in meta["apps"].items():
        rows = list(csv.DictReader(open(f"{d}/{name}/series.csv")))
        apps[name] = dict(a, rows=rows, start=int(rows[0]["unix_us"]) - float(rows[0]["t_s"]) * 1e6)
    cpu = list(csv.DictReader(open(d + "/cpu.csv")))
    return d, meta, apps, cpu


def plot(tag):
    d, meta, apps, cpu = load(tag)
    t0 = min(a["start"] for a in apps.values())
    dur = max(sum(s for _, s in a["steps"]) for a in apps.values())
    n = len(apps)
    dest = meta.get("dest")
    nrows = 4 if dest else 3
    kmax = max(meta["k"], meta.get("kd") or 0)
    plt.rcParams.update({"font.size": 9, "font.family": "DejaVu Sans", "axes.edgecolor": GRID, "axes.labelcolor": MUTED,
                         "xtick.color": MUTED, "ytick.color": MUTED, "text.color": INK, "axes.titlesize": 10})
    fig, axs = plt.subplots(nrows, n, figsize=(max(7.0, 3.5 * n), 6.4 + 1.5 * (nrows - 3)), sharex=True, squeeze=False,
                            gridspec_kw={"height_ratios": [3] + [1.3] * (nrows - 1)}, facecolor=SURFACE)
    lat_hi = max(float(r[k]) for a in apps.values() for r in a["rows"] for k, _, _ in PCT)
    lat_lo = min(float(r["p50_us"]) for a in apps.values() for r in a["rows"] if float(r["p50_us"]) > 0)
    for j, (name, a) in enumerate(apps.items()):
        cap = meta["capacity"][a["kind"]]
        x = [(int(r["unix_us"]) - t0) / 1e6 for r in a["rows"]]
        ax = axs[0][j]
        for key, label, color in PCT:
            ax.plot(x, [max(float(r[key]), 0.1) for r in a["rows"]], color=color, lw=1.4, label=label)
        ax.set_yscale("log")
        ax.set_ylim(lat_lo * 0.7, max(lat_hi * 6, lat_lo * 40))
        ax.yaxis.set_major_formatter(FuncFormatter(fmt_us))
        ax.set_title(f"{name}  (100% = {cap / 1e6:g} M req/s)", loc="left", color=INK)
        if j == 0:
            ax.set_ylabel("latency per 100 ms")
            ax.legend(frameon=False, loc="upper left", ncol=3, handlelength=1.2, columnspacing=1)
        # load, percent of capacity
        ax = axs[1][j]
        sx, sy, t = [], [], (a["start"] - t0) / 1e6
        for rate, secs in a["steps"]:
            sx += [t, t + secs]
            sy += [100 * rate / cap] * 2
            t += secs
        ax.plot(sx, sy, color=OFFERED, lw=1.4, label="offered")
        if a["rows"][0].get("replies"):
            ax.plot(x, [100 * float(r["replies"]) * 10 / cap for r in a["rows"]], color=ACHIEVED, lw=1.2, label="achieved")
        top = max(100, max(sy))
        ax.set_ylim(0, top * 1.05)
        ax.set_yticks([0, 50, 100] if top <= 100 else [0, 50, 100, round(top)])
        if j == 0:
            ax.set_ylabel("load, % of capacity")
            ax.legend(frameon=False, loc="upper left", ncol=2, handlelength=1.2)
        # cores
        for row, host, f in [(2, "sr04", "stat.log")] + ([(3, dest, "dest_stat.log")] if dest else []):
            ax = axs[row][j]
            st = stat_cores(f"{d}/{name}/{f}")
            if st:
                cx = [(u - t0) / 1e6 for u, _, _ in st]
                ax.fill_between(cx, [b for _, _, b in st], color=BUSY, lw=0, label="running requests")
                ax.plot(cx, [h for _, h, _ in st], color=CORES, lw=1.2, label="held")
            elif row == 2:
                cx = [(int(r["unix_us"]) - t0) / 1e6 for r in cpu]
                ax.plot(cx, [float(r[name]) for r in cpu], color=CORES, lw=1.2, label="held")
            ax.set_ylim(0, kmax + 0.5)
            ax.set_yticks([0, kmax // 2, kmax])
            if j == 0:
                ax.set_ylabel(f"cores on {host}")
                ax.legend(frameon=False, loc="upper left", ncol=2, handlelength=1.2)
        axs[nrows - 1][j].set_xlabel("time (s)")
    for ax in axs.flat:
        ax.set_facecolor(SURFACE)
        ax.grid(True, color=GRID, lw=0.6)
        ax.set_axisbelow(True)
        ax.set_xlim(0, dur)
        ax.tick_params(length=0)
        for s in ("top", "right"):
            ax.spines[s].set_visible(False)
    if n > 1:  # total cores used by all servers, as text: it is the number the machine constrains
        tot = [sum(float(r[k]) for k in apps) for r in cpu if 0 <= (int(r["unix_us"]) - t0) / 1e6 <= dur]
        fig.text(0.995, 0.005, f"all servers together: peak {max(tot):.1f} cores, mean {sum(tot) / len(tot):.1f}",
                 ha="right", va="bottom", color=MUTED, fontsize=8)
    fig.suptitle(f"{tag}: {n} application{'s' if n > 1 else ''} on sr04, {meta['k']} kthreads max each "
                 f"({meta['g']} guaranteed), clients on sr02" + (f", CPU-pressure migration to {dest}" if dest else ""), x=0.01, ha="left", fontsize=11)
    fig.tight_layout(rect=(0, 0.015, 1, 0.97))
    out = f"{d}/plot.png"
    fig.savefig(out, dpi=130, facecolor=SURFACE)
    plt.close(fig)
    print(out)


if __name__ == "__main__":
    for t in sys.argv[1:]:
        plot(t)
