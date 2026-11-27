#!/bin/bash
# Quicksand SocialNetwork as the LC task on one runtime (no destination, so nothing migrates), with
# synthetic BE antagonists started and stopped in phases while the load runs, to look for
# memory-bandwidth interference. sr04: main server (18.18.1.2, NU_PRIORITY=lc) + antagonist (18.18.1.20, BE).
# sr05: controller (18.18.1.1) and client (18.18.1.100, 13 guaranteed cores). Run on sr04.
# Both NICs must be at MTU 9000 (Nu sets host_mtu 9000); at 1500 on sr04 the client hangs at "benching...".
#
#   run.sh MOPS [STEP_AT_S STEP_MOPS]     (comma-separated step lists, as colocate_autoscale/single.sh)
#   PHASES="none:15 spin:15 none:10 copy:15"   antagonist per phase (none spin scan copy set) and seconds
#   K=26 (server kthreads)  BE_T=26 (antagonist threads)  MIX=65,35,0,0  GRAPH=soc-delicious
# Logs to logs/<stamp>/: events (us), client, timeseries* (client p99/p99.9 per 10 ms / 100 ms),
#   membw.csv (perf, 100 ms, starts at membw-start.txt), cpu (us, ticks of server, ticks of antagonist)
set -u
MOPS=${1:-0.5}; STEP_AT=${2:-0}; STEP_MOPS=${3:-0}
PHASES=${PHASES:-"none:15 spin:15 none:10 scan:15 none:10 copy:15 none:10 set:15 none:10"}
K=${K:-26}; BE_T=${BE_T:-26}; MIX=${MIX:-65,35,0,0}
DUR=0; for p in $PHASES; do DUR=$((DUR + ${p#*:})); done
QS=/home/bcwh/git/Quicksand; MAIN=${MAIN:-$QS/app/socialNetwork/quicksand/build/src/main}; SN=$QS/app/socialNetwork/quicksand
DIR=$QS/exp/social_net/bw; OUT=$DIR/logs/$(date +%Y%m%d-%H%M%S); GO=$OUT/go
now_us() { echo $(($(date +%s%N) / 1000)); }
event() { echo "$(now_us) $*" | tee -a $OUT/events; }
remote() { ssh sr05 bash -s; }
on() { if [ $1 = sr04 ]; then bash -s; else remote; fi; }
wait_for() { on $1 <<<"timeout $4 bash -c 'until grep -q -e \"$3\" $2 2>/dev/null; do sleep 0.5; done'"; }
cleanup() {
	local gone='for p in antag main ctrl_main iokerneld perf; do sudo pkill -9 -x $p; done
	timeout 120 bash -c "while pgrep -x \"iokerneld|ctrl_main|main|antag\" >/dev/null; do sleep 0.5; done"; true'
	bash -c "$gone"; remote <<<"$gone"; sleep 1
}
die() { event "FAILED: $*"; cleanup; exit 1; }
if [ "${1:-}" = --cleanup ]; then OUT=/tmp; cleanup; exit 0; fi

[ "$(md5sum < $MAIN)" = "$(ssh sr05 "bash -c 'md5sum < $MAIN'")" ] || { echo "binary differs on sr05"; exit 1; }
mkdir -p $OUT; ssh sr05 mkdir -p $OUT
cleanup
event start mops=$MOPS step_at_s=$STEP_AT step_mops=$STEP_MOPS k=$K be_t=$BE_T mix=$MIX phases=$(echo $PHASES | tr ' ' ,)

for h in sr04 sr05; do on $h <<<"sudo bash -c \"nohup $QS/caladan/iokerneld ias noht 0-27 > $OUT/iok_$h 2>&1 &\""; done
for h in sr04 sr05; do wait_for $h $OUT/iok_$h "running dataplane" 60 || die "iokernel $h"; done
for try in 1 2 3; do
	remote <<<"cd $OUT; sudo bash -c \"nohup stdbuf -o0 $QS/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 > $OUT/ctrl 2>&1 &\""
	wait_for sr05 $OUT/ctrl "^wall_us" 10 && break
	remote <<<"sudo pkill -x ctrl_main; sleep 1"; [ $try = 3 ] && die "controller"
done
sleep 2
remote <<<"cd $OUT; sudo bash -c \"nohup stdbuf -o0 $MAIN -l 1 -t 18.18.1.1 -i 18.18.1.100 -k 13 -g 13 --isol > $OUT/client 2>&1 &\""
sleep 5
(cd $SN; sudo bash -c "nohup env NU_PRIORITY=${PRIO:-lc} SN_GRAPH=${GRAPH:-soc-delicious} SN_HYBRID=0 stdbuf -o0 $MAIN -l 1 -t 18.18.1.1 -i 18.18.1.2 -k $K --nomemps --nocpups -m -- 18.18.1.100 $MOPS $STEP_AT $STEP_MOPS $DUR $OUT/ $GO $MIX 1 1,1,100 0 > $OUT/srv 2>&1 &")
wait_for sr05 $OUT/client "client ready" 3600 || die "graph load"
event graph_loaded

printf 'host_addr 18.18.1.20\nhost_netmask 255.255.255.0\nhost_gateway 18.18.1.1\nruntime_kthreads %s\nruntime_guaranteed_kthreads 0\nruntime_spinning_kthreads 0\nruntime_priority be\n' $BE_T > $OUT/antag.config
date +%s.%N > $OUT/membw-start.txt
sudo bash -c "nohup perf stat -a -x, -I 100 -e uncore_imc/cas_count_read/,uncore_imc/cas_count_write/ -o $OUT/membw.csv sleep 100000 > /dev/null 2>&1 &"
SRV=$(pgrep -x main | head -1)
# PERF_SRV=1: also count the server's cycles, instructions and last-level-cache misses each second (srvperf.csv)
[ -n "${PERF_SRV:-}" ] && { date +%s.%N > $OUT/srvperf-start.txt; sudo bash -c "nohup perf stat -p $SRV -x, -I 1000 -e cycles,instructions,cache-misses,cycle_activity.stalls_l3_miss -o $OUT/srvperf.csv sleep 100000 > /dev/null 2>&1 &"; }
ticks() { awk '{print $14 + $15}' /proc/$1/stat 2>/dev/null || echo 0; }
( while true; do a=$(pgrep -x antag | head -1); echo "$(now_us) $(ticks $SRV) $(ticks ${a:-0})"; sleep 0.2; done > $OUT/cpu ) & SAMPLER=$!
remote <<<"sudo touch $GO"
event go
sleep 1.1   # the client's clock starts about 1.1 s after go
for p in $PHASES; do
	name=${p%:*}; secs=${p#*:}
	event "phase $name start"
	[ $name != none ] && sudo bash -c "nohup $DIR/antag $OUT/antag.config $BE_T $name > $OUT/antag_$name 2>&1 &"
	sleep $secs
	[ $name != none ] && { sudo pkill -9 -x antag; }
	event "phase $name end"
done
wait_for sr05 $OUT/client "client done" ${DONE_WAIT:-120} || event "client did not finish"
event client_done
kill $SAMPLER
cleanup
scp -q "sr05:$OUT/*" $OUT/; sudo chown -R $(id -u):$(id -g) $OUT
event finished
echo "client: $(grep -A1 real_mops $OUT/client | tail -1)"
echo $OUT
