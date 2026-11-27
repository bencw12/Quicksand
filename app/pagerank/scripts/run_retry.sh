#!/bin/bash
# run_retry.sh <run.sh args>: rerun up to 3 times until the main log has DONE
# (startup sometimes fails to dial the controller or bring up an iokernel).
R=/home/bcwh/git/Quicksand/app/pagerank/results/runs
for a in 1 2 3; do
	out=$($(dirname $0)/run.sh "$@" 2>&1)
	d=$(echo "$out" | sed -n 's/^out: //p')
	if [ -n "$d" ] && grep -q DONE $d/main 2>/dev/null; then echo "$out"; exit 0; fi
	echo "attempt $a failed (${d:-no dir})" >&2
	sleep 3
done
exit 1
