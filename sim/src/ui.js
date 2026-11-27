/* The page: transport controls, cluster view, history charts, side panel. */
(function () {
  'use strict';
  const QS = window.QS;
  const $ = (id) => document.getElementById(id);
  const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  const clone = (o) => JSON.parse(JSON.stringify(o));
  const col = (i) => `var(--app-${i % 8})`;
  const MAX_DOTS = 240;

  let scn = clone(QS.PRESETS[0]); // what the simulation runs
  let draft = clone(scn);         // what the Setup and Constants tabs edit
  let policyId = 'nu';
  let sim = null;
  let backStack = [];
  let selNode = 0;
  let timer = null;

  /* ---------------- running ---------------- */

  function rebuild(toT) {
    sim = new QS.Sim(scn, policyId);
    if (toT > 0) sim.run(toT);
    if (selNode >= sim.nodes.length) selNode = 0;
    render();
  }

  function advance(us, untilEvent, keepBack) {
    if (!keepBack) backStack.push(sim.now);
    try {
      sim.run(us, untilEvent);
    } catch (e) {
      sim.logEv(null, 'warn', 'simulation error: ' + e.message);
      stopPlay();
    }
    render();
  }

  function stopPlay() {
    if (timer) clearInterval(timer);
    timer = null;
    $('b-play').textContent = 'Play';
    $('b-play').classList.remove('on');
  }

  function loadScenario(s) {
    stopPlay();
    scn = QS.normalize(clone(s));
    draft = clone(scn);
    backStack = [];
    renderSetup();
    renderInjectForm();
    $('sel-node').innerHTML = scn.nodes.map((n, i) => `<option value="${i}">${esc(n.name)}</option>`).join('');
    setDirty(false);
    rebuild(0);
  }

  /* ---------------- cluster view ---------------- */

  function instHtml(x, node) {
    const c = col(x.app.id), P = sim.P, pr = x.ps;
    const chips = [];
    if (x.app.nu && pr.startUs >= 0 && !pr.cpuPressure) {
      chips.push(`<span class="chip warn">congested ${QS.fmtT(sim.now - pr.startUs)} / ${QS.fmtT(P.cpuThreshUs)}</span>`);
    } else if (!x.app.nu && x.congested) {
      chips.push('<span class="chip warn">congested</span>');
    }
    if (pr.cpuPressure) chips.push('<span class="chip crit">CPU pressure</span>');
    if (x.app.nu && pr.toReleaseMb > 0) chips.push(`<span class="chip crit">release ${QS.fmtMb(pr.toReleaseMb)}</span>`);
    if (pr.status === 'HANDLING') chips.push(`<span class="chip act">handling ${esc(x.activity)}</span>`);
    if (x.dead) chips.push('<span class="chip crit">OOM-killed</span>');
    if (x.lpStatus && x.lpStatus.acquired && pr.status !== 'HANDLING') chips.push('<span class="chip act">held as destination</span>');

    let dots = '';
    if (x.app.nu) {
      let n = 0;
      const tip = (p) => `#${p.id} ${x.app.groups[p.group].name}: ${QS.fmtMb(p.memMb)}${p.rssMb !== p.memMb ? ` (${QS.fmtMb(p.rssMb)} resident)` : ''}, load ${p.load} (measured ${p.meas.toFixed(2)}), moved ${p.hops}×`;
      for (const p of x.proclets) {
        if (n++ >= MAX_DOTS) break;
        dots += `<i class="dot g${p.group % 3}${p.state !== 'present' ? ' out' : ''}" title="${esc(tip(p))}"></i>`;
      }
      for (const p of sim.migrating) {
        if (p.app === x.app && p.dest === node.id) dots += `<i class="dot in g${p.group % 3}" title="arriving: ${esc(tip(p))}"></i>`;
      }
      if (x.proclets.size > MAX_DOTS) dots += `<span class="muted">+${x.proclets.size - MAX_DOTS}</span>`;
    }
    const cores = x.congested
      ? `<span class="short">${x.granted} of ${x.want} cores</span>` : `${x.granted} cores`;
    const st = x.lpStatus;
    return `<div class="inst${x.dead ? ' dead' : ''}" style="--c:${c}">
      <div class="inst-h"><i class="sw"></i><b>${esc(x.app.name)}</b><span class="tag">${x.app.kind}${x.app.nu ? ' · NU' : ''}</span>
        <span class="num">${cores} · ${QS.fmtMb(x.memMb)}${x.softMb ? ` (${QS.fmtMb(x.softMb)} soft)` : ''}${x.app.nu ? ` · ${x.proclets.size} proclets` : ''}</span></div>
      ${chips.length ? `<div class="chips">${chips.join('')}</div>` : ''}
      ${st ? `<div class="ctrl">controller sees <span class="num">${st.free.cores} cores, ${QS.fmtMb(st.free.memMbs)}</span> free here</div>` : ''}
      ${dots ? `<div class="dots">${dots}</div>` : ''}
    </div>`;
  }

  function nodeHtml(node) {
    const P = sim.P;
    const cpu = node.insts.map((x) => {
      const c = col(x.app.id), w = Math.max(0, x.granted - x.hc);
      return `<i class="seg" style="--c:${c};width:${(w / node.cores) * 100}%"></i>` +
        (x.hc ? `<i class="seg h" style="--c:${c};width:${(Math.min(x.hc, x.granted) / node.cores) * 100}%" title="pressure handlers"></i>` : '');
    }).join('');
    const mem = node.insts.map((x) =>
      `<i class="seg" style="--c:${col(x.app.id)};width:${Math.min(100, ((x.memMb - x.softMb) / node.memMb) * 100)}%"></i>` +
      (x.softMb ? `<i class="seg s" style="--c:${col(x.app.id)};width:${(x.softMb / node.memMb) * 100}%" title="soft (evictable) memory"></i>` : '')).join('');
    const mark = Math.max(0, 100 * (1 - P.memLowMb / node.memMb));
    return `<article class="node${node.id === selNode ? ' sel' : ''}" data-node="${node.id}">
      <div class="node-h"><h2>${esc(node.name)}</h2><span class="muted num">${node.cores} cores · ${QS.fmtMb(node.memMb)}</span></div>
      <div class="meter"><span class="lab">CPU</span><div class="track">${cpu}</div><span class="val">${node.idle} idle</span></div>
      <div class="meter"><span class="lab">MEM</span><div class="track">${mem}<i class="mark" style="left:${mark}%" title="low watermark"></i></div>
        <span class="val${node.memLow ? ' short' : ''}">${QS.fmtMb(node.freeMb)} free</span></div>
      ${node.insts.map((x) => instHtml(x, node)).join('')}
    </article>`;
  }

  function renderLog() {
    const el = $('log'), rows = sim.log.slice(-400);
    const stick = el.scrollTop + el.clientHeight >= el.scrollHeight - 30;
    el.innerHTML = rows.length ? '<table>' + rows.map((e) => {
      const who = [e.node >= 0 ? sim.nodes[e.node].name : '', e.app >= 0 ? sim.apps[e.app].name : ''].filter(Boolean).join(' · ');
      return `<tr class="k-${e.kind}"><td class="n">${QS.fmtT(e.t)}</td><td class="w">${esc(who)}</td><td class="m">${esc(e.msg)}</td></tr>`;
    }).join('') + '</table>' : '<p class="muted">Nothing has happened yet. Step forward, or press Next event.</p>';
    if (stick) el.scrollTop = el.scrollHeight;
  }

  function renderTimeline() {
    const items = scn.timeline.map((e, i) => ({ e, i })).sort((a, b) => a.e.t - b.e.t);
    $('timeline').innerHTML = items.length ? items.map(({ e, i }) =>
      `<li class="${e.t <= sim.now ? 'past' : ''}"><span class="num">${QS.fmtT(e.t)}</span><span>${esc(sim.describe(e))}</span>
       <button class="link" data-rm-tl="${i}" title="Remove and replay">remove</button></li>`).join('')
      : '<li class="muted">No scheduled changes.</li>';
  }

  function render() {
    $('clock').textContent = QS.fmtT(sim.now);
    $('tickno').textContent = 'tick ' + sim.tick;
    const s = sim.stats;
    $('summary').innerHTML = [
      ['handler runs', s.handlerRuns], ['rounds', s.rounds], ['proclets migrated', s.migrated],
      ['moved', QS.fmtMb(s.mbMoved)], ['skipped', s.skipped], ['refusals', s.denied],
    ].concat(s.evictedMb ? [['soft memory evicted', QS.fmtMb(s.evictedMb)]] : [],
      s.parked ? [['checkpointed to disk', s.parked], ['restored', s.restored]] : [],
      s.killed ? [['OOM kills', s.killed], ['proclets lost', s.deadProclets]] : []).map(([k, v]) => `<span><span class="muted">${k}</span> <b>${v}</b></span>`).join('');
    $('shapes').innerHTML = '<span>One mark per proclet:</span>' + sim.apps.filter((a) => a.nu).map((a) =>
      a.groups.map((g, gi) => `<span style="--c:${col(a.id)}"><i class="dot g${gi % 3}"></i> ${esc(a.name)} ${esc(g.name)} (${QS.fmtMb(g.memMb)}, ${g.load} cores)</span>`).join('')).join('') +
      '<span class="key"><i class="dot"></i> present</span><span class="key"><i class="dot out"></i> leaving</span><span class="key"><i class="dot in"></i> arriving</span>';
    $('cluster').innerHTML = sim.nodes.map(nodeHtml).join('');
    renderLog();
    renderTimeline();
    $('sel-node').value = String(selNode);
    const st = sim.settled(), el = $('status');
    el.className = 'chip ' + (st === 'quiet' ? 'done' : st === 'stuck' ? 'stuck' : '');
    el.textContent = st === 'quiet' ? (sim.now ? 'settled: nothing left to react to' : '')
      : st === 'stuck' ? 'stuck: pressure remains, handlers move nothing' : '';
    renderOutcome();
    renderRounds();
    drawCharts();
  }

  /* ---------------- outcome per application ---------------- */

  function renderOutcome() {
    const pct = (a, b) => (b > 0 ? ((100 * a) / b).toFixed(1) + '%' : '–');
    const moved = {};
    for (const r of sim.rounds) if (r.src >= 0 && r.dst >= 0) moved[r.app] = (moved[r.app] || 0) + r.moves.length;
    $('outcome').innerHTML = `<table class="outcome"><tr><th>app</th><th>class</th><th title="cores of work it wants right now, over all nodes">wants now</th><th title="share of that it is getting right now">served now</th>
      <th title="share of all the work it wanted since t = 0 that it got">served so far</th><th title="time with any instance short of cores, or with proclets parked or lost">time short</th>
      <th>proclets moved</th><th>on disk</th><th>lost</th></tr>${sim.apps.map((a) => {
        let d = a.lostLoad, w = 0;
        for (const x of a.insts.values()) { d += x.demand; w += x.demand * x.ratio; }
        const dead = sim.proclets.reduce((n, p) => n + (p.app === a && p.state === 'dead' ? 1 : 0), 0);
        return `<tr><td><i class="sw" style="--c:${col(a.id)}"></i> ${esc(a.name)}</td><td>${a.kind}</td><td class="num">${d.toFixed(2)}</td>
          <td class="num${w < d - 1e-6 ? ' short' : ''}">${pct(w, d)}</td><td class="num">${pct(a.acc.served, a.acc.demand)}</td><td class="num">${QS.fmtT(a.acc.shortUs)}</td>
          <td class="num">${moved[a.id] || 0}</td><td class="num">${a.parked.length + (a.restoring ? 1 : 0)}</td><td class="num${dead ? ' short' : ''}">${dead}</td></tr>`;
      }).join('')}</table>`;
  }

  /* ---------------- migration decisions ---------------- */

  const where = (n) => (n < 0 ? 'disk' : sim.nodes[n].name);

  function renderRounds() {
    const flows = new Map();
    for (const r of sim.rounds) {
      if (!r.moves.length) continue;
      const k = `${r.app}:${r.src}:${r.dst}`, f = flows.get(k) || { r, n: 0, mb: 0 };
      f.n += r.moves.length;
      f.mb += r.moves.reduce((a, m) => a + m.memMb, 0);
      flows.set(k, f);
    }
    $('flows').innerHTML = Array.from(flows.values()).map((f) =>
      `<span><i class="sw" style="--c:${col(f.r.app)}"></i> ${esc(sim.apps[f.r.app].name)}: ${esc(where(f.r.src))} → ${esc(where(f.r.dst))} <b class="num">×${f.n}</b> (${QS.fmtMb(f.mb)})</span>`).join('');
    if (!sim.rounds.length) {
      $('rounds').innerHTML = '<p class="muted">No migration rounds yet. A round is one batch of proclets offered to one destination.</p>';
      return;
    }
    const el = $('rounds'), stick = el.scrollTop + el.clientHeight >= el.scrollHeight - 30;
    const open = new Set(Array.from(el.querySelectorAll('details[open]')).map((d) => d.dataset.r));
    el.innerHTML = `<table><tr><th>#</th><th>time</th><th>app</th><th>from → to</th><th>why</th><th>destination had</th><th>outcome</th></tr>
      ${sim.rounds.map((r) => {
        const app = sim.apps[r.app], by = {};
        for (const m of r.moves) by[m.group] = (by[m.group] || 0) + 1;
        const groups = Object.keys(by).map((g) => `${by[g]} ${esc(app.groups[g].name)}`).join(', ');
        const mb = r.moves.reduce((a, m) => a + m.memMb, 0);
        const why = r.src < 0 ? 'a node has room again'
          : [r.cpu ? 'CPU pressure' : '', r.toReleaseMb ? `release ${QS.fmtMb(r.toReleaseMb)}` : '', r.dst < 0 ? 'no node had room' : ''].filter(Boolean).join(', ');
        const notes = [];
        if (r.t1 == null) notes.push('in progress');
        if (r.skipped) notes.push(`${r.skipped} skipped, pressure gone`);
        if (r.refused) notes.push('destination refused the next one');
        return `<tr><td class="n num">${r.id + 1}</td>
          <td class="n num">${QS.fmtT(r.t0)}${r.t1 != null ? ' – ' + QS.fmtT(r.t1) : ' –'}</td>
          <td class="n"><i class="sw" style="--c:${col(r.app)}"></i> ${esc(app.name)}</td>
          <td class="n">${esc(where(r.src))} → ${esc(where(r.dst))}</td>
          <td>${why}</td>
          <td class="n num">${r.destFree ? `${r.destFree.cores} cores, ${QS.fmtMb(r.destFree.memMbs)}` : '–'}</td>
          <td><details data-r="${r.id}"${open.has(String(r.id)) ? ' open' : ''}><summary>moved <b>${r.moves.length}</b> of ${r.offered} offered${groups ? ` (${groups}; ${QS.fmtMb(mb)})` : ''}${notes.length ? ` <span class="bad">· ${notes.join(' · ')}</span>` : ''}</summary>
            <div class="ids">${r.moves.map((m) => `#${m.p} ${QS.fmtT(m.t1 - m.t0)}`).join(' · ') || 'none'}</div></details></td></tr>`;
      }).join('')}</table>`;
    if (stick) el.scrollTop = el.scrollHeight;
  }

  function drawLanes() {
    const cv = $('ch-lanes'), css = getComputedStyle(document.documentElement);
    const v = (n) => css.getPropertyValue(n).trim();
    const lane = 30, T = 6, B = 16, L = 52, R = 6;
    const disk = sim.rounds.some((r) => r.src < 0 || r.dst < 0) || sim.apps.some((a) => a.restoring);
    const lanes = sim.nodes.map((n) => n.name).concat(disk ? ['disk'] : []);
    cv.style.height = T + B + lane * lanes.length + 'px';
    const dpr = window.devicePixelRatio || 1, W = cv.clientWidth, H = T + B + lane * lanes.length;
    if (!W) return;
    cv.width = W * dpr;
    cv.height = H * dpr;
    const g = cv.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    const pw = W - L - R, win = +$('sel-win').value;
    const t1 = Math.max(sim.now, 1), t0 = win ? Math.max(0, t1 - win) : 0;
    const X = (t) => L + ((Math.min(Math.max(t, t0), t1) - t0) / (t1 - t0)) * pw;
    const Y = (n) => T + lane * (n < 0 ? sim.nodes.length : n) + lane / 2;
    g.font = '10px ' + (v('--mono') || 'monospace');
    g.textBaseline = 'middle';
    lanes.forEach((name, i) => {
      g.strokeStyle = v('--line');
      g.lineWidth = 1;
      g.beginPath();
      g.moveTo(L, Y(i));
      g.lineTo(L + pw, Y(i));
      g.stroke();
      g.fillStyle = v('--muted');
      g.textAlign = 'right';
      g.fillText(name, L - 6, Y(i));
    });
    for (const sp of sim.spans) {
      const e = sp.t1 == null ? sim.now : sp.t1;
      if (e < t0) continue;
      g.globalAlpha = 0.3;
      g.fillStyle = v(`--app-${sp.app % 8}`);
      g.fillRect(X(sp.t0), Y(sp.node) - 5, Math.max(1, X(e) - X(sp.t0)), 10);
      g.globalAlpha = 1;
    }
    const line = (app, src, dst, a, b, live) => {
      if (b < t0) return;
      g.strokeStyle = g.fillStyle = v(`--app-${app % 8}`);
      g.lineWidth = 1.2;
      g.globalAlpha = live ? 0.5 : 0.9;
      g.beginPath();
      g.moveTo(X(a), Y(src));
      g.lineTo(X(b), Y(dst));
      g.stroke();
      if (!live) {
        g.beginPath();
        g.arc(X(b), Y(dst), 2, 0, 6.3);
        g.fill();
      }
      g.globalAlpha = 1;
    };
    for (const r of sim.rounds) for (const m of r.moves) line(r.app, r.src, r.dst, m.t0, m.t1, false);
    for (const p of sim.migrating) {
      const f = Math.min(1, (sim.now - p.t0) / Math.max(1e-9, p.t1 - p.t0));
      const ys = Y(p.node) + (Y(p.dest) - Y(p.node)) * f;
      g.strokeStyle = v(`--app-${p.app.id % 8}`);
      g.globalAlpha = 0.6;
      g.setLineDash([3, 2]);
      g.beginPath();
      g.moveTo(X(p.t0), Y(p.node));
      g.lineTo(X(sim.now), ys);
      g.stroke();
      g.setLineDash([]);
      g.globalAlpha = 1;
    }
    for (const e of sim.timeline) {
      if (e.t < t0 || e.t > t1) continue;
      g.strokeStyle = v('--accent');
      g.setLineDash([2, 3]);
      g.beginPath();
      g.moveTo(X(e.t), T);
      g.lineTo(X(e.t), H - B);
      g.stroke();
      g.setLineDash([]);
    }
    g.fillStyle = v('--muted');
    g.textBaseline = 'top';
    g.textAlign = 'left';
    g.fillText(QS.fmtT(t0), L, H - B + 3);
    g.textAlign = 'right';
    g.fillText(QS.fmtT(t1), L + pw, H - B + 3);
  }

  /* ---------------- history charts ---------------- */

  function drawStack(cv, key, cap, dashAt, fmt) {
    const css = getComputedStyle(document.documentElement);
    const v = (n) => css.getPropertyValue(n).trim();
    const dpr = window.devicePixelRatio || 1, W = cv.clientWidth, H = cv.clientHeight;
    if (!W) return;
    cv.width = W * dpr;
    cv.height = H * dpr;
    const g = cv.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    const L = 52, R = 6, T = 6, B = 16, pw = W - L - R, ph = H - T - B;
    const hist = sim.hist, win = +$('sel-win').value;
    const t1 = Math.max(sim.now, 1), t0 = win ? Math.max(0, t1 - win) : 0;
    let i0 = 0;
    while (i0 < hist.length - 1 && hist[i0 + 1].t < t0) i0++;
    const stride = Math.max(1, Math.floor((hist.length - i0) / (pw * 2)));
    const pts = [];
    for (let i = i0; i < hist.length; i += stride) pts.push(hist[i]);
    if (pts[pts.length - 1] !== hist[hist.length - 1]) pts.push(hist[hist.length - 1]);
    const X = (t) => L + ((Math.max(t, t0) - t0) / (t1 - t0)) * pw;
    const Y = (y) => T + ph - (Math.min(y, cap) / cap) * ph;
    const node = sim.nodes[selNode];
    const base = pts.map(() => 0);
    node.insts.forEach((x, k) => {
      const top = pts.map((h, j) => base[j] + h.n[selNode][key][k]);
      g.beginPath();
      g.moveTo(X(pts[0].t), Y(base[0]));
      for (let j = 0; j < pts.length; j++) {
        if (j) g.lineTo(X(pts[j].t), Y(top[j - 1]));
        g.lineTo(X(pts[j].t), Y(top[j]));
      }
      g.lineTo(X(t1), Y(top[top.length - 1]));
      g.lineTo(X(t1), Y(base[base.length - 1]));
      for (let j = pts.length - 1; j >= 0; j--) {
        g.lineTo(X(pts[j].t), Y(base[j]));
        if (j) g.lineTo(X(pts[j].t), Y(base[j - 1]));
      }
      g.closePath();
      g.fillStyle = v(`--app-${x.app.id % 8}`);
      g.fill();
      for (let j = 0; j < pts.length; j++) base[j] = top[j];
    });
    g.strokeStyle = v('--line');
    g.lineWidth = 1;
    g.strokeRect(L + 0.5, T + 0.5, pw - 1, ph - 1);
    if (dashAt != null) {
      g.strokeStyle = v('--crit');
      g.setLineDash([4, 3]);
      g.beginPath();
      g.moveTo(L, Y(dashAt));
      g.lineTo(L + pw, Y(dashAt));
      g.stroke();
      g.setLineDash([]);
    }
    g.fillStyle = v('--muted');
    g.font = '10px ' + (v('--mono') || 'monospace');
    g.textAlign = 'right';
    g.textBaseline = 'middle';
    g.fillText(fmt(cap), L - 5, T + 5);
    g.fillText(fmt(cap / 2), L - 5, Y(cap / 2));
    g.fillText('0', L - 5, T + ph - 3);
    g.textBaseline = 'top';
    g.textAlign = 'left';
    g.fillText(QS.fmtT(t0), L, T + ph + 3);
    g.textAlign = 'right';
    g.fillText(QS.fmtT(t1), L + pw, T + ph + 3);
  }

  function drawCharts() {
    const node = sim.nodes[selNode];
    if (!node) return;
    $('legend').innerHTML = node.insts.map((x) => `<span><i class="sw" style="--c:${col(x.app.id)}"></i> ${esc(x.app.name)}</span>`).join('');
    drawLanes();
    drawStack($('ch-cpu'), 'g', node.cores, null, (y) => y + ' cores');
    drawStack($('ch-mem'), 'm', node.memMb, node.memMb - sim.P.memLowMb, (y) => (y / 1024).toFixed(1) + ' GB');
  }

  /* ---------------- "Change" tab ---------------- */

  function injectTargets() {
    const out = [];
    scn.apps.forEach((a, ai) => {
      a.place.forEach((pl, ni) => {
        if (pl.on) out.push({ v: `base:${ai}:${ni}`, label: `${a.name} on ${scn.nodes[ni].name}: baseline cores / memory` });
      });
      if (a.nu) a.groups.forEach((g, gi) => {
        out.push({ v: `group:${ai}:${gi}:-1`, label: `${a.name} ${g.name} proclets, all nodes: load / size each` });
        a.place.forEach((pl, ni) => {
          if (pl.on) out.push({ v: `group:${ai}:${gi}:${ni}`, label: `${a.name} ${g.name} proclets now on ${scn.nodes[ni].name}: load / size each` });
        });
      });
    });
    return out;
  }

  function renderInjectForm() {
    const ts = injectTargets();
    $('inject').innerHTML = `
      <div class="row"><select id="inj-target" aria-label="What to change">${ts.map((t) => `<option value="${t.v}">${esc(t.label)}</option>`).join('')}</select></div>
      <div class="row">
        <label><span id="inj-l1">cores</span> <input id="inj-a" type="number" step="any" min="0" placeholder="same"></label>
        <label><span id="inj-l2">memory MB</span> <input id="inj-b" type="number" step="any" min="0" placeholder="same"></label>
        <label>in <input id="inj-delay" type="number" step="any" min="0" value="0"> ms</label>
      </div>
      <div class="row"><button id="inj-go" class="primary">Schedule change</button><span id="inj-msg" class="muted">Blank fields stay as they are. A delay of 0 applies now.</span></div>`;
    syncInjectLabels();
  }

  function syncInjectLabels() {
    const t = $('inj-target');
    if (!t || !t.value) return;
    const g = t.value.startsWith('group');
    $('inj-l1').textContent = g ? 'load (cores each)' : 'cores';
    $('inj-l2').textContent = g ? 'size (MB each)' : 'memory MB';
  }

  function doInject() {
    const parts = $('inj-target').value.split(':'), a = $('inj-a').value, b = $('inj-b').value;
    if (a === '' && b === '') {
      $('inj-msg').textContent = 'Enter at least one new value.';
      return;
    }
    const e = { t: sim.now + Math.max(0, +$('inj-delay').value || 0) * 1000, type: parts[0], app: +parts[1] };
    if (e.type === 'base') {
      e.node = +parts[2];
      if (a !== '') e.cores = +a;
    } else {
      e.group = +parts[2];
      e.node = +parts[3];
      if (a !== '') e.load = +a;
    }
    if (b !== '') e.memMb = +b;
    scn.timeline.push(e);
    draft.timeline = clone(scn.timeline);
    sim.inject(clone(e));
    $('inj-msg').textContent = `Scheduled at ${QS.fmtT(e.t)}.`;
    render();
  }

  /* ---------------- Setup and Constants tabs ---------------- */

  const num = (p, v, step) => `<input type="number" step="${step || 'any'}" min="0" data-p="${p}" id="f-${p}" value="${v}">`;
  const txt = (p, v) => `<input type="text" data-p="${p}" id="f-${p}" value="${esc(v)}">`;
  const chk = (p, v) => `<input type="checkbox" data-p="${p}" id="f-${p}"${v ? ' checked' : ''}>`;

  function renderSetup() {
    const d = draft;
    let h = `<fieldset><legend>Nodes</legend><div class="scroll-x"><table class="grid">
      <tr><th>name</th><th>cores</th><th>memory MB</th><th></th></tr>
      ${d.nodes.map((n, i) => `<tr><td>${txt(`nodes.${i}.name`, n.name)}</td><td>${num(`nodes.${i}.cores`, n.cores, 1)}</td>
        <td>${num(`nodes.${i}.memMb`, n.memMb)}</td><td><button class="link" data-act="rmNode:${i}">remove</button></td></tr>`).join('')}
      </table></div><div class="row"><button data-act="addNode">Add node</button></div></fieldset>`;
    d.apps.forEach((a, ai) => {
      const p = `apps.${ai}`;
      h += `<fieldset style="--c:${col(ai)}"><legend><i class="sw"></i> ${esc(a.name)}</legend>
        <div class="row"><label>name ${txt(p + '.name', a.name)}</label>
          <label>class <select data-p="${p}.kind" id="f-${p}.kind"><option${a.kind === 'LC' ? ' selected' : ''}>LC</option><option${a.kind === 'BE' ? ' selected' : ''}>BE</option></select></label>
          <label>${chk(p + '.nu', a.nu)} Nu app (proclets migrate)</label></div>
        <div class="row"><label>guaranteed cores ${num(p + '.guaranteed', a.guaranteed, 1)}</label>
          <label>max cores (0 = all) ${num(p + '.maxCores', a.maxCores, 1)}</label></div>
        ${a.nu ? `<div class="row"><label>${chk(p + '.reactCpu', a.reactCpu)} reacts to CPU pressure</label><label>${chk(p + '.reactMem', a.reactMem)} reacts to memory pressure</label></div>
        <h3>Proclet groups</h3><div class="scroll-x"><table class="grid"><tr><th>name</th><th>MB each</th><th>resident MB (0 = same)</th><th>load each (cores)</th><th></th></tr>
          ${a.groups.map((g, gi) => `<tr><td>${txt(`${p}.groups.${gi}.name`, g.name)}</td><td>${num(`${p}.groups.${gi}.memMb`, g.memMb)}</td><td>${num(`${p}.groups.${gi}.rssMb`, g.rssMb || 0)}</td>
            <td>${num(`${p}.groups.${gi}.load`, g.load)}</td><td><button class="link" data-act="rmGroup:${ai}:${gi}">remove</button></td></tr>`).join('')}
        </table></div><div class="row"><button data-act="addGroup:${ai}">Add group</button></div>` : ''}
        <h3>Placement at t = 0</h3><div class="scroll-x"><table class="grid">
          <tr><th>node</th><th>runs</th><th>baseline cores</th><th>baseline MB</th><th>soft MB</th>${a.nu ? a.groups.map((g) => `<th># ${esc(g.name)}</th>`).join('') : ''}</tr>
          ${a.place.map((pl, ni) => `<tr><td>${esc(d.nodes[ni].name)}</td><td>${chk(`${p}.place.${ni}.on`, pl.on)}</td>
            <td>${num(`${p}.place.${ni}.baseCores`, pl.baseCores)}</td><td>${num(`${p}.place.${ni}.baseMemMb`, pl.baseMemMb)}</td><td>${num(`${p}.place.${ni}.softMb`, pl.softMb || 0)}</td>
            ${a.nu ? a.groups.map((g, gi) => `<td>${num(`${p}.place.${ni}.counts.${gi}`, pl.counts[gi], 1)}</td>`).join('') : ''}</tr>`).join('')}
        </table></div>
        <div class="row"><button class="link" data-act="rmApp:${ai}">remove app</button></div></fieldset>`;
    });
    h += '<div class="row"><button data-act="addApp">Add app</button></div>';
    $('setup').innerHTML = h;

    const secs = {};
    for (const def of QS.PARAM_DEFS) (secs[def.section] = secs[def.section] || []).push(def);
    const cur = Object.assign(QS.defaultParams(), d.params);
    $('params').innerHTML = Object.keys(secs).map((s) => `<fieldset><legend>${esc(s)}</legend>
      ${secs[s].map((def) => `<div><div class="row"><label for="f-params.${def.key}">${esc(def.label)}</label>
        ${num('params.' + def.key, cur[def.key])}<span class="muted">${esc(def.unit)}</span></div>
        ${def.src ? `<div class="src">${esc(def.src)}</div>` : ''}</div>`).join('')}</fieldset>`).join('');
    $('json').value = JSON.stringify(d);
  }

  function setDirty(on) {
    $('dirty').hidden = $('dirty2').hidden = !on;
  }

  function onDraftChange(ev) {
    const el = ev.target, p = el.dataset.p;
    if (!p) return;
    const path = p.split('.');
    let o = draft;
    for (let i = 0; i < path.length - 1; i++) o = o[path[i]];
    const k = path[path.length - 1];
    o[k] = el.type === 'checkbox' ? el.checked : el.type === 'number' ? +el.value || 0 : el.value;
    setDirty(true);
    if (k === 'nu' || k === 'name') renderSetup();
    else $('json').value = JSON.stringify(draft);
  }

  function onDraftAct(ev) {
    const act = ev.target.dataset.act;
    if (!act) return;
    const [name, a, b] = act.split(':');
    const d = draft;
    if (name === 'addNode') {
      const last = d.nodes[d.nodes.length - 1] || { cores: 16, memMb: 65536 };
      d.nodes.push({ name: 'node' + d.nodes.length, cores: last.cores, memMb: last.memMb });
    } else if (name === 'rmNode' && d.nodes.length > 1) {
      d.nodes.splice(+a, 1);
      d.apps.forEach((x) => x.place.splice(+a, 1));
      d.timeline = d.timeline.filter((e) => e.node !== +a).map((e) => (e.node > +a ? Object.assign(e, { node: e.node - 1 }) : e));
    } else if (name === 'addApp') {
      d.apps.push({ name: 'app' + d.apps.length, kind: 'BE', nu: true, groups: [{ name: 'proclet', memMb: 64, load: 0.1 }], place: [] });
    } else if (name === 'rmApp') {
      d.apps.splice(+a, 1);
      d.timeline = d.timeline.filter((e) => e.app !== +a).map((e) => (e.app > +a ? Object.assign(e, { app: e.app - 1 }) : e));
    } else if (name === 'addGroup') {
      d.apps[+a].groups.push({ name: 'group' + d.apps[+a].groups.length, memMb: 64, load: 0.1 });
    } else if (name === 'rmGroup') {
      d.apps[+a].groups.splice(+b, 1);
      d.apps[+a].place.forEach((pl) => pl.counts.splice(+b, 1));
      d.timeline = d.timeline.filter((e) => !(e.type === 'group' && e.app === +a && e.group === +b))
        .map((e) => (e.type === 'group' && e.app === +a && e.group > +b ? Object.assign(e, { group: e.group - 1 }) : e));
    } else return;
    QS.normalize(d);
    setDirty(true);
    renderSetup();
  }

  /* ---------------- wiring ---------------- */

  function init() {
    $('sel-scn').innerHTML = QS.PRESETS.map((p, i) => `<option value="${i}">${esc(p.name)}</option>`).join('') + '<option value="-1" hidden>custom</option>';
    $('sel-pol').innerHTML = Object.keys(QS.policies).map((id) => `<option value="${id}">${esc(QS.policies[id].label || id)}</option>`).join('');
    const about = () => {
      const s = QS.PRESETS[+$('sel-scn').value];
      $('about').textContent = (s ? s.about + ' ' : '') + 'Policy: ' + (QS.policies[policyId].blurb || '');
    };

    $('sel-scn').onchange = () => { loadScenario(QS.PRESETS[+$('sel-scn').value]); about(); };
    $('sel-pol').onchange = () => { policyId = $('sel-pol').value; stopPlay(); backStack = []; rebuild(0); about(); };
    $('sel-node').onchange = () => { selNode = +$('sel-node').value; render(); };
    $('sel-win').onchange = drawCharts;
    $('cluster').onclick = (e) => {
      const n = e.target.closest('[data-node]');
      if (n) { selNode = +n.dataset.node; render(); }
    };

    $('transport').onclick = (e) => {
      const s = e.target.dataset.step;
      if (s) advance(s === 'tick' ? sim.P.tickUs : +s);
    };
    $('b-jump').onclick = () => advance(Math.max(0, +$('jump-ms').value || 0) * 1000);
    $('b-next').onclick = () => advance(1e6, true);
    const toEnd = () => {
      stopPlay();
      backStack.push(sim.now);
      const cap = sim.now + 5e6;
      // Step past any state that already looks settled, then run until it is.
      sim.run(sim.P.tickUs);
      if (!sim.settled()) sim.run(5e6, false, true);
      if (sim.now >= cap) sim.logEv(null, 'warn', 'Run to end stopped after 5 s of simulated time without settling');
      render();
    };
    $('b-end').onclick = toEnd;
    $('b-reset').onclick = () => { stopPlay(); backStack = []; rebuild(0); };
    $('b-back').onclick = () => { stopPlay(); rebuild(backStack.length ? backStack.pop() : 0); };
    $('b-play').onclick = () => {
      if (timer) return stopPlay();
      backStack.push(sim.now);
      $('b-play').textContent = 'Pause';
      $('b-play').classList.add('on');
      timer = setInterval(() => {
        advance(+$('play-speed').value, false, true);
        if (sim.settled()) stopPlay();
      }, 50);
    };
    document.addEventListener('keydown', (e) => {
      if (/INPUT|TEXTAREA|SELECT/.test(e.target.tagName) || e.metaKey || e.ctrlKey || e.altKey) return;
      if (e.key === 'ArrowRight') { advance(e.shiftKey ? 1000 : sim.P.tickUs); e.preventDefault(); }
      else if (e.key === 'n' || e.key === 'N') advance(1e6, true);
      else if (e.key === 'e' || e.key === 'E') toEnd();
    });

    $('tabs').onclick = (e) => {
      const t = e.target.dataset.tab;
      if (!t) return;
      for (const b of $('tabs').children) {
        b.classList.toggle('on', b.dataset.tab === t);
        $('tab-' + b.dataset.tab).hidden = b.dataset.tab !== t;
      }
    };

    $('inject').addEventListener('change', (e) => { if (e.target.id === 'inj-target') syncInjectLabels(); });
    $('inject').addEventListener('click', (e) => { if (e.target.id === 'inj-go') doInject(); });
    $('timeline').onclick = (e) => {
      const i = e.target.dataset.rmTl;
      if (i == null) return;
      scn.timeline.splice(+i, 1);
      draft.timeline = clone(scn.timeline);
      rebuild(sim.now);
    };

    for (const id of ['setup', 'params']) {
      $(id).addEventListener('change', onDraftChange);
      $(id).addEventListener('click', onDraftAct);
    }
    const apply = () => { $('sel-scn').value = '-1'; loadScenario(draft); about(); };
    $('b-apply').onclick = $('b-apply2').onclick = apply;
    $('b-json-load').onclick = () => {
      try {
        draft = QS.normalize(JSON.parse($('json').value));
        apply();
        $('json-msg').textContent = 'Loaded.';
      } catch (err) {
        $('json-msg').textContent = 'Not valid scenario JSON: ' + err.message;
      }
    };
    $('b-json-copy').onclick = () => {
      const ta = $('json');
      const fallback = () => { ta.select(); $('json-msg').textContent = 'Selected. Copy with Ctrl/Cmd + C.'; };
      if (navigator.clipboard) navigator.clipboard.writeText(ta.value).then(() => { $('json-msg').textContent = 'Copied.'; }, fallback);
      else fallback();
    };

    window.addEventListener('resize', drawCharts);
    const mq = window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)');
    if (mq && mq.addEventListener) mq.addEventListener('change', drawCharts);
    new MutationObserver(drawCharts).observe(document.documentElement, { attributes: true, attributeFilter: ['data-theme'] });

    loadScenario(QS.PRESETS[0]);
    about();
  }

  init();
})();
