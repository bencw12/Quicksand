#!/bin/bash
# cpu_sampler.sh <ip>... : every 200 ms, print wall-clock us and the CPU
# ticks (utime + stime, 1/CLK_TCK s) used so far by each Nu runtime, found
# by its "-i <ip>" argument. Caladan parks idle kthreads, so the rate of
# ticks is roughly the cores the runtime holds.
pids=()
for ip in "$@"; do
	pid=0
	for p in $(pgrep -x main); do
		tr '\0' ' ' < /proc/$p/cmdline | grep -q -- "-i $ip " && pid=$p
	done
	pids+=($pid)
done
echo "# clk_tck=$(getconf CLK_TCK) ips=$* pids=${pids[*]}"
while true; do
	line="$(($(date +%s%N) / 1000))"
	for pid in "${pids[@]}"; do
		line+=" $(awk '{print $14 + $15}' /proc/$pid/stat 2>/dev/null || echo -1)"
	done
	echo "$line"
	sleep 0.2
done
