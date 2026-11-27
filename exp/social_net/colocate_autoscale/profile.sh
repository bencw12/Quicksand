#!/bin/bash
# profile.sh <ip> <at_s> <dur_s> <out_dir> : after <at_s> seconds, sample the
# Nu runtime started with "-i <ip>" for <dur_s> seconds (perf, 999 Hz, LBR
# call graphs), then write text reports next to the data:
#   perf_<ip>.txt     flat, by symbol
#   perf_<ip>_dso.txt flat, by binary / library / kernel
#   perf_<ip>_cg.txt  call graphs (callers of the hottest symbols)
#   perf_<ip>_cpu.txt, _tid.txt, _tidsym.txt, _cpusym.txt  by CPU, thread,
#                     thread and symbol, CPU and symbol (perf_<ip>.data kept)
ip=$1 at=$2 dur=$3 out=$4
PERF=perf
$PERF --version >/dev/null 2>&1 || PERF=$(ls /usr/lib/linux-tools/*/perf | tail -1)
pid=0
for p in $(pgrep -x main); do
	tr '\0' ' ' < /proc/$p/cmdline | grep -q -- "-i $ip " && pid=$p
done
[ $pid = 0 ] && { echo "no runtime for $ip"; exit 1; }
sleep $at
data=$out/perf_$ip.data
$PERF record -q -F 999 --sample-cpu --call-graph lbr -p $pid -o $data -- sleep $dur
$PERF report -q -i $data --stdio --no-children -g none --sort sym \
	--percent-limit 0.2 > $out/perf_$ip.txt 2>/dev/null
$PERF report -q -i $data --stdio --no-children -g none --sort dso \
	> $out/perf_${ip}_dso.txt 2>/dev/null
$PERF report -q -i $data --stdio --no-children -g caller,0.5,callee --sort sym \
	--percent-limit 1 > $out/perf_${ip}_cg.txt 2>/dev/null
$PERF report -q -i $data --stdio --no-children -g none --sort cpu \
	> $out/perf_${ip}_cpu.txt 2>/dev/null
$PERF report -i $data --stdio --no-children -g none --sort pid \
	> $out/perf_${ip}_tid.txt 2>&1
$PERF report -i $data --stdio --no-children -g none --sort pid,sym \
	--percent-limit 0.3 > $out/perf_${ip}_tidsym.txt 2>&1
$PERF report -q -i $data --stdio --no-children -g none --sort cpu,sym \
	--percent-limit 0.5 > $out/perf_${ip}_cpusym.txt 2>/dev/null
chmod a+r $data
echo "profiled $ip (pid $pid) from +${at}s for ${dur}s"
