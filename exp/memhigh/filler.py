#!/usr/bin/env python3
"""filler.py MB READY_FILE: hold MB of touched, locked anonymous memory until
killed (fine-grained ballast for mfill.sh). Never an OOM victim."""
import ctypes, mmap, signal, sys

open("/proc/self/oom_score_adj", "w").write("-1000")
mb = int(sys.argv[1])
if mb > 0:
    m = mmap.mmap(-1, mb << 20, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS | getattr(mmap, "MAP_POPULATE", 0x8000))
    ctypes.CDLL(None).mlockall(1)  # MCL_CURRENT
open(sys.argv[2], "w").write("ready\n")
signal.pause()
