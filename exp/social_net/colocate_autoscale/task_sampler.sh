#!/bin/bash
# task_sampler.sh <ip> : every 100 ms, print wall-clock us and, for every
# thread of the Nu runtime started with "-i <ip>", tid:ticks:cpu (utime +
# stime in 1/CLK_TCK s, and the CPU it last ran on).
ip=$1
pid=0
for p in $(pgrep -x main); do
	tr '\0' ' ' < /proc/$p/cmdline | grep -q -- "-i $ip " && pid=$p
done
echo "# clk_tck=$(getconf CLK_TCK) ip=$ip pid=$pid"
while [ -d /proc/$pid ]; do
	line="$(($(date +%s%N) / 1000))"
	for t in /proc/$pid/task/*; do
		line+=" $(awk '{print $1 ":" $14 + $15 ":" $39}' $t/stat 2>/dev/null)"
	done
	echo "$line"
	sleep 0.1
done
