// Browser test for the time shown on a user's message.
//
// Requirement: every user bubble shows when the user typed it, in the format
// yyyy/mm/dd HH:MM:SS.
//
// What is pinned here:
//   * a user message with created_at shows that time (local time, exact
//     yyyy/mm/dd HH:MM:SS), inside the bubble;
//   * an older message without created_at simply has no time element (not an
//     empty box, not a crash);
//   * assistant bubbles never carry the user's time element;
//   * a newly sent message shows the current time right away (optimistic push).
//
//   node tests/ui_user_time.mjs [path-to-tea_agent-binary]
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
const CHROME = process.env.CHROME_BIN || '/usr/bin/google-chrome';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const waitFor = async (fn, timeout = 15000, step = 150) => {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (await fn()) return true;
    await sleep(step);
  }
  return false;
};

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok || !detail ? '' : '  ' + detail));
};

const pad2 = (x) => (x < 10 ? '0' : '') + x;
const localTime = (iso) => {
  const d = new Date(iso);
  return d.getFullYear() + '/' + pad2(d.getMonth() + 1) + '/' + pad2(d.getDate()) + ' ' +
    pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
};

const T1 = '2026-01-01T00:00:00Z';
const T2 = '2026-01-02T03:04:05Z';
const T3 = '2026-03-04T05:06:07Z';

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_user_time_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
const proj = path.join(tmp, 'proj');
const sessions = path.join(proj, '.tea_agent_run', 'sessions');
fs.mkdirSync(sessions, { recursive: true });

const SID = 's_user_time_ui';
const messages = [
  { role: 'user', content: '带时间的第一条', created_at: T1 },
  { role: 'assistant', content: '回答一', created_at: '2026-01-01T00:00:01Z' },
  { role: 'user', content: '没有时间的老消息' },                      // old session: no created_at
  { role: 'assistant', content: '回答二', created_at: '2026-01-02T03:04:06Z' },
  { role: 'user', content: '带时间的第三条', created_at: T2 },
];
fs.writeFileSync(path.join(sessions, SID + '.json'), JSON.stringify({
  id: SID, title: '用户时间', created_at: T1, updated_at: T2, messages,
}, null, 2));
fs.writeFileSync(path.join(sessions, 'index.json'), JSON.stringify([{
  id: SID, title: '用户时间', created_at: T1, updated_at: T2, message_count: messages.length,
}], null, 2));

let agent, chrome, ws, mockServer;
try {
  // A provider that answers with one short SSE line; only the live-send
  // check needs it.
  mockServer = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      res.writeHead(200, { 'Content-Type': 'text/event-stream' });
      res.write('data: ' + JSON.stringify({
        id: 'c', choices: [{ index: 0, delta: { content: '好的' }, finish_reason: 'stop' }],
      }) + '\n\n');
      res.write('data: [DONE]\n\n');
      res.end();
    });
  });
  await new Promise((r) => mockServer.listen(0, '127.0.0.1', r));

  fs.writeFileSync(path.join(tmp, 'provider.yaml'), `version: 1
providers:
  mock:
    api_url: http://127.0.0.1:${mockServer.address().port}
    api_key: sk-test
    default_model: m
    models:
      m: {}
`);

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
  const booted = await waitFor(async () => {
    try {
      return (await evalJs(`document.querySelectorAll('.msg.user').length`)) === 3;
    } catch (e) { return false; }
  });
  if (!booted) throw new Error('the user bubbles never rendered');

  const bubbles = () => evalJs(`Array.prototype.map.call(
    document.querySelectorAll('#messages .msg.user'), function (n) {
      var t = n.querySelector('.msg-time');
      return { text: n.textContent, time: t ? t.textContent : null };
    })`);

  let b = await bubbles();
  check('the first user bubble carries its created_at time',
    b[0] && b[0].time === localTime(T1), JSON.stringify(b[0]) + ' expected ' + localTime(T1));
  check('the time has the yyyy/mm/dd HH:MM:SS shape',
    b[0] && /^\d{4}\/\d{2}\/\d{2} \d{2}:\d{2}:\d{2}$/.test(b[0].time), JSON.stringify(b[0] && b[0].time));
  check('the third user bubble carries its own time',
    b[2] && b[2].time === localTime(T2), JSON.stringify(b[2]) + ' expected ' + localTime(T2));
  check('a user message without created_at shows no time element',
    b[1] && b[1].time === null, JSON.stringify(b[1]));
  check('assistant bubbles carry no user-time element',
    (await evalJs(`document.querySelectorAll('#messages .msg.assistant .msg-time').length`)) === 0);

  // Live send: the optimistic bubble must show a time at once (today, HH:MM:SS).
  await evalJs(`(function(){
    var ta = document.getElementById('input');
    ta.value = '刚发的一条';
    ta.dispatchEvent(new Event('input', { bubbles: true }));
    document.getElementById('send').click();
    return true;
  })()`);
  const sent = await waitFor(async () => (await evalJs(`document.querySelectorAll('.msg.user').length`)) >= 4);
  check('the sent message appears as a new user bubble', sent);
  b = await bubbles();
  const fresh = b[b.length - 1];
  check('the new bubble shows a time in the same format',
    !!fresh && /^\d{4}\/\d{2}\/\d{2} \d{2}:\d{2}:\d{2}$/.test(fresh.time), JSON.stringify(fresh));
} catch (e) {
  check('no exception', false, e && e.stack ? e.stack : String(e));
} finally {
  try { if (ws) ws.close(); } catch {}
  for (const p of [chrome, agent]) { try { if (p) p.kill(); } catch {} }
  try { mockServer && mockServer.close(); } catch {}
  await sleep(300);
  try { fs.rmSync(tmp, { recursive: true, force: true }); } catch {}
}

const failed = results.filter((r) => !r.ok);
console.log(`\n${results.length - failed.length}/${results.length} checks passed`);
process.exit(failed.length === 0 ? 0 : 1);
