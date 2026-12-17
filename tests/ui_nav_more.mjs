// Browser test for the sidebar "更多" group (终端 / 记忆 / 日志 / 设置).
//
// What is pinned here:
//   * 对话 and 文件 are top-level rows; 终端 / 记忆 / 日志 / 设置 live inside
//     #nav-more-group, which is hidden by default (aria-expanded=false);
//   * clicking 更多 opens the group (aria-expanded=true), clicking again
//     closes it;
//   * selecting a row inside the group switches the view and marks 更多 active,
//     even after the group is collapsed again;
//   * a reload starts collapsed again (the state is not persisted).
//
//   node tests/ui_nav_more.mjs [path-to-tea_agent-binary]
//
// Requires google-chrome (or CHROME_BIN) and node >= 18.
import { spawn } from 'node:child_process';
import fs from 'node:fs';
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
const waitFor = async (fn, timeout = 12000, step = 150) => {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    try { if (await fn()) return true; } catch (e) { /* keep waiting */ }
    await sleep(step);
  }
  return false;
};

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_navmore_ui_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
const proj = path.join(tmp, 'proj');
fs.mkdirSync(proj, { recursive: true });
fs.writeFileSync(path.join(tmp, 'provider.yaml'), `version: 1
providers:
  mock:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-test
    default_model: m
    models: {m: {max_context_tokens: 32768, supports_tools: true}}
`);

let agent, chrome, ws;
try {
  const agentPort = await freePort();
  agent = spawn(BIN, ['--config', path.join(tmp, 'provider.yaml'), '--tea-home', path.join(tmp, 'home'),
    '--port', String(agentPort), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', proj], { stdio: 'ignore' });
  for (let i = 0; i < 200; i++) {
    try { if ((await getJson(agentPort, '/api/health')).status === 200) break; } catch {}
    await sleep(150);
  }

  chrome = await acquireBrowser(tmp, 'chrome', { windowSize: '1280,900' });
  ws = wsConnect(chrome.webSocketDebuggerUrl);
  await new Promise((r) => ws.on('open', r));
  let id = 0;
  const pending = new Map();
  ws.on('message', (raw) => {
    const msg = JSON.parse(raw);
    if (msg.id && pending.has(msg.id)) { pending.get(msg.id)(msg); pending.delete(msg.id); }
  });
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

  await send('Page.enable');
  await send('Runtime.enable');
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });

  const state = () => evalJs(`(function(){
    var vis = function (sel) {
      var n = document.querySelector(sel);
      if (!n) return false;
      return !!(n.offsetWidth || n.offsetHeight || n.getClientRects().length);
    };
    var group = document.getElementById('nav-more-group');
    var toggle = document.getElementById('nav-more-toggle');
    var rows = Array.prototype.map.call(document.querySelectorAll('#nav-more-group .nav-row[data-view]'),
      function (b) { return { view: b.dataset.view, visible: !!(b.offsetWidth || b.offsetHeight) }; });
    return {
      groupHidden: group ? group.classList.contains('hidden') : null,
      expanded: toggle ? toggle.getAttribute('aria-expanded') : null,
      toggleActive: toggle ? toggle.classList.contains('active') : null,
      toggleVisible: vis('#nav-more-toggle'),
      chatVisible: vis('.nav-row[data-view="chat"]'),
      filesVisible: vis('.nav-row[data-view="files"]'),
      rows: rows,
      view: (function(){ var v = document.querySelector('.view:not(.hidden)'); return v ? v.id : ''; })(),
    };
  })()`);

  const booted = await waitFor(async () => {
    const s = await state();
    return s && s.toggleVisible && s.chatVisible && s.groupHidden === true;
  }, 15000, 250);
  check('boot: 更多 is visible, 对话/文件 are top-level', booted, JSON.stringify(await state()));
  let s = await state();
  check('boot: the group is collapsed by default (aria-expanded=false)',
    s.groupHidden === true && s.expanded === 'false', JSON.stringify(s));
  check('boot: 终端/记忆/日志/设置 rows are not visible while collapsed',
    s.rows.length === 4 && s.rows.every((r) => !r.visible) &&
    ['shell', 'memory', 'logs', 'settings'].every((v) => s.rows.some((r) => r.view === v)),
    JSON.stringify(s.rows));

  // Expand.
  await evalJs(`document.getElementById('nav-more-toggle').click(); true`);
  const opened = await waitFor(async () => {
    const x = await state();
    return x.groupHidden === false && x.expanded === 'true';
  }, 5000, 100);
  s = await state();
  check('clicking 更多 opens the group', opened, JSON.stringify(s));
  check('the rows inside become visible (memory/logs/settings)',
    ['memory', 'logs', 'settings'].every((v) => s.rows.some((r) => r.view === v && r.visible)),
    JSON.stringify(s.rows));

  // Pick 设置 from the group.
  await evalJs(`document.querySelector('.nav-row[data-view="settings"]').click(); true`);
  const settingsShown = await waitFor(async () => (await state()).view === 'view-settings', 5000, 100);
  s = await state();
  check('selecting 设置 switches the view', settingsShown, JSON.stringify(s));
  check('更多 gets the active mark when a grouped view is current', s.toggleActive === true, JSON.stringify(s));

  // Collapse again.
  await evalJs(`document.getElementById('nav-more-toggle').click(); true`);
  const closed = await waitFor(async () => (await state()).groupHidden === true, 5000, 100);
  s = await state();
  check('clicking 更多 again collapses the group', closed && s.expanded === 'false', JSON.stringify(s));
  check('the active view stays 设置 and 更多 stays active', s.view === 'view-settings' && s.toggleActive === true,
    JSON.stringify(s));

  // Reload: collapsed again (state not persisted), view restored from localStorage.
  // Wait for boot to actually finish (the static HTML already has the collapsed
  // attributes before app.js runs, so those alone are not proof of a reload).
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  const reloaded = await waitFor(async () => {
    const x = await state();
    return x.toggleVisible && x.groupHidden === true && x.expanded === 'false' &&
      x.view === 'view-settings';
  }, 15000, 250);
  s = await state();
  check('after a reload the group is collapsed again by default', reloaded, JSON.stringify(s));
  check('after a reload the saved view (设置) is still current and 更多 active',
    s.view === 'view-settings' && s.toggleActive === true, JSON.stringify(s));
} catch (e) {
  console.error('harness error:', e && e.stack ? e.stack : e);
  results.push({ name: 'harness', ok: false });
} finally {
  if (ws) ws.close();
  if (chrome) chrome.kill('SIGKILL');
  if (agent) agent.kill('SIGTERM');
  await sleep(300);
  fs.rmSync(tmp, { recursive: true, force: true });
}

const failed = results.filter((r) => !r.ok);
console.log(failed.length ? `\n${failed.length} FAILED` : '\nALL PASS');
process.exit(failed.length ? 1 : 0);
