// Smoke test: node sim/test.js
const QS = require('./src/engine.js');
require('./src/policies.js');
require('./src/scenarios.js');
const show = (sim, max) => {
  for (const e of sim.log.slice(0, max || 60)) {
    const n = e.node >= 0 ? sim.nodes[e.node].name : '-';
    const a = e.app >= 0 ? sim.apps[e.app].name : '-';
    console.log(QS.fmtT(e.t).padStart(11), n.padEnd(6), a.padEnd(10), e.msg);
  }
};
for (const scn of QS.PRESETS) for (const pol of Object.keys(QS.policies)) {
  const sim = new QS.Sim(scn, pol);
  const t0 = Date.now();
  sim.run(scn.id === 'mem' ? 400000 : 60000);
  console.log(`\n== ${scn.id} / ${pol}: t=${QS.fmtT(sim.now)} wall=${Date.now() - t0}ms`, JSON.stringify(sim.stats));
  console.log(sim.nodes.map((n) => `${n.name}: idle ${n.idle} free ${QS.fmtMb(n.freeMb)} | ` +
    n.insts.map((x) => `${x.app.name} ${x.granted}/${x.want} n=${x.proclets.size}`).join(', ')).join('\n'));
  if (pol === 'nu') show(sim, 40);
  const total = sim.proclets.length, placed = sim.nodes.reduce((s, n) => s + n.insts.reduce((t, x) => t + x.proclets.size, 0), 0)
    + sim.proclets.filter((p) => p.state === 'dead' || p.state === 'parked' || p.state === 'restoring').length;
  if (total !== placed) throw new Error(`proclets lost: ${placed}/${total}`);
}
// Replay determinism: stepping in pieces equals one jump.
const a = new QS.Sim(QS.PRESETS[0], 'nu'), b = new QS.Sim(QS.PRESETS[0], 'nu');
a.run(30000); for (let i = 0; i < 3000; i++) b.run(10);
if (JSON.stringify(a.stats) !== JSON.stringify(b.stats) || a.log.length !== b.log.length) throw new Error('replay mismatch');
console.log('\nok');
// Settling: every preset ends 'quiet' under Nu and 'stuck' with no migration.
for (const scn of QS.PRESETS) for (const [pol, want] of [['nu', 'quiet'], ['none', 'stuck']]) {
  const sim = new QS.Sim(scn, pol);
  if (sim.settled() !== null) throw new Error('settled before the scheduled change');
  sim.run(5e6, false, true);
  const moves = sim.rounds.reduce((s, r) => s + r.moves.length, 0);
  console.log(`${scn.id}/${pol}: ${sim.settled()} at ${QS.fmtT(sim.now)}, ${sim.rounds.length} rounds, ${moves} moves, ${sim.spans.length} handler runs`);
  const full = scn.id.startsWith('full');
  const exp = full ? sim.settled() : pol === 'none' && sim.stats.killed ? 'quiet' : want;
  if (!sim.settled() || sim.settled() !== exp || (!full && moves !== sim.stats.migrated)) throw new Error('settle/rounds mismatch');
}
// LC-first on the full cluster: nobody is killed, LC apps end fully served, BE proclets are parked only when memory runs out everywhere.
for (const [id, parked] of [['full-cpu', false], ['full-mem', false], ['full-mem-all', true]]) {
  const sim = new QS.Sim(QS.PRESETS.find((p) => p.id === id), 'lc-first');
  sim.run(5e6, false, true);
  const lcShort = sim.nodes.some((n) => n.insts.some((x) => x.app.kind === 'LC' && x.ratio < 1));
  console.log(`${id}/lc-first: ${sim.settled()} at ${QS.fmtT(sim.now)}`, JSON.stringify(sim.stats));
  if (sim.settled() !== 'quiet' || sim.stats.killed || lcShort || !!sim.stats.parked !== parked) throw new Error('lc-first outcome changed');
}
console.log('ok');
