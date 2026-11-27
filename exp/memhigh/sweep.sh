#!/bin/bash
# sweep.sh "IOTHREADS..." "SCALES..." [RUN_S=20]
# Redis-alone capacity sweep: for each io-threads setting and trace time-scale,
# a fresh native Redis in box/lc (pinned to cores 24-25, memory.high=max, no Nu
# grower) replays cluster12 [0, SCALE*RUN_S) s compressed into RUN_S seconds.
# Logs to logs/sweep-<stamp>/io<N>-x<SCALE>/; summary table in summary.txt.
# CPU layout on sr04 (HT siblings are i and i+28; never use a sibling of a busy core):
#   0-23 Nu iokerneld/runtimes (28-51 idle), 24-25 Redis (52-53 idle),
#   26 monitors/samplers (54 idle), 27/55 spare.
set -u
REDIS_CPUS=24,25; MON_CPU=26
IOS=${1:-"1 4"}; SCALES=${2:-"10 20 30 40"}; RUN_S=${3:-20}
CG=/sys/fs/cgroup/box
RB=/home/bcwh/sn-junction/rootfs/redis/usr/local/bin
TOP=/home/bcwh/git/Quicksand/exp/memhigh/logs/sweep-$(date +%Y%m%d-%H%M%S); mkdir -p $TOP
RAWDIR=/home/bcwh/lg-trace/raw-sweep

for io in $IOS; do for sc in $SCALES; do
	OUT=$TOP/io$io-x$sc; mkdir -p $OUT
	echo max | sudo tee $CG/memory.high > /dev/null
	sudo pkill -9 -x redis-server
	timeout 30 bash -c 'while pgrep -x redis-server > /dev/null; do sleep 0.2; done'
	sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; exec sudo -u $USER setsid -f taskset -c $REDIS_CPUS \
	  $RB/redis-server --port 6379 --bind 192.10.10.104 --protected-mode no --save '' \
	  --appendonly no --io-threads $io --io-threads-do-reads yes --logfile $OUT/redis.log" \
	  > /dev/null 2>&1 < /dev/null
	sleep 1
	echo max > $OUT/high_mb
	( while true; do echo "$(date +%s.%N) $(( $(cat $CG/memory.current)>>20 )) 0 $(( $(cat $CG/lc/memory.current)>>20 )) 0"; sleep 0.05; done ) > $OUT/cg.log &
	MON=$!; taskset -pc $MON_CPU $MON > /dev/null
	ssh -n sr05 "cd ~/lg-trace && sed -e 's/^duration:.*/duration: $RUN_S/' \
	  -e 's/replay-end-sec:.*/replay-end-sec: $((sc * RUN_S))/' -e 's/time-scale:.*/time-scale: $sc/' \
	  -e 's#raw-samples-dir:.*#raw-samples-dir: $RAWDIR#' mtest.yaml > sweep.yaml && \
	  sudo rm -rf $RAWDIR && sudo ./loadgen sweep.yaml" > $OUT/loadgen.log 2>&1
	kill $MON
	$RB/redis-cli -h 192.10.10.104 info cpu > $OUT/redis_cpu
	$RB/redis-cli -h 192.10.10.104 info memory | grep used_memory_human >> $OUT/redis_cpu
	scp -q "sr05:$RAWDIR/*.bin" $OUT/raw.bin
	tp=$(grep -o 'tput = [0-9.]*' $OUT/loadgen.log | awk '{print $3}')
	adh=$(grep -o 'adherence [0-9.]*%' $OUT/loadgen.log | awk '{print $2}')
	set_=$(grep 'type = set' $OUT/loadgen.log | sed 's/.*m = \([0-9.]*\)us, p99 = \([0-9.]*\)us, p99.9 \([0-9.]*\)us.*/\1 \2 \3/')
	cpu=$(awk -F: '/used_cpu_(user|sys)_main_thread/{s+=$2} END{printf "%.1f", s}' $OUT/redis_cpu)
	printf "io=%s x%-3s tput=%-9s adh=%-9s set mean/p99/p99.9 us= %s  main_cpu_s=%s\n" \
	  $io $sc "$tp" "$adh" "$set_" "$cpu" | tee -a $TOP/summary.txt
done; done
echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -9 -x redis-server
echo "out: $TOP"
