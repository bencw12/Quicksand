#!/bin/bash
# baseline.sh [LOADGEN_YAML]   env HIGH_MB=<MB> sets box memory.high once Redis is up (default max)
# Redis alone: fresh native Redis in box/lc, no memory limit, no Nu grower, same
# loadgen replay as mtest.sh. Polls Redis's main-dict stats every 200 ms
# (DEBUG HTSTATS 0) to record when it is rehashing. Logs to logs/baseline-<stamp>/.
# CPU layout on sr04 (HT siblings are i and i+28; never use a sibling of a busy core):
#   0-23 Nu iokerneld/runtimes (28-51 idle), 24-25 Redis (52-53 idle),
#   26 monitors/samplers (54 idle), 27/55 spare.
set -u
REDIS_CPUS=24,25; MON_CPU=26
YAML=${1:-mtest.yaml}
CG=/sys/fs/cgroup/box
RB=/home/bcwh/sn-junction/rootfs/redis/usr/local/bin
OUT=/home/bcwh/git/Quicksand/exp/memhigh/logs/baseline-$(date +%Y%m%d-%H%M%S); mkdir -p $OUT
RAWDIR=$(ssh -n sr05 "grep raw-samples-dir ~/lg-trace/$YAML" | awk '{print $2}')

echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -9 -x redis-server; sudo pkill -9 -x bench_memcg_gro
timeout 30 bash -c 'while pgrep -x "redis-server|bench_memcg_gro" > /dev/null; do sleep 0.2; done'
sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; exec sudo -u $USER setsid -f taskset -c $REDIS_CPUS $RB/redis-server \
  --port 6379 --bind 192.10.10.104 --protected-mode no --save '' --appendonly no \
  --enable-debug-command yes --logfile $OUT/redis.log" > /dev/null 2>&1 < /dev/null
sleep 1
HIGH_MB=${HIGH_MB:-max}
[ "$HIGH_MB" = max ] || echo $((HIGH_MB << 20)) | sudo tee $CG/memory.high > /dev/null
echo $HIGH_MB > $OUT/high_mb

# unix_s keys rehashing(0/1) table_size   from DEBUG HTSTATS 0 + DBSIZE
( while true; do
	s=$($RB/redis-cli -h 192.10.10.104 debug htstats 0 2>/dev/null)
	k=$($RB/redis-cli -h 192.10.10.104 dbsize 2>/dev/null)
	r=$(grep -c "rehashing target" <<< "$s")
	sz=$(grep -m1 "table size:" <<< "$s" | awk '{print $NF}')
	echo "$(date +%s.%N) $k $r ${sz:-0}"
	sleep 0.2
done ) > $OUT/htstats.log &
POLL=$!; taskset -pc $MON_CPU $POLL > /dev/null
( while true; do echo "$(date +%s.%N) $(( $(cat $CG/memory.current)>>20 )) 0 $(( $(cat $CG/lc/memory.current)>>20 )) 0"; sleep 0.05; done ) > $OUT/cg.log &
MON=$!; taskset -pc $MON_CPU $MON > /dev/null
taskset -c $MON_CPU python3 /home/bcwh/git/Quicksand/exp/memhigh/memcg_fast.py 1000 $OUT/cg_fast.log $CG $CG/lc &
FAST=$!

ssh -n sr05 "cd ~/lg-trace && sudo rm -rf $RAWDIR && sudo ./loadgen $YAML" > $OUT/loadgen.log 2>&1
kill $POLL $MON $FAST
echo max | sudo tee $CG/memory.high > /dev/null
scp -q "sr05:$RAWDIR/*.bin" $OUT/raw.bin
echo "out: $OUT"
