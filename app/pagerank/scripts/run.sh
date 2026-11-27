#!/bin/bash
# Run one Quicksand PageRank configuration.
#
#   run.sh <mode> <P> <threads/part> "<host:ip:kthreads> ..." [app key=val ...]
#
# The first server is the main server. The controller (18.18.1.1) runs on
# $CTRL_HOST (default sr05). Each host gets one iokerneld. Servers ignore CPU/memory pressure
# (--nomemps --nocpups) so nothing migrates during throughput runs.
# Logs: results/runs/<stamp>_<mode>_P<P>_t<threads>_<n>srv/
# A sampler records per-process CPU time and RSS every 0.5 s on every host.
set -u
MODE=$1; P=$2; TH=$3; SERVERS=($4); shift 4
EXTRA="$*"
QS=/home/bcwh/git/Quicksand
BIN=$QS/app/pagerank/quicksand/pagerank
GRAPH=${GRAPH:-/home/bcwh/git/be-app/gapbs/benchmark/graphs/twitter.prg}
CTRL_IP=18.18.1.1
declare -A IOK_CORES=([sr04]="0-27" [sr05]="4-27")
RUN=$(date +%Y%m%d-%H%M%S)_${MODE}_P${P}_t${TH}_${#SERVERS[@]}srv
OUT=$QS/app/pagerank/results/runs/$RUN
mkdir -p $OUT

CTRL_HOST=${CTRL_HOST:-sr05}
hosts=$(for s in "${SERVERS[@]}"; do echo ${s%%:*}; done; echo $CTRL_HOST)
hosts=$(echo "$hosts" | sort -u)
on() { local h=$1; shift; if [ $h = sr04 ]; then bash -c "$*"; else ssh -n $h "bash -c '$*'"; fi; }
on_bg() { local h=$1; shift; if [ $h = sr04 ]; then bash -c "$*" & else ssh -n $h "bash -c '$*'" & fi; }

cleanup() {
	for h in $hosts; do
		on $h "sudo pkill -9 -x pagerank; sudo pkill -9 -x ctrl_main; sudo pkill -9 -x iokerneld; pkill -x pr_sampler.sh; true" 2>/dev/null
	done
	for h in $hosts; do
		on $h "timeout 60 bash -c \"while pgrep -x \\\"iokerneld|ctrl_main|pagerank\\\" >/dev/null; do sleep 0.3; done\"; true"
	done
}
wait_for() { # host file pattern timeout
	on $1 "timeout $4 bash -c \"until grep -q \\\"$3\\\" $2 2>/dev/null; do sleep 0.3; done\""
}

# Every host must run the identical binary.
want=$(md5sum < $BIN | cut -c1-32)
for h in $hosts; do
	[ $h = sr04 ] && continue
	rsync -a $BIN $QS/app/pagerank/scripts/pr_sampler.sh $h:$(dirname $BIN)/ 2>/dev/null
	rsync -a $QS/app/pagerank/scripts/pr_sampler.sh $h:$QS/app/pagerank/scripts/
	got=$(ssh -n $h "md5sum < $BIN" | cut -c1-32)
	[ "$got" = "$want" ] || { echo "binary mismatch on $h"; exit 1; }
done

trap 'cleanup; exit 1' INT
cleanup
echo "== $RUN: $MODE P=$P threads=$TH servers=${SERVERS[*]} $EXTRA" | tee $OUT/info
for h in $hosts; do
	on $h "mkdir -p $OUT; sudo bash -c \"nohup $QS/caladan/iokerneld ias noht ${IOK_CORES[$h]} > $OUT/iok_$h 2>&1 &\""
done
for h in $hosts; do wait_for $h $OUT/iok_$h "running dataplane" 60 || { echo "iokernel $h failed"; cleanup; exit 1; }; done
on $CTRL_HOST "cd $OUT; sudo bash -c \"nohup stdbuf -o0 $QS/bin/ctrl_main -k 1 -g 1 -p 1 -i $CTRL_IP > $OUT/ctrl 2>&1 &\""
wait_for $CTRL_HOST $OUT/ctrl "register_node" 30 || { echo "controller failed"; cleanup; exit 1; }
sleep 1

# CPU/RSS sampler on every host: "time pid cpu_ticks rss_kb"
for h in $hosts; do
	on_bg $h "setsid $QS/app/pagerank/scripts/pr_sampler.sh $OUT/samples_$h > /dev/null 2>&1 < /dev/null"
done

ips=""
for i in "${!SERVERS[@]}"; do
	IFS=: read h ip k <<< "${SERVERS[$i]}"
	ips="$ips${ips:+,}$ip"
	[ $i = 0 ] && continue
	on $h "cd $OUT; sudo bash -c \"nohup stdbuf -o0 $BIN -l 1 -t $CTRL_IP -i $ip -k $k -g $k --nomemps --nocpups > $OUT/srv_$i 2>&1 &\""
done
sleep 5
IFS=: read h ip k <<< "${SERVERS[0]}"
on $h "cd $OUT; sudo bash -c \"nohup stdbuf -o0 $BIN -m -l 1 -t $CTRL_IP -i $ip -k $k -g $k --nomemps --nocpups -- $MODE $GRAPH $P $TH $ips $EXTRA > $OUT/main 2>&1 &\""
wait_for $h $OUT/main "DONE\\|FAILED\\|Abort\\|BUG\\|panic" ${TIMEOUT:-1200}
sleep 1
for h in $hosts; do [ $h = sr04 ] || scp -q "$h:$OUT/*" $OUT/ 2>/dev/null; done
cleanup
grep -E "load\+build|DONE|top" $OUT/main
echo "out: $OUT"
