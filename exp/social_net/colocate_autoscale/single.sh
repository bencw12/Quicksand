#!/bin/bash
# One Quicksand SocialNetwork app, kthreads capped, optional load step.
#
#   sr02  client (isolated node), 18.18.1.100
#   sr05  controller, 18.18.1.1
#   MAIN_HOST=sr04 (default): main server on sr04 (18.18.1.2) holding all
#         state; sr05's server (18.18.1.3) joins empty after the graph is
#         loaded unless NO_DEST=1
#   MAIN_HOST=sr05: main server on sr05 (18.18.1.3), no other server
#
#   single.sh MOPS STEP_AT_S STEP_MOPS [DURATION_S]
#     STEP_AT_S and STEP_MOPS may be comma-separated lists, e.g.
#     single.sh 0.2 15,35 0.9,0.2 55   (0 0: constant load)
#   K=22 (default)   kthreads for the main server runtime (no bursting past it)
#   DEST_K=$K        kthreads for the destination runtime on sr05
#   PS_EXTRA=1       migrate on extra cores: the main server's iokernel runs
#                    with psextra and its runtime gets K+HANDLERS kthreads;
#                    the last HANDLERS (CALADAN_PS_RESERVED_KTHREADS) run
#                    nothing but the migration handlers, and requests get
#                    the other K
#   HANDLERS=3       migration handlers; must match the build's
#                    Migrator::kTransmitProcletNumThreads
#   PS_THRESH=5000   us of congestion before the main server's iokernel
#                    signals CPU pressure
#   PS_HOLD=0        us it keeps signalling pressure after congestion ends,
#                    so a migration round moves more proclets
#   SRV_ARGS=...     extra Nu/Caladan options for every server runtime,
#                    e.g. --nocpups (don't react to CPU pressure)
#   MIX=55,30,14,1   percent of user timeline, home timeline, compose post
#                    and remove posts requests (follow gets the remainder);
#                    MIX=65,35,0,0 is read-only
#   INIT_POSTS=1     give every user 1-20 posts while loading the graph
#   TL=1,1,100       timeline reads: posts per read, and the range the first
#                    post's position is drawn from (10,0,0: newest 10 posts)
#   ZIPF=0           Zipf exponent for picking users (0: uniform)
#   DEST_AT=S        the destination joins S s into the run instead of before
#                    it (e.g. after a warmup at peak load, so shards finish
#                    splitting before anything can migrate)
#   NO_BATCH=1       send RPCs without the adaptive batching wait
#   HYBRID=nu        the Nu artifact's architecture: pinned entry, ids in timelines
#   HYBRID=1         store whole posts in the timelines (capped at 20) so a
#                    read is one call served inside the user's shard
#   GRAPH=name       datasets/social-graph/<name> (default soc-delicious;
#                    socfb-Princeton12 or socfb-Reed98 load much faster)
#   PROFILE="AT DUR" perf-sample every server runtime from AT s to AT+DUR s
#                    of the run (profile.sh: perf_<ip>*.txt)
#
# Every server runtime logs Caladan's summed cycle counters to stat_<ip>
# (CALADAN_STAT_LOG): program_cycles is time running uthreads, sched_cycles
# time in the scheduler loop (polling, stealing, spinning before parking).
# Each also writes census_<ip> (NU_PROCLET_LOG): every 500 ms, the count,
# memory and CPU load of the proclets present there, by kind (service shard,
# data shard, shard mapping, other). Migrations are logged with their kind in
# srv_<ip> ("Transmit proclet: kind = ...").
# Run on sr04. Results go to logs/single_<time>/.
set -u
MOPS=${1:-0}
STEP_AT=${2:-0}
STEP_MOPS=${3:-0}
DUR=${4:-45}
K=${K:-22}
MAIN_HOST=${MAIN_HOST:-sr04}
DEST_K=${DEST_K:-$K}
MAIN_K=$K
RESERVED=0
HANDLERS=${HANDLERS:-3}
[ -n "${PS_EXTRA:-}" ] && MAIN_K=$((K + HANDLERS)) && RESERVED=$HANDLERS
MIX=${MIX:-55,30,14,1}
INIT_POSTS=${INIT_POSTS:-0}
IOK_ARGS="ias noht 0-27"

QS=/home/bcwh/git/Quicksand
SN=$QS/app/socialNetwork/quicksand
MAIN=$SN/build/src/main
DIR=$QS/exp/social_net/colocate_autoscale
RUN=single_$(date +%Y%m%d-%H%M%S)
OUT=$DIR/logs/$RUN
GO=$OUT/go

now_us() { echo $(($(date +%s%N) / 1000)); }
event() { echo "$(now_us) $*" | tee -a $OUT/events; }
die() { event "FAILED: $*"; cleanup; exit 1; }
# Remote shells are fish; always run scripts through bash.
remote() { ssh $1 bash -s; }
# on <sr04|host> : run stdin as a bash script there
on() { if [ $1 = sr04 ]; then bash -s; else remote $1; fi; }

# wait_for <host> <file> <pattern> <timeout_s>
wait_for() {
	on $1 <<<"timeout $4 bash -c 'until grep -q -e \"$3\" $2 2>/dev/null; do sleep 0.5; done'"
}

cleanup() {
	local gone='timeout 300 bash -c "while pgrep -x profile.sh >/dev/null; do sleep 1; done"
	for p in iokerneld ctrl_main main cpu_sampler.sh task_sampler.sh; do
		sudo pkill -9 -x $p; done
	timeout 120 bash -c "while pgrep -x \"iokerneld|ctrl_main|main\" >/dev/null; do sleep 0.5; done"
	true'
	bash -c "$gone"
	for h in sr02 sr05; do remote $h <<<"$gone"; done
	sleep 1
}

preflight() {
	local ok=1 h want=$(md5sum < $MAIN | cut -c1-32)
	for h in sr04 sr02 sr05; do
		local got=$(on $h <<<'echo $(cat /proc/sys/kernel/randomize_va_space) $(lsmod | grep -c "^ksched") $(md5sum < '$MAIN' | cut -c1-32)')
		[ "$got" = "0 1 $want" ] || { echo "preflight $h: aslr ksched md5 = $got"; ok=0; }
	done
	[ $ok = 1 ]
}

# server <host> <ip> [-m -- app args...] : start a server runtime
server() {
	local h=$1 ip=$2 k=$3 res=0
	shift 3
	[ $ip = $MAIN_IP ] && res=$RESERVED
	on $h <<-EOS
	cd $SN; sudo bash -c "nohup env SN_GRAPH=${GRAPH:-soc-delicious} SN_HYBRID=${HYBRID:-0} NU_RPC_NO_BATCH=${NO_BATCH:-0} NU_RPC_LOG=$OUT/rpc_$ip CALADAN_PS_RESERVED_KTHREADS=$res CALADAN_STAT_LOG=$OUT/stat_$ip NU_PROCLET_LOG=$OUT/census_$ip stdbuf -o0 $MAIN -l 1 -t 18.18.1.1 -i $ip -k $k ${SRV_ARGS:-} $* > $OUT/srv_$ip 2>&1 &"
	EOS
}

if [ "${1:-}" = --cleanup ]; then cleanup; exit 0; fi
case $MAIN_HOST in
sr04) MAIN_IP=18.18.1.2 ;;
sr05) MAIN_IP=18.18.1.3; NO_DEST=1 ;;
*) echo "MAIN_HOST must be sr04 or sr05"; exit 1 ;;
esac
preflight || { echo "sync binaries first"; exit 1; }
mkdir -p $OUT
ln -sfn $RUN $DIR/logs/latest
for h in sr02 sr05; do ssh $h mkdir -p $OUT; done
echo "== $RUN main=$MAIN_HOST k=$K mops=$MOPS->$STEP_MOPS@${STEP_AT}s duration=${DUR}s dest=${NO_DEST:+none}"
cleanup
event start mops=$MOPS step_at_s=$STEP_AT step_mops=$STEP_MOPS duration_s=$DUR k=$K dest_k=$DEST_K ps_extra=${PS_EXTRA:-} handlers=$HANDLERS ps_thresh=${PS_THRESH:-} ps_hold=${PS_HOLD:-} main_host=$MAIN_HOST mix=$MIX init_posts=$INIT_POSTS tl=${TL:-1,1,100} zipf=${ZIPF:-0} hybrid=${HYBRID:-0} no_batch=${NO_BATCH:-0} dest_at=${DEST_AT:-} no_dest=${NO_DEST:-} srv_args=$(echo ${SRV_ARGS:-} | tr " " _)

# 1. iokernels. sr02's first mlx5 port is 100G; use the 400G one.
for h in sr04 sr05; do
	args="$IOK_ARGS"
	[ $h = $MAIN_HOST ] && [ -n "${PS_EXTRA:-}" ] && args="$args psextra"
	[ $h = $MAIN_HOST ] && [ -n "${PS_THRESH:-}" ] && args="$args psthresh $PS_THRESH"
	[ $h = $MAIN_HOST ] && [ -n "${PS_HOLD:-}" ] && args="$args pshold $PS_HOLD"
	on $h <<<"sudo bash -c \"nohup $QS/caladan/iokerneld $args > $OUT/iok_$h 2>&1 &\""
done
remote sr02 <<<"sudo bash -c \"nohup $QS/caladan/iokerneld $IOK_ARGS nicpci 0000:9c:00.0 > $OUT/iok_sr02 2>&1 &\""
for h in sr04 sr05 sr02; do
	wait_for $h $OUT/iok_$h "running dataplane" 60 || die "iokernel $h"
done
event iokernels_up

# 2. Controller, one core. Its runtime sometimes hangs during startup
# before it prints its stats header, and servers then fail to dial it, so
# restart it until the header shows up.
for try in 1 2 3; do
	remote sr05 <<<"cd $OUT; sudo bash -c \"nohup stdbuf -o0 $QS/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 > $OUT/ctrl 2>&1 &\""
	wait_for sr05 $OUT/ctrl "^wall_us" 10 && break
	event "controller hung at startup (try $try), restarting"
	remote sr05 <<<"sudo pkill -x ctrl_main; sleep 1"
	[ $try = 3 ] && die "controller"
done
sleep 2
event ctrl_up

# 3. Client: isolated node, 13 guaranteed cores (as in run.sh).
remote sr02 <<<"cd $OUT; sudo bash -c \"nohup stdbuf -o0 $MAIN -l 1 -t 18.18.1.1 -i 18.18.1.100 -k 13 -g 13 --isol > $OUT/client 2>&1 &\""
sleep 5
event client_up

# 4. Main server: loads soc-delicious, creates the client proclet on sr02,
# which waits for $GO.
server $MAIN_HOST $MAIN_IP $MAIN_K -m -- 18.18.1.100 $MOPS $STEP_AT $STEP_MOPS $DUR $OUT/ $GO $MIX $INIT_POSTS ${TL:-1,1,100} ${ZIPF:-0}
wait_for sr02 $OUT/client "client ready" 3600 || die "graph load"
event graph_loaded

# 5. Destination joins holding nothing, now or (DEST_AT) during the run.
join_dest() {
	server sr05 18.18.1.3 $DEST_K
	timeout 120 bash -c "until [ \"\$(ssh sr05 tail -1 $OUT/ctrl | awk '{print \$3}')\" = 3 ]; do sleep 1; done" || die "destination join"
	sleep 3
	event destination_up
}
# sr05's samplers and profiler; they find the runtime when they start.
watch_dest() {
	remote sr05 <<<"sudo bash -c \"nohup $DIR/cpu_sampler.sh 18.18.1.3 > $OUT/cpu_sr05 2>&1 &\""
	if [ -n "${PROFILE:-}" ]; then
		local p=($PROFILE) at=$(( ${PROFILE%% *} - ($(now_us) - GO_US) / 1000000 ))
		remote sr05 <<<"sudo bash -c \"nohup $DIR/profile.sh 18.18.1.3 $at ${p[1]} $OUT > $OUT/profile_18.18.1.3 2>&1 &\""
	fi
}
[ -z "${NO_DEST:-}" ] && [ -z "${DEST_AT:-}" ] && join_dest

# 6. CPU samplers, then go.
sudo bash -c "nohup $DIR/cpu_sampler.sh 18.18.1.2 > $OUT/cpu_sr04 2>&1 &"
sudo bash -c "nohup $DIR/task_sampler.sh $MAIN_IP > $OUT/tasks_$MAIN_IP 2>&1 &"
remote sr02 <<<"sudo touch $GO"
GO_US=$(now_us)
event go
if [ -n "${PROFILE:-}" ]; then
	set -- $PROFILE
	sudo bash -c "nohup $DIR/profile.sh $MAIN_IP $1 $2 $OUT > $OUT/profile_$MAIN_IP 2>&1 &"
	event "profiling from +$1 s for $2 s"
fi
if [ -z "${NO_DEST:-}" ]; then
	if [ -n "${DEST_AT:-}" ]; then
		# the client's clock starts about 1.1 s after go
		sleep $(echo "$DEST_AT + 1.1 - ($(now_us) - $GO_US) / 1000000" | bc -l)
		join_dest
	fi
	watch_dest
fi
wait_for sr02 $OUT/client "client done" $((DUR * 4 + 300)) || event "client did not finish"
event client_done

cleanup
for h in sr02 sr05; do scp -q "$h:$OUT/*" $OUT/; done
sudo chown -R $(id -u):$(id -g) $OUT
event finished
echo "client: $(grep -A1 real_mops $OUT/client | tail -1)"
