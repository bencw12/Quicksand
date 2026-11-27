#!/usr/bin/env python3
"""Cores per category from profile.sh reports.

  python3 -I profile_buckets.py <logs/single_...>...

perf's percentages are of on-CPU samples, which include the runtime's
scheduler loop, so each is scaled by the runtime's busy + scheduler cores
over the profiled window (stat_<ip>) to give cores.
"""
import pathlib
import re
import sys

BUCKETS = [
    ("scheduler (idle polling, stealing, parking)",
     r"steal_work|^schedule|thread_ready|thread_yield|softirq_pending|mlx5_qs_have_work|"
     r"update_monitor_cycles|thread_park|__jmp_thread|prioritize_local_rcu|spin_lock|jmp_runtime"),
    ("network stack (TCP, NIC, softirq)",
     r"^_*tcp_|mlx5_|directpath|softirq_run|net_|udp_|ip_|eth_|mbuf"),
    ("RPC, serialization, copies",
     r"RPC|cereal|streambuf|memmove|memcpy|serialize|ArchivePool|Post::Post|IASStream|"
     r"RPCReturner|Promise|move_only_function<void \(\)>::_S_invoke<nu::rpc"),
    ("memory allocation",
     r"SlabAllocator|operator delete|operator new|malloc|free\b|_int_"),
    ("Nu proclet bookkeeping (attach, CPU load, pressure)",
     r"attach_and_disable_migration|CPULoad|PressureHandler|update_sorted_proclets|"
     r"MigrationGuard|ProcletServer::__run_closure|try_run|RCU|rcu"),
    ("app work (timeline and post lookups)",
     r"social_network|apply_on|find_data|GeneralTSUMap|Timeline"),
]


def cores_in_window(run, ip, lo_s, hi_s):
    lat = [list(map(int, l.split())) for l in open(run / "timeseries_999")]
    w0 = lat[0][0] - lat[0][1]
    rows = [list(map(int, l.split())) for l in open(run / f"stat_{ip}")
            if not l.startswith("#") and len(l.split()) == 9]
    sel = [r for r in rows if w0 + lo_s * 1e6 <= r[0] < w0 + hi_s * 1e6]
    a, b = sel[0], sel[-1]
    dt = b[1] - a[1]
    return (b[2] - a[2]) / dt, (b[3] - a[3]) / dt


def symbols(f):
    for l in open(f):
        m = re.match(r"\s*([\d.]+)%\s+\[(.)\]\s+(.*)", l)
        if m:
            yield float(m.group(1)), m.group(2), m.group(3)


for run in map(pathlib.Path, sys.argv[1:]):
    p = dict(kv.split("=", 1) for kv in next(
        l for l in open(run / "events") if " start " in l).split()[2:] if "=" in kv)
    at, dur = next(l for l in open(run / "events") if "profiling from" in l).split()[3::3][:2]
    lo, hi = float(at.lstrip("+")), float(at.lstrip("+")) + float(dur)
    print(f"== {run.name} k={p['k']} dest_k={p.get('dest_k', '-')} "
          f"no_dest={p['no_dest'] or '-'}  window {lo:.0f}-{hi:.0f} s")
    totals = {}
    for f in sorted(run.glob("perf_*.txt")):
        if f.name.endswith(("_dso.txt", "_cg.txt", "_cpu.txt", "_tid.txt", "_tidsym.txt", "_cpusym.txt")):
            continue
        ip = f.name[5:-4]
        busy, sched = cores_in_window(run, ip, lo, hi)
        cpu = busy + sched
        acc = {name: 0.0 for name, _ in BUCKETS}
        acc["kernel"] = 0.0
        listed = 0.0
        for pct, kind, sym in symbols(f):
            listed += pct
            if kind == "k":
                acc["kernel"] += pct
                continue
            for name, rx in BUCKETS:
                if re.search(rx, sym):
                    acc[name] += pct
                    break
            else:
                acc.setdefault("other listed", 0.0)
                acc["other listed"] += pct
        acc["unlisted (<0.2% each)"] = 100 - listed
        print(f"   {ip}: busy {busy:.2f} + sched {sched:.2f} = {cpu:.2f} cores")
        for name, pct in acc.items():
            c = pct / 100 * cpu
            totals[name] = totals.get(name, 0) + c
            print(f"      {name:52s} {pct:5.1f}%  {c:5.2f} cores")
    if len(list(run.glob("perf_*_dso.txt"))) > 1:
        print("   total over machines:")
        for name, c in totals.items():
            print(f"      {name:52s} {c:5.2f} cores")
