// Browser test: a subtask's **own session** -- can you go in, and can you
// come back?
//
// The drawer (tests/ui_subagent_drawer.mjs) shows the subtask's live turn as
// an overlay. That is not the same thing as the subtask's session: the kernel
// gives every subtask a real session of its own (src/subagent.cpp --
// create_session with the parent's id as subagent_parent), and its whole
// transcript lives there.
//
// The contract pinned here:
//   * after a turn that handed the task to the pool, the subtask's session is
//     in the session list -- it is a real conversation, not a mirage;
//   * clicking it opens **that** session: the closed prompt the subtask was
//     given and its own answer;
//   * the subtask's session remembers the parent that delegated it
//     (subagent_parent), so the page offers a way back: 「← 返回父会话」;
//   * going back lands in the parent's conversation, with the parent's own
//     answer still there.
//
//   node tests/ui_subagent_session.mjs [path-to-tea_agent-binary]
//
// Requires google-chrome (or CHROME_BIN) and node >= 18.
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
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

// Markers that only ever appear in one place each:
//   CHILDPROMPT  - the closed prompt the subtask was given (child session only)
//   CHILDANSWER  - the subtask's own answer (child session and the merged output)
//   PARENTMERGED - the parent's own answer (parent session only)
const CHILDPROMPT = 'You are one of';
const CHILDANSWER = 'CHILDANSWER-PROBE';
const PARENTMERGED = 'PARENTMERGED-PROBE';

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_sa_sess_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
fs.mkdirSync(path.join(tmp, 'proj'), { recursive: true });

let agent, chrome, ws, mockServer;
try {
  // A provider that knows the three roles: the parent (calls the pool), the
  // child (answers), and the parent again (merges).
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
      const isChild = all.indexOf(CHILDPROMPT) >= 0;
      const afterTool = msgs.some((m) => m.role === 'tool');
      res.writeHead(200, { 'Content-Type': 'text/event-stream' });
      const send = (o) => res.write('data: ' + JSON.stringify(o) + '\n\n');
      const text = (t) => {
        send({ id: 'c', choices: [{ index: 0, delta: { content: t }, finish_reason: null }] });
        send({ id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'stop' }] });
        res.write('data: [DONE]\n\n');
        res.end();
      };
      if (isChild) { text(CHILDANSWER); return; }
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
                    tasks: [{ title: '子任务乙', prompt: 'Read the notes.', mode: 'ro' }],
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
      // The pool is done: the parent merges.
      setTimeout(() => text(PARENTMERGED), 300);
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

  ws = (await import('./mini_ws.mjs')).wsConnect(target.webSocketDebuggerUrl);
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

  // The session list, and the one row that is a subtask's own session.
  const sessionRows = () => evalJs(`(function(){
    return Array.prototype.map.call(document.querySelectorAll('#session-list .sess-row'),
      function (n) { return { title: (n.querySelector('.sess-title') || {}).textContent || '',
                              active: n.className.indexOf('active') >= 0 }; });
  })()`);

  const chatText = () => evalJs(`(function(){
    var m = document.getElementById('messages');
    return m ? m.textContent : '';
  })()`);

  // ---- the turn: the parent hands the task to the pool --------------------
  await evalJs(`(function(){
    var i = document.getElementById('input');
    i.value = 'survey the workspace';
    i.dispatchEvent(new Event('input'));
    document.getElementById('send').click();
    return true;
  })()`);

  const ended = await waitFor(async () => await evalJs('window.teaState.streaming === false'), 30000);
  check('the parent turn finished', ended === true);

  // ---- the subtask's session is in the session list (3-level tree) -------
  // 主题 → 第 1 次 subagent → 子任务会话：子会话不铺在顶层，两级都要展开。
  // The list refreshes a moment after the turn ends (the kernel writes the
  // subtask's session while the pool runs), so wait for it.
  const expander = await waitFor(async () => {
    return await evalJs(`!!document.querySelector('#session-list > .sess-item > .sess-kids-toggle')`);
  }, 15000);
  check('the topic that used the subagent pool offers to expand it', expander === true);
  check('subagent sessions are not laid flat on the top level',
    (await sessionRows()).every((r) => r.title.indexOf('subagent:') < 0),
    JSON.stringify(await sessionRows()));
  await evalJs(`document.querySelector('#session-list .sess-kids-toggle').click(); true`);
  const runShown = await waitFor(async () => {
    return await evalJs(`(function(){
      var r = document.querySelector('#session-list .sess-run-head');
      return !!(r && r.textContent.indexOf('第 1 次 subagent') >= 0 &&
                r.textContent.indexOf('1 个子任务') >= 0);
    })()`);
  }, 5000);
  check('level 2: the run shows up as 第 1 次 subagent with its subtask count', runShown === true,
    await evalJs(`(document.querySelector('#session-list .sess-run-head') || {}).textContent || ''`));
  await evalJs(`document.querySelector('#session-list .sess-run-head').click(); true`);
  const listed = await waitFor(async () => {
    const rows = await sessionRows();
    return rows.some((r) => r.title.indexOf('子任务乙') >= 0);
  }, 15000);
  check("the subtask's session is in the session list", listed,
    JSON.stringify(await sessionRows()));

  // The subtask's session id: read it off the list (the subagent panel is
  // gone by now -- a turn's subtasks belong to that turn).
  const childId = await evalJs(`(function(){
    var list = (window.teaState && window.teaState.sessions) || [];
    for (var i = 0; i < list.length; i++) {
      if ((list[i].title || '').indexOf('subagent:') >= 0) return list[i].id || '';
    }
    return '';
  })()`);
  check('the subtask has a session of its own', !!childId, String(childId));

  const parentId = await evalJs('window.teaState.session ? window.teaState.session.id : ""');
  check('the parent session is a different one', parentId && parentId !== childId,
    parentId + ' vs ' + childId);

  // ---- click it: the subtask's own session opens --------------------------
  await evalJs(`(function(){
    var rows = document.querySelectorAll('#session-list .sess-row');
    for (var i = 0; i < rows.length; i++) {
      var t = (rows[i].querySelector('.sess-title') || {}).textContent || '';
      if (t.indexOf('子任务乙') >= 0) { rows[i].click(); return true; }
    }
    return false;
  })()`);

  const opened = await waitFor(async () => {
    const cur = await evalJs('window.teaState.session ? window.teaState.session.id : ""');
    return cur === childId;
  }, 10000);
  check('clicking it opens the subtask\'s own session', opened,
    await evalJs('window.teaState.session ? window.teaState.session.id : ""'));

  const childChat = await chatText();
  check("the subtask's closed prompt is in its session", childChat.indexOf(CHILDPROMPT) >= 0,
    childChat.slice(0, 200));
  check("the subtask's own answer is in its session", childChat.indexOf(CHILDANSWER) >= 0,
    childChat.slice(0, 200));

  // ---- and a way back ----------------------------------------------------
  const backExists = await evalJs(`(function(){
    var b = document.querySelector('#messages .subagent-parent-back');
    return !!b;
  })()`);
  check('the subtask\'s session offers a way back to the parent', backExists === true);

  if (backExists) {
    await evalJs(`(function(){
      var b = document.querySelector('#messages .subagent-parent-back');
      b.click(); return true;
    })()`);
    const back = await waitFor(async () => {
      const cur = await evalJs('window.teaState.session ? window.teaState.session.id : ""');
      return cur === parentId;
    }, 10000);
    check('going back lands in the parent session', back === true,
      await evalJs('window.teaState.session ? window.teaState.session.id : ""'));
    const parentChat = await chatText();
    check("the parent's own answer is still there", parentChat.indexOf(PARENTMERGED) >= 0,
      parentChat.slice(0, 200));
  }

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

const failed = results.filter((r) => !r.ok).length;
console.log('\n' + (results.length - failed) + '/' + results.length + ' checks passed');
process.exit(failed ? 1 : 0);
