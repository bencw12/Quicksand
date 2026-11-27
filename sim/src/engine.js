/*
 * Nu/Quicksand migration simulator: the mechanism.
 *
 * A fixed-tick model of what sits underneath Nu's migration policy:
 *   - the IAS iokernel: core allocation, congestion, the pressure FSM
 *     (caladan/iokernel/ias.c, ias_ps.c) and resource reporting (ias_rp.c);
 *   - the per-node Nu runtime: CPU-load estimates, the sorted-proclet
 *     snapshots, and the wire protocol of Migrator::__migrate / load;
 *   - the controller's per-node bookkeeping (src/ctrl.cpp).
 * The decisions themselves (which proclets, which destination, when to stop)
 * live in policies.js and are run as generators: a policy `yield`s a number
 * of microseconds whenever the real code would block.
 */
(function (root) {
  'use strict';
  const QS = (root.QS = root.QS || {});
  const MB = 1 << 20;

  // key, default, unit, section, label, where the number comes from
  QS.PARAM_DEFS = [
    ['tickUs', 10, 'µs', 'iokernel', 'Tick / poll interval', 'IAS_POLL_INTERVAL_US'],
    ['memLowMb', 1024, 'MB', 'iokernel', 'Memory low watermark', 'IAS_PS_MEM_LOW_MB; also the controller\'s kMemLowWaterMarkMBs'],
    ['cpuThreshUs', 5000, 'µs', 'iokernel', 'Congestion before CPU pressure', 'IAS_PS_CPU_THRESH_US (cfg.ps_thresh_us)'],
    ['cpuHoldUs', 0, 'µs', 'iokernel', 'CPU pressure hold after congestion', 'cfg.ps_hold_us'],
    ['psIntervalUs', 500, 'µs', 'iokernel', 'Min gap between handler runs', 'IAS_PS_INTERVAL_US'],
    ['rpIntervalUs', 250, 'µs', 'iokernel', 'Resource report interval', 'IAS_RP_INTERVAL_US'],
    ['numHandlers', 3, 'cores', 'iokernel', 'Cores taken by pressure handlers', 'kNumAuxHandlers + 1 = kTransmitProcletNumThreads'],
    ['psextra', 0, '0/1', 'iokernel', 'psextra: handlers only on spare cores', 'cfg.psextra; a round is deferred if the app cannot take that many more cores'],
    ['movingMinWin', 20, 'reports', 'Nu', 'Controller moving-min window', 'kMovingMinWinTimeUs / IAS_RP_INTERVAL_US'],
    ['sortedUpdateUs', 50000, 'µs', 'Nu', 'Sorted-proclet snapshot interval', 'kSortedProcletsUpdateIntervalUs'],
    ['minProcletsCpu', 32, 'proclets', 'Nu', 'Min proclets picked on CPU pressure', 'kMinNumProcletsOnCPUPressure'],
    ['utilFixedUs', 25, 'µs', 'Nu', 'Utility: fixed migration cost', 'Utility::kFixedCostUs'],
    ['utilBwGbps', 100, 'Gbps', 'Nu', 'Utility: assumed bandwidth', 'Utility::kNetBwGbps'],
    ['cpuDecayUs', 5000, 'µs', 'Nu', 'CPU-load estimate interval', 'CPULoad::kDecayIntervalUs'],
    ['cpuEwma', 0.1, '', 'Nu', 'CPU-load estimate EWMA weight', 'CPULoad::kEMWAWeight'],
    ['migGbps', 49, 'Gbps', 'Timing estimates', 'Proclet copy throughput', 'measured from "Transmit proclet" lines: median 49 Gbps (p5 40, p95 52) for ~60 MB proclets in exp/memhigh; small social-net proclets fit about 100 µs per MB'],
    ['migFixedUs', 100, 'µs', 'Timing estimates', 'Fixed cost per migrated proclet', 'measured as transmit-to-transmit gap minus copy time: median 42 µs on an idle app (exp/memhigh), 145 µs under load (exp/social_net)'],
    ['ctrlRpcUs', 60, 'µs', 'Timing estimates', 'Controller RPC round trip', 'upper bound: "Detect pressure" to first "Reader wait" is 73 µs median (p95 793) and also covers picking and the first approval'],
    ['approvalUs', 5, 'µs', 'Timing estimates', 'Destination approval per proclet', 'guess, not separable in the logs: one byte each way on the migration connection'],
    ['rcuFailProb', 0, '0..1', 'Timing estimates', 'Chance a proclet is skipped (reader wait fails)', 'try_mark_proclet_migrating returning false'],
    ['oomKill', 1, '0/1', 'Beyond Nu', 'OOM kill when a node runs out of memory', 'not Nu: Linux kills the process with the most resident memory once free memory would go below zero'],
    ['evictSoft', 2, '0/1/2', 'Beyond Nu', 'Evict soft memory: 0 never, 1 only while a proclet is arriving, 2 on any shortfall', 'LC-first policy only; a design option, not in Nu. Eviction is treated as instant'],
    ['parkToDisk', 1, '0/1', 'Beyond Nu', 'Checkpoint BE proclets to disk when no node has room', 'LC-first policy only; a design option, not in Nu'],
    ['diskGbps', 16, 'Gbps', 'Beyond Nu', 'Checkpoint write and read throughput', 'assumption: about 2 GB/s, one NVMe drive'],
    ['restoreMarginMb', 2048, 'MB', 'Beyond Nu', 'Free memory above the watermark needed to bring a proclet back', 'assumption; must exceed the proclet size or it thrashes'],
    ['restoreCheckUs', 10000, 'µs', 'Beyond Nu', 'How often parked proclets are reconsidered', 'assumption'],
    ['histUs', 100, 'µs', 'Simulator', 'Chart sample interval', ''],
    ['seed', 1, '', 'Simulator', 'Random seed', 'only used by the skip chance above'],
  ].map(([key, def, unit, section, label, src]) => ({ key, def, unit, section, label, src }));

  QS.defaultParams = () => Object.fromEntries(QS.PARAM_DEFS.map((d) => [d.key, d.def]));

  function mulberry32(a) {
    return function () {
      a = (a + 0x6d2b79f5) | 0;
      let t = Math.imul(a ^ (a >>> 15), 1 | a);
      t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
      return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
  }

  QS.fmtT = function (us) {
    if (us < 1000) return us.toFixed(0) + ' µs';
    if (us < 1e6) return (us / 1000).toFixed(us % 1000 ? 2 : 0) + ' ms';
    return (us / 1e6).toFixed(4) + ' s';
  };
  QS.fmtMb = function (mb) {
    return Math.abs(mb) >= 1024 ? (mb / 1024).toFixed(2) + ' GB' : mb.toFixed(mb % 1 ? 1 : 0) + ' MB';
  };

  class Sim {
    constructor(scn, policyId) {
      const P = (this.P = Object.assign(QS.defaultParams(), scn.params || {}));
      this.policy = QS.makePolicy(policyId || 'nu', P);
      this.now = 0;
      this.tick = 0;
      this.log = [];
      this.hist = [];
      this.migrating = new Set();
      this.rounds = [];   // every migration round: who moved what, where, and why
      this.spans = [];    // every pressure-handler run
      this.idleRuns = 0;  // consecutive handler runs that moved nothing
      this.stats = { handlerRuns: 0, rounds: 0, migrated: 0, skipped: 0, denied: 0, mbMoved: 0, parked: 0, restored: 0, killed: 0, deadProclets: 0, evictedMb: 0 };
      this.restoreAt = 0;
      this.lastChange = 0; // last time the workload or the placement changed
      this.rand = mulberry32(P.seed);
      this.proclets = [];
      this.nodes = scn.nodes.map((n, i) => ({
        id: i, name: n.name || 'node' + i, cores: n.cores, memMb: n.memMb,
        insts: [], idle: n.cores, usedMb: 0, freeMb: n.memMb, memLow: false, softMb: 0, evicting: 0,
      }));
      this.apps = scn.apps.map((a, i) => {
        const app = {
          id: i, name: a.name || 'app' + i, kind: a.kind === 'LC' ? 'LC' : 'BE', nu: a.nu !== false,
          guaranteed: a.guaranteed || 0, maxCores: a.maxCores || 0,
          reactCpu: a.reactCpu !== false, reactMem: a.reactMem !== false,
          groups: (a.groups || []).map((g) => Object.assign({}, g)),
          insts: new Map(),
          parked: [], restoring: null, lostLoad: 0,
          // core-µs of work wanted and done, and µs with any instance short of cores
          acc: { demand: 0, served: 0, shortUs: 0 },
          // The controller's view of this logical process (LPInfo in ctrl.hpp).
          lp: { nodes: [], rr: 0 },
        };
        (a.place || []).forEach((pl, ni) => {
          if (!pl || !pl.on || !this.nodes[ni]) return;
          const x = this.mkInst(app, this.nodes[ni], pl);
          if (app.nu) (pl.counts || []).forEach((c, gi) => {
            for (let k = 0; k < c && app.groups[gi]; k++) this.addProclet(x, gi);
          });
        });
        app.lp.rr = app.lp.nodes.length; // rr_iter starts at end()
        return app;
      });
      this.timeline = (scn.timeline || []).map((e) => Object.assign({}, e)).sort((a, b) => a.t - b.t);
      this.tlIdx = 0;

      // Warm start: the system has been running, so every runtime has already
      // reported to the controller and built its sorted-proclet snapshot.
      this.account();
      for (const app of this.apps) if (app.nu) for (const st of app.lp.nodes) {
        this.report(st.inst);
        this.updateSorted(st.inst);
      }
      this.sample();
    }

    mkInst(app, node, pl) {
      const x = {
        app, node, baseCores: pl.baseCores || 0, baseMemMb: pl.baseMemMb || 0,
        softMb: pl.softMb || 0, dead: false, stalled: false, heldDest: null, round: null,
        proclets: new Set(), dirty: true, agg: { load: 0, mem: 0, n: 0 }, incomingMb: 0, memMb: 0,
        demand: 0, want: 0, granted: 0, hc: 0, congested: false, ratio: 1,
        // struct resource_pressure_info + the iokernel's per-proc pressure state
        ps: { status: 'NONE', lastUs: -1e18, cpuPressure: false, toReleaseMb: 0, startUs: -1, lastCongUs: -1e18 },
        rpLastUs: 0, loadAt: 0, sortedAt: 0, sorted: null,
        gen: null, hTime: 0, activity: '',
      };
      x.limit = app.maxCores > 0 ? Math.min(app.maxCores, node.cores) : node.cores;
      node.insts.push(x);
      app.insts.set(node.id, x);
      if (app.nu) {
        x.lpStatus = { node: node.id, inst: x, isol: false, acquired: false, free: { cores: 0, memMbs: 0 }, series: [] };
        app.lp.nodes.push(x.lpStatus);
        x.rt = this.mkRuntime(x);
      }
      return x;
    }

    addProclet(x, gi) {
      const g = x.app.groups[gi];
      const p = {
        id: this.proclets.length, app: x.app, group: gi, node: x.node.id,
        memMb: g.memMb || 0, load: g.load || 0, meas: g.load || 0,
        // Resident memory, when it differs from the size Nu reports and copies.
        rssMb: g.rssMb > 0 ? g.rssMb : g.memMb || 0,
        state: 'present', migratable: true, dest: -1, t0: 0, t1: 0, hops: 0,
      };
      this.proclets.push(p);
      x.proclets.add(p);
      return p;
    }

    logEv(x, kind, msg, t) {
      // A handler that keeps retrying and moving nothing would repeat the same
      // lines every 500 µs; say each thing once until something changes.
      if (x && x.ps) {
        if (kind === 'mig') x.said = null;
        else if (kind === 'warn' || kind === 'pick' || kind === 'ps') {
          if (x.quiet && (kind !== 'warn' || (x.said && x.said.has(msg)))) return;
          if (kind === 'warn') (x.said = x.said || new Set()).add(msg);
        }
      }
      this.log.push({
        t: t == null ? this.now : t, kind, msg,
        node: x && x.node ? x.node.id : -1, app: x ? (x.app ? x.app.id : x.id) : -1,
      });
    }

    /* ---------------- user timeline ---------------- */

    describe(e) {
      const app = this.apps[e.app];
      if (!app) return 'unknown app';
      const parts = [];
      if (e.type === 'base') {
        if (e.cores != null) parts.push(`cores → ${e.cores}`);
        if (e.memMb != null) parts.push(`memory → ${QS.fmtMb(e.memMb)}`);
        const n = this.nodes[e.node];
        return `${app.name} @ ${n ? n.name : '?'} baseline: ${parts.join(', ')}`;
      }
      if (e.load != null) parts.push(`load → ${e.load} cores each`);
      if (e.memMb != null) parts.push(`size → ${QS.fmtMb(e.memMb)} each`);
      const g = app.groups[e.group];
      const where = e.node != null && e.node >= 0 && this.nodes[e.node] ? ` on ${this.nodes[e.node].name}` : '';
      return `${app.name} ${g ? g.name : '?'} proclets${where}: ${parts.join(', ')}`;
    }

    applyEvent(e) {
      const app = this.apps[e.app];
      if (!app) return;
      if (e.type === 'base') {
        const x = app.insts.get(e.node);
        if (!x || x.dead) return;
        if (e.cores != null) x.baseCores = e.cores;
        if (e.memMb != null) x.baseMemMb = e.memMb;
      } else {
        for (const p of this.proclets) {
          if (p.app !== app || p.group !== e.group) continue;
          if (e.node != null && e.node >= 0 && p.node !== e.node) continue;
          if (e.load != null) p.load = e.load;
          if (e.memMb != null) {
            p.rssMb = p.memMb > 0 ? (p.rssMb * e.memMb) / p.memMb : e.memMb;
            p.memMb = e.memMb;
          }
        }
        for (const x of app.insts.values()) x.dirty = true;
        this.recomputeLost(app);
      }
      this.lastChange = this.now;
      this.logEv(app, 'user', this.describe(e), e.t);
    }

    applyDue() {
      let n = 0;
      while (this.tlIdx < this.timeline.length && this.timeline[this.tlIdx].t <= this.now) {
        this.applyEvent(this.timeline[this.tlIdx++]);
        n++;
      }
      return n;
    }

    /** Add a change at time e.t (>= now). Applied at once if it is due. */
    inject(e) {
      let i = this.timeline.length;
      while (i > this.tlIdx && this.timeline[i - 1].t > e.t) i--;
      this.timeline.splice(i, 0, e);
      if (this.applyDue()) this.account();
    }

    /* ---------------- iokernel: cores and memory ---------------- */

    account() {
      for (const node of this.nodes) for (const x of node.insts) x.incomingMb = 0;
      for (const p of this.migrating) {
        const dx = p.app.insts.get(p.dest);
        const f = Math.min(1, Math.max(0, (this.now - p.t0) / Math.max(1e-9, p.t1 - p.t0)));
        dx.incomingMb += p.rssMb * f;
      }
      for (const node of this.nodes) {
        this.accountMem(node);
        this.evict(node);
        // Out of memory: the kernel kills whoever holds the most.
        for (let k = 0; this.P.oomKill && node.freeMb < 0 && k < node.insts.length; k++) {
          let v = null;
          for (const x of node.insts) if (!x.dead && x.memMb > 0 && (!v || x.memMb > v.memMb)) v = x;
          if (!v) break;
          this.kill(v);
          this.accountMem(node);
        }
        this.allocCores(node);
      }
    }

    accountMem(node) {
      let used = 0, soft = 0;
      for (const x of node.insts) {
        if (x.dirty) {
          let load = 0, mem = 0;
          for (const p of x.proclets) {
            mem += p.rssMb;
            if (p.state === 'present') load += p.load; // threads are paused while it moves
          }
          x.agg = { load, mem, n: x.proclets.size };
          x.dirty = false;
        }
        x.memMb = x.baseMemMb + x.softMb + x.agg.mem + x.incomingMb;
        used += x.memMb;
        soft += x.softMb;
      }
      node.usedMb = used;
      node.softMb = soft;
      node.freeMb = Math.floor(node.memMb - used);
    }

    /* Drop soft (evictable) memory to stay at the watermark, if the policy allows it. */
    evict(node) {
      const mode = this.policy.evictMode ? this.policy.evictMode() : 0;
      let need = this.P.memLowMb - node.freeMb, did = 0;
      if (mode && need > 0 && node.softMb > 0) {
        let arriving = mode === 2;
        for (const x of node.insts) if (x.incomingMb > 0) arriving = true;
        if (arriving) {
          const order = node.insts.filter((x) => x.softMb > 0)
            .sort((a, b) => (a.app.kind === b.app.kind ? b.softMb - a.softMb : a.app.kind === 'BE' ? -1 : 1));
          for (const x of order) {
            const d = Math.min(x.softMb, need);
            x.softMb -= d;
            need -= d;
            did += d;
            if (need <= 0) break;
          }
        }
      }
      if (did > 0) {
        if (!node.evicting) this.logEv({ node, id: -1 }, 'mem', 'evicting soft memory to stay at the watermark');
        node.evicting += did;
        node.evictAt = this.lastChange = this.now;
        this.stats.evictedMb += did;
        this.accountMem(node);
      } else if (node.evicting && this.now - node.evictAt >= 1000) {
        this.logEv({ node, id: -1 }, 'mem', `evicted ${QS.fmtMb(node.evicting)} of soft memory; ${QS.fmtMb(node.softMb)} left`);
        node.evicting = 0;
      }
    }

    recomputeLost(app) {
      let l = 0;
      for (const p of this.proclets) if (p.app === app && (p.state === 'parked' || p.state === 'dead' || p.state === 'restoring')) l += p.load;
      app.lostLoad = l + (app.lostBase || 0);
    }

    /* The OOM killer takes one app's process on one node, with every proclet in it. */
    kill(x) {
      const app = x.app, node = x.node;
      let n = 0;
      const die = (p) => {
        p.state = 'dead';
        p.node = -1;
        p.dest = -1;
        this.migrating.delete(p);
        n++;
      };
      for (const p of Array.from(x.proclets)) die(p);
      for (const p of Array.from(this.migrating)) {
        if (p.app !== app || p.dest !== node.id) continue;
        const sx = app.insts.get(p.node);
        if (sx) {
          sx.proclets.delete(p);
          sx.dirty = true;
        }
        if (app.restoring === p) app.restoring = null;
        die(p);
      }
      this.logEv(x, 'oom', `out of memory: ${app.name} killed on ${node.name} (${QS.fmtMb(x.memMb)}, ${n} proclets lost)`);
      app.lostBase = (app.lostBase || 0) + x.baseCores;
      x.proclets.clear();
      x.baseMemMb = x.baseCores = x.softMb = 0;
      x.dead = x.dirty = true;
      if (x.gen) {
        x.gen = null;
        x.span.t1 = this.now;
        if (x.round && x.round.t1 == null) x.round.t1 = this.now;
        if (x.heldDest) x.heldDest.acquired = false;
      }
      x.activity = '';
      Object.assign(x.ps, { status: 'NONE', cpuPressure: false, toReleaseMb: 0, startUs: -1 });
      if (x.lpStatus) {
        x.lpStatus.acquired = false;
        x.lpStatus.isol = true; // the controller no longer offers it
      }
      this.lastChange = this.now;
      this.stats.killed++;
      this.stats.deadProclets += n;
      this.recomputeLost(app);
    }

    /*
     * ias.c in one shot per tick. Guaranteed cores come first; then LC apps
     * burst, then BE apps take what is left (BE can't preempt LC; within a
     * class, bursts are evened out as ias_can_preempt_core does). An app that
     * wants a core it can't have is congested.
     *
     * Pressure handlers run on the app's own kthreads (ias_ps_preempt_core
     * picks from sd->p->active_threads), so they displace the app's own work
     * rather than other apps. Only an app holding fewer cores than it has
     * handlers gets more, and it gets them as if it were LC.
     */
    allocCores(node) {
      const P = this.P;
      let avail = node.cores;
      for (const x of node.insts) {
        x.demand = x.baseCores + x.agg.load;
        x.hc = x.ps.status === 'HANDLING' ? P.numHandlers : 0;
        x.want = Math.ceil(x.demand - 1e-9) + x.hc;
        let lim = x.limit;
        if (P.psextra && x.app.nu) lim = Math.max(1, lim - P.numHandlers) + x.hc;
        x.cap = Math.min(x.want, Math.max(lim, x.hc));
        x.granted = 0;
      }
      for (const lc of [true, false]) for (const x of node.insts) {
        if ((x.app.kind === 'LC') !== lc) continue;
        const g = Math.min(Math.max(0, Math.min(x.cap, x.app.guaranteed) - x.granted), avail);
        x.granted += g;
        avail -= g;
      }
      for (const lc of [true, false]) {
        const c = node.insts.filter((x) => (x.app.kind === 'LC') === lc && x.granted < x.cap);
        while (avail > 0 && c.length) {
          let b = 0;
          for (let i = 1; i < c.length; i++) {
            if (c[i].granted - c[i].app.guaranteed < c[b].granted - c[b].app.guaranteed) b = i;
          }
          c[b].granted++;
          avail--;
          if (c[b].granted >= c[b].cap) c.splice(b, 1);
        }
      }
      // ias_add_kthread for handlers the app has no core for, with is_lc forced on.
      for (const x of node.insts) {
        while (x.granted < x.hc) {
          if (avail > 0) avail--;
          else {
            let v = null;
            const spare = (o) => o.granted - Math.max(o.hc, o.app.guaranteed);
            for (const be of [true, false]) {
              if (v) break;
              for (const o of node.insts) {
                if (o === x || (o.app.kind !== 'LC') !== be || spare(o) <= 0) continue;
                if (!v || spare(o) > spare(v)) v = o;
              }
            }
            if (!v) break;
            v.granted--;
          }
          x.granted++;
        }
      }
      node.idle = avail;
      for (const x of node.insts) {
        x.congested = x.granted < x.want;
        const work = Math.max(0, x.granted - x.hc);
        x.ratio = x.demand > 0 ? Math.min(1, work / x.demand) : 1;
      }
    }

    /** ResourceReporter::get_free_cores (burning cores are not modelled). */
    freeCores(x) {
      let idle = x.node.idle;
      // Under an LC-first policy, cores that BE apps hold beyond their guarantee are an LC app's for the taking.
      if (x.app.kind === 'LC' && this.policy.lcPreemptsBe && this.policy.lcPreemptsBe()) {
        for (const o of x.node.insts) if (o.app.kind !== 'LC') idle += Math.max(0, o.granted - o.hc - o.app.guaranteed);
      }
      return Math.max(0, Math.min(idle, x.limit - x.granted));
    }

    /* ---------------- iokernel: ias_ps_poll ---------------- */

    psPoll(node) {
      const P = this.P, now = this.now;
      const free = node.freeMb;
      const toRelease = free < P.memLowMb ? P.memLowMb - free : 0;
      if (!!toRelease !== node.memLow) {
        node.memLow = !!toRelease;
        this.logEv({ node, id: -1 }, 'mem', toRelease
          ? `free memory ${QS.fmtMb(free)} is below the ${QS.fmtMb(P.memLowMb)} watermark: ${QS.fmtMb(toRelease)} to release`
          : `free memory back above the watermark (${QS.fmtMb(free)})`);
      }
      for (const x of node.insts) {
        if (!x.app.nu || x.dead) continue;
        const pr = x.ps;
        let has = false;
        if (!toRelease) x.stalled = false;
        pr.toReleaseMb = this.policy.memToRelease(x, toRelease);
        has = pr.toReleaseMb > 0;
        if (this.policy.reactsToCpu(x.app)) {
          if (x.congested) {
            pr.lastCongUs = now;
            if (pr.startUs < 0) {
              pr.startUs = now;
              this.logEv(x, 'cong', `congested: wants ${x.want} cores, has ${x.granted}`);
            } else if (now - pr.startUs >= P.cpuThreshUs) {
              if (!pr.cpuPressure) this.logEv(x, 'cpu', `CPU pressure set after ${QS.fmtT(now - pr.startUs)} of congestion`);
              pr.cpuPressure = true;
              has = true;
            }
          } else if (pr.cpuPressure && now - pr.lastCongUs < P.cpuHoldUs) {
            has = true;
          } else {
            if (pr.cpuPressure) this.logEv(x, 'cpu', 'CPU pressure cleared');
            else if (pr.startUs >= 0) this.logEv(x, 'cong', 'congestion ended before the threshold');
            pr.startUs = -1;
            pr.cpuPressure = false;
          }
        }
        if (!has && pr.status !== 'HANDLING') {
          x.quiet = false;
          x.said = null;
        }
        if (pr.status === 'HANDLED') pr.status = 'NONE'; // reserved cores are returned
        if (pr.status === 'NONE' && has && pr.lastUs + P.psIntervalUs < now) this.startHandler(x);
      }
    }

    startHandler(x) {
      const P = this.P;
      if (P.psextra) {
        // ias_ps_run_on_reserved: needs numHandlers cores the app could take.
        let can = x.node.idle;
        for (const o of x.node.insts) {
          if (o !== x && o.app.kind !== 'LC') can += Math.max(0, o.granted - o.hc - o.app.guaranteed);
        }
        if (can < P.numHandlers) {
          if (!x.deferred) this.logEv(x, 'ps', 'psextra: handling deferred, no spare cores for the handlers');
          x.deferred = true;
          return;
        }
      }
      x.deferred = false;
      x.ps.lastUs = this.now;
      x.ps.status = 'HANDLING';
      x.hTime = this.now;
      x.activity = 'starting';
      x.gen = this.policy.mainHandler(x.rt);
      x.span = { app: x.app.id, node: x.node.id, t0: this.now, t1: null, moved: 0 };
      this.spans.push(x.span);
      this.stats.handlerRuns++;
      const why = [];
      if (x.ps.cpuPressure) why.push('CPU pressure');
      if (x.ps.toReleaseMb) why.push(`${QS.fmtMb(x.ps.toReleaseMb)} to release`);
      this.logEv(x, 'ps', `pressure handler starts on ${P.numHandlers} cores (${why.join(', ')})`);
    }

    /* ---------------- ias_rp_poll + Controller::report_free_resource ---------------- */

    report(x) {
      const st = x.lpStatus;
      const soft = this.policy.evictMode && this.policy.evictMode() ? x.node.softMb : 0;
      st.series.push({ cores: this.freeCores(x), memMbs: Math.max(0, x.node.freeMb) + soft });
      if (st.series.length > this.P.movingMinWin) st.series.shift();
      let c = Infinity, m = Infinity;
      for (const r of st.series) {
        c = Math.min(c, r.cores);
        m = Math.min(m, r.memMbs);
      }
      st.free = { cores: c, memMbs: m };
      x.rpLastUs = this.now;
    }

    /* ---------------- Nu runtime background threads ---------------- */

    /** PressureHandler::update_sorted_proclets */
    updateSorted(x) {
      const P = this.P, us = [];
      for (const p of x.proclets) {
        if (p.state !== 'present' || !p.migratable) continue;
        const bytes = p.memMb * MB;
        const time = P.utilFixedUs + bytes / (P.utilBwGbps / 8) / 1000;
        us.push({ proclet: p, cpuUtil: p.meas / time, memUtil: bytes / time });
      }
      x.sorted = {
        cpu: us.slice().sort((a, b) => b.cpuUtil - a.cpuUtil),
        mem: us.slice().sort((a, b) => b.memUtil - a.memUtil),
      };
      x.sortedAt = this.now;
    }

    updateLoads(x) {
      const w = this.P.cpuEwma;
      for (const p of x.proclets) if (p.state === 'present') p.meas += w * (p.load * x.ratio - p.meas);
      x.loadAt = this.now;
    }

    /* ---------------- what a policy sees: one runtime on one node ---------------- */

    mkRuntime(x) {
      const sim = this, P = this.P, pr = x.ps, lp = x.app.lp;
      return {
        sim, inst: x, P, node: x.node, app: x.app,
        now: () => x.hTime,
        hasCpuPressure: () => pr.cpuPressure,
        toReleaseMemMbs: () => pr.toReleaseMb,
        hasMemPressure: () => pr.toReleaseMb > 0,
        hasPressure: () => pr.cpuPressure || pr.toReleaseMb > 0,
        /** The stale, utility-ordered snapshot; entries may be erased. */
        sortedProclets: (kind) => (x.sorted ? x.sorted[kind] : null),
        allProclets: () => Array.from(x.proclets).filter((p) => p.state === 'present'),
        /** ProcletManager::get_proclet_info: null once the proclet has left. */
        procletInfo: (p) => (p.node === x.node.id && p.state === 'present'
          ? { migratable: p.migratable, memBytes: p.memMb * MB, heapBytes: p.memMb * MB, cpuLoad: p.meas }
          : null),
        flushCpuLoad: () => {},
        // Not visible to real Nu, but handy for alternative policies.
        freeCores: () => sim.freeCores(x),
        cpuDeficit: () => Math.max(0, x.want - x.granted),
        log: (msg, kind) => sim.logEv(x, kind || 'pick', msg, x.hTime),
        setActivity: (s) => { x.activity = s; },

        *acquireNode() {
          yield P.ctrlRpcUs;
          if (x.lpStatus.acquired) return false;
          x.lpStatus.acquired = true;
          return true;
        },
        *releaseNode() {
          x.lpStatus.acquired = false;
          yield P.ctrlRpcUs;
        },
        *acquireMigrationDest(hasMemPressure, resource) {
          yield P.ctrlRpcUs;
          const d = sim.policy.acquireMigrationDest(lp, x.node.id, hasMemPressure, resource);
          x.heldDest = d ? d.status : null;
          return d;
        },
        *releaseDest(dest) {
          dest.status.acquired = false;
          x.heldDest = null;
          yield P.ctrlRpcUs;
        },
        /** Not in Nu: write proclets to storage instead of sending them to a node. */
        parkRound: (tasks) => sim.parkRound(x, tasks),
        migrateRound: (dest, memPressure, tasks) => sim.migrateRound(x, dest, memPressure, tasks),
      };
    }

    /*
     * Migrator::__migrate on the source and Migrator::load on the destination.
     * Returns how many tasks were consumed (migrated or skipped); fewer than
     * tasks.length means the destination refused one.
     */
    *migrateRound(x, dest, memPressure, tasks) {
      if (!tasks.length) return 0;
      const P = this.P, pr = x.ps;
      const dnode = this.nodes[dest.node], dx = x.app.insts.get(dest.node);
      const t0 = x.hTime;
      let localFree = this.freeCores(dx);
      let i = 0, migrated = 0, skipped = 0, mb = 0, refused = false;
      const rec = {
        id: this.rounds.length, app: x.app.id, src: x.node.id, dst: dest.node, t0, t1: null,
        mem: memPressure, cpu: pr.cpuPressure, toReleaseMb: pr.toReleaseMb,
        destFree: { cores: dest.free.cores, memMbs: dest.free.memMbs },
        offered: tasks.length, moves: [], skipped: 0, refused: false,
      };
      this.rounds.push(rec);
      x.round = rec;
      x.activity = `→ ${dnode.name}: sending ${tasks.length} tasks`;
      yield P.approvalUs;
      const evictable = this.policy.evictMode && this.policy.evictMode();
      for (; i < tasks.length; i++) {
        const t = tasks[i], p = t.proclet;
        if (dx.dead) {
          refused = true;
          break;
        }
        const ok = this.policy.approveLoad({
          usableMemMbs: dnode.freeMb + (evictable ? dnode.softMb : 0) - P.memLowMb, cpuPressure: dx.ps.cpuPressure, freeCores: localFree,
        }, memPressure, t);
        if (ok) localFree -= t.cores;
        yield P.approvalUs;
        if (!ok) {
          refused = true;
          break;
        }
        const has = memPressure ? pr.toReleaseMb > 0 : pr.cpuPressure || pr.toReleaseMb > 0;
        if (!has || p.node !== x.node.id || p.state !== 'present' || this.rand() < P.rcuFailProb) {
          skipped++;
          rec.skipped++;
          continue;
        }
        const dur = P.migFixedUs + (p.memMb * 8388.608) / P.migGbps;
        p.state = 'migrating';
        p.dest = dest.node;
        p.t0 = x.hTime;
        p.t1 = x.hTime + dur;
        this.migrating.add(p);
        x.dirty = true;
        x.activity = `→ ${dnode.name}: proclet ${i + 1}/${tasks.length} (${QS.fmtMb(p.memMb)}, ${QS.fmtT(dur)})`;
        yield dur;
        if (p.state === 'dead') { // the destination was OOM-killed mid-copy
          refused = true;
          break;
        }
        this.migrating.delete(p);
        x.proclets.delete(p);
        dx.proclets.add(p);
        p.node = dest.node;
        p.state = 'present';
        p.dest = -1;
        p.hops++;
        x.dirty = dx.dirty = true;
        migrated++;
        this.lastChange = this.now;
        this.stats.migrated++;
        this.stats.mbMoved += p.memMb;
        mb += p.memMb;
        rec.moves.push({ p: p.id, group: p.group, memMb: p.memMb, cores: t.cores, t0: p.t0, t1: p.t1 });
        x.span.moved++;
      }
      yield P.approvalUs;
      const s = this.stats;
      s.rounds++;
      s.skipped += skipped;
      if (refused) s.denied++;
      rec.refused = refused;
      rec.t1 = x.hTime;
      let msg = `round → ${dnode.name}: migrated ${migrated} of ${tasks.length} (${QS.fmtMb(mb)}) in ${QS.fmtT(x.hTime - t0)}`;
      if (skipped) msg += `, skipped ${skipped} (pressure gone)`;
      if (refused) msg += `, ${dnode.name} refused the next one`;
      this.logEv(x, refused ? 'warn' : 'mig', msg, x.hTime);
      return i;
    }

    /* Not in Nu: checkpoint proclets to storage. They stop running until restored. */
    *parkRound(x, tasks) {
      const P = this.P, pr = x.ps, app = x.app;
      const rec = {
        id: this.rounds.length, app: app.id, src: x.node.id, dst: -1, t0: x.hTime, t1: null,
        mem: true, cpu: false, toReleaseMb: pr.toReleaseMb, destFree: null,
        offered: tasks.length, moves: [], skipped: 0, refused: false,
      };
      this.rounds.push(rec);
      x.round = rec;
      let i = 0, mb = 0;
      for (; i < tasks.length; i++) {
        const p = tasks[i].proclet;
        if (pr.toReleaseMb <= 0) break;
        if (p.node !== x.node.id || p.state !== 'present') {
          rec.skipped++;
          continue;
        }
        const dur = P.migFixedUs + (p.rssMb * 8388.608) / P.diskGbps;
        p.state = 'parking';
        p.t0 = x.hTime;
        p.t1 = x.hTime + dur;
        x.dirty = true;
        x.activity = `→ disk: proclet ${i + 1}/${tasks.length} (${QS.fmtMb(p.rssMb)}, ${QS.fmtT(dur)})`;
        yield dur;
        x.proclets.delete(p);
        p.state = 'parked';
        p.node = -1;
        app.parked.push(p);
        x.dirty = true;
        mb += p.rssMb;
        rec.moves.push({ p: p.id, group: p.group, memMb: p.rssMb, cores: tasks[i].cores, t0: p.t0, t1: p.t1 });
        x.span.moved++;
        this.lastChange = this.now;
        this.stats.parked++;
        this.recomputeLost(app);
      }
      rec.t1 = x.hTime;
      this.logEv(x, 'warn', `no node had room: checkpointed ${rec.moves.length} proclets (${QS.fmtMb(mb)}) to disk in ${QS.fmtT(x.hTime - rec.t0)}`, x.hTime);
      return i;
    }

    /* Where a parked proclet of this app could come back to, or null. */
    restoreTarget(app) {
      if (!app.parked.length || app.restoring) return null;
      const p = app.parked[app.parked.length - 1];
      let best = null;
      for (const x of app.insts.values()) {
        if (x.dead || x.ps.toReleaseMb > 0 || x.node.memLow) continue;
        if (x.node.freeMb - this.P.memLowMb - this.P.restoreMarginMb < p.rssMb) continue;
        if (!best || x.node.freeMb > best.node.freeMb) best = x;
      }
      return best;
    }

    restorePoll() {
      const P = this.P;
      for (const app of this.apps) {
        const p = app.restoring;
        if (p && this.now >= p.t1) {
          const dx = app.insts.get(p.dest);
          this.migrating.delete(p);
          dx.proclets.add(p);
          p.node = p.dest;
          p.dest = -1;
          p.state = 'present';
          dx.dirty = true;
          app.restoring = null;
          this.lastChange = this.now;
          this.stats.restored++;
          this.recomputeLost(app);
          this.rounds.push({
            id: this.rounds.length, app: app.id, src: -1, dst: p.node, t0: p.t0, t1: p.t1, mem: false, cpu: false, toReleaseMb: 0,
            destFree: null, offered: 1, moves: [{ p: p.id, group: p.group, memMb: p.rssMb, cores: p.load, t0: p.t0, t1: p.t1 }], skipped: 0, refused: false,
          });
          this.logEv(dx, 'mig', `restored proclet #${p.id} (${QS.fmtMb(p.rssMb)}) from disk; ${app.parked.length} still parked`);
        }
      }
      if (this.now < this.restoreAt) return;
      this.restoreAt = this.now + P.restoreCheckUs;
      for (const app of this.apps) {
        const dx = this.restoreTarget(app);
        if (!dx) continue;
        const p = app.parked.pop();
        p.state = 'restoring';
        p.dest = dx.node.id;
        p.t0 = this.now;
        p.t1 = this.now + P.migFixedUs + (p.rssMb * 8388.608) / P.diskGbps;
        app.restoring = p;
        this.migrating.add(p);
      }
    }

    /* ---------------- the clock ---------------- */

    sample() {
      this.hist.push({
        t: this.now,
        n: this.nodes.map((node) => ({
          g: node.insts.map((x) => x.granted), d: node.insts.map((x) => x.want), m: node.insts.map((x) => x.memMb),
        })),
      });
    }

    step() {
      const P = this.P;
      this.applyDue();
      this.now += P.tickUs;
      this.tick++;
      const now = this.now;
      this.account();
      for (const app of this.apps) {
        let short = app.lostLoad > 0;
        for (const x of app.insts.values()) {
          app.acc.demand += x.demand * P.tickUs;
          app.acc.served += x.demand * x.ratio * P.tickUs;
          if (x.ratio < 1 - 1e-9) short = true;
        }
        app.acc.demand += app.lostLoad * P.tickUs;
        if (short) app.acc.shortUs += P.tickUs;
      }
      this.restorePoll();
      for (const node of this.nodes) this.psPoll(node);
      for (const node of this.nodes) for (const x of node.insts) {
        if (!x.app.nu || x.dead) continue;
        if (x.rpLastUs + P.rpIntervalUs < now) this.report(x);
        if (now - x.loadAt >= P.cpuDecayUs) this.updateLoads(x);
        if (now - x.sortedAt >= P.sortedUpdateUs) this.updateSorted(x);
      }
      for (const node of this.nodes) for (const x of node.insts) {
        let guard = 0;
        while (x.gen && x.hTime <= now) {
          const r = x.gen.next();
          if (r.done) {
            x.gen = null;
            x.span.t1 = x.hTime;
            this.idleRuns = x.span.moved ? 0 : this.idleRuns + 1;
            x.stalled = !x.span.moved;
            if (x.stalled && !x.quiet) {
              this.logEv(x, 'ps', `pressure handled after ${QS.fmtT(x.hTime - x.ps.lastUs)} with nothing moved; retries every ${QS.fmtT(P.psIntervalUs)} are not logged until one moves something`, x.hTime);
              x.quiet = true;
            } else if (!x.stalled) x.quiet = false;
            x.ps.status = 'HANDLED';
            x.activity = '';
            if (!x.stalled) this.logEv(x, 'ps', `pressure handled after ${QS.fmtT(x.hTime - x.ps.lastUs)}`, x.hTime);
            break;
          }
          x.hTime += Math.max(0, r.value || 0);
          if (++guard > 100000) throw new Error('policy handler is spinning without yielding time');
        }
      }
      if (now - this.hist[this.hist.length - 1].t >= P.histUs) this.sample();
    }

    /*
     * Is there anything left to watch? Returns null while the run is live,
     * 'quiet' once no change is scheduled and no app is congested, under
     * pressure, or migrating, and 'stuck' when pressure remains but the last
     * three handler runs moved nothing (so it will repeat forever).
     */
    settled() {
      if (this.tlIdx < this.timeline.length || this.migrating.size) return null;
      let busy = false;
      for (const node of this.nodes) for (const x of node.insts) {
        if (!x.app.nu || x.dead) continue;
        const pr = x.ps;
        if (x.gen || pr.status !== 'NONE' || pr.cpuPressure || pr.toReleaseMb > 0 || pr.startUs >= 0) busy = true;
        if (x.gen && x.round && x.round.t1 == null) return null;         // a copy is in progress
        if (pr.startUs >= 0 && !pr.cpuPressure) return null;             // congestion still being timed
      }
      for (const app of this.apps) if (this.restoreTarget(app)) return null;
      if (!busy) return 'quiet';
      const P = this.P;
      if (this.now - this.lastChange < 2 * P.cpuThreshUs + P.cpuHoldUs + 4 * P.psIntervalUs) return null;
      return this.idleRuns >= 3 ? 'stuck' : null;
    }

    /**
     * Advance by `us`; with untilEvent, stop as soon as something is logged;
     * with untilSettled, stop once settled() says so.
     */
    run(us, untilEvent, untilSettled) {
      const end = this.now + us - 1e-6, n0 = this.log.length;
      while (this.now < end) {
        this.step();
        if (untilEvent && this.log.length > n0) break;
        if (untilSettled && this.settled()) break;
      }
      this.account();
      const h = this.hist[this.hist.length - 1];
      if (h.t < this.now) this.sample();
    }
  }

  QS.Sim = Sim;
  QS.MB = MB;
  if (typeof module !== 'undefined') module.exports = QS;
})(typeof window !== 'undefined' ? window : globalThis);
