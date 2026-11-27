#!/bin/bash
# mfill.sh HEADROOM_MB [LOADGEN_YAML]
# Whole-machine version of mtest.sh: no cgroup limit. sr04's physical memory is
# filled with ballast until only LOW_MB + HEADROOM_MB is free, then loadgen
# (sr05) replays the trace against a fresh Redis. Nu's iokerneld watches the
# machine's free RAM (no `memcg`), so it asks the BE (grid PageRank) to release
# memory once Redis has eaten HEADROOM_MB, and Nu migrates proclets to sr02.
# Env: LOW_MB (Nu's low mark, default 1024 = Nu's own default), TUNE=1 (shrink
#   the kernel's reserves for the run: min_free_kbytes=$MIN_FREE_KB (default
#   8192), watermark_scale_factor=1, watermark_boost_factor=0,
#   lowmem_reserve_ratio=0), N (392), PR_MODE (grid), PR_THREADS (8), BE_K.
# Env HOG="THREADS TOTAL_MB": instead of Redis + loadgen, the LC is hog (hog.c),
#   which allocates TOTAL_MB as fast as the kernel allows on cores 24,25,27.
# Env PROCLET_LOG=1: write Nu's proclet census and per-proclet dump to the run dir.
# Ballast = hugepage pool (coarse; owned by no process, released instantly) +
# filler.py (exact; locked, OOM-exempt). PageRank is the designated OOM victim
# (oom_score_adj 1000), Redis and everything else are spared.
# All settings are restored on exit, and a watchdog restores them after 300 s
# even if this script dies.
# Processes still sit in box/lc and box/be (memory.high = max) for accounting.
set -u
REDIS_CPUS=24,25; MON_CPU=26
HEADROOM=$1; YAML=${2:-mtest-x20.yaml}
LOW_MB=${LOW_MB:-1024}; TUNE=${TUNE:-0}; MIN_FREE_KB=${MIN_FREE_KB:-8192}
HOG=${HOG:-}; HOG_CPUS=24,25,27
N=${N:-392}; PR_MODE=${PR_MODE:-grid}; PR_THREADS=${PR_THREADS:-8}; BE_K=${BE_K:-8}; BE_K_DEST=${BE_K_DEST:-$BE_K}
Q=/home/bcwh/git/Quicksand; CG=/sys/fs/cgroup/box; M=$Q/exp/memhigh
PR=$Q/app/pagerank/quicksand/pagerank
GRAPH=${GRAPH:-/home/bcwh/git/be-app/gapbs/benchmark/graphs/twitter.prg}
SAMPLER=$Q/app/pagerank/scripts/pr_sampler.sh
BE_MAIN="$PR -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -k $BE_K -g $BE_K --nocpups -- $PR_MODE $GRAPH $N $PR_THREADS 18.18.1.2 iters=1000000 eps=0"
BE_DEST="$PR -l 1 -t 18.18.1.1 -i 18.18.1.3 -k $BE_K_DEST -g $BE_K_DEST --nocpups"
REDIS=/home/bcwh/sn-junction/rootfs/redis/usr/local/bin/redis-server
OUT=$M/logs/mfill-$(date +%Y%m%d-%H%M%S); mkdir -p $OUT
# PROCLET_LOG=1: Nu's proclet census (per kind) and per-proclet dump, every 500 ms.
[ "${PROCLET_LOG:-0}" = 1 ] && BE_MAIN="env NU_PROCLET_LOG=$OUT/proclets NU_PROCLET_DUMP=$OUT/proclet_dump $BE_MAIN"
IOK_LOG=$M/logs/iok_sr04
ts() { date +%s.%N; }
event() { echo "$(ts) $*" | tee -a $OUT/events; }
wait_for() { timeout $3 bash -c "until grep -q -- '$2' $1 2>/dev/null; do sleep 0.1; done"; }
free_mb() { awk '/^MemFree/{print int($2/1024)}' /proc/meminfo; }
free_kb() { awk '/^MemFree/{print $2}' /proc/meminfo; }

ssh -n sr02 "md5sum < $PR" | cmp -s - <(md5sum < $PR) || { echo "pagerank binary differs on sr02"; exit 1; }
for h in sr04 sr02; do
	if [ $h = sr04 ]; then m=$(cat /sys/class/net/400gp1/mtu); else m=$(ssh -n $h cat /sys/class/net/400gp1/mtu); fi
	[ "$m" = 9000 ] || { echo "$h 400gp1 mtu is $m, need 9000"; exit 1; }
done
[ -n "$HOG" ] || RAWDIR=$(ssh -n sr05 "bash -c 'grep raw-samples-dir ~/lg-trace/$YAML'" | awk '{print $2}')
[ -n "$HOG" ] || [ -n "$RAWDIR" ] || { echo "no raw-samples-dir in sr05:~/lg-trace/$YAML"; exit 1; }

# Settings to restore, whatever happens.
HP0=$(cat /proc/sys/vm/nr_hugepages)
cat > $OUT/restore.sh <<R
#!/bin/bash
echo $HP0 > /proc/sys/vm/nr_hugepages
pkill -9 -f '^python3 $M/filler.py'
sysctl -qw vm.min_free_kbytes=$(sysctl -n vm.min_free_kbytes) vm.watermark_scale_factor=$(sysctl -n vm.watermark_scale_factor) \
  vm.watermark_boost_factor=$(sysctl -n vm.watermark_boost_factor) vm.lowmem_reserve_ratio="$(sysctl -n vm.lowmem_reserve_ratio)"
R
chmod +x $OUT/restore.sh
cleanup() {
	sudo $OUT/restore.sh
	[ -f $OUT/watchdog_pid ] && sudo kill -- -$(cat $OUT/watchdog_pid) 2>/dev/null
	kill ${MON:-} ${FAST:-} ${FREEP:-} 2>/dev/null; sudo kill ${PROC:-} 2>/dev/null
	pkill -x pr_sampler.sh; ssh -n sr02 "pkill -x pr_sampler.sh" > /dev/null 2>&1
	sudo pkill -9 -x pagerank; ssh -n sr02 "sudo pkill -9 -x pagerank" > /dev/null 2>&1
	sudo pkill -9 -x hog
}
trap cleanup EXIT

# 0. Clean slate.
echo max | sudo tee $CG/memory.high > /dev/null
sudo pkill -9 -x hog; sudo pkill -9 -x redis-server; sudo pkill -9 -x synthlc; sudo pkill -9 -x pagerank; sudo pkill -x ctrl_main; sudo pkill -x iokerneld
timeout 30 bash -c 'while pgrep -x "redis-server|pagerank" > /dev/null; do sleep 0.2; done' || { echo "old redis/pagerank still alive"; exit 1; }
ssh -n sr02 "sudo pkill -x ctrl_main; sudo pkill -9 -x pagerank; sudo pkill -x iokerneld" > /dev/null 2>&1
sleep 10
cat $GRAPH > /dev/null
sudo bash -c "nohup stdbuf -o0 -e0 $Q/caladan/iokerneld ias noht 0-23 psmemlow $LOW_MB > $IOK_LOG 2>&1 < /dev/null &"
ssh -n -f sr02 "mkdir -p $OUT; sudo bash -c 'nohup stdbuf -o0 -e0 $Q/caladan/iokerneld ias noht 0-27 \
  nicpci 0000:9c:00.0 > $OUT/iok_sr02 2>&1 < /dev/null &'" > /dev/null 2>&1
sleep 8
ssh -n -f sr02 "sudo bash -c 'nohup stdbuf -o0 $Q/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 \
  > $OUT/ctrl 2>&1 < /dev/null &'" > /dev/null 2>&1
sleep 4

# 1. The LC, never an OOM victim: a fresh Redis, or the armed hog.
if [ -n "$HOG" ]; then
	sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; echo -1000 > /proc/self/oom_score_adj; exec taskset -c $HOG_CPUS stdbuf -o0 $M/hog $HOG $OUT/hog.out" > $OUT/hog.log 2>&1 < /dev/null &
	wait_for $OUT/hog.log armed 20 || { echo "hog did not arm"; exit 1; }
else
sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; echo -1000 > /proc/self/oom_score_adj; exec sudo -u $USER setsid -f taskset -c $REDIS_CPUS $REDIS \
  --port 6379 --bind 192.10.10.104 --protected-mode no --save '' --appendonly no \
  --logfile $OUT/redis.log" > /dev/null 2>&1 < /dev/null
fi
sleep 1
echo $LOW_MB > $OUT/low_mb
( while true; do echo "$(ts) $(( $(cat $CG/memory.current)>>20 )) $(( $(cat $CG/be/memory.current)>>20 )) $(( $(cat $CG/lc/memory.current)>>20 )) 0"; sleep 0.05; done ) > $OUT/cg.log &
MON=$!; taskset -pc $MON_CPU $MON > /dev/null
taskset -c $MON_CPU python3 $M/memcg_fast.py 1000 $OUT/cg_fast.log $CG $CG/be $CG/lc &
FAST=$!

# 2. PageRank: the designated OOM victim.
sudo bash -c "echo \$\$ > $CG/be/cgroup.procs; echo 1000 > /proc/self/oom_score_adj; cd $OUT; exec stdbuf -o0 $BE_MAIN" > $OUT/grow 2>&1 < /dev/null &
wait_for $OUT/grow "running with lpid" 20 || { event "pagerank did not register with the controller; aborting"; sudo pkill -9 -x redis-server; exit 1; }
wait_for $OUT/grow "T_ITER_START" 600 || event "pagerank never started iterating"
sleep 5
TARGET=$(( $(cat $CG/be/memory.current) >> 20 ))
event "pagerank iterating; starting destination"
ssh -n -f sr02 "sudo bash -c 'cd $OUT; nohup stdbuf -o0 $BE_DEST > $OUT/dest 2>&1 < /dev/null &'" > /dev/null 2>&1
ssh -n sr02 "timeout 30 bash -c 'until grep -q \"running with lpid\" $OUT/dest; do sleep 0.2; done'" \
  && event "destination registered" || { event "destination did NOT register within 30 s"; sudo pkill -9 -x redis-server; exit 1; }
ssh -n sr02 "mkdir -p $(dirname $SAMPLER)"; rsync -a $SAMPLER sr02:$SAMPLER
setsid taskset -c $MON_CPU $SAMPLER $OUT/samples_sr04 > /dev/null 2>&1 < /dev/null &
ssh -n -f sr02 "setsid $SAMPLER $OUT/samples_sr02 > /dev/null 2>&1 < /dev/null &" > /dev/null 2>&1

# 3. Fill the machine. Kernel reserves first, so the ballast sees the final floor.
# Watchdog (own process group, OOM-exempt): undo everything after 240 s regardless.
sudo setsid bash -c "echo -1000 > /proc/self/oom_score_adj; echo \$\$ > $OUT/watchdog_pid; sleep 240; $OUT/restore.sh" > /dev/null 2>&1 < /dev/null &
if [ $TUNE = 1 ]; then
	sudo sysctl -qw vm.min_free_kbytes=$MIN_FREE_KB vm.watermark_scale_factor=1 vm.watermark_boost_factor=0 vm.lowmem_reserve_ratio="0 0 0 0 0"
fi
sudo sync; echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null
WANT=$((LOW_MB + HEADROOM))
F=$(free_mb)
# Coarse: hugepages, leaving ~600 MB above the target for the exact filler.
ADD=$(( (F - WANT - 600) / 2 )); [ $ADD -lt 0 ] && ADD=0
echo $((HP0 + ADD)) | sudo tee /proc/sys/vm/nr_hugepages > /dev/null
event "hugepage ballast: asked $ADD pages, got $(( $(cat /proc/sys/vm/nr_hugepages) - HP0 )); free $(free_mb) MB"
echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null
# Exact: the lowest free memory seen over 2 s (PageRank's usage ripples) lands on WANT.
MINF=$(free_kb); for _ in $(seq 200); do f=$(free_kb); [ $f -lt $MINF ] && MINF=$f; sleep 0.01; done
FILL=$(( MINF / 1024 - WANT )); [ $FILL -lt 0 ] && FILL=0
sudo taskset -c $MON_CPU python3 $M/filler.py $FILL $OUT/filler_ready > /dev/null 2>&1 &
wait_for $OUT/filler_ready ready 60 || event "filler never became ready"
sleep 1
MINF=$(free_kb); for _ in $(seq 100); do f=$(free_kb); [ $f -lt $MINF ] && MINF=$f; sleep 0.01; done
grep -E "^Node 0, zone|^ +(min|low|high|managed|protection) |nr_free_pages" /proc/zoneinfo > $OUT/zoneinfo
grep -E "MemFree|MemAvailable|^Cached|Buffers|HugePages_Total|SUnreclaim|SReclaimable" /proc/meminfo > $OUT/meminfo_start
# For the plots: the box usage at which Nu's low mark is reached.
HIGH_MB=$(( ($(cat $CG/memory.current) >> 20) + MINF / 1024 - LOW_MB )); echo $HIGH_MB > $OUT/high_mb
event "start high_mb=$HIGH_MB low_mb=$LOW_MB n=$N rate_mb=0 target_mb=$TARGET yaml=$YAML be=pagerank be_k=$BE_K be_k_dest=$BE_K_DEST pr_mode=$PR_MODE pr_threads=$PR_THREADS headroom_mb=$HEADROOM hog=\"$HOG\" machine_fill=1 tune=$TUNE min_free_kb=$(sysctl -n vm.min_free_kbytes) filler_mb=$FILL free_mb=$((MINF / 1024))"
event "pagerank holding $TARGET MB; machine free $((MINF / 1024)) MB (low mark $LOW_MB)"
sudo dmesg -C
taskset -c $MON_CPU python3 $M/free_fast.py 500 $OUT/free_fast.log &
FREEP=$!
sleep 3

# 4. LC load.
if [ -n "$HOG" ]; then
	event "hog start"
	sudo pkill -USR1 -x hog
	wait_for $OUT/hog.log done 60 && event "hog done; machine free $(free_mb) MB" || event "hog did NOT finish within 60 s; machine free $(free_mb) MB"
	sleep 2
else
sudo taskset -c $MON_CPU python3 $M/procsample.py 1000 $OUT/proc.log $(pgrep -x redis-server) $CG &
PROC=$!
event "loadgen start"
ssh -n sr05 "bash -c 'cd ~/lg-trace && sudo rm -rf $RAWDIR && sudo ./loadgen $YAML'" > $OUT/loadgen.log 2>&1
event "loadgen done; machine free $(free_mb) MB"

fi

# 5. Tear down and collect.
sudo dmesg | grep -i -E "out of memory|oom-kill|Killed process|page allocation failure" > $OUT/oom
pgrep -x pagerank > /dev/null && echo alive > $OUT/be_alive || echo dead > $OUT/be_alive
sleep 2
cleanup; trap - EXIT
cp $IOK_LOG $OUT/iok
[ -n "$HOG" ] || scp -q "sr05:$RAWDIR/*.bin" $OUT/raw.bin
scp -q "sr02:$OUT/dest" "sr02:$OUT/ctrl" "sr02:$OUT/iok_sr02" "sr02:$OUT/samples_sr02" $OUT/ 2>/dev/null
echo "BE at the end: $(cat $OUT/be_alive); OOM/alloc-failure lines: $(wc -l < $OUT/oom)"; head -3 $OUT/oom | cut -c1-160
echo "out: $OUT"
