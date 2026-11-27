#!/bin/bash
# Two Quicksand SocialNetwork instances colocated on sr04; app A's load steps
# up partway through, app B's stays constant. sr05 joins both apps empty after
# their state is loaded, so it is the only place either can scale out to.
#
#   sr02  clients (isolated nodes): A 18.18.1.100, B 18.18.1.101
#   sr04  main servers holding all state: A 18.18.1.2, B 18.18.1.5
#   sr05  controllers (A 18.18.1.1, B 18.18.1.4; the controller keeps one
#         global proclet map with a fixed main-proclet id, so each app needs
#         its own) and the destination servers: A 18.18.1.3, B 18.18.1.6
#
#   run.sh A_MOPS A_STEP_AT_S A_STEP_MOPS B_MOPS [DURATION_S]
#   NO_DEST=1 run.sh ...     never start sr05's servers (calibration)
#
# iokernels run "ias noht 0-27": cores 0-1 for the iokernel, 2-27 for
# runtimes, hyperthread siblings unused. Both apps are BE (Nu hardcodes it).
# Run on sr04. Results go to logs/run_<time>/.
set -u
[ "${1:-}" = --cleanup ] && CLEANUP_ONLY=1
A_MOPS=${1:-0}
A_STEP_AT=${2:-0}
A_STEP_MOPS=${3:-0}
B_MOPS=${4:-0}
DUR=${5:-40}
IOK_ARGS="ias noht 0-27"

QS=/home/bcwh/git/Quicksand
SN=$QS/app/socialNetwork/quicksand
MAIN=$SN/build/src/main
DIR=$QS/exp/social_net/colocate_autoscale
RUN=run_$(date +%Y%m%d-%H%M%S)
OUT=$DIR/logs/$RUN
GO=$OUT/go

now_us() { echo $(($(date +%s%N) / 1000)); }
event() { echo "$(now_us) $*" | tee -a $OUT/events; }
die() { event "FAILED: $*"; cleanup; exit 1; }
# Remote shells are fish; always run scripts through bash.
remote() { ssh $1 bash -s; }

# wait_for <local|host> <file> <pattern> <timeout_s> [min_count]
wait_for() {
	local script="timeout $4 bash -c 'until [ \$(cat $2 2>/dev/null | grep -c -e \"$3\") -ge ${5:-1} ]; do sleep 0.5; done'"
	if [ $1 = local ]; then bash -c "$script"; else remote $1 <<<"$script"; fi
}

cleanup() {
	local gone='for p in iokerneld ctrl_main main cpu_sampler.sh; do
		sudo pkill -9 -x $p; done
	timeout 120 bash -c "while pgrep -x \"iokerneld|ctrl_main|main\" >/dev/null; do sleep 0.5; done"
	true'
	bash -c "$gone"
	for h in sr02 sr05; do remote $h <<<"$gone"; done
	sleep 1
}

preflight() {
	local ok=1 h want=$(md5sum < $MAIN | cut -c1-32)
	for h in local sr02 sr05; do
		local check='echo $(cat /proc/sys/kernel/randomize_va_space) $(lsmod | grep -c "^ksched") $(md5sum < '$MAIN' | cut -c1-32)'
		local got
		if [ $h = local ]; then got=$(bash -c "$check"); else got=$(remote $h <<<"$check"); fi
		[ "$got" = "0 1 $want" ] || { echo "preflight $h: aslr ksched md5 = $got"; ok=0; }
	done
	[ $ok = 1 ]
}

if [ "${1:-}" = --cleanup ]; then cleanup; exit 0; fi
preflight || { echo "sync binaries first"; exit 1; }
mkdir -p $OUT
ln -sfn $RUN $DIR/logs/latest
for h in sr02 sr05; do ssh $h mkdir -p $OUT; done
echo "== $RUN A=$A_MOPS->$A_STEP_MOPS@${A_STEP_AT}s B=$B_MOPS duration=${DUR}s"
cleanup
event start a_mops=$A_MOPS a_step_at_s=$A_STEP_AT a_step_mops=$A_STEP_MOPS b_mops=$B_MOPS duration_s=$DUR no_dest=${NO_DEST:-}

# 1. iokernels. sr02's first mlx5 port is 100G; use the 400G one.
sudo bash -c "nohup $QS/caladan/iokerneld $IOK_ARGS > $OUT/iok_sr04 2>&1 &"
remote sr05 <<<"sudo bash -c \"nohup $QS/caladan/iokerneld $IOK_ARGS > $OUT/iok_sr05 2>&1 &\""
remote sr02 <<<"sudo bash -c \"nohup $QS/caladan/iokerneld $IOK_ARGS nicpci 0000:9c:00.0 > $OUT/iok_sr02 2>&1 &\""
wait_for local $OUT/iok_sr04 "running dataplane" 60 &&
	wait_for sr05 $OUT/iok_sr05 "running dataplane" 60 &&
	wait_for sr02 $OUT/iok_sr02 "running dataplane" 60 || die "iokernel"
event iokernels_up

# 2. One controller per app, one core each.
remote sr05 <<-EOS
cd $OUT
sudo bash -c "nohup stdbuf -o0 $QS/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 > $OUT/ctrl_a 2>&1 &"
sudo bash -c "nohup stdbuf -o0 $QS/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.4 > $OUT/ctrl_b 2>&1 &"
EOS
sleep 5
event ctrls_up

# 3. Clients: isolated nodes (no proclets placed there except the pinned
# client), 13 guaranteed cores each so they don't disturb each other.
remote sr02 <<-EOS
cd $OUT
sudo bash -c "nohup stdbuf -o0 $MAIN -l 1 -t 18.18.1.1 -i 18.18.1.100 -k 13 -g 13 --isol > $OUT/client_a 2>&1 &"
sudo bash -c "nohup stdbuf -o0 $MAIN -l 1 -t 18.18.1.4 -i 18.18.1.101 -k 13 -g 13 --isol > $OUT/client_b 2>&1 &"
EOS
sleep 5
event clients_up

# 4. Main servers on sr04. Each loads soc-delicious, creates its client
# proclet on sr02, and the client waits for $GO.
cd $SN
sudo bash -c "nohup stdbuf -o0 $MAIN -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -- 18.18.1.100 $A_MOPS $A_STEP_AT $A_STEP_MOPS $DUR $OUT/a_ $GO > $OUT/main_a 2>&1 &"
sudo bash -c "nohup stdbuf -o0 $MAIN -m -l 1 -t 18.18.1.4 -i 18.18.1.5 -- 18.18.1.101 $B_MOPS 0 0 $DUR $OUT/b_ $GO > $OUT/main_b 2>&1 &"
wait_for sr02 $OUT/client_a "client ready" 900 &&
	wait_for sr02 $OUT/client_b "client ready" 900 || die "graph load"
event graphs_loaded

# 5. Destination servers join both apps holding nothing.
if [ -z "${NO_DEST:-}" ]; then
	remote sr05 <<-EOS
	cd $OUT
	sudo bash -c "nohup stdbuf -o0 $MAIN -l 1 -t 18.18.1.1 -i 18.18.1.3 > $OUT/dest_a 2>&1 &"
	sudo bash -c "nohup stdbuf -o0 $MAIN -l 1 -t 18.18.1.4 -i 18.18.1.6 > $OUT/dest_b 2>&1 &"
	EOS
	timeout 120 bash -c "until [ \"\$(ssh sr05 tail -1 $OUT/ctrl_a | awk '{print \$3}')\" = 3 ] &&
		[ \"\$(ssh sr05 tail -1 $OUT/ctrl_b | awk '{print \$3}')\" = 3 ]; do sleep 1; done" || die "destination join"
	sleep 3
	event destinations_up
fi

# 6. CPU samplers, then go.
sudo bash -c "nohup $DIR/cpu_sampler.sh 18.18.1.2 18.18.1.5 > $OUT/cpu_sr04 2>&1 &"
remote sr05 <<<"sudo bash -c \"nohup $DIR/cpu_sampler.sh 18.18.1.3 18.18.1.6 > $OUT/cpu_sr05 2>&1 &\""
remote sr02 <<<"sudo touch $GO"
event go
wait_for sr02 $OUT/client_a "client done" $((DUR * 4 + 300)) &&
	wait_for sr02 $OUT/client_b "client done" 120 || event "client did not finish"
event clients_done

cleanup
for h in sr02 sr05; do scp -q "$h:$OUT/*" $OUT/; done
sudo chown -R $(id -u):$(id -g) $OUT
event finished
for c in a b; do echo "$c: $(grep -A1 real_mops $OUT/client_$c | tail -1)"; done
