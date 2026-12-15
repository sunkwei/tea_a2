// Browser test for the subagent drawer.
//
// The contract pinned here:
//   * the subagent panel appears when a turn hands the task to a pool;
//   * clicking a subagent row opens the drawer with **that subtask's** live
//     session: its own words, its thinking, the tools it called;
//   * the drawer is an overlay: the parent's turn keeps running underneath and
//     the parent's bubble is still there when the drawer closes;
//   * 「← 返回主会话」 closes the drawer and the parent's scroll position is
//     where it was;
//   * Esc closes it too;
//   * a turn that ends closes the drawer (the subagents belong to that turn).
//
//   node tests/ui_subagent_drawer.mjs [path-to-tea_agent-binary]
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

const REPO_ROOT = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const BIN = process.argv[2] || path.join(REPO_ROOT, 'build', 'bin', 'tea_agent');

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const freePort = () => new Promise((res) => {
  const s = net.createServer();
  s.listen(0, '127.0.0.1', () => { const p = s.address().port; s.close(() => res(p)); });
});
const getJson = (port, p) => new Promise((res, rej) => {
  http.get({ host: '127.0.0.1', port, path: p }, (r) => {
    let b = ''; r.on('data', (d) => (b += d)); r.on('end', () => res({ status: r.statusCode, body: b }));
  }).on('error', rej);
});
const waitFor = async (fn, timeout = 20000, step = 150) => {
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

const CHILD_TEXT = '子任务自己写的正文 CHILDTEXT';
const CHILD_THINK = '子任务自己的思考 CHILDTHINK';
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_sa_ui_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
fs.mkdirSync(path.join(tmp, 'proj'), { recursive: true });

let agent, chrome, ws, mockServer;
try {
  // A provider that knows the three roles: the parent (calls the pool), the
  // child (answers with text + thinking), and the parent again (merges).
  mockServer = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      const payload = JSON.parse(body || '{}');
      const msgs = payload.messages || [];
      const all = msgs.map((m) => {
        const c = m.content;
        return typeof c === 'string' ? c : JSON.stringify(c || '');
      }).join('\n');
      const isChild = all.indexOf('You are one of') >= 0;
      const afterTool = msgs.some((m) => m.role === 'tool');
      res.writeHead(200, { 'Content-Type': 'text/event-stream' });
      const send = (o) => res.write('data: ' + JSON.stringify(o) + '\n\n');
      const text = (t) => {
        send({ id: 'c', choices: [{ index: 0, delta: { content: t }, finish_reason: null }] });
        send({ id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'stop' }] });
        res.write('data: [DONE]\n\n');
        res.end();
      };
      if (isChild) {
        // The child thinks first, then answers: both must reach the drawer.
        send({ id: 'c', choices: [{ index: 0, delta: { reasoning_content: CHILD_THINK },
          finish_reason: null }] });
        setTimeout(() => text(CHILD_TEXT), 150);
        return;
      }
      if (!afterTool) {
        // The parent hands the task to the pool.
        send({
          id: 'c', choices: [{
            index: 0,
            delta: {
              role: 'assistant',
              tool_calls: [{
                index: 0, id: 'call_sa', type: 'function',
                function: {
                  name: 'toolkit_subagent',
                  arguments: JSON.stringify({
                    goal: 'Survey the workspace.',
                    tasks: [{ title: '子任务甲', prompt: 'Read the notes. MODE-READ', mode: 'ro' }],
                  }),
                },
              }],
            },
            finish_reason: null,
          }],
        });
        send({ id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'tool_calls' }] });
        res.write('data: [DONE]\n\n');
        res.end();
        return;
      }
      // The pool is done: the parent merges. Slow enough that the drawer can
      // be opened while the turn is still running.
      setTimeout(() => text('合并完成 MERGED'), 2500);
    });
  });
  await new Promise((r) => mockServer.listen(0, '127.0.0.1', r));

  fs.writeFileSync(path.join(tmp, 'provider.yaml'), `version: 1
providers:
  mock:
    api_url: http://127.0.0.1:${mockServer.address().port}
    api_key: sk-test
    default_model: m
    models: {m: {max_context_tokens: 32768, supports_tools: true}}
`);

  const agentPort = await freePort();
  agent = spawn(BIN, ['--config', path.join(tmp, 'provider.yaml'),
    '--tea-home', path.join(tmp, 'home'),
    '--port', String(agentPort), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', path.join(tmp, 'proj')], { stdio: 'ignore' });
  for (let i = 0; i < 120; i++) {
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
  await send('Page.addScriptToEvaluateOnNewDocument', {
    source: "window.__errs=[];window.addEventListener('error',function(e){window.__errs.push(String(e.message)+' @'+e.filename+':'+e.lineno);});",
  });
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await waitFor(async () => await evalJs('window.teaState && window.teaState.workspace ? true : false'));

  const panel = () => evalJs(`(function(){
    var p = document.getElementById('subagent-panel');
    return {
      hidden: !p || p.classList.contains('hidden'),
      count: (document.getElementById('subagent-count') || {}).textContent || '',
      rows: Array.prototype.map.call(document.querySelectorAll('#subagent-list .subagent-item'),
        function (n) { return { text: n.textContent, cls: n.className }; }),
    };
  })()`);

  const drawer = () => evalJs(`(function(){
    var d = document.getElementById('subagent-drawer');
    if (!d || d.classList.contains('hidden')) return null;
    return {
      title: (document.getElementById('subagent-drawer-title') || {}).textContent || '',
      meta: (document.getElementById('subagent-drawer-meta') || {}).textContent || '',
      body: (document.getElementById('subagent-drawer-body') || {}).textContent || '',
      position: getComputedStyle(d).position,
    };
  })()`);

  // ---- send a message: the pool runs --------------------------------------
  await evalJs(`(function(){
    var i = document.getElementById('input');
    i.value = 'survey the workspace';
    i.dispatchEvent(new Event('input'));
    document.getElementById('send').click();
    return true;
  })()`);

  const shown = await waitFor(async () => {
    const p = await panel();
    return p && !p.hidden && p.rows.length === 1;
  }, 25000);
  check('the subagent panel shows the subtask', shown, JSON.stringify(await panel()));

  let p = await panel();
  check('the row names the subtask', p.rows[0].text.indexOf('子任务甲') >= 0,
    JSON.stringify(p.rows[0].text));

  // ---- click the row: the drawer opens ------------------------------------
  await evalJs(`document.querySelectorAll('#subagent-list .subagent-item')[0].click(); true`);
  const opened = await waitFor(async () => !!(await drawer()), 8000);
  check('clicking the row opens the drawer', opened);

  let d = await drawer();
  check('the drawer is an overlay (it does not take layout space)',
    d && d.position === 'fixed', d && d.position);
  check('the drawer is titled with the subtask',
    d && d.title.indexOf('子任务甲') >= 0, d && d.title);

  // The child's own words reach the drawer (they are forwarded by the kernel).
  const gotText = await waitFor(async () => {
    const x = await drawer();
    return x && x.body.indexOf('CHILDTEXT') >= 0;
  }, 15000);
  check('the drawer shows the subtask\'s own words', gotText,
    JSON.stringify((await drawer() || {}).body || '').slice(0, 200));
  d = await drawer();
  check('the drawer shows the subtask\'s thinking (folded away)',
    d && d.body.indexOf('CHILDTHINK') >= 0,
    JSON.stringify((d && d.body) || '').slice(0, 200));

  // ---- the parent is still running underneath ------------------------------
  const streaming = await evalJs('window.teaState.streaming === true');
  check('the parent turn keeps running under the drawer', streaming === true);

  // ---- 「打开完整会话」: the subtask's own session, in a new tab ----------
  // The drawer is this round's live mirror; the whole conversation lives in
  // the subtask's own session.  It opens in a NEW tab on purpose: the
  // parent's turn is still running under the drawer and this tab must keep
  // watching it.
  const childSid = (d && (d.meta.match(/s_[0-9a-f]+/) || [''])[0]) || '';
  check('the drawer names the subtask\'s session', !!childSid, d && d.meta);
  await evalJs(`(function(){
    window.__opened = null;
    window.open = function (u) { window.__opened = u; return {}; };
    return true;
  })()`);
  await evalJs(`document.getElementById('subagent-drawer-open').click(); true`);
  const openedUrl = await evalJs('window.__opened || ""');
  check('the drawer opens the subtask\'s session in a new tab',
    openedUrl.indexOf('?s=') >= 0 && openedUrl.indexOf(childSid) >= 0, openedUrl);

  // ---- 「← 返回主会话」: back to the parent --------------------------------
  const before = await evalJs('(document.getElementById("chat-scroll") || {}).scrollTop || 0');
  await evalJs(`document.getElementById('subagent-drawer-back').click(); true`);
  await sleep(300);
  check('the back button closes the drawer', (await drawer()) === null);
  const after = await evalJs('(document.getElementById("chat-scroll") || {}).scrollTop || 0');
  check('the parent\'s scroll position is untouched', before === after,
    before + ' -> ' + after);

  // ---- Esc closes it too ---------------------------------------------------
  await evalJs(`document.querySelectorAll('#subagent-list .subagent-item')[0].click(); true`);
  await waitFor(async () => !!(await drawer()), 5000);
  await evalJs(`document.dispatchEvent(new KeyboardEvent('keydown', {key:'Escape', bubbles:true})); true`);
  await sleep(300);
  check('Esc closes the drawer', (await drawer()) === null);

  // ---- the turn ends: the drawer is gone with it --------------------------
  const ended = await waitFor(async () => await evalJs('window.teaState.streaming === false'), 30000);
  check('the parent turn finished', ended === true);
  await sleep(500);
  check('a finished turn leaves no drawer open', (await drawer()) === null);
  const bandGone = await evalJs(`(function(){
    var p = document.getElementById('subagent-panel');
    return (!p || p.classList.contains('hidden')) &&
           (!window.teaState || (window.teaState.subagents || []).length === 0);
  })()`);
  check('a finished turn takes the subagent band away', bandGone === true);
  const stillThere = await evalJs(`(function(){
    var m = document.getElementById('messages');
    return m ? m.textContent.indexOf('MERGED') >= 0 : false;
  })()`);
  check('the parent\'s own answer is still in the conversation', stillThere === true);

  const errs = await evalJs('(window.__errs || []).join(" | ")');
  check('the page logged no errors', !errs, errs || '');
} catch (e) {
  check('the test ran to the end', false, String((e && e.stack) || e));
} finally {
  try { if (ws) ws.close(); } catch {}
  try { if (chrome) await chrome.close(); } catch {}
  try { if (agent) agent.kill(); } catch {}
  try { if (mockServer) mockServer.close(); } catch {}
}

const failed = results.filter((r) => !r.ok);
console.log('');
console.log(`${results.length - failed.length}/${results.length} checks passed`);
if (failed.length) {
  console.log('FAILED: ' + failed.map((f) => f.name).join(', '));
}
process.exit(failed.length ? 1 : 0);
