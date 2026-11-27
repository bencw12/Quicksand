/*
 * Migration policies.
 *
 * NuPolicy mirrors the code in this repo line for line where it can:
 *   mainHandler            PressureHandler::__main_handler   src/pressure_handler.cpp
 *   pickTasks              PressureHandler::pick_tasks       src/pressure_handler.cpp
 *   migrate                Migrator::migrate                 src/migrator.cpp
 *   acquireMigrationDest   Controller::acquire_migration_dest  src/ctrl.cpp
 *   approveLoad            the approval test in Migrator::load  src/migrator.cpp
 *
 * To add a policy: subclass NuPolicy (or write a class with the same five
 * methods), override what differs, and call QS.registerPolicy. mainHandler
 * and migrate are generators; `yield n` blocks the handler for n µs and
 * `yield* rt.something()` runs a mechanism step that takes time. `rt` is the
 * runtime of one app on one node, see mkRuntime in engine.js.
 */
(function (root) {
  'use strict';
  const QS = (root.QS = root.QS || {});
  const MB = 1 << 20;

  class NuPolicy {
    constructor(P) {
      this.P = P;
    }

    /* Mechanism hooks the engine asks about; the defaults are what Nu and the iokernel do. */
    /** Does congestion of this app raise CPU pressure? */
    reactsToCpu(app) {
      return app.reactCpu;
    }
    /** How much of the node's memory shortfall this app instance is told to release. */
    memToRelease(x, toReleaseMb) {
      return x.app.reactMem ? toReleaseMb : 0;
    }
    /** 0: soft memory is never evicted. */
    evictMode() {
      return 0;
    }
    /** Do cores that BE apps hold count as free for an LC app's migrations? */
    lcPreemptsBe() {
      return false;
    }

    *mainHandler(rt) {
      const P = this.P;
      // A node that is currently someone's migration destination can't start.
      if (!(yield* rt.acquireNode())) {
        rt.log('controller refused acquire_node (this node is a migration destination)', 'warn');
        return;
      }
      while (rt.hasPressure()) {
        const minNumProclets = rt.hasCpuPressure() ? P.minProcletsCpu : 0;
        const minMemMbs = rt.toReleaseMemMbs();
        const picked = this.pickTasks(rt, minNumProclets, minMemMbs);
        if (!picked.length) {
          rt.log('no migratable proclets left to pick', 'warn');
          break;
        }
        const mem = picked.reduce((s, t) => s + t.resource.memMbs, 0);
        rt.log(`picked ${picked.length} proclets, ${QS.fmtMb(mem)} (asked for ≥ ${minNumProclets} proclets, ≥ ${minMemMbs} MB)`);
        const numMigrated = yield* this.migrate(rt, picked);
        if (numMigrated !== picked.length) break;
      }
      yield* rt.releaseNode();
    }

    pickTasks(rt, minNumProclets, minMemMbs) {
      let done = false;
      let totalMemMbs = 0; // uint32_t in the real code
      const picked = [];
      const dedupper = new Set();

      const pickFn = (p) => {
        const info = rt.procletInfo(p);
        if (info) {
          if (info.migratable && !dedupper.has(p)) {
            const memMbs = info.memBytes / MB;
            let cpuLoad = info.cpuLoad;
            // Under CPU congestion a proclet's load is very likely
            // underestimated, so assume it is at least one core.
            if (minNumProclets) cpuLoad = Math.max(cpuLoad, 1.0);
            picked.push({
              proclet: p, size: info.heapBytes, cores: cpuLoad,
              resource: { cores: cpuLoad, memMbs },
            });
            dedupper.add(p);
            // uint32_t += float truncates: proclets under 1 MB never add up.
            totalMemMbs = Math.trunc(totalMemMbs + memMbs);
            done = totalMemMbs >= minMemMbs && picked.length >= minNumProclets;
          }
        }
        return !!info;
      };

      const traverse = (sorted) => {
        if (!sorted) return;
        let i = 0;
        while (i < sorted.length && !done) {
          if (pickFn(sorted[i].proclet)) i++;
          else sorted.splice(i, 1);
        }
      };

      // Memory pressure wins the ordering when both are present.
      traverse(rt.sortedProclets(minMemMbs ? 'mem' : 'cpu'));

      if (!done) {
        rt.flushCpuLoad();
        for (const p of rt.allProclets()) {
          if (done) break;
          pickFn(p);
        }
      }
      return picked;
    }

    *migrate(rt, tasks) {
      const congestedDests = new Set();
      let it = 0;
      while (it < tasks.length && rt.hasPressure()) {
        const hasMemPressure = rt.hasMemPressure();
        const dest = yield* rt.acquireMigrationDest(hasMemPressure, tasks[it].resource);
        if (!dest) {
          rt.log('controller found no destination with enough free resource', 'warn');
          break;
        }
        if (congestedDests.has(dest.node)) {
          yield* rt.releaseDest(dest);
          break;
        }
        const round = [];
        const cur = { cores: 0, memMbs: 0 };
        for (let k = it; k < tasks.length; k++) {
          cur.cores += tasks[k].resource.cores;
          cur.memMbs += tasks[k].resource.memMbs;
          let tooMuch = cur.memMbs > dest.free.memMbs;
          if (!hasMemPressure) tooMuch = tooMuch || cur.cores > dest.free.cores;
          if (tooMuch) break;
          round.push(tasks[k]);
        }
        const delta = yield* rt.migrateRound(dest, hasMemPressure, round);
        if (delta < round.length) congestedDests.add(dest.node);
        yield* rt.releaseDest(dest);
        it += delta;
      }
      return it;
    }

    /*
     * Runs on the controller. lp.nodes is ordered by node id (std::map by
     * IP), lp.rr is the round-robin cursor with lp.nodes.length as end().
     * Returns null or { node, status, free } with the node marked acquired.
     */
    acquireMigrationDest(lp, requestor, hasMemPressure, resource) {
      const P = this.P, nodes = lp.nodes, end = nodes.length;
      const initial = lp.rr;
      const search = (filter) => {
        do {
          if (lp.rr === end) lp.rr = 0;
          const n = nodes[lp.rr];
          if (n.node !== requestor && !n.isol && !n.acquired && filter(n)) return true;
        } while (++lp.rr !== initial);
        return false;
      };
      const enoughCpu = (n) => n.free.cores >= resource.cores + 1;
      const enoughMem = (n) => n.free.memMbs >= resource.memMbs + P.memLowMb;

      // Round 1: any candidate with enough of both.
      let found = search((n) => enoughCpu(n) && enoughMem(n));
      // Round 2: under memory pressure, enough memory will do.
      if (!found && hasMemPressure) found = search(enoughMem);
      if (!found) return null;

      const st = nodes[lp.rr];
      st.acquired = true;
      lp.rr++;
      return { node: st.node, status: st, free: { cores: st.free.cores, memMbs: st.free.memMbs } };
    }

    /** The destination's say on one task; `local` is its view of itself. */
    approveLoad(local, remoteMemPressure, task) {
      const localMemPressure = local.usableMemMbs < Math.floor(task.size / MB);
      const localCpuPressure = local.cpuPressure || local.freeCores <= task.cores;
      return remoteMemPressure ? !localMemPressure : !localMemPressure && !localCpuPressure;
    }
  }
  NuPolicy.label = 'Nu (as implemented)';
  NuPolicy.blurb = 'Utility-ordered picking, at least 32 proclets on CPU pressure, round-robin destinations.';

  /* Same picking, but the controller sends work to the emptiest node. */
  class MostFreeDest extends NuPolicy {
    acquireMigrationDest(lp, requestor, hasMemPressure, resource) {
      const P = this.P;
      const key = (n) => (hasMemPressure ? n.free.memMbs : n.free.cores);
      let best = null;
      for (const n of lp.nodes) {
        if (n.node === requestor || n.isol || n.acquired) continue;
        if (n.free.memMbs < resource.memMbs + P.memLowMb) continue;
        if (!hasMemPressure && n.free.cores < resource.cores + 1) continue;
        if (!best || key(n) > key(best)) best = n;
      }
      if (!best) return null;
      best.acquired = true;
      return { node: best.node, status: best, free: { cores: best.free.cores, memMbs: best.free.memMbs } };
    }
  }
  MostFreeDest.label = 'Nu picking, most-free destination';
  MostFreeDest.blurb = 'Example variant: the controller picks the node with the most free cores (or memory) instead of round-robin.';

  /*
   * Picks only as much measured load as the node is short of, with no
   * 32-proclet floor and no "assume one core each".
   */
  class DeficitPick extends NuPolicy {
    pickTasks(rt, minNumProclets, minMemMbs) {
      if (minMemMbs) return super.pickTasks(rt, 0, minMemMbs);
      const need = rt.cpuDeficit();
      const picked = [];
      let got = 0;
      const sorted = rt.sortedProclets('cpu') || [];
      for (const u of sorted) {
        if (got >= need) break;
        const info = rt.procletInfo(u.proclet);
        if (!info || !info.migratable || info.cpuLoad <= 0) continue;
        picked.push({
          proclet: u.proclet, size: info.heapBytes, cores: info.cpuLoad,
          resource: { cores: info.cpuLoad, memMbs: info.memBytes / MB },
        });
        got += info.cpuLoad;
      }
      return picked;
    }
  }
  DeficitPick.label = 'Deficit-sized picking';
  DeficitPick.blurb = 'Example variant: on CPU pressure, pick just enough measured load to cover the cores the app is short of.';

  /*
   * Nu's picking and destinations, with latency-critical apps put first:
   *   - a BE app short of cores is just slower; only a starved LC app raises
   *     CPU pressure, and then it is the LC app's proclets that move;
   *   - cores BE apps hold beyond their guarantee count as free when an LC
   *     proclet looks for a destination;
   *   - on a memory shortfall the BE apps on the node release first; an LC
   *     app is only asked once no BE app there can still make progress;
   *   - a destination may evict soft memory to take a proclet (evictSoft);
   *   - a BE app that finds no destination checkpoints proclets to disk
   *     (parkToDisk); they come back when a node has room again.
   */
  class LcFirst extends NuPolicy {
    reactsToCpu(app) {
      return app.kind === 'LC' && app.reactCpu;
    }
    memToRelease(x, toReleaseMb) {
      if (!x.app.reactMem || !toReleaseMb) return 0;
      if (x.app.kind !== 'LC') return toReleaseMb;
      for (const o of x.node.insts) {
        if (o.app.nu && o.app.kind !== 'LC' && o.app.reactMem && !o.dead && !o.stalled && o.proclets.size) return 0;
      }
      return toReleaseMb;
    }
    evictMode() {
      return this.P.evictSoft;
    }
    lcPreemptsBe() {
      return true;
    }
    *migrate(rt, tasks) {
      let it = yield* super.migrate(rt, tasks);
      if (it < tasks.length && this.P.parkToDisk && rt.app.kind !== 'LC' && rt.hasMemPressure()) {
        it += yield* rt.parkRound(tasks.slice(it));
      }
      return it;
    }
  }
  LcFirst.label = 'LC first (BE yields cores, moves first on memory)';
  LcFirst.blurb = 'Nu\'s picking, but BE apps never react to CPU pressure, LC proclets move only when LC apps are starved, BE moves first on a memory shortfall, destinations may evict soft memory, and BE proclets are checkpointed to disk when no node has room.';

  class NoMigration extends NuPolicy {
    *mainHandler(rt) {
      yield rt.P.ctrlRpcUs;
    }
  }
  NoMigration.label = 'No migration (baseline)';
  NoMigration.blurb = 'Handlers run and return at once; shows what the pressure looks like if nothing moves.';

  QS.policies = {};
  QS.registerPolicy = (id, cls) => { QS.policies[id] = cls; };
  QS.makePolicy = (id, P) => new (QS.policies[id] || NuPolicy)(P);
  QS.NuPolicy = NuPolicy;
  QS.registerPolicy('nu', NuPolicy);
  QS.registerPolicy('lc-first', LcFirst);
  QS.registerPolicy('most-free', MostFreeDest);
  QS.registerPolicy('deficit', DeficitPick);
  QS.registerPolicy('none', NoMigration);

  if (typeof module !== 'undefined') module.exports = QS;
})(typeof window !== 'undefined' ? window : globalThis);
