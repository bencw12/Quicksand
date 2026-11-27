#!/bin/bash
# Migration experiments: five apps start at loads that hold about half of sr04's cores, then spike for 20 s.
# Each spike schedule runs twice: with CPU-pressure migration to sr05, and without (no destination).
cd "$(dirname "$0")"
B_KV=0.18; B_SILO=0.19; B_SN=0.155
s() { echo "$1:10,$2:20,$1:10"; }   # base, spike
run() {  # name kv1 kv2 silo sn1 sn2 (spike loads)
    local n=$1 args="kv1=$(s $B_KV $2) kv2=$(s $B_KV $3) silo=$(s $B_SILO $4) sn1=$(s $B_SN $5) sn2=$(s $B_SN $6)"
    python3 run.py mig-$n $args --pressure --dest sr05
    python3 run.py nomig-$n $args
}
run diff 0.50 0.36 0.47 0.42 0.53      # every app spikes, by different amounts; each stays under its 8 cores
run same 0.50 0.50 0.50 0.50 0.50      # every app to 50%
run one-kv 1.20 $B_KV $B_SILO $B_SN $B_SN   # only kv1 spikes (past its own 8 cores)
run one-sn $B_KV $B_KV $B_SILO 1.20 $B_SN   # only sn1 spikes
