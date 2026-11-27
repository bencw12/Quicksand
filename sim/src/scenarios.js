/*
 * Scenario format (plain JSON, what the Setup tab edits and exports):
 *   nodes:    [{ name, cores, memMb }]
 *   apps:     [{ name, kind: 'LC'|'BE', nu, guaranteed, maxCores (0 = all),
 *                reactCpu, reactMem,
 *                groups: [{ name, memMb, load, rssMb? }]  per-proclet size and CPU load (cores);
 *                        memMb is what Nu reports and copies, rssMb (default = memMb) is
 *                        what the proclet really holds resident on its node
 *                place:  [{ on, baseCores, baseMemMb, softMb, counts: [per group] }]  one per node;
 *                        softMb is evictable memory (a cache) on top of the baseline }]
 *   timeline: [{ t (µs), type: 'base', app, node, cores?, memMb? }
 *              { t, type: 'group', app, group, node? (-1 = all), load?, memMb? }]
 *   params:   overrides for QS.PARAM_DEFS
 * An app with nu=false is a plain Caladan app: only its baseline counts.
 */
(function (root) {
  'use strict';
  const QS = (root.QS = root.QS || {});
  const GB = 1024;

  QS.normalize = function (s) {
    s.nodes = s.nodes || [];
    s.apps = s.apps || [];
    s.timeline = s.timeline || [];
    s.params = s.params || {};
    s.nodes.forEach((n, i) => {
      n.name = n.name || 'node' + i;
      n.cores = +n.cores || 1;
      n.memMb = +n.memMb || 1024;
    });
    s.apps.forEach((a, i) => {
      a.name = a.name || 'app' + i;
      a.kind = a.kind === 'LC' ? 'LC' : 'BE';
      a.nu = a.nu !== false;
      a.guaranteed = +a.guaranteed || 0;
      a.maxCores = +a.maxCores || 0;
      a.reactCpu = a.reactCpu !== false;
      a.reactMem = a.reactMem !== false;
      a.groups = a.groups || [];
      a.groups.forEach((g) => { g.rssMb = +g.rssMb > 0 ? +g.rssMb : 0; });
      a.place = a.place || [];
      a.place.length = s.nodes.length;
      for (let n = 0; n < s.nodes.length; n++) {
        const pl = (a.place[n] = a.place[n] || { on: false });
        pl.on = !!pl.on;
        pl.baseCores = +pl.baseCores || 0;
        pl.baseMemMb = +pl.baseMemMb || 0;
        pl.softMb = +pl.softMb || 0;
        pl.counts = pl.counts || [];
        pl.counts.length = a.groups.length;
        for (let g = 0; g < a.groups.length; g++) pl.counts[g] = +pl.counts[g] || 0;
      }
    });
    return s;
  };

  const on = (baseCores, baseMemMb, counts, softMb) => ({ on: true, baseCores, baseMemMb, counts: counts || [], softMb: softMb || 0 });
  const LC_NAMES = ['kv-a', 'kv-b', 'vec-a', 'vec-b', 'cache'];

  QS.PRESETS = [
    {
      id: 'cpu',
      name: 'LC burst takes cores from a BE app',
      about: 'memcached on node0 jumps from 4 to 10 cores at 1 ms. The batch app is squeezed from 12 cores to 6, stays congested for 5 ms, then Nu starts migrating compute proclets.',
      nodes: [0, 1, 2].map((i) => ({ name: 'node' + i, cores: 16, memMb: 64 * GB })),
      apps: [
        { name: 'memcached', kind: 'LC', nu: false, guaranteed: 4, groups: [], place: [on(4, 8 * GB)] },
        {
          name: 'batch', kind: 'BE', nu: true,
          groups: [{ name: 'compute', memMb: 8, load: 0.25 }, { name: 'shard', memMb: 256, load: 0.02 }],
          place: [on(0, 512, [44, 20]), on(0, 512, [8, 4]), on(0, 512, [0, 0])],
        },
      ],
      timeline: [{ t: 1000, type: 'base', app: 0, node: 0, cores: 10 }],
    },
    {
      id: 'mem',
      name: 'LC memory growth squeezes a BE store',
      about: 'memcached on node0 grows by 2 GB at 1 ms, which leaves no free memory. Nu has to release 1 GB to get back to the watermark, and each 512 MB shard takes about 88 ms to copy at 49 Gbps.',
      nodes: [0, 1, 2].map((i) => ({ name: 'node' + i, cores: 16, memMb: 32 * GB })),
      apps: [
        { name: 'memcached', kind: 'LC', nu: false, guaranteed: 4, groups: [], place: [on(4, 6 * GB)] },
        {
          name: 'kv-store', kind: 'BE', nu: true,
          groups: [{ name: 'shard', memMb: 512, load: 0.05 }],
          place: [on(0, 0, [48]), on(0, 0, [8]), on(0, 0, [8])],
        },
      ],
      timeline: [{ t: 1000, type: 'base', app: 0, node: 0, memMb: 8 * GB }],
    },
    {
      id: 'uneven',
      name: 'Uneven destinations',
      about: 'Same CPU burst, but node1 is nearly full with another LC app. Round-robin tries it first, node1 refuses after a couple of proclets, and the rest go to node2 and node3.',
      nodes: [0, 1, 2, 3].map((i) => ({ name: 'node' + i, cores: 16, memMb: 64 * GB })),
      apps: [
        { name: 'frontend', kind: 'LC', nu: false, guaranteed: 4, groups: [], place: [on(4, 4 * GB)] },
        { name: 'search', kind: 'LC', nu: false, guaranteed: 4, groups: [], place: [null, on(13, 16 * GB)] },
        {
          name: 'batch', kind: 'BE', nu: true,
          groups: [{ name: 'compute', memMb: 16, load: 0.25 }],
          place: [on(0, 512, [48]), on(0, 512, [0]), on(0, 512, [4]), on(0, 512, [4])],
        },
      ],
      timeline: [{ t: 1000, type: 'base', app: 0, node: 0, cores: 12 }],
    },
    {
      /*
       * From exp/memhigh/logs/mfill-20261124-105400 (pagerank grid on sr04, hog
       * as the LC, destination on sr02), run with NU_PROCLET_DUMP. Measured:
       * the size of all 392 proclets as Nu reports it (11 to 72 MB, 20.4 GB in
       * total, binned into the six groups below), 14441 MB actually resident,
       * 1107 MB free at the start, -k 8 -g 8 --nocpups, 6.3 cores of work
       * inside proclets, hog allocating 9000 MB in 1.34 s. Assumed: resident
       * memory is the same 71% of reported size for every proclet, and the
       * 6.3 cores are spread evenly. Guessed: sr02's size.
       */
      id: 'pagerank',
      name: 'PageRank (grid) under a memory hog',
      about: 'Modelled on your mfill run of 2026-11-24: PageRank holds 14.4 GB in 392 proclets on sr04 with 1.1 GB free, and a hog allocates 9 GB at about 6.7 GB/s from 1 ms. In the real run Nu moved 94 proclets (5.7 GB by its own count) to sr02 in the first second, could not keep up, and PageRank was OOM-killed. The simulator kills it too once free memory runs out (Constants, "OOM kill").',
      nodes: [{ name: 'sr04', cores: 28, memMb: 15568 }, { name: 'sr02', cores: 28, memMb: 64 * GB }],
      apps: [
        { name: 'hog', kind: 'LC', nu: false, guaranteed: 3, groups: [], place: [on(3, 0)] },
        {
          name: 'pagerank', kind: 'BE', nu: true, guaranteed: 8, maxCores: 8, reactCpu: false,
          groups: [[64, 29], [57.5, 128], [52.5, 105], [47.5, 72], [42.5, 45], [28, 13]].map(([mb]) => (
            { name: mb + ' MB', memMb: mb, rssMb: +(mb * 0.708).toFixed(1), load: 0.016 })),
          place: [on(0, 0, [29, 128, 105, 72, 45, 13]), on(0, 0, [0, 0, 0, 0, 0, 0])],
        },
      ],
      timeline: Array.from({ length: 36 }, (_, i) => ({ t: 1000 + i * 37300, type: 'base', app: 0, node: 0, memMb: (i + 1) * 250 })),
    },
    ...[
      /* Invented numbers, chosen so that every node is full at t = 0. */
      {
        id: 'full-cpu',
        name: 'Full cluster: LC apps burst past the BE cores',
        about: 'At 1 ms two LC apps on node0 jump from 1 to 4 cores, which the BE apps absorb. At 20 ms two more do: 17 cores of LC demand on a 16-core node.',
        timeline: [
          { t: 1000, type: 'group', app: 0, group: 0, node: 0, load: 0.5 },
          { t: 1000, type: 'group', app: 1, group: 0, node: 0, load: 0.5 },
          { t: 20000, type: 'group', app: 2, group: 0, node: 0, load: 0.5 },
          { t: 20000, type: 'group', app: 3, group: 0, node: 0, load: 0.5 },
        ],
      },
      {
        id: 'full-mem',
        name: 'Full cluster: an LC app grows on one node',
        about: 'From 1 ms the cache app on node1 grows by 6 GB at 5 GB/s. The other nodes have 1 GB each above the watermark, plus 8 GB of BE soft memory.',
        timeline: Array.from({ length: 30 }, (_, i) => ({ t: 1000 + i * 40000, type: 'base', app: 4, node: 1, memMb: (i + 1) * 200 })),
      },
      {
        id: 'full-mem-all',
        name: 'Full cluster: an LC app grows on every node',
        about: 'From 1 ms the cache app grows by 10 GB on all four nodes at 5 GB/s each. That is more than the 8 GB of soft memory per node, so something has to give.',
        timeline: [].concat(...[0, 1, 2, 3].map((n) => Array.from({ length: 50 }, (_, i) => ({ t: 1000 + i * 40000, type: 'base', app: 4, node: n, memMb: (i + 1) * 200 })))),
      },
    ].map((v) => Object.assign({
      nodes: [0, 1, 2, 3].map((i) => ({ name: 'node' + i, cores: 16, memMb: 64 * GB })),
      apps: LC_NAMES.map((name) => ({
        name, kind: 'LC', nu: true, guaranteed: 1,
        groups: [{ name: 'shard', memMb: 512, load: 0.125 }],
        place: [0, 1, 2, 3].map(() => on(0, 0, [8])),
      })).concat(['analytics', 'training'].map((name) => ({
        name, kind: 'BE', nu: true, guaranteed: 1,
        groups: [{ name: 'task', memMb: 256, load: 0.5 }, { name: 'data', memMb: 512, load: 0.01 }],
        place: [0, 1, 2, 3].map(() => on(0, 0, [12, 28], 4 * GB)),
      }))),
    }, v, { about: 'Four 16-core, 64 GB nodes, all busy: each runs five LC stores (1 core, 4 GB in 512 MB shards) and two BE apps that want 7 cores each and share the other 11. 62 GB is in use, 8 GB of it BE soft memory. ' + v.about + ' Compare "Nu (as implemented)" with "LC first".' })),
  ].map(QS.normalize);

  if (typeof module !== 'undefined') module.exports = QS;
})(typeof window !== 'undefined' ? window : globalThis);
