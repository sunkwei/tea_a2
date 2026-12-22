// Browser test for the "本工作区 tokens" card in the sidebar.
//
// The web UI shows the current workspace's cumulative token spend - input,
// cached input, output - and refreshes it after every turn:
//   * the three numbers come from GET /api/workspaces/{id}/tokens, which sums
//     the trajectories; a seeded trajectory must show up after boot;
//   * the full numbers are in the card's tooltip (the visible text is short:
//     1.0k / 600 / 40);
//   * finishing a turn (SSE done) triggers a refresh, so the provider-reported
//     usage of that turn is added to the card;
//   * switching workspace loads that workspace's numbers instead.
//
//   node tests/ui_workspace_tokens.mjs [path-to-tea_agent-binary]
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

// The provider reports this usage on the SSE stream (prompt_tokens includes the
// cached part, OpenAI style).
const TURN_USAGE = { prompt_tokens: 2000, completion_tokens: 300, total_tokens: 2300,
                     prompt_tokens_details: { cached_tokens: 1500 } };

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_wstok_ui_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
const projA = path.join(tmp, 'proj_a');
const projB = path.join(tmp, 'proj_b');
fs.mkdirSync(projA, { recursive: true });
fs.mkdirSync(projB, { recursive: true });

// Seed trajectories before the agent boots: A has one turn, B has another.
const seedTraj = (proj, sid, prompt, cached, completion) => {
  const dir = path.join(proj, '.tea_agent_run', 'trajectories');
  fs.mkdirSync(dir, { recursive: true });
  const rec = {
    version: 1, turn_id: 't_seed_' + sid, session_id: sid, workspace_id: 'ws_seed',
    provider: 'mock', model: 'm', started_at: '2026-12-17T00:00:00.000Z',
    elapsed_ms: 5, ok: true, iterations: 1,
    usage: { prompt_tokens: prompt, cached_tokens: cached, completion_tokens: completion,
             total_tokens: prompt + completion, estimated: false },
    steps: [{ index: 0, kind: 'model', tokens: { prompt, cached, completion },
              usage_estimated: false }],
    files_changed: [], finished_at: '2026-12-17T00:00:01.000Z',
  };
  fs.writeFileSync(path.join(dir, sid + '.jsonl'), JSON.stringify(rec) + '\n');
};
seedTraj(projA, 's_seed_a', 1000, 600, 40);   // -> 1.0k / 600 / 40
seedTraj(projB, 's_seed_b', 500, 400, 20);    // -> 500 / 400 / 20

let agent, chrome, ws, mock;
try {
  mock = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      const chunk = (payload) => 'data: ' + JSON.stringify(payload) + '\n\n';
      const stream = chunk({ id: 'c', object: 'chat.completion.chunk',
        choices: [{ index: 0, delta: { content: '好的。' }, finish_reason: null }] })
        + chunk({ id: 'c', object: 'chat.completion.chunk',
        choices: [{ index: 0, delta: {}, finish_reason: 'stop' }] })
        + chunk({ id: 'c', object: 'chat.completion.chunk', choices: [], usage: TURN_USAGE })
        + 'data: [DONE]\n\n';
      res.writeHead(200, { 'Content-Type': 'text/event-stream', 'Content-Length': Buffer.byteLength(stream) });
      res.end(stream);
    });
  });
  await new Promise((r) => mock.listen(0, '127.0.0.1', r));

  fs.writeFileSync(path.join(tmp, 'provider.yaml'), `version: 1
providers:
  mock:
    api_url: http://127.0.0.1:${mock.address().port}
    api_key: sk-test
    default_model: m
    models: {m: {max_context_tokens: 32768, supports_tools: true}}
`);

  const agentPort = await freePort();
  agent = spawn(BIN, ['--config', path.join(tmp, 'provider.yaml'), '--tea-home', path.join(tmp, 'home'),
    '--port', String(agentPort), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', projA, '--workspace', projB], { stdio: 'ignore' });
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

  const vals = () => evalJs(`({
    prompt: document.getElementById('ws-tokens-prompt').textContent,
    cached: document.getElementById('ws-tokens-cached').textContent,
    completion: document.getElementById('ws-tokens-completion').textContent,
    hit: document.getElementById('ws-tokens-hit').textContent,
    lines: document.querySelectorAll('#ws-tokens .ws-tokens-row').length,
    title: document.getElementById('ws-tokens').title,
    hidden: document.getElementById('ws-tokens-block').classList.contains('hidden'),
    ws: document.getElementById('ws-chip-text').textContent,
  })`);

  const booted = await waitFor(async () => {
    const v = await vals();
    return v && !v.hidden && v.ws && v.ws !== '未选择' && v.prompt !== '—';
  }, 15000, 250);
  check('boot: the card loads the workspace totals', booted, JSON.stringify(await vals()));
  let v = await vals();
  check('boot: the three numbers match the seeded trajectory (1.0k / 600 / 40)',
    v.prompt === '1.0k' && v.cached === '600' && v.completion === '40', JSON.stringify(v));
  check('boot: the hit rate is cached / prompt (60.0%)', v.hit === '60.0%', JSON.stringify(v));
  check('the card is two lines: hit rate + P/C/O', v.lines === 2, JSON.stringify(v));
  check('boot: the tooltip carries the exact numbers and the counts',
    v.title.indexOf('1,000') >= 0 && v.title.indexOf('600') >= 0 && v.title.indexOf('40') >= 0
      && v.title.indexOf('共 1 轮 / 1 个会话') >= 0, v.title);

  // One turn through the composer: after `done` the card refreshes.
  await evalJs(`(function(){
    var ta = document.getElementById('input');
    ta.value = '你好';
    ta.dispatchEvent(new Event('input'));
    document.getElementById('send').click();
    return true;
  })()`);
  const updated = await waitFor(async () => {
    const x = await vals();
    return x.prompt === '3.0k' && x.cached === '2.1k' && x.completion === '340';
  }, 15000, 200);
  v = await vals();
  check('after the turn ends the card adds the turn usage (3.0k / 2.1k / 340)', updated, JSON.stringify(v));
  check('after the turn the hit rate follows (70.0%)', v.hit === '70.0%', JSON.stringify(v));
  check('the tooltip follows the counts (2 turns / 2 sessions)',
    v.title.indexOf('3,000') >= 0 && v.title.indexOf('2,100') >= 0 && v.title.indexOf('340') >= 0
      && v.title.indexOf('共 2 轮 / 2 个会话') >= 0, v.title);

  // Switching workspace shows that workspace's numbers.
  await evalJs(`document.getElementById('ws-chip').click(); true`);
  await sleep(250);
  await evalJs(`(function(){
    var b = Array.prototype.filter.call(document.querySelectorAll('#ws-dropdown .dd-item'),
      function (x) { return x.textContent.indexOf('proj_b') >= 0; })[0];
    if (b) b.click();
    return true;
  })()`);
  const switched = await waitFor(async () => {
    const x = await vals();
    return x.ws === 'proj_b' && x.prompt === '500' && x.cached === '400' && x.completion === '20';
  }, 10000, 200);
  check('switching workspace loads that workspace totals (500 / 400 / 20)',
    switched, JSON.stringify(await vals()));
  check('the switched workspace shows its own hit rate (80.0%)',
    (await vals()).hit === '80.0%', JSON.stringify(await vals()));
} catch (e) {
  console.error('harness error:', e && e.stack ? e.stack : e);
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
