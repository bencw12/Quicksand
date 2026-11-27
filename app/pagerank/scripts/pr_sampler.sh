#!/bin/bash
# pr_sampler.sh <out>: every 0.25 s, "unix_time pid comm cpu_ticks rss_kb" for pagerank and iokerneld.
while true; do
	for p in $(pgrep -x 'pagerank|iokerneld'); do
		echo "$(date +%s.%N) $p $(cat /proc/$p/comm 2>/dev/null) $(awk '{print $14+$15}' /proc/$p/stat 2>/dev/null) $(awk '/VmRSS/{print $2}' /proc/$p/status 2>/dev/null)"
	done
	sleep 0.25
done > "$1"
