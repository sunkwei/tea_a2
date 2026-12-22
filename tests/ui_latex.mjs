// Browser test: the built-in KaTeX renders LaTeX formulas in the chat.
//
// What is pinned here:
//   * $...$ and \(...\) render as inline KaTeX (a .katex element);
//   * $$...$$ and \[...\] render as display KaTeX (.katex-display);
//   * * and _ inside a formula are NOT taken as markdown emphasis;
//   * $ in code (inline `...` and fenced blocks) stays literal;
//   * $100 and $200 (currency) stays literal;
//   * the KaTeX assets are embedded in the binary (no CDN, works offline):
//     /katex.min.js, /katex.min.css, and the woff2 fonts are served.
//
//   node tests/ui_latex.mjs [path-to-tea_agent-binary]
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

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const postJson = (port, p, body) => new Promise((res, rej) => {
  const data = JSON.stringify(body || {});
  const req = http.request({ host: '127.0.0.1', port, path: p, method: 'POST',
    headers: { 'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(data) } },
  (r) => {
    let b = ''; r.on('data', (d) => (b += d)); r.on('end', () => {
      try { res({ status: r.statusCode, body: JSON.parse(b || 'null') }); }
      catch (e) { res({ status: r.statusCode, body: b }); }
    });
  });
  req.on('error', rej);
  req.end(data);
});
// Binary-safe GET: fonts are binary and getJson would decode them as text.
const getBytes = (port, p) => new Promise((res, rej) => {
  http.get({ host: '127.0.0.1', port, path: p }, (r) => {
    const chunks = []; r.on('data', (d) => chunks.push(d));
    r.on('end', () => res({ status: r.statusCode, body: Buffer.concat(chunks), headers: r.headers }));
  }).on('error', rej);
});

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok || !detail ? '' : '  ' + detail));
};
const waitFor = async (fn, timeout = 30000, step = 200) => {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (await fn()) return true;
    await sleep(step);
  }
  return false;
};

const ANSWER = [
  '行内 $E = mc^2$ 和 \\(a^2 + b^2 = c^2\\)。',
  '',
  '块级：',
  '',
  '$$F = ma$$',
  '',
  '\\[\\frac{1}{2}\\]',
  '',
  '强调陷阱：$a * b * c$ 与 $a_b_c$ 都不该被 markdown 改掉。',
  '',
  '代码里的美元：`$x^2$` 保持原样。',
  '',
  '```',
  '$y^2$',
  '```',
  '',
  '金额：$100 和 $200 也是原样。',
].join('\n');

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_latex_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
fs.mkdirSync(path.join(tmp, 'proj'), { recursive: true });

let agent, chrome, ws, mock;
try {
  mock = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      res.writeHead(200, { 'Content-Type': 'text/event-stream' });
      const chunk = (delta, finish = null) => res.write('data: ' + JSON.stringify({
        id: 'c', object: 'chat.completion.chunk',
        choices: [{ index: 0, delta, finish_reason: finish }],
      }) + '\n\n');
      chunk({ content: ANSWER });
      chunk({}, 'stop');
      res.write('data: [DONE]\n\n');
      res.end();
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
      m:
        max_context_tokens: 4000
        max_output_tokens: 600
`);

  const agentPort = await freePort();
  agent = spawn(BIN, ['--config', path.join(tmp, 'provider.yaml'), '--tea-home', path.join(tmp, 'home'),
    '--port', String(agentPort), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', path.join(tmp, 'proj')], { stdio: 'ignore' });
  let up = false;
  for (let i = 0; i < 200; i++) {
    try { if ((await getJson(agentPort, '/api/health')).status === 200) { up = true; break; } } catch {}
    await sleep(150);
  }
  if (!up) throw new Error('the agent never came up');

  // ---- the assets are embedded and served (offline KaTeX) ----------------
  const kjs = await getBytes(agentPort, '/katex.min.js');
  check('katex.min.js is served from the binary', kjs.status === 200 && kjs.body.length > 100000,
    `status=${kjs.status} bytes=${kjs.body.length}`);
  const kcss = await getBytes(agentPort, '/katex.min.css');
  check('katex.min.css is served from the binary',
    kcss.status === 200 && kcss.body.toString('utf8').indexOf('@font-face') >= 0,
    `status=${kcss.status} bytes=${kcss.body.length}`);
  const fontFile = path.join(REPO_ROOT, 'web', 'katex', 'fonts', 'KaTeX_Main-Regular.woff2');
  const fontWant = fs.statSync(fontFile).size;
  const kfont = await getBytes(agentPort, '/KaTeX_Main-Regular.woff2');
  // A binary asset cut at its first NUL byte would come back shorter than the file.
  check('a woff2 font is served whole (not cut at a NUL)',
    kfont.status === 200 && kfont.body.length === fontWant,
    `status=${kfont.status} got=${kfont.body.length} want=${fontWant}`);

  let wid = '';
  const gotWs = await waitFor(async () => {
    try {
      const body = JSON.parse((await getJson(agentPort, '/api/workspaces')).body || 'null');
      if (body && body.workspaces && body.workspaces.length) { wid = body.workspaces[0].id; return true; }
    } catch (e) { /* not up yet */ }
    return false;
  }, 20000, 250);
  if (!gotWs) throw new Error('no workspace');
  // warmup: the first turn pays for the environment probe
  const warm = await postJson(agentPort, `/api/workspaces/${wid}/sessions`, { title: 'warmup' });
  const warmId = (warm.body && warm.body.id) || '';
  if (warmId) await postJson(agentPort, '/api/chat', { workspace_id: wid, session_id: warmId, provider: 'mock', message: 'warmup' });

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
      return (await evalJs(`!!document.getElementById('input') &&
        !!(window.teaState && window.teaState.workspace)`)) === true;
    } catch (e) { return false; }
  }, 20000, 250);
  check('the page came up', booted);

  await evalJs(`(function(){
    var ta = document.getElementById('input');
    ta.value = '公式测试';
    ta.dispatchEvent(new Event('input'));
    document.getElementById('send').click();
    return true;
  })()`);

  const done = await waitFor(async () =>
    (await evalJs(`!!(window.teaState && !window.teaState.streaming)`)) === true, 30000, 250);
  check('the turn finished', done);
  await sleep(400);

  const dom = await evalJs(`(function(){
    var nodes = document.querySelectorAll('.msg.assistant .md');
    var last = nodes[nodes.length - 1];
    if (!last) return null;
    return {
      katex: last.querySelectorAll('.katex').length,
      display: last.querySelectorAll('.katex-display').length,
      em: last.querySelectorAll('em').length,
      strong: last.querySelectorAll('strong').length,
      text: last.innerText,
      html: last.innerHTML,
    };
  })()`);
  if (!dom) throw new Error('no assistant message rendered');

  check('formulas rendered as KaTeX', dom.katex >= 5, `katex=${dom.katex}`);
  check('$$...$$ and \\[...\\] rendered as display math', dom.display >= 2, `display=${dom.display}`);
  check('* and _ inside a formula are not emphasis', dom.em === 0 && dom.strong === 0,
    `em=${dom.em} strong=${dom.strong}`);
  check('no raw $$F = ma$$ left in the text', dom.text.indexOf('$$F = ma$$') < 0, dom.text.slice(0, 200));
  check('inline code stays literal', dom.text.indexOf('$x^2$') >= 0 && dom.html.indexOf('$x^2$') >= 0);
  check('fenced block stays literal', dom.html.indexOf('$y^2$') >= 0);
  check('currency stays literal', dom.text.indexOf('$100') >= 0 && dom.text.indexOf('$200') >= 0,
    dom.text.slice(-120));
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
