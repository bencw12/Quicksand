#!/bin/bash
# pstest.sh HIGH_MB NUM_PROCLETS RATE_MB TARGET_MB HOLD_S
# Memory-pressure detection test, no migration: fresh native Redis in box/lc
# (idle), bench_memcg_grow as the only Nu server in box/be on sr04. Expects
# sr04's iokerneld running with `memcg /sys/fs/cgroup/box psmemlow N` and
# restarts ctrl_main on sr02 (18.18.1.1) itself. Logs to logs/pstest-<stamp>/.
set -u
HIGH_MB=$1; N=$2; RATE=$3; TARGET=$4; HOLD=$5
Q=/home/bcwh/git/Quicksand; CG=/sys/fs/cgroup/box
REDIS=/home/bcwh/sn-junction/rootfs/redis/usr/local/bin/redis-server
OUT=$Q/exp/memhigh/logs/pstest-$(date +%Y%m%d-%H%M%S); mkdir -p $OUT
IOK_LOG=$Q/exp/memhigh/logs/iok_sr04

# Fresh controller on sr02 every run (an lpid stays 'destroying' after a run).
ssh -n sr02 "sudo pkill -x ctrl_main; sleep 1; cd $OUT 2>/dev/null || mkdir -p $OUT; sudo bash -c 'nohup stdbuf -o0 $Q/bin/ctrl_main -k 1 -g 1 -p 1 -i 18.18.1.1 > $OUT/ctrl 2>&1 < /dev/null &'" > /dev/null 2>&1
sleep 4

# Fresh Redis every run (trace keys carry TTLs; never reuse an instance).
sudo pkill -x redis-server; sleep 1
echo max | sudo tee $CG/memory.high >/dev/null
sudo bash -c "echo \$\$ > $CG/lc/cgroup.procs; exec sudo -u $USER setsid -f $REDIS \
  --port 6379 --bind 192.10.10.104 --protected-mode no --save '' --appendonly no --logfile $OUT/redis.log" > /dev/null 2>&1 < /dev/null
sleep 1
echo $((HIGH_MB << 20)) | sudo tee $CG/memory.high >/dev/null
echo "box high=${HIGH_MB}MB current=$(( $(cat $CG/memory.current) >> 20 ))MB; $(grep 'ps: memory pressure from' $IOK_LOG | tail -1 | sed 's/.*ps: //')"
IOK_LINES=$(wc -l < $IOK_LOG)

# box memory monitor: unix_s box_mb be_mb lc_mb high_events
( while true; do echo "$(date +%s.%N) $(( $(cat $CG/memory.current)>>20 )) $(( $(cat $CG/be/memory.current)>>20 )) $(( $(cat $CG/lc/memory.current)>>20 )) $(awk '/^high/{print $2}' $CG/memory.events)"; sleep 0.1; done ) > $OUT/cg.log &
MON=$!

sudo bash -c "echo \$\$ > $CG/be/cgroup.procs; cd $OUT; exec timeout 180 stdbuf -o0 $Q/bin/bench_memcg_grow \
  -m -l 1 -t 18.18.1.1 -i 18.18.1.2 -k 4 -g 4 -- $N $RATE $TARGET $HOLD" > $OUT/grow 2>&1
echo "grower exit $?"
kill $MON
tail -n +$((IOK_LINES + 1)) $IOK_LOG > $OUT/iok
echo $((HIGH_MB)) > $OUT/high_mb
echo "out: $OUT"
