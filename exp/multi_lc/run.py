#!/usr/bin/env python3
"""Run several LC applications at once on sr04, each driven by its own client runtime on sr02.

    run.py TAG APP=SCHEDULE [APP=SCHEDULE ...] [--k 8] [--g 1] [--pressure]

Every application is its own logical process (own lpid) under one controller on sr04: a server
runtime on sr04 and an isolated client runtime on sr02 that only hosts the pinned open-loop client
proclet. All clients are released together (a "go" file), so the schedules share one clock.

APP is one of APPS below (kv1 kv2 silo sn1 sn2). SCHEDULE is "load:seconds,load:seconds,...": the
offered load changes instantly at each boundary. A load up to 2 is a fraction of the application's
capacity (CAPACITY below); anything larger is requests per second.

    run.py solo-kv1 kv1=0.1:10,0.5:10,0.8:10,0.1:10
    run.py all-10 kv1=0.1:30 kv2=0.1:30 silo=0.1:30 sn1=0.1:30 sn2=0.1:30

Output in logs/TAG/: meta.json, <app>/series.csv (t_s, unix_us, offered, replies, p50_us, p99_us,
p999_us per 100 ms), <app>/steps.json, cpu.csv (cores used by each server runtime), logs.
Servers react to CPU pressure only with --pressure; --dest HOST adds an empty runtime per application there
(started after loading, so nothing is placed on it) for them to migrate to.
"""
import argparse, json, os, shlex, subprocess, sys, threading, time

QS = os.path.expanduser("~/git/Quicksand")
LCAPP = os.path.expanduser("~/git/lc-app")
SN = QS + "/app/socialNetwork/quicksand"
HERE = os.path.dirname(os.path.abspath(__file__))
CLIENT = "sr02"
CTRL_IP = "10.40.44.10"
NET = "-n 255.255.0.0 -w 10.40.1.1"
MTU = os.environ.get("QS_MTU", "9000")

# kind, lpid, server ip (sr04), client ip (sr02), client kthreads
# One controller for all of them (ctl). This needs the controller change that keeps the main proclet's
# location per logical process (src/ctrl.cpp); stock Nu accepts only one main node per controller.
APPS = {
    "kv1": dict(kind="nukv", lpid=11, sip="10.40.44.21", cip="10.40.44.31", dip="10.40.44.51", ctl=CTRL_IP, ck=6),
    "kv2": dict(kind="nukv", lpid=12, sip="10.40.44.22", cip="10.40.44.32", dip="10.40.44.52", ctl=CTRL_IP, ck=6),
    # nomig: the Silo port's proclets are pinned (letting its shards migrate, LC_PIN=0, stalls it), so it
    # never reacts to CPU pressure and gets no destination runtime.
    "silo": dict(nomig=True, kind="silo", lpid=13, sip="10.40.44.23", cip="10.40.44.33", dip="10.40.44.53", ctl=CTRL_IP, ck=3),
    "sn1": dict(kind="sn", lpid=14, sip="10.40.44.24", cip="10.40.44.34", dip="10.40.44.54", ctl=CTRL_IP, ck=5),
    "sn2": dict(kind="sn", lpid=15, sip="10.40.44.25", cip="10.40.44.35", dip="10.40.44.55", ctl=CTRL_IP, ck=5),
}
EXE = {"nukv": LCAPP + "/ports/bin/qs_nukv", "silo": LCAPP + "/ports/bin/qs_silo", "sn": SN + "/build/src/main"}
# Requests per second taken as 100% load, with 8 server kthreads (see logs/cap-*).
CAPACITY = json.load(open(HERE + "/capacity.json")) if os.path.exists(HERE + "/capacity.json") else {}
# Runtimes sharing a host need static neighbour entries for each other. The controller runs on sr04,
# or on the destination host when there is one (so it is not on the machine that runs out of cores).
PEERS = ",".join([CTRL_IP] + [a["sip"] for a in APPS.values()])
PEERS_SRC = ",".join(a["sip"] for a in APPS.values())
PEERS_DST = ",".join([CTRL_IP] + [a["dip"] for a in APPS.values()])
SN_MIX = os.environ.get("SN_MIX", "65,35,0,0")


def sh(cmd, host=None, check=False):
    if host:
        cmd = f"ssh -o BatchMode=yes {host} {shlex.quote('bash -c ' + shlex.quote(cmd))}"
    return subprocess.run(cmd, shell=True, capture_output=True, text=True, check=check)


def stop(dest=None):
    kill = "for p in qs_nukv qs_silo main ctrl_main; do sudo pkill -9 -x $p; done; true"
    sh(kill)
    sh(kill, CLIENT)
    if dest:
        sh(kill, dest)
    time.sleep(1)


def parse_sched(app, s):
    steps = []
    for part in s.split(","):
        load, secs = part.split(":")
        load = float(load)
        rate = load * CAPACITY[APPS[app]["kind"]] if load <= 2 else load
        steps.append((rate, float(secs)))
    return steps


def start_app(name, steps, out, a):
    A, kind = APPS[name], APPS[name]["kind"]
    exe, d = EXE[kind], f"{out}/{name}"
    rd = f"/tmp/multi_lc/{os.path.basename(out)}/{name}"   # on the client host
    os.makedirs(d, exist_ok=True)
    sh(f"mkdir -p {rd}", CLIENT)
    base = f"-l {A['lpid']} -t {A['ctl']} {NET}"
    ps = "--nomemps" if a.pressure and not A.get("nomig") else "--nomemps --nocpups"
    env = {"NU_PRIORITY": "lc", "NU_MTU": MTU}
    if kind == "sn":
        env.update(SN_GRAPH=os.environ.get("SN_GRAPH", "soc-delicious"), SN_HYBRID="0")
        at, t = [], 0
        for _, secs in steps[:-1]:
            t += secs
            at.append(t)
        step_at = ",".join(f"{x:g}" for x in at) or "0"
        step_mops = ",".join(f"{r / 1e6:.6f}" for r, _ in steps[1:]) or "0"
        dur = sum(s for _, s in steps)
        app_args = (f"-- {A['cip']} {steps[0][0] / 1e6:.6f} {step_at} {step_mops} {dur:g} {rd}/ "
                    f"/tmp/multi_lc/go {SN_MIX} 1 1,1,100 0")
        cwd = SN
    else:
        env.update(LC_CLIENT_IP=A["cip"], LC_LOAD=",".join(f"{r:.0f}:{s:g}" for r, s in steps), LC_OUT=d + "/",
                   LC_GO="/tmp/multi_lc/go", LC_ARCH="hybrid", LC_PLACE="one", LC_IP_A=A["sip"], LC_IP_B=A["sip"])
        if kind == "silo":
            env["NU_RPC_POOL"] = "32"
        env.update({k: v for k, v in os.environ.items() if k.startswith(("LC_", "KV_", "SILO_"))})
        app_args, cwd = "", "/tmp"
    envs = " ".join(f"{k}={shlex.quote(str(v))}" for k, v in env.items())
    ck = A["ck"]
    sh(f"cd /tmp && sudo env {envs} setsid -f stdbuf -o0 {exe} {base} -k {ck} -g {ck} -p {ck} --isol -i {A['cip']} "
       f"> {rd}/client.log 2>&1 < /dev/null", CLIENT)
    time.sleep(3)
    sh(f"cd {cwd} && sudo env {envs} NU_LOCAL_PEERS={PEERS_SRC if a.dest else PEERS} CALADAN_STAT_LOG={d}/stat.log NU_PROCLET_LOG={d}/proclets.log setsid -f stdbuf -o0 {exe} -m {base} -k {a.k} -g {a.g} "
       f"-p 0 {ps} -i {A['sip']} {app_args} > {d}/server.log 2>&1 < /dev/null")
    return rd


def start_dest(name, out, a):
    """A second server runtime of the application on the destination host; it starts empty."""
    A, kind = APPS[name], APPS[name]["kind"]
    rd = f"/tmp/multi_lc/{os.path.basename(out)}/{name}"
    env = {"NU_PRIORITY": "lc", "NU_MTU": MTU, "NU_LOCAL_PEERS": PEERS_DST, "CALADAN_STAT_LOG": f"{rd}/dest_stat.log",
           "NU_PROCLET_LOG": f"{rd}/dest_proclets.log"}
    if kind == "silo":
        env["NU_RPC_POOL"] = "32"
    envs = " ".join(f"{k}={shlex.quote(str(v))}" for k, v in env.items())
    sh(f"mkdir -p {rd} && cd /tmp && sudo env {envs} setsid -f stdbuf -o0 {EXE[kind]} -l {A['lpid']} -t {A['ctl']} {NET} "
       f"-k {a.kd or a.k} -g {a.g} -p 0 --nomemps -i {A['dip']} > {rd}/dest.log 2>&1 < /dev/null", a.dest)
    return rd


def grep(path, pat, host=None):
    return sh(f"grep -a -q -e {shlex.quote(pat)} {path}", host).returncode == 0


def is_ready(name, out, rd):
    if APPS[name]["kind"] == "sn":
        return grep(f"{rd}/client.log", "client ready", CLIENT)
    return grep(f"{out}/{name}/server.log", "lcload: ready")


def is_done(name, out, rd):
    k = APPS[name]["kind"]
    return grep(f"{out}/{name}/server.log", "bench done" if k == "sn" else f"qs_{k}: done")


def cpu_sampler(pids, path, stop_ev):
    """cores used by each server runtime, from /proc/<pid>/stat, every 100 ms."""
    hz = os.sysconf("SC_CLK_TCK")
    names = list(pids)

    def ticks(pid):
        try:
            f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
            return int(f[11]) + int(f[12])
        except OSError:
            return None
    with open(path, "w") as o:
        o.write("unix_us," + ",".join(names) + "\n")
        last, lt = {n: ticks(pids[n]) for n in names}, time.time()
        while not stop_ev.wait(0.1):
            now = time.time()
            cur = {n: ticks(pids[n]) for n in names}
            row = [(cur[n] - last[n]) / hz / (now - lt) if cur[n] is not None and last[n] is not None else 0 for n in names]
            o.write(f"{int(now * 1e6)}," + ",".join(f"{x:.2f}" for x in row) + "\n")
            last, lt = cur, now


def sn_series(d, steps):
    """SocialNetwork writes one file per percentile (wall us, offset us, latency us); merge them."""
    cols = {}
    for key, f in (("p50", "timeseries_50_100ms"), ("p99", "timeseries_99_100ms"), ("p999", "timeseries_999_100ms")):
        try:
            for line in open(f"{d}/{f}"):
                w, _, lat = line.split()
                cols.setdefault(int(w), {})[key] = float(lat)
        except OSError:
            return False
    if not cols:
        return False
    t0 = min(cols)
    with open(f"{d}/series.csv", "w") as o:
        o.write("t_s,unix_us,started,replies,p50_us,p99_us,p999_us\n")
        for w in sorted(cols):
            c = cols[w]
            o.write(f"{(w - t0) / 1e6:.3f},{w},,,{c.get('p50', 0):.2f},{c.get('p99', 0):.2f},{c.get('p999', 0):.2f}\n")
    return True


def run(a):
    out = f"{HERE}/logs/{a.tag}"
    scheds = {}
    for spec in a.apps:
        name, s = spec.split("=")
        scheds[name] = parse_sched(name, s)
    need = sum(APPS[n]["ck"] for n in scheds)
    if need > 27:
        sys.exit(f"client kthreads {need} > 27 physical cores on {CLIENT}")
    os.makedirs(out, exist_ok=True)
    stop(a.dest)
    # Binaries the client host needs (same path, same MD5).
    for kind in {APPS[n]["kind"] for n in scheds}:
        e = EXE[kind]
        sh(f"mkdir -p {os.path.dirname(e)}", CLIENT)
        for h in [CLIENT] + ([a.dest] if a.dest else []):
            sh(f"mkdir -p {os.path.dirname(e)}", h)
            subprocess.run(["rsync", "-a", e, f"{h}:{e}"], check=True)
    for host in [None, CLIENT] + ([a.dest] if a.dest else []):
        r = sh(f"{LCAPP}/scripts/iok.sh quicksand", host)
        if r.returncode:
            sys.exit(f"iokerneld failed on {host or 'sr04'}:\n{r.stdout}{r.stderr}")
        sh("sudo rm -rf /tmp/multi_lc/go; mkdir -p /tmp/multi_lc", host)
    if a.dest:
        subprocess.run(["rsync", "-a", f"{QS}/bin/ctrl_main", f"{a.dest}:/tmp/multi_lc/ctrl_main"], check=True)
        sh(f"cd /tmp && sudo env NU_MTU={MTU} NU_LOCAL_PEERS={PEERS_DST} setsid -f /tmp/multi_lc/ctrl_main -k 1 -g 1 -p 0 "
           f"-i {CTRL_IP} {NET} > /tmp/multi_lc/ctrl.log 2>&1 < /dev/null", a.dest)
    else:
        sh(f"cd /tmp && sudo env NU_MTU={MTU} NU_LOCAL_PEERS={PEERS} setsid -f {QS}/bin/ctrl_main -k 1 -g 1 -p 0 "
           f"-i {CTRL_IP} {NET} > {out}/ctrl.log 2>&1 < /dev/null")
    time.sleep(3)
    rds = {}
    for name, steps in scheds.items():
        rds[name] = start_app(name, steps, out, a)
        time.sleep(2)
    t0 = time.time()
    while not all(is_ready(n, out, rds[n]) for n in scheds):
        dead = [n for n in scheds if grep(f"{out}/{n}/server.log", "FATAL")]
        if dead or time.time() - t0 > a.timeout:
            print("server died:", dead) if dead else None
            stop(a.dest)
            sys.exit("timed out waiting for the applications to load; see " + out)
        time.sleep(1)
    print(f"all {len(scheds)} applications loaded after {time.time() - t0:.0f} s", flush=True)
    if a.dest:
        movers = [n for n in scheds if not APPS[n].get("nomig")]
        for n in movers:
            start_dest(n, out, a)
        time.sleep(6)
        bad = [n for n in movers if sh(f"pgrep -f -- '-i {APPS[n]['dip']}( |$)'", a.dest).returncode
               or grep(f"{out}/{n}/server.log", "FATAL")]
        if bad:
            stop(a.dest)
            sys.exit(f"destination runtime failed for {bad}; see {out}")
    time.sleep(2)
    pids = {}
    for n in scheds:
        r = sh(f"pgrep -f -- '-i {APPS[n]['sip']}( |$)' | head -1")
        pids[n] = r.stdout.strip()
    stop_ev = threading.Event()
    th = threading.Thread(target=cpu_sampler, args=(pids, f"{out}/cpu.csv", stop_ev))
    th.start()
    go = time.time()
    sh("sudo touch /tmp/multi_lc/go", CLIENT)
    sh("sudo touch /tmp/multi_lc/go")
    dur = max(sum(s for _, s in st) for st in scheds.values())
    json.dump({"tag": a.tag, "go_unix": go, "k": a.k, "g": a.g, "pressure": a.pressure, "dest": a.dest, "kd": a.kd or a.k, "mtu": MTU, "capacity": CAPACITY,
               "apps": {n: {"kind": APPS[n]["kind"], "client_k": APPS[n]["ck"], "steps": st} for n, st in scheds.items()}},
              open(f"{out}/meta.json", "w"), indent=1)
    time.sleep(dur)
    t1 = time.time()
    while not all(is_done(n, out, rds[n]) for n in scheds) and time.time() - t1 < 60:
        time.sleep(1)
    stop_ev.set()
    th.join()
    ok = {n: is_done(n, out, rds[n]) for n in scheds}
    time.sleep(1)
    stop(a.dest)
    for n in scheds:
        subprocess.run(f"scp -q '{CLIENT}:{rds[n]}/*' {out}/{n}/", shell=True)
        if a.dest and not APPS[n].get("nomig"):
            subprocess.run(f"scp -q '{a.dest}:{rds[n]}/dest*' {out}/{n}/", shell=True)
    sh(f"cp /tmp/lc-app-iokerneld.log {out}/iok_sr04.log")
    if a.dest:
        subprocess.run(f"scp -q {a.dest}:/tmp/multi_lc/ctrl.log {out}/ctrl.log", shell=True)
        subprocess.run(f"scp -q {a.dest}:/tmp/lc-app-iokerneld.log {out}/iok_{a.dest}.log", shell=True)
    sh(f"sudo chown -R $USER {shlex.quote(out)}")
    for n, st in scheds.items():
        if APPS[n]["kind"] == "sn":
            ok[n] = sn_series(f"{out}/{n}", st) and ok[n]
            log = open(f"{out}/{n}/client.log", errors="replace").read()
            tail = log[log.find("real_mops"):][:200].strip() if "real_mops" in log else "no summary"
            print(f"{n}: {tail}")
        else:
            try:
                for s in json.load(open(f"{out}/{n}/results.json")):
                    l = s["latencies"]["all"]
                    print(f"{n}: offered {s['offered_load']:>9.0f} achieved {s['achieved_tput']:>9.0f} drop {s['drop_pct']:.2f}% "
                          f"p50 {l['median_lat']:>8.1f} p99 {l['p99_lat']:>9.1f} p99.9 {l['p999_lat']:>9.1f} us  "
                          f"send delay {s['send_delay_mean']:.1f}/{s['send_delay_max']:.0f} us")
            except (OSError, ValueError):
                ok[n] = False
    print(out, "OK" if all(ok.values()) else f"FAILED: {[n for n in ok if not ok[n]]}")
    return 0 if all(ok.values()) else 1


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("tag")
    ap.add_argument("apps", nargs="*")
    ap.add_argument("--k", type=int, default=8, help="kthreads per server runtime")
    ap.add_argument("--g", type=int, default=1, help="guaranteed kthreads per server runtime")
    ap.add_argument("--pressure", action="store_true", help="server runtimes react to CPU pressure (migrate)")
    ap.add_argument("--dest", help="host for a second, empty server runtime per application (migration destination)")
    ap.add_argument("--kd", type=int, default=0, help="kthreads per destination runtime (default: --k)")
    ap.add_argument("--timeout", type=float, default=240)
    a = ap.parse_intermixed_args()
    if a.tag == "stop":
        stop(a.dest)
        sys.exit(0)
    sys.exit(run(a))
