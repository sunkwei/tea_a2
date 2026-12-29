// Browser test: the cursor must sit on the character the terminal cursor is on.
//
// The bug this pins down: the cursor was placed by arithmetic ("column x
// measured character width") in the wrong coordinate space. The overlay is
// absolutely positioned *inside* the scrolling screen, so its left/top live
// in the screen's content space, while the code fed it viewport deltas -
// so the cursor drifted by exactly the scroll offset (and by the border
// width). A zoomed page rewraps the text, the screen scrolls, and the
// cursor visibly left the character it belongs to.
//
// The check: ask the browser where the character is (a Range over the row's
// text) and ask the page where the cursor is (its client rect). They must
// agree - and they must still agree after the screen has been scrolled,
// which is where the old arithmetic fell apart.
//
//   node tests/ui_shell_cursor.mjs [path-to-tea_agent-binary]
//
// Requires google-chrome (or CHROME_BIN) and node >= 18.
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { wsConnect } from './mini_ws.mjs';
import { acquireBrowser } from './chrome_pool.mjs';
import { freePort, getJson } from './harness.mjs';

const REPO_ROOT = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const BIN = process.argv[2] || path.join(REPO_ROOT, 'build', 'bin', 'tea_agent');

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok || !detail ? '' : '  ' + detail));
};
const waitFor = async (fn, timeout = 25000, step = 250) => {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (await fn()) return true;
    await sleep(step);
  }
  return false;
};

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_shellcur_'));
const home = path.join(tmp, 'home');
const proj = path.join(tmp, 'proj');
for (const d of [home, proj]) fs.mkdirSync(d, { recursive: true });
fs.writeFileSync(path.join(tmp, 'provider.yaml'), `version: 1
providers:
  mock:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-test
    default_model: m
    models: {m: {supports_tools: true}}
`);

let agent, chrome, ws;

async function startAgent(env) {
  const port = await freePort();
  const spawnArgs = ['--config', path.join(tmp, 'provider.yaml'), '--tea-home', home,
    '--port', String(port), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', proj];
  // TEA_TEST_WEB_DIR serves the UI from disk instead of the embedded copy -
  // that is how the baseline run (old app.js, new binary) is done.
  if (process.env.TEA_TEST_WEB_DIR) spawnArgs.push('--web-dir', process.env.TEA_TEST_WEB_DIR);
  const proc = spawn(BIN, spawnArgs, { stdio: 'ignore', cwd: tmp,
    env: { ...process.env, ...(env || {}) } });
  for (let i = 0; i < 100; i++) {
    try { if ((await getJson(port, '/api/health')).status === 200) return { proc, port }; } catch {}
    await sleep(150);
  }
  throw new Error('agent did not start');
}

let id = 0;
const pending = new Map();
const send = (method, params) => new Promise((res) => {
  const mid = ++id; pending.set(mid, res);
  ws.send({ id: mid, method, params });
});
const evalJs = async (expr) => {
  const r = await send('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true });
  if (r.result && r.result.exceptionDetails) {
    throw new Error(JSON.stringify(r.result.exceptionDetails.exception || r.result.exceptionDetails));
  }
  return r.result && r.result.result ? r.result.result.value : undefined;
};
const pressKey = async (key, opts = {}) => {
  const base = { key, code: opts.code || key, windowsVirtualKeyCode: opts.vk || 0 };
  if (opts.ctrl) base.modifiers = 2;
  if (opts.text !== undefined) base.text = opts.text;
  await send('Input.dispatchKeyEvent', { type: 'keyDown', ...base });
  await send('Input.dispatchKeyEvent', { type: 'keyUp', ...base });
};
const typeText = async (text) => {
  for (const ch of text) {
    await pressKey(ch, { code: 'Key' + ch.toUpperCase(), vk: ch.toUpperCase().charCodeAt(0), text: ch });
    await sleep(15);
  }
};

// Where is the cursor, and where should it be?
//
// The expected position comes from the emulator's own state (which cell the
// terminal cursor is on) and from the browser's own layout (where that
// character ended up). The cursor overlay is measured separately: the two
// must agree.
const probe = () => evalJs(`(function(){
  var shell = window.teaShell;
  var t = shell && shell.term;
  if (!t) return { error: 'no terminal' };
  var screen = document.getElementById('shell-screen');
  var rowsEl = document.getElementById('shell-rows');
  var overlay = document.getElementById('term-cursor');
  if (!screen || !rowsEl || !overlay) return { error: 'no terminal elements' };

  var all = t.back.concat(t.lines);
  var total = all.length;
  var end = Math.max(0, total - t.viewOffset);
  var start = Math.max(0, end - t.rows);
  var row = t.back.length + t.cy;
  if (row < start || row >= end) return { error: 'the cursor is not on screen', row: row };
  var line = all[row] || [];

  // Which character of the row is the cursor on? A wide character takes two
  // cells but is drawn once, so the cells that are a wide character's second
  // half are not drawn at all.
  var chars = 0;
  for (var i = 0; i < t.cx && i < line.length; i++) {
    if (!line[i] || line[i].cont) continue;
    chars++;
  }

  var rowEl = rowsEl.children[row - start];
  if (!rowEl) return { error: 'no row element' };

  // Find that character in the row's text nodes.
  var found = null, seen = 0;
  var walker = document.createTreeWalker(rowEl, NodeFilter.SHOW_TEXT, null);
  var node;
  while ((node = walker.nextNode())) {
    var len = node.nodeValue.length;
    if (chars < seen + len) { found = { node: node, off: chars - seen }; break; }
    seen += len;
  }
  if (!found) return { error: 'the character is not in the row', chars: chars };

  // Where the browser put it: the cell origin (a collapsed range is the
  // caret position, i.e. the start of the character's box) and the glyph.
  var cellRange = document.createRange();
  cellRange.setStart(found.node, found.off);
  cellRange.collapse(true);
  var cell = cellRange.getBoundingClientRect();
  var glyphRange = document.createRange();
  glyphRange.setStart(found.node, found.off);
  glyphRange.setEnd(found.node, found.off + 1);
  var glyph = glyphRange.getBoundingClientRect();

  var ov = overlay.getBoundingClientRect();
  var rowRect = rowEl.getBoundingClientRect();
  return {
    error: '',
    col: t.cx, row: row, chars: chars,
    text: (found.node.nodeValue[found.off] || ' '),
    overlay: { left: ov.left, top: ov.top, right: ov.right, bottom: ov.bottom,
               width: ov.width, height: ov.height },
    cell: { left: cell.left, top: cell.top },
    glyph: { left: glyph.left, right: glyph.right, top: glyph.top, bottom: glyph.bottom },
    rowRect: { top: rowRect.top, left: rowRect.left },
    scrollTop: screen.scrollTop, scrollLeft: screen.scrollLeft,
    hidden: overlay.classList.contains('hidden')
  };
})()`);

const report = (p) => JSON.stringify({
  col: p.col, text: p.text, scrollTop: p.scrollTop,
  dx: p.overlay.left - p.cell.left,
  dy: p.overlay.top - p.rowRect.top,
  glyphInside: p.glyph.left >= p.overlay.left - 1.5 && p.glyph.right <= p.overlay.right + 1.5,
});

// The cursor has to be on the character, in the same place the browser drew
// it - and it has to stay there when the screen scrolls.
const checkAligned = (name, p, tol = 1.5) => {
  if (p.error) { check(name, false, p.error); return; }
  const dx = p.overlay.left - p.cell.left;
  const dy = p.overlay.top - p.rowRect.top;
  const onGlyph = p.glyph.left >= p.overlay.left - tol && p.glyph.right <= p.overlay.right + tol;
  const ok = Math.abs(dx) <= tol && Math.abs(dy) <= tol && onGlyph;
  check(name, ok, 'dx=' + dx.toFixed(2) + ' dy=' + dy.toFixed(2) +
    ' glyphInside=' + onGlyph + ' ' + report(p));
};

try {
  const started = await startAgent();
  agent = started.proc;
  const agentPort = started.port;

  chrome = await acquireBrowser(tmp);
  ws = wsConnect(chrome.webSocketDebuggerUrl);
  await new Promise((r) => ws.on('open', r));
  ws.on('message', (raw) => {
    const msg = JSON.parse(raw);
    if (msg.id && pending.has(msg.id)) { pending.get(msg.id)(msg); pending.delete(msg.id); }
  });
  await send('Page.enable');
  await send('Runtime.enable');
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await sleep(1500);

  await evalJs(`document.getElementById('nav-shell').click(); true`);
  const session = await waitFor(async () => {
    const st = await evalJs(`(function(){ var s = window.teaShell; return s && s.id ? 1 : 0; })()`);
    return st === 1;
  });
  check('the terminal starts', session === true);

  // Put some text on the screen and leave the cursor after it, so the
  // cursor is not in the first column (a first-column cursor hides a
  // horizontal error).
  await evalJs(`document.getElementById('shell-input').focus(); true`);
  await typeText('echo tea-cursor-probe');
  await sleep(600);

  const p0 = await probe();
  checkAligned('the cursor sits on the character it belongs to', p0);

  // Now scroll the screen. The cursor is inside the scrolling screen, so it
  // scrolls with the text - the old arithmetic mixed the two spaces up and
  // the cursor drifted by exactly the scroll offset.
  await evalJs(`(function(){
    var s = document.getElementById('shell-screen');
    s.scrollTop = 23;
    return true;
  })()`);
  await sleep(200);
  const p1 = await probe();
  check('the screen really scrolled', p1.scrollTop === 23, 'scrollTop=' + p1.scrollTop);
  checkAligned('the cursor stays on its character after the screen scrolled', p1);

  // And a zoomed page: the viewport gets narrower, the terminal rewraps,
  // the screen scrolls again - the situation that showed the bug.
  await send('Emulation.setDeviceMetricsOverride',
    { width: 760, height: 700, deviceScaleFactor: 1.3, mobile: false });
  await sleep(1200);
  const zoomed = async () => {
    let p = await probe();
    if (p.error) {
      // The terminal may have been resized and the cursor moved off screen;
      // type something to give it a home again.
      await evalJs(`document.getElementById('shell-input').focus(); true`);
      await typeText('x');
      await sleep(600);
      p = await probe();
    }
    return p;
  };
  checkAligned('the cursor sits on its character in the zoomed page', await zoomed());

  // Zoomed and filled: the zoomed terminal is narrower, so the text rewraps
  // and the character cells move. The cursor has to follow the text exactly -
  // the old code measured the character width once (80 'M's) and counted with
  // it, which drifts from where the browser actually drew the characters.
  await evalJs(`document.getElementById('shell-input').focus(); true`);
  const many = process.platform === 'win32'
    ? '1..60 | % { "tea-zoom-" + $_ }'
    : 'seq 1 60';
  await typeText(many);
  await pressKey('Enter', { code: 'Enter', vk: 13, text: '\r' });
  await waitFor(async () => {
    const p = await probe();
    return !p.error && p.text !== ' ';
  }, 20000, 400);
  await sleep(500);
  // Tight tolerance: the cursor has to sit on the cell to the pixel.
  checkAligned('the cursor sits exactly on its character in the zoomed page',
    await zoomed(), 0.5);
} catch (e) {
  check('the test ran to the end', false, e && e.message ? e.message : String(e));
} finally {
  for (const p of [agent]) {
    if (!p) continue;
    try { p.kill(); } catch {}
  }
  if (ws) { try { ws.close(); } catch {} }
  if (chrome) { try { await chrome.kill(); } catch {} }
}

console.log();
console.log(`${results.filter((r) => r.ok).length}/${results.length} checks passed`);
const failed = results.filter((r) => !r.ok).map((r) => r.name);
if (failed.length) {
  console.log('FAILED: ' + failed.join(', '));
  process.exit(1);
}
