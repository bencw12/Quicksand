#!/bin/bash
# bigset.sh NUM_PROCLETS BE_MB VALUE_MB [INTERVAL_S=10] [GET_RPS=20000] [DURATION_S=60]
# Large-SET test: the Nu grower fills box/be on sr04 to BE_MB and holds it, a
# Nu destination joins on sr02, and loadgen (sr05, app redis-bigset) sends a
# fresh Redis in box/lc small GETs plus one SET of VALUE_MB every INTERVAL_S.
# The first SET is a warm-up with no memory limit: Redis's receive window on
# the SET connection opens slowly (about 2 MB/s for the first 3 s), so that
# SET is slow whatever the memory state. After it, with only GETs running, box
# memory.high is set MARGIN_MB (default 4) above the box's current usage, so
# the box has almost no headroom: each later SET must push Nu to migrate about
# VALUE_MB of proclets. BE_MB must cover those SETs (DURATION_S / INTERVAL_S).
# env: LOW_MB (iokerneld low mark, default 1), MARGIN_MB (max: never set a
#      limit, the no-pressure baseline), FIRST_SET_S (default 5), LOADGEN
#      (binary in sr05:~/lg-trace, default loadgen), COMMAND (set: the value
#      is sent over the network; setbit: one SETBIT at the last bit, Redis
#      allocates and zero-fills the string itself), CLIENT_CONFIG (Caladan
#      config in sr05:~/lg-trace, default client.config), REDIS_THP=1 (Redis
#      backs its heap with 2 MB transparent huge pages: jemalloc thp:always
#      and disable-thp no), BE (grower, default; or pagerank: the Quicksand
#      PageRank port in blocked mode on the Twitter graph as the BE, with
#      NUM_PROCLETS partitions of one thread each on BE_K (default 8) kthreads,
#      iterating until killed; BE_MB is ignored and measured instead; the
#      destination gets BE_K_DEST kthreads, default BE_K; CPU time and RSS of
#      both PageRank processes are sampled into samples_<host>).
#      LC (redis, default; or synthlc: the synthetic Caladan server in
#      app/synthlc at 192.10.10.105 with 4 LC kthreads from the iokerneld's
#      cores, whose GETs spin for GET_SPIN_US, default 10, and whose SETs
#      allocate and write the value without ever freeing it).
#      DEST=local runs the controller and the destination runtime on sr04 too
#      (same iokerneld, destination outside the box cgroup) and never touches
#      sr02; the destination's log and samples keep their "sr02" file names.
#      INTERVAL_S must be >= 9.
# Restarts both iokernelds (sr04 in memcg mode) and the controller every run.
# Logs to logs/bigset-<stamp>/ (raw loadgen samples copied in as raw.bin).
# CPU layout on sr04 (HT siblings are i and i+28; never use a sibling of a busy core):
#   0-23 Nu iokerneld/runtimes (28-51 idle), 24-25 Redis (52-53 idle),
#   26 monitors/samplers (54 idle), 27/55 spare.
set -u
DEST=${DEST:-sr02}
# rem CMD: run CMD on the machine that hosts the controller and the destination.
rem() { if [ $DEST = local ]; then bash -c "$1"; else ssh -n sr02 "$1"; fi; }
REDIS_CPUS=24,25; MON_CPU=26
N=$1; TARGET=$2; VALUE_MB=$3; INTERVAL=${4:-10}; RPS=${5:-20000}; DUR=${6:-60}
LOW_MB=${LOW_MB:-1}; MARGIN_MB=${MARGIN_MB:-4}; FIRST=${FIRST_SET_S:-5}; LOADGEN=${LOADGEN:-loadgen}
COMMAND=${COMMAND:-set}; CLIENT_CONFIG=${CLIENT_CONFIG:-client.config}
THP_ENV=; THP_ARG=; [ -n "${REDIS_THP:-}" ] && { THP_ENV="env JE_MALLOC_CONF=thp:always"; THP_ARG="--disable-thp no"; }
Q=/home/bcwh/git/Quicksand; CG=/sys/fs/cgroup/box
GROW=$Q/bin/bench_memcg_grow
BE=${BE:-grower}; BE_K=${BE_K:-8}; BE_K_DEST=${BE_K_DEST:-$BE_K}
PR_MODE=${PR_MODE:-blocked}; PR_THREADS=${PR_THREADS:-1}  # pagerank mode and threads per partition
SAMPLER=$Q/app/pagerank/scripts/pr_sampler.sh
PR=$Q/app/pagerank/quicksand/pagerank
GRAPH=${GRAPH:-/home/bcwh/git/be-app/gapbs/benchmark/graphs/twitter.prg}
if [ $BE = pagerank ]; then
	BE_PROC=pagerank
	# CPU-pressure reaction off: only memory pressure may migrate proclets.
	BE_MAIN="$PR -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -k $BE_K -g $BE_K --nocpups -- $PR_MODE $GRAPH $N $PR_THREADS 18.18.1.2 iters=1000000 eps=0"
	BE_DEST="$PR -l 1 -t 18.18.1.1 -i 18.18.1.3 -k $BE_K_DEST -g $BE_K_DEST --nocpups"
	if [ $DEST != local ]; then
		ssh -n sr02 "mkdir -p $(dirname $SAMPLER)"; rsync -a $SAMPLER sr02:$SAMPLER
		ssh -n sr02 "md5sum < $PR" | cmp -s - <(md5sum < $PR) || { echo "pagerank binary differs on sr02"; exit 1; }
	fi
	# Read the graph from outside the box, so its page cache is not charged to box/be.
	cat $GRAPH > /dev/null
else
	BE_PROC=bench_memcg_gro
	BE_MAIN="$GROW -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -k 4 -g 4 -- $N 500 $TARGET 3600"
	BE_DEST="$GROW -l 1 -t 18.18.1.1 -i 18.18.1.3 -k 4 -g 4"
fi
REDIS=/home/bcwh/sn-junction/rootfs/redis/usr/local/bin/redis-server
LC=${LC:-redis}; GET_SPIN_US=${GET_SPIN_US:-10}
if [ $LC = synthlc ]; then LC_PROC=synthlc; LC_IP=192.10.10.105; else LC_PROC=redis-server; LC_IP=192.10.10.104; fi
OUT=$Q/exp/memhigh/logs/bigset-$(date +%Y%m%d-%H%M%S); mkdir -p $OUT
IOK_LOG=$Q/exp/memhigh/logs/iok_sr04
RAWDIR=/home/bcwh/lg-trace/raw-bigset
ts() { date +%s.%N; }
event() { echo "$(ts) $*" | tee -a $OUT/events; }
wait_for() {  # file pattern timeout_s
	timeout $3 bash -c "until grep -q -- '$2' $1 2>/dev/null; do sleep 0.1; done"
}
box_mb() { echo $(( $(cat $CG/memory.current) >> 20 )); }

# Preflight: Nu runtimes send 9000-byte frames; a 1500 port MTU on either end
# (mlx5 bifurcated: the netdev MTU is the port MTU) silently breaks migration.
for h in sr04 $([ $DEST = local ] || echo sr02); do
	if [ $h = sr04 ]; then m=$(cat /sys/class/net/400gp1/mtu); else m=$(ssh -n $h cat /sys/class/net/400gp1/mtu); fi
	[ "$m" = 9000 ] || { echo "$h 400gp1 mtu is $m, need 9000"; exit 1; }
done
ssh -n sr05 "test -x ~/lg-trace/$LOADGEN" || { echo "sr05:~/lg-trace/$LOADGEN missing"; exit 1; }

cat > $OUT/bigset.yaml <<EOF
server: {ip: $LC_IP, port: 6379, transport: tcp}
backend: {type: dpdk, caladan-config: /home/bcwh/lg-trace/$CLIENT_CONFIG}
leader: true
peers: []
start-rate: $RPS
end-rate: $RPS
rate-func: linear
runs: 1
duration: $DUR
drop-timer-ms: 5000
src-ip: 192.10.10.5
tcp-connections: 64
udp-connections: 0
raw-samples-dir: $RAWDIR
app: !redis-bigset
  value-bytes: $((VALUE_MB << 20))
  command: $COMMAND
  set-interval-sec: $INTERVAL
  first-set-sec: $FIRST
EOF
scp -q $OUT/bigset.yaml sr05:lg-trace/bigset.yaml || exit 1
# Co-located runtimes need fixed MACs and static ARP (see src/command_line.cpp).
LP=; [ $DEST = local ] && { LP="env NU_LOCAL_PEERS=18.18.1.1,18.18.1.2,18.18.1.3"; BE_MAIN="$LP $BE_MAIN"; BE_DEST="$LP $BE_DEST"; }

# 0. Clean slate every run (see mtest.sh).
echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -x ctrl_main; sudo pkill -9 -x redis-server; sudo pkill -9 -x synthlc; sudo pkill -9 -x bench_memcg_gro; sudo pkill -9 -x pagerank; sudo pkill -x iokerneld
timeout 30 bash -c 'while pgrep -x "redis-server|synthlc|bench_memcg_gro|pagerank" > /dev/null; do sleep 0.2; done' \
  || { echo "old redis/grower still alive"; exit 1; }
[ $DEST = local ] || ssh -n sr02 "sudo pkill -x ctrl_main; sudo pkill -x bench_memcg_gro; sudo pkill -9 -x pagerank; sudo pkill -x iokerneld" > /dev/null 2>&1
sleep 3
sudo bash -c "nohup stdbuf -o0 -e0 $Q/caladan/iokerneld ias noht 0-23 memcg $CG psmemlow $LOW_MB \
  > $IOK_LOG 2>&1 < /dev/null &"
[ $DEST = local ] || ssh -n -f sr02 "mkdir -p $OUT; sudo bash -c 'nohup stdbuf -o0 -e0 $Q/caladan/iokerneld ias noht 0-27 \
  nicpci 0000:9c:00.0 > $OUT/iok_sr02 2>&1 < /dev/null &'" > /dev/null 2>&1
sleep 8
if [ $DEST = local ]; then
	sudo bash -c "nohup stdbuf -o0 $LP $Q/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 > $OUT/ctrl 2>&1 < /dev/null &"
else
ssh -n -f sr02 "sudo bash -c 'nohup stdbuf -o0 $Q/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 \
  > $OUT/ctrl 2>&1 < /dev/null &'" > /dev/null 2>&1
fi
sleep 4

# 1. Fresh Redis. memory.high stays at max until step 4.
if [ $LC = synthlc ]; then
	sed "s/kthreads 4/kthreads ${LC_K:-4}/" $Q/exp/memhigh/synthlc.config > $OUT/synthlc.config  # LC_K: synthlc cores
	sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; cd $OUT; exec setsid -f stdbuf -o0 $Q/app/synthlc/synthlc \
	  $OUT/synthlc.config 6379 $GET_SPIN_US > $OUT/synthlc.log 2>&1" < /dev/null
	wait_for $OUT/synthlc.log "synthlc ready" 20 || { echo "synthlc did not start"; exit 1; }
else
sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; exec sudo -u $USER setsid -f $THP_ENV taskset -c $REDIS_CPUS $REDIS \
  --port 6379 --bind 192.10.10.104 --protected-mode no --save '' --appendonly no $THP_ARG \
  --logfile $OUT/redis.log" > /dev/null 2>&1 < /dev/null
fi
sleep 1
grep 'ps: memory pressure from' $IOK_LOG | tail -1 | sed 's/.*low mark \([0-9]*\).*/\1/' > $OUT/low_mb

# box memory monitor: unix_s box_mb be_mb lc_mb high_events
( while true; do echo "$(ts) $(box_mb) $(( $(cat $CG/be/memory.current)>>20 )) $(( $(cat $CG/lc/memory.current)>>20 )) $(awk '/^high/{print $2}' $CG/memory.events)"; sleep 0.05; done ) > $OUT/cg.log &
MON=$!; taskset -pc $MON_CPU $MON > /dev/null
taskset -c $MON_CPU python3 $Q/exp/memhigh/memcg_fast.py 1000 $OUT/cg_fast.log $CG $CG/be $CG/lc &
FAST=$!

# 2. Grower: fill to TARGET at 500 MB/s, then hold (killed at the end).
sudo bash -c "echo \$\$ > $CG/be/cgroup.procs; cd $OUT; exec stdbuf -o0 $BE_MAIN" > $OUT/grow 2>&1 < /dev/null &
# The controller on sr02 sometimes hangs at startup; then nothing can register.
wait_for $OUT/grow "running with lpid" 20 || {
	event "grower did not register with the controller; aborting"
	kill $MON $FAST; sudo pkill -9 -x $BE_PROC; sudo pkill -9 -x $LC_PROC
	rem "sudo pkill -x ctrl_main; [ $DEST = local ] || sudo pkill -x iokerneld" > /dev/null 2>&1
	exit 1
}
# 3. Destination joins once the grower holds its target: while it grows it is
# CPU-congested, and with a destination present Nu migrates proclets for that.
if [ $BE = pagerank ]; then
	# Ready once the graph is loaded and partitioned and it starts iterating.
	wait_for $OUT/grow "T_ITER_START" 600 || event "pagerank never started iterating"
	sleep 5
	TARGET=$(( $(cat $CG/be/memory.current) >> 20 ))
else
	timeout 120 bash -c "until awk -F= '/held_mb=/ && \$2 >= $TARGET {f=1} END {exit !f}' $OUT/grow 2>/dev/null; do sleep 0.2; done" \
	  || event "grower never reached target"
fi
event "start low_mb=$(cat $OUT/low_mb) margin_mb=$MARGIN_MB n=$N target_mb=$TARGET value_mb=$VALUE_MB command=$COMMAND redis_thp=${REDIS_THP:-0} client_config=$CLIENT_CONFIG dest=$DEST interval_s=$INTERVAL get_rps=$RPS lc=$LC lc_k=${LC_K:-4} get_spin_us=$GET_SPIN_US be=$BE be_k=$BE_K be_k_dest=$BE_K_DEST pr_mode=$PR_MODE pr_threads=$PR_THREADS"
event "BE holding $TARGET MB; box=$(box_mb)MB; starting destination"
MAIN_PID=$(pgrep -x $BE_PROC | head -1)
if [ $DEST = local ]; then
	# Started from this shell's cgroup, so its memory is not charged to the box.
	sudo bash -c "cd $OUT; nohup stdbuf -o0 $BE_DEST > $OUT/dest 2>&1 < /dev/null &"
else
ssh -n -f sr02 "sudo bash -c 'cd $OUT; nohup stdbuf -o0 $BE_DEST \
  > $OUT/dest 2>&1 < /dev/null &'" > /dev/null 2>&1
fi
rem "timeout 30 bash -c 'until grep -q \"running with lpid\" $OUT/dest; do sleep 0.2; done'" \
  && event "destination registered" || { event "destination did NOT register within 30 s"; cleanup 2>/dev/null; exit 1; }
pgrep -x $BE_PROC | grep -vx "$MAIN_PID" | head -1 > $OUT/dest_pid
if [ $BE = pagerank ]; then
	setsid taskset -c $MON_CPU $SAMPLER $OUT/samples_sr04 > /dev/null 2>&1 < /dev/null &
	[ $DEST = local ] || ssh -n -f sr02 "setsid $SAMPLER $OUT/samples_sr02 > /dev/null 2>&1 < /dev/null &" > /dev/null 2>&1
fi
sleep 3
event "before load: box=$(box_mb)MB be=$(( $(cat $CG/be/memory.current)>>20 ))MB"

# 4. LC load in the background; the limit goes on while only GETs are running.
sudo taskset -c $MON_CPU python3 $Q/exp/memhigh/procsample.py 1000 $OUT/proc.log $(pgrep -x $LC_PROC | head -1) $CG &
PROC=$!
event "loadgen start"
ssh -n sr05 "cd ~/lg-trace && sudo rm -rf $RAWDIR && sudo ./$LOADGEN bigset.yaml" > $OUT/loadgen.log 2>&1 &
LG=$!
wait_for $OUT/loadgen.log "Generating request schedules done" 60 || event "loadgen never started its run"
event "loadgen run begins"
if [ -n "${PERF:-}" ]; then
	# Profile both PageRank processes for 20 s from 1.5 s before the second SET
	# (the first under the limit). perf timestamps are CLOCK_MONOTONIC; the
	# perf_*.off files hold realtime - monotonic.
	PERF_CMD="python3 -c 'import time; print(time.time() - time.monotonic())' > $OUT/perf_HOST.off; \
	  perf record -F 199 --call-graph dwarf,8192 -k CLOCK_MONOTONIC -p \$(pgrep -x pagerank) -o $OUT/perf_HOST.data -- sleep 20 > $OUT/perf_HOST.log 2>&1"
	( sleep $(echo "$FIRST + $INTERVAL - 1.5" | bc); sudo bash -c "${PERF_CMD//HOST/sr04}" ) < /dev/null &
	( sleep $(echo "$FIRST + $INTERVAL - 1.5" | bc); ssh -n sr02 "sudo bash -c \"${PERF_CMD//HOST/sr02}\"" ) < /dev/null &
fi
if [ "$MARGIN_MB" = max ]; then
	echo max > $OUT/high_mb
	event "no memory limit (baseline)"
else
	# After the warm-up SET: highest box usage over 2 s of GET load, in bytes,
	# plus the margin.
	sleep $((FIRST + 5))
	PEAK=0
	for _ in $(seq 200); do c=$(cat $CG/memory.current); [ $c -gt $PEAK ] && PEAK=$c; sleep 0.01; done
	HIGH=$((PEAK + (MARGIN_MB << 20)))
	echo $HIGH | sudo tee $CG/memory.high > /dev/null
	echo $((HIGH >> 20)) > $OUT/high_mb
	event "memory.high set to $HIGH bytes = 2 s peak $((PEAK >> 20)) MB + $MARGIN_MB MB; box=$(box_mb)MB"
fi
wait $LG
echo "redis AnonHugePages: $(sudo awk '/AnonHugePages/{print $2, $3}' /proc/$(pgrep -x $LC_PROC | head -1)/smaps_rollup)" | tee $OUT/redis_thp
event "loadgen done; box=$(box_mb)MB be=$(( $(cat $CG/be/memory.current)>>20 ))MB lc=$(( $(cat $CG/lc/memory.current)>>20 ))MB"
sudo kill $PROC

# 5. Tear down and collect.
sleep 2
kill $MON $FAST
if [ -n "${PERF:-}" ]; then
	ssh -n sr02 "sudo chmod a+r $OUT/perf_sr02.data"; sudo chmod a+r $OUT/perf_sr04.data
fi
pkill -x pr_sampler.sh; [ $DEST = local ] || ssh -n sr02 "pkill -x pr_sampler.sh" > /dev/null 2>&1
echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -9 -x $BE_PROC
[ $DEST = local ] || ssh -n sr02 "sudo pkill -9 -x $BE_PROC" > /dev/null 2>&1
cp $IOK_LOG $OUT/iok
scp -q "sr05:$RAWDIR/*.bin" $OUT/raw.bin
if [ $DEST = local ]; then
	sudo pkill -x ctrl_main
	# One sampler saw both runtimes: move the destination's lines to its own file.
	if [ -f $OUT/samples_sr04 ]; then
		dp=$(cat $OUT/dest_pid)
		awk -v p="$dp" '$2 == p' $OUT/samples_sr04 > $OUT/samples_sr02
		awk -v p="$dp" '$2 != p' $OUT/samples_sr04 > $OUT/samples_sr04.tmp && mv $OUT/samples_sr04.tmp $OUT/samples_sr04
	fi
else
scp -q "sr02:$OUT/dest" "sr02:$OUT/ctrl" "sr02:$OUT/iok_sr02" "sr02:$OUT/samples_sr02" $OUT/ 2>/dev/null
fi
python3 $Q/exp/memhigh/bigset_summary.py $OUT
[ $BE = pagerank ] && python3 $Q/exp/memhigh/pr_cpu.py $OUT
echo "out: $OUT"
