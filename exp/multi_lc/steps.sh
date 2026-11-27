#!/bin/bash
# Steps 2-4 of the multi-LC plan (see run.py). Run on sr04.
cd "$(dirname "$0")"
S=0.1:10,0.5:10,0.8:10,0.1:10
for a in kv1 silo sn1; do python3 run.py solo-$a $a=$S; done
python3 run.py all-10 kv1=0.1:30 kv2=0.1:30 silo=0.1:30 sn1=0.1:30 sn2=0.1:30
# Same 10 -> 50 -> 80 -> 10 pattern, shifted by 10 s per application.
python3 run.py all-staggered \
  kv1=0.1:10,0.5:10,0.8:10,0.1:40 \
  kv2=0.1:20,0.5:10,0.8:10,0.1:30 \
  silo=0.1:30,0.5:10,0.8:10,0.1:20 \
  sn1=0.1:40,0.5:10,0.8:10,0.1:10 \
  sn2=0.1:50,0.5:10,0.8:10
# Extra: every application steps at the same moment (80% of all five needs more cores than sr04 has).
python3 run.py all-together kv1=$S kv2=$S silo=$S sn1=$S sn2=$S
