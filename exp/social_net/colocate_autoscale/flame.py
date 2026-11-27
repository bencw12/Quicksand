#!/usr/bin/env python3
"""Folded stacks and a flame graph from profile.sh's perf data.

  python3 -I flame.py <out_prefix> <title> <logs/single_...>...

Runs perf script on each perf_<ip>.data, with the machine as the root frame.
LBR call chains cross uthread switches, so each stack is cut at the first
frame leaving the current uthread (schedule, thread_exit, ...): frames past
that belong to whatever ran earlier on the kthread.
"""
import glob
import pathlib
import re
import subprocess
import sys

CUT = re.compile(r"^(schedule|thread_exit|thread_finish_exit|thread_yield|"
                 r"thread_park|__jmp_|nu::Thread::trampoline)")
NAMES = {"18.18.1.2": "sr04", "18.18.1.3": "sr05"}
PERF = sorted(glob.glob("/usr/lib/linux-tools/*/perf"))[-1]
FG = pathlib.Path.home() / "git/FlameGraph/flamegraph.pl"


def clean(sym):
    sym = re.sub(r" \[clone [^\]]*\]", "", sym)
    sym = sym.replace("std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >", "std::string")
    return sym.replace(";", ":")[:200]


def stacks(data):
    out = subprocess.run([PERF, "script", "-i", str(data), "-F", "ip,sym", "--max-stack", "64"],
                         capture_output=True, text=True, errors="replace").stdout
    for block in out.split("\n\n"):
        frames = []
        for l in block.splitlines():
            m = re.match(r"\s*[0-9a-f]+ (.*)", l)
            if m:
                frames.append(clean(m.group(1)))
        if not frames:
            continue
        # frames are leaf first; keep the leaf's uthread segment
        kept = []
        for i, f in enumerate(frames):
            kept.append(f)
            if i and CUT.match(f):
                break
        yield kept[::-1]


prefix, title, runs = sys.argv[1], sys.argv[2], sys.argv[3:]
folded = {}
for run in map(pathlib.Path, runs):
    for data in sorted(run.glob("perf_*.data")):
        host = NAMES[data.stem[5:]]
        for s in stacks(data):
            k = ";".join([host] + s)
            folded[k] = folded.get(k, 0) + 1
pathlib.Path(prefix + ".folded").write_text("".join(f"{k} {v}\n" for k, v in folded.items()))
svg = subprocess.run(["perl", str(FG), "--title", title, "--width", "1600", "--minwidth", "0.2",
                      prefix + ".folded"], capture_output=True, text=True)
pathlib.Path(prefix + ".svg").write_text(svg.stdout)
print(prefix + ".svg", sum(folded.values()), "samples")
