#!/bin/bash
# mtest.sh HIGH_MB NUM_PROCLETS GROW_RATE_MB TARGET_MB [LOADGEN_YAML]
# Migration test: the Nu grower fills box/be on sr04 to TARGET_MB and holds it;
# then a Nu destination server joins on sr02 and loadgen (sr05) replays the
# trace against a fresh Redis in box/lc. As Redis eats the box headroom, Nu
# should migrate grower proclets to sr02.
# Restarts both iokernelds (sr04 in memcg mode, low mark $LOW_MB, default 256)
# and the controller on sr02 every run.
# Env BE=pagerank: the BE is the Quicksand PageRank port instead of the grower
# (PR_MODE, default blocked; NUM_PROCLETS partitions of one thread; BE_K /
# BE_K_DEST kthreads on sr04 / sr02, default 8; twitter graph; iterating until
# killed). GROW_RATE_MB and TARGET_MB are ignored, and HIGH_MB is the headroom:
# memory.high is set to the box's 2 s peak usage once PageRank iterates, plus
# HIGH_MB. CPU-pressure reaction is off for it.
# Logs to logs/mtest-<stamp>/ (raw loadgen samples copied in as raw.bin).
# CPU layout on sr04 (HT siblings are i and i+28; never use a sibling of a busy core):
#   0-23 Nu iokerneld/runtimes (28-51 idle), 24-25 Redis (52-53 idle),
#   26 monitors/samplers (54 idle), 27/55 spare.
set -u
REDIS_CPUS=24,25; MON_CPU=26
HIGH_MB=$1; N=$2; RATE=$3; TARGET=$4; YAML=${5:-mtest.yaml}
Q=/home/bcwh/git/Quicksand; CG=/sys/fs/cgroup/box
GROW=$Q/bin/bench_memcg_grow
BE=${BE:-grower}; BE_K=${BE_K:-8}; BE_K_DEST=${BE_K_DEST:-$BE_K}; PR_MODE=${PR_MODE:-blocked}; PR_THREADS=${PR_THREADS:-1}
PR=$Q/app/pagerank/quicksand/pagerank
GRAPH=${GRAPH:-/home/bcwh/git/be-app/gapbs/benchmark/graphs/twitter.prg}
SAMPLER=$Q/app/pagerank/scripts/pr_sampler.sh
if [ $BE = pagerank ]; then
	BE_PROC=pagerank
	BE_MAIN="$PR -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -k $BE_K -g $BE_K --nocpups -- $PR_MODE $GRAPH $N $PR_THREADS 18.18.1.2 iters=1000000 eps=0"
	BE_DEST="$PR -l 1 -t 18.18.1.1 -i 18.18.1.3 -k $BE_K_DEST -g $BE_K_DEST --nocpups"
	ssh -n sr02 "md5sum < $PR" | cmp -s - <(md5sum < $PR) || { echo "pagerank binary differs on sr02"; exit 1; }
	cat $GRAPH > /dev/null
else
	BE_PROC=bench_memcg_gro
	BE_MAIN="$GROW -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -k 4 -g 4 -- $N $RATE $TARGET 3600"
	BE_DEST="$GROW -l 1 -t 18.18.1.1 -i 18.18.1.3 -k 4 -g 4"
fi
REDIS=/home/bcwh/sn-junction/rootfs/redis/usr/local/bin/redis-server
OUT=$Q/exp/memhigh/logs/mtest-$(date +%Y%m%d-%H%M%S); mkdir -p $OUT
IOK_LOG=$Q/exp/memhigh/logs/iok_sr04
RAWDIR=$(ssh -n sr05 "grep raw-samples-dir ~/lg-trace/$YAML" | awk '{print $2}')
ts() { date +%s.%N; }
event() { echo "$(ts) $*" | tee -a $OUT/events; }
wait_for() {  # file pattern timeout_s
	timeout $3 bash -c "until grep -q -- '$2' $1 2>/dev/null; do sleep 0.1; done"
}

# Preflight: Nu runtimes send 9000-byte frames; a 1500 port MTU on either end
# (mlx5 bifurcated: the netdev MTU is the port MTU) silently breaks migration.
for h in sr04 sr02; do
	if [ $h = sr04 ]; then m=$(cat /sys/class/net/400gp1/mtu); else m=$(ssh -n $h cat /sys/class/net/400gp1/mtu); fi
	[ "$m" = 9000 ] || { echo "$h 400gp1 mtu is $m, need 9000"; exit 1; }
done

# 0. Clean slate every run, like colocate_autoscale/run.sh: killed Nu runtimes
# leave an iokerneld unable to serve new ones. sr04: iokerneld (memcg mode),
# Redis, grower. sr02: iokerneld, controller, destination.
LOW_MB=${LOW_MB:-256}
# Unthrottle first (a process stuck in memory.high throttling barely runs), then
# SIGKILL and wait: a lingering Redis keeps the port and the box charge.
echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -9 -x redis-server; sudo pkill -9 -x bench_memcg_gro; sudo pkill -9 -x pagerank; sudo pkill -x iokerneld
timeout 30 bash -c 'while pgrep -x "redis-server|bench_memcg_gro|pagerank" > /dev/null; do sleep 0.2; done' \
  || { echo "old redis/grower still alive"; exit 1; }
ssh -n sr02 "sudo pkill -x ctrl_main; sudo pkill -x bench_memcg_gro; sudo pkill -9 -x pagerank; sudo pkill -x iokerneld" > /dev/null 2>&1
sleep 3
sudo bash -c "nohup stdbuf -o0 -e0 $Q/caladan/iokerneld ias noht 0-23 memcg $CG psmemlow $LOW_MB \
  > $IOK_LOG 2>&1 < /dev/null &"
ssh -n -f sr02 "mkdir -p $OUT; sudo bash -c 'nohup stdbuf -o0 -e0 $Q/caladan/iokerneld ias noht 0-27 \
  nicpci 0000:9c:00.0 > $OUT/iok_sr02 2>&1 < /dev/null &'" > /dev/null 2>&1
sleep 8
ssh -n -f sr02 "sudo bash -c 'nohup stdbuf -o0 $Q/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 \
  > $OUT/ctrl 2>&1 < /dev/null &'" > /dev/null 2>&1
sleep 4

# 1. Fresh Redis (trace keys carry TTLs; never reuse an instance).
sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; exec sudo -u $USER setsid -f taskset -c $REDIS_CPUS $REDIS \
  --port 6379 --bind 192.10.10.104 --protected-mode no --save '' --appendonly no \
  --logfile $OUT/redis.log" > /dev/null 2>&1 < /dev/null
sleep 1
if [ $BE != pagerank ]; then
	echo $((HIGH_MB << 20)) | sudo tee $CG/memory.high > /dev/null
	echo $HIGH_MB > $OUT/high_mb
fi
grep 'ps: memory pressure from' $IOK_LOG | tail -1 | sed 's/.*low mark \([0-9]*\).*/\1/' > $OUT/low_mb
[ $BE = pagerank ] || event "start high_mb=$HIGH_MB low_mb=$(cat $OUT/low_mb) n=$N rate_mb=$RATE target_mb=$TARGET yaml=$YAML"

# box memory monitor: unix_s box_mb be_mb lc_mb high_events
( while true; do echo "$(ts) $(( $(cat $CG/memory.current)>>20 )) $(( $(cat $CG/be/memory.current)>>20 )) $(( $(cat $CG/lc/memory.current)>>20 )) $(awk '/^high/{print $2}' $CG/memory.events)"; sleep 0.05; done ) > $OUT/cg.log &
MON=$!; taskset -pc $MON_CPU $MON > /dev/null
# 1 ms sampler for timing memory release (box be lc, MB), on a core outside iokerneld's 0-23.
taskset -c $MON_CPU python3 $Q/exp/memhigh/memcg_fast.py 1000 $OUT/cg_fast.log $CG $CG/be $CG/lc &
FAST=$!

# 2. Grower: fill to TARGET, then hold (long HOLD_S; killed at the end).
sudo bash -c "echo \$\$ > $CG/be/cgroup.procs; cd $OUT; exec stdbuf -o0 $BE_MAIN" > $OUT/grow 2>&1 < /dev/null &
if [ $BE = pagerank ]; then
	wait_for $OUT/grow "running with lpid" 20 || {
		event "pagerank did not register with the controller; aborting"
		kill $MON $FAST; sudo pkill -9 -x pagerank; sudo pkill -9 -x redis-server
		ssh -n sr02 "sudo pkill -x ctrl_main; sudo pkill -x iokerneld" > /dev/null 2>&1
		exit 1
	}
	# Destination joins once PageRank iterates (all partitions are placed on sr04).
	wait_for $OUT/grow "T_ITER_START" 600 || event "pagerank never started iterating"
	sleep 5
	TARGET=$(( $(cat $CG/be/memory.current) >> 20 ))
	event "pagerank iterating; starting destination"
else
	# 3. Destination joins once the grower's proclets exist (placement happens only
	# at creation, so all growth stays on sr04) but before any pressure: a node
	# registering while another node's pressure handler is retrying wedged sr04.
	wait_for $OUT/grow "held_mb=" 60 || event "grower never started"
	event "grower proclets created; starting destination"
fi
ssh -n -f sr02 "sudo bash -c 'cd $OUT; nohup stdbuf -o0 $BE_DEST \
  > $OUT/dest 2>&1 < /dev/null &'" > /dev/null 2>&1
ssh -n sr02 "timeout 30 bash -c 'until grep -q \"running with lpid\" $OUT/dest; do sleep 0.2; done'" \
  && event "destination registered" || event "destination did NOT register within 30 s"
if [ $BE = pagerank ]; then
	ssh -n sr02 "mkdir -p $(dirname $SAMPLER)"; rsync -a $SAMPLER sr02:$SAMPLER
	setsid taskset -c $MON_CPU $SAMPLER $OUT/samples_sr04 > /dev/null 2>&1 < /dev/null &
	ssh -n -f sr02 "setsid $SAMPLER $OUT/samples_sr02 > /dev/null 2>&1 < /dev/null &" > /dev/null 2>&1
	PEAK=0
	for _ in $(seq 200); do c=$(cat $CG/memory.current); [ $c -gt $PEAK ] && PEAK=$c; sleep 0.01; done
	HEADROOM=$HIGH_MB; HIGH=$((PEAK + (HEADROOM << 20))); HIGH_MB=$((HIGH >> 20))
	echo $HIGH | sudo tee $CG/memory.high > /dev/null
	echo $HIGH_MB > $OUT/high_mb
	event "start high_mb=$HIGH_MB low_mb=$(cat $OUT/low_mb) n=$N rate_mb=0 target_mb=$TARGET yaml=$YAML be=pagerank be_k=$BE_K be_k_dest=$BE_K_DEST pr_mode=$PR_MODE pr_threads=$PR_THREADS headroom_mb=$HEADROOM"
	event "pagerank holding $TARGET MB; box=$(( $(cat $CG/memory.current)>>20 ))MB"
else
	wait_for $OUT/grow "held_mb=$TARGET" 120 || event "grower never reached target"
	event "grower holding $TARGET MB; box=$(( $(cat $CG/memory.current)>>20 ))MB"
fi
sleep 3

# 4. LC load.
# Diagnostics: TCP counters around the run; Redis thread state + box PSI/reclaim at 1 ms.
nstat -az > $OUT/nstat_before 2>/dev/null
sudo taskset -c $MON_CPU python3 $Q/exp/memhigh/procsample.py 1000 $OUT/proc.log $(pgrep -x redis-server) $CG &
PROC=$!
if [ -n "${PERF:-}" ]; then
	sudo taskset -c $MON_CPU perf record -F 999 -g -C 0-10,24,25 -o $OUT/perf.data -- sleep 40 > $OUT/perf.log 2>&1 &
	PERFP=$!
fi
event "loadgen start"
ssh -n sr05 "cd ~/lg-trace && sudo rm -rf $RAWDIR && sudo ./loadgen $YAML" > $OUT/loadgen.log 2>&1
event "loadgen done"
nstat -az > $OUT/nstat_after 2>/dev/null
sudo kill $PROC
[ -n "${PERF:-}" ] && { sudo kill -INT $(pgrep -f "perf record -F 999") 2>/dev/null; wait $PERFP 2>/dev/null; }

# 5. Tear down and collect.
sleep 2
kill $MON $FAST
pkill -x pr_sampler.sh; ssh -n sr02 "pkill -x pr_sampler.sh" > /dev/null 2>&1
echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -9 -x $BE_PROC
ssh -n sr02 "sudo pkill -9 -x $BE_PROC" > /dev/null 2>&1
cp $IOK_LOG $OUT/iok
scp -q "sr05:$RAWDIR/*.bin" $OUT/raw.bin
scp -q "sr02:$OUT/dest" "sr02:$OUT/ctrl" "sr02:$OUT/iok_sr02" "sr02:$OUT/samples_sr02" $OUT/ 2>/dev/null
echo "out: $OUT"
