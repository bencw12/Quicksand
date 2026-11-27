"""Shared helpers for the memhigh plotters: describe a run's offered load and
how fast Redis's memory grows, from loadgen.log and cg.log in a run dir."""
import re

import numpy as np


def load_info(d):
    """Offered load from loadgen.log: dict(rps, set_pct, trace, scale)."""
    log = open(f"{d}/loadgen.log").read()
    m = re.search(r"replaying trace .*? at (\d+)x: (\d+) requests over ([\d.]+) s \((\d+) rps mean\)"
                  r".*?get (\d+), set (\d+)", log)
    trace = re.search(r"loaded \d+ records from \S*/([^/\s]+?)(?:\.\d+-\d+s)?\.bin", log)
    get, set_ = int(m.group(5)), int(m.group(6))
    return dict(scale=int(m.group(1)), rps=int(m.group(4)), set_pct=100 * set_ / (get + set_),
                trace=trace.group(1) if trace else "trace")


def redis_mem_rate(d, anchor, high=None):
    """Growth rate (MB/s) of box/lc (Redis) from cg.log, fit over the first
    stretch of the run where Redis grows freely: 1 s after loadgen start until
    box first exceeds memory.high (or the end of the samples)."""
    cg = np.loadtxt(f"{d}/cg.log")
    t, box, lc = cg[:, 0] - anchor, cg[:, 1], cg[:, 3]
    end = t[-1]
    if high is not None:
        over = t[(box > high) & (t > 0)]
        if len(over):
            end = over[0]
    m = (t >= 1) & (t <= end - 0.2)
    return np.polyfit(t[m], lc[m], 1)[0]


def describe(d, anchor, high=None):
    i = load_info(d)
    rate = redis_mem_rate(d, anchor, high)
    return (f"{i['rps'] / 1e3:.0f}k req/s ({i['set_pct']:.0f}% SET, Twitter {i['trace']} trace "
            f"replayed at {i['scale']}× speed); Redis memory grows {rate:.0f} MB/s")
