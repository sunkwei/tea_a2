// The thinking-strength selector in the top bar.
//
// The provider's quota badge used to sit here. It is gone: the top bar asked
// the provider for its quota every 30 seconds, and that is a request per
// browser per half minute for a number that changes on its own. In its place:
// a dropdown that says how hard the model should think - "high" by default.
//
// What is pinned here:
//   * the dropdown is in the top bar and starts at "high";
//   * the level goes out with the message and reaches the provider (the
//     upstream request body carries `reasoning_effort`);
//   * "auto" means "do not send the field at all" - then the model's own
//     configuration decides;
//   * a model that does not declare `supports_reasoning` never gets the
//     field: the gateway would reject it;
//   * the quota badge is gone (the top bar must not ask for it any more).
//
//   node tests/ui_effort.mjs [path-to-tea_agent-binary]
//
// Requires google-chrome (or CHROME_BIN) and node >= 18.
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { wsConnect } from './mini_ws.mjs';
import { acquireBrowser } from './chrome_pool.mjs';
import { freePort, getJson } from './harness.mjs';

const REPO_ROOT = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const BIN = process.argv[2] || path.join(REPO_ROOT, 'build', 'bin', 'tea_agent');
const CHROME = process.env.CHROME_BIN || '/usr/bin/google-chrome';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (detail ? '  ' + detail : ''));
};

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_effort_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
fs.mkdirSync(path.join(tmp, 'proj'), { recursive: true });

let agent, chrome, ws, mock;
// The bodies the provider saw, one per model request.
const sentBodies = [];

try {
  const sse = [
    { id: 'c', choices: [{ index: 0, delta: { content: 'ok' }, finish_reason: null }] },
    { id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'stop' }] },
  ].map((c) => 'data: ' + JSON.stringify(c) + '\n\n').join('') + 'data: [DONE]\n\n';

  mock = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      try { sentBodies.push(JSON.parse(body)); } catch (e) { sentBodies.push({}); }
      res.writeHead(200, { 'Content-Type': 'text/event-stream', 'Content-Length': Buffer.byteLength(sse) });
      res.end(sse);
    });
  });
  await new Promise((r) => mock.listen(0, '127.0.0.1', r));

  fs.writeFileSync(path.join(tmp, 'provider.yaml'), `version: 1
providers:
  mock:
    api_url: http://127.0.0.1:${mock.address().port}
    api_key: sk-test
    default_model: m
    models:
      m: {supports_tools: true, supports_reasoning: true}
  plain:
    api_url: http://127.0.0.1:${mock.address().port}
    api_key: sk-test
    default_model: m2
    models:
      m2: {supports_tools: true}
`);

  const agentPort = await freePort();
  agent = spawn(BIN, ['--config', path.join(tmp, 'provider.yaml'), '--tea-home', path.join(tmp, 'home'),
    '--port', String(agentPort), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', path.join(tmp, 'proj')], { stdio: 'ignore' });
  for (let i = 0; i < 200; i++) {
    try { if ((await getJson(agentPort, '/api/health')).status === 200) break; } catch {}
    await sleep(150);
  }

  chrome = await acquireBrowser(tmp, 'chrome', { windowSize: '1280,900' });
  const target = { webSocketDebuggerUrl: chrome.webSocketDebuggerUrl };
  if (!target) throw new Error('no chrome page target');

  ws = wsConnect(target.webSocketDebuggerUrl);
  await new Promise((r) => ws.on('open', r));
  let id = 0;
  const pending = new Map();
  ws.on('message', (raw) => {
    const msg = JSON.parse(raw);
    if (msg.id && pending.has(msg.id)) { pending.get(msg.id)(msg); pending.delete(msg.id); }
  });
  const send = (method, params) => new Promise((res) => {
    const mid = ++id;
    pending.set(mid, res);
    ws.send({ id: mid, method, params });
  });
  const evalJs = async (expr) => {
    const r = await send('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true });
    if (r.result && r.result.exceptionDetails) {
      throw new Error(JSON.stringify(r.result.exceptionDetails.exception || r.result.exceptionDetails));
    }
    return r.result && r.result.result ? r.result.result.value : undefined;
  };
  const waitFor = async (expr, tries = 80) => {
    for (let i = 0; i < tries; i++) {
      const v = await evalJs(expr);
      if (v) return v;
      await sleep(150);
    }
    return null;
  };

  await send('Page.enable');
  await send('Runtime.enable');
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await sleep(2000);

  // ---- 1. the dropdown is there, and it starts at "high" --------------------
  const sel = await waitFor(`(function(){
    var s = document.getElementById('effort-select');
    if (!s) return null;
    return { value: s.value, disabled: s.disabled,
             options: Array.from(s.options).map(function (o) { return o.value; }),
             title: s.title };
  })()`);
  check('the top bar has a thinking-strength dropdown', !!sel, JSON.stringify(sel));
  check('it starts at "high"', sel && sel.value === 'high', sel ? sel.value : 'no select');
  check('the levels come from the server (auto..max)',
    sel && sel.options.indexOf('auto') >= 0 && sel.options.indexOf('high') >= 0 &&
    sel.options.indexOf('max') >= 0, sel ? sel.options.join(',') : '');
  check('it says which level the model itself has',
    sel && /provider\.yaml/.test(sel.title || ''), sel ? sel.title : '');

  // ---- 2. the quota badge is gone -----------------------------------------
  const badge = await evalJs(`(function(){
    var c = document.getElementById('usage-chip');
    return { present: !!c, hidden: c ? c.classList.contains('hidden') : null };
  })()`);
  check('the quota badge is gone from the top bar', badge && badge.present === false,
    JSON.stringify(badge));

  // ---- 3. the level goes out with the message ------------------------------
  const say = async (text) => {
    const before = sentBodies.length;
    await evalJs(`(function(){
      var ta = document.getElementById('input');
      ta.value = ${JSON.stringify(text)};
      ta.dispatchEvent(new Event('input'));
      document.getElementById('send').click();
      return true;
    })()`);
    for (let i = 0; i < 80 && sentBodies.length === before; i++) await sleep(150);
    await sleep(400);
    return sentBodies[sentBodies.length - 1] || null;
  };

  const first = await say('hello');
  check('the request reaches the provider', !!first, JSON.stringify(first));
  check('the provider saw reasoning_effort "high"',
    first && first.reasoning_effort === 'high', first ? JSON.stringify(first.reasoning_effort) : '');

  // ---- 4. choosing another level changes what goes out ---------------------
  await evalJs(`(function(){
    var s = document.getElementById('effort-select');
    s.value = 'low';
    s.dispatchEvent(new Event('change'));
    return true;
  })()`);
  const second = await say('again');
  check('after choosing "low" the provider sees "low"',
    second && second.reasoning_effort === 'low', second ? JSON.stringify(second.reasoning_effort) : '');

  // ---- 5. "auto" means: do not send the field at all -----------------------
  await evalJs(`(function(){
    var s = document.getElementById('effort-select');
    s.value = 'auto';
    s.dispatchEvent(new Event('change'));
    return true;
  })()`);
  const third = await say('auto please');
  check('"auto" leaves the field out of the request',
    third && third.reasoning_effort === undefined,
    third ? JSON.stringify(third.reasoning_effort) : '');

  // ---- 6. a model that cannot think never gets the field ------------------
  await evalJs(`(function(){
    localStorage.setItem('tea_agent_ui_v1', JSON.stringify({ model: { provider: 'plain', model: 'm2' } }));
    return true;
  })()`);
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await sleep(1800);
  const plain = await waitFor(`(function(){
    var s = document.getElementById('effort-select');
    return s ? { value: s.value, disabled: s.disabled, title: s.title } : null;
  })()`);
  check('a model without supports_reasoning gets a disabled dropdown',
    plain && plain.disabled === true, JSON.stringify(plain));
  check('the dropdown says why it is disabled',
    plain && /supports_reasoning/.test(plain.title || ''), plain ? plain.title : '');
  const fourth = await say('plain model');
  check('and no reasoning_effort is sent for it',
    fourth && fourth.reasoning_effort === undefined,
    fourth ? JSON.stringify(fourth.reasoning_effort) : '');
} catch (e) {
  console.error('harness error:', e.message);
  results.push({ name: 'harness', ok: false });
} finally {
  if (ws) ws.close();
  if (chrome) chrome.kill('SIGKILL');
  if (agent) agent.kill('SIGTERM');
  if (mock) mock.close();
  await sleep(300);
  fs.rmSync(tmp, { recursive: true, force: true });
}

const failed = results.filter((r) => !r.ok);
console.log(failed.length ? `\n${failed.length} FAILED` : '\nALL PASS');
process.exit(failed.length ? 1 : 0);
