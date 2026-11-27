// Bundles src/ into one self-contained page: node sim/build.js
//   index.html          open directly in a browser (file:// works)
//   nu-sim.page.html    the same page without the <html> wrapper, for publishing
const fs = require('fs');
const path = require('path');
const src = (f) => fs.readFileSync(path.join(__dirname, 'src', f), 'utf8');

const head = `<title>Nu Migration Simulator</title>
<meta name="claude:viewport-fit-sides" content="cover">
<link rel="stylesheet" href="https://fonts.googleapis.com/css2?family=IBM+Plex+Mono:wght@400;600&family=IBM+Plex+Sans:wght@400;500;600&display=swap">
<style>
${src('style.css')}</style>`;
const body = src('body.html') + ['engine.js', 'policies.js', 'scenarios.js', 'ui.js']
  .map((f) => `<script>\n${src(f)}</script>\n`).join('');

fs.writeFileSync(path.join(__dirname, 'nu-sim.page.html'), head + '\n' + body);
fs.writeFileSync(path.join(__dirname, 'index.html'),
  `<!doctype html>\n<html lang="en">\n<head>\n<meta charset="utf-8">\n<meta name="viewport" content="width=device-width, initial-scale=1">\n${head}\n</head>\n<body>\n${body}</body>\n</html>\n`);
console.log('wrote index.html and nu-sim.page.html');
