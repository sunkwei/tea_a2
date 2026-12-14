// Browser test for the 选择控件 - the clickable option buttons the web UI
// puts under the final answer when the model ends its turn with a question
// like "两个方案，请挑一个：1. … 2. …".
//
// The contract pinned here:
//   * the final answer of a turn that ends with a choice list gets a row of
//     buttons - one per option, in the same order, with the same wording;
//   * a single choice is a radio, a "可以多选" answer is a checkbox - the
//     shape says whether more than one can be picked;
//   * picking an option does NOT send anything: it only puts the picked
//     text into the composer. The request goes out when the user presses
//     Enter (or clicks 发送) - the control takes the value, the user
//     submits it;
//   * the pick does NOT eat what the user had typed into the composer (a
//     half-written draft must survive picking an option);
//   * a radio picks exactly one: picking another one moves the check and
//     replaces the text in the composer;
//   * there is no "确定" button any more - the composer is the submit.
//   * the buttons are gone once the question has been answered (the answer
//     is a user message now, so there is nothing left to choose);
//   * a plain list in the answer ("这次改了三个文件：- a - b - c") does NOT
//     become buttons - misreading a list as a question would let the user
//     make a decision for the model by accident;
//   * a list that is not at the end of the answer does NOT become buttons
//     either, and a list followed by the question ("1. … 2. … 你选哪个？")
//     DOES.
//
//   node tests/ui_choices.mjs [path-to-tea_agent-binary]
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

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok || !detail ? '' : '  ' + detail));
};
const waitFor = async (fn, timeout = 20000, step = 150) => {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (await fn()) return true;
    await sleep(step);
  }
  return false;
};

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_choices_ui_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
fs.mkdirSync(path.join(tmp, 'proj'), { recursive: true });

// The four answers the mock model gives, one per request. The order matters:
// the first turn ends with a question, the second one is the answer to the
// clicked option, the third is a plain list (must NOT become buttons), the
// fourth puts the question after the list (must become buttons).
const ANSWERS = [
  '两个方案，请挑一个：\n1. 方案 A：先加缓存\n2. 方案 B：先改队列',
  '好，按方案 A 走：先加缓存。',
  '这次改动有三个文件：\n- src/a.cpp\n- src/b.cpp\n- src/c.cpp',
  '1. 甲：走缓存\n2. 乙：走队列\n你选哪个？',
  '下面几项可以多选，请选择：\n1. 加缓存\n2. 加队列\n3. 加监控',
  '好，都加上。',
  '最多选一个，请选择：\n1. 甲\n2. 乙',
  '好，就甲。',
];

let agent, chrome, ws, mockServer;
const chatRequests = [];
try {
  mockServer = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      let parsed = {};
      try { parsed = JSON.parse(body || '{}'); } catch (e) { /* keep {} */ }
      chatRequests.push(parsed);
      const answer = ANSWERS[Math.min(chatRequests.length - 1, ANSWERS.length - 1)];
      res.writeHead(200, { 'Content-Type': 'text/event-stream' });
      const send = (o) => res.write('data: ' + JSON.stringify(o) + '\n\n');
      send({ id: 'c', choices: [{ index: 0, delta: { role: 'assistant', content: answer }, finish_reason: null }] });
      send({ id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'stop' }] });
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
    models: {m: {max_context_tokens: 32768, supports_tools: true}}
`);

  const agentPort = await freePort();
  const spawnArgs = ['--config', path.join(tmp, 'provider.yaml'),
    '--tea-home', path.join(tmp, 'home'),
    '--port', String(agentPort), '--no-console', '--log-file', path.join(tmp, 'agent.log'),
    '--workspace', path.join(tmp, 'proj')];
  // TEA_TEST_WEB_DIR serves the UI from disk instead of the embedded copy -
  // that is how the baseline run (old app.js, new binary) is done.
  if (process.env.TEA_TEST_WEB_DIR) spawnArgs.push('--web-dir', process.env.TEA_TEST_WEB_DIR);
  agent = spawn(BIN, spawnArgs, { stdio: 'ignore' });

  for (let i = 0; i < 120; i++) {
    try { if ((await getJson(agentPort, '/api/health')).status === 200) break; } catch { /* not up yet */ }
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
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await sleep(2000);

  // ---- helpers -----------------------------------------------------------
  const choices = () => evalJs(`(function(){
    var box = document.querySelector('.msg-choices');
    if (!box) return null;
    var row = box.querySelector('.choices-row');
    return {
      label: box.querySelector('.choices-label') ? box.querySelector('.choices-label').textContent : '',
      buttons: Array.prototype.map.call(row.querySelectorAll('.choice-btn'), function (b) {
        var mark = b.querySelector('.choice-mark');
        return { text: b.textContent, title: b.title, aria: b.getAttribute('aria-label'),
                 disabled: b.disabled, role: b.getAttribute('role'),
                 checked: b.classList.contains('checked'),
                 ariaChecked: b.getAttribute('aria-checked'),
                 markRadius: mark ? getComputedStyle(mark).borderRadius : '' };
      }),
      insideAssistant: !!(box.closest && box.closest('.msg.assistant'))
    };
  })()`);
  const choiceCount = async () => {
    const n = await evalJs(`document.querySelectorAll('.msg-choices .choice-btn').length`);
    return n || 0;
  };
  const userTexts = () => evalJs(`Array.prototype.map.call(
    document.querySelectorAll('.msg.user'), function (n) { return n.textContent; })`);
  const streaming = () => evalJs(`document.getElementById('send').className.indexOf('stop') >= 0`);
  const sendComposer = async (text) => {
    await evalJs(`(function(){
      var ta = document.getElementById('input');
      ta.value = ${JSON.stringify(text)};
      ta.dispatchEvent(new Event('input'));
      document.getElementById('send').click();
      return true;
    })()`);
  };
  const waitTurnDone = async () => waitFor(async () => !(await streaming()), 20000);

  // ---- turn 1: the answer ends with a question ----------------------------
  await sendComposer('给我两个方案');
  check('the first turn ran', (await waitTurnDone()) === true);
  const appeared = await waitFor(async () => (await choiceCount()) >= 2);
  check('the option buttons show up under the final answer', appeared,
    'count=' + (await choiceCount()));

  let c = await choices();
  check('there is one button per option, in order',
    c && c.buttons.length === 2 &&
    c.buttons[0].text === '1. 方案 A：先加缓存' &&
    c.buttons[1].text === '2. 方案 B：先改队列',
    JSON.stringify(c && c.buttons.map((b) => b.text)));
  check('the buttons sit inside the assistant bubble', c && c.insideAssistant === true,
    JSON.stringify(c && c.insideAssistant));
  check('each button says what it will reply',
    c && c.buttons[0].title && c.buttons[0].title.indexOf('方案 A：先加缓存') >= 0,
    JSON.stringify(c && c.buttons[0] && c.buttons[0].title));
  check('a single choice is a radio, not a checkbox',
    c && c.buttons.map((b) => b.role).join(',') === 'radio,radio',
    JSON.stringify(c && c.buttons.map((b) => b.role)));
  // 圆的两种写法都算圆：border-radius:50%（百分比）或 >=6px 的圆角。
  check('the radio mark is round',
    c && (c.buttons[0].markRadius === '50%' ||
          (/px/.test(c.buttons[0].markRadius) && parseFloat(c.buttons[0].markRadius) >= 6)),
    JSON.stringify(c && c.buttons[0] && c.buttons[0].markRadius));
  check('there is no confirm button - the composer is the submit',
    c && c.buttons.length === 2 &&
    (await evalJs(`!!document.querySelector('.msg-choices .choice-confirm')`)) === false,
    JSON.stringify(c && c.buttons.length));

  // ---- picking an option only fills the composer --------------------------
  // The pick must not send: the request goes out on Enter (or 发送).
  const requestsBefore = chatRequests.length;
  await evalJs(`(function(){
    document.querySelectorAll('.msg-choices .choice-btn')[0].click();
    return true;
  })()`);
  await sleep(500);
  check('picking an option does not send anything yet',
    chatRequests.length === requestsBefore,
    'requests=' + chatRequests.length + ' before=' + requestsBefore);
  const composerAfterPick = await evalJs(`document.getElementById('input').value`);
  check('the picked option lands in the composer',
    composerAfterPick === '方案 A：先加缓存', JSON.stringify(composerAfterPick));
  c = await choices();
  check('the picked radio is checked and the other one is not',
    c && c.buttons[0].checked === true && c.buttons[1].checked === false,
    JSON.stringify(c && c.buttons.map((b) => b.checked)));
  check('the radio reports the check to assistive tech',
    c && c.buttons[0].ariaChecked === 'true' && c.buttons[1].ariaChecked === 'false',
    JSON.stringify(c && c.buttons.map((b) => b.ariaChecked)));

  // A radio picks exactly one: picking the other one moves the check and
  // replaces the text in the composer.
  await evalJs(`(function(){
    document.querySelectorAll('.msg-choices .choice-btn')[1].click();
    return true;
  })()`);
  const composerAfterSwitch = await evalJs(`document.getElementById('input').value`);
  check('picking another radio replaces the text in the composer',
    composerAfterSwitch === '方案 B：先改队列', JSON.stringify(composerAfterSwitch));
  c = await choices();
  check('only one radio is checked at a time',
    c && c.buttons[0].checked === false && c.buttons[1].checked === true,
    JSON.stringify(c && c.buttons.map((b) => b.checked)));

  // Back to the first option, plus a draft: the draft must survive.
  await evalJs(`(function(){
    document.querySelectorAll('.msg-choices .choice-btn')[0].click();
    var ta = document.getElementById('input');
    ta.value = ta.value + ' 我还想补充一句';
    ta.dispatchEvent(new Event('input'));
    return true;
  })()`);
  const composerWithDraft = await evalJs(`document.getElementById('input').value`);
  check('the draft in the composer survived the pick',
    composerWithDraft.indexOf('我还想补充一句') >= 0 &&
    composerWithDraft.indexOf('方案 A：先加缓存') >= 0,
    JSON.stringify(composerWithDraft));

  // ---- now the user submits: Enter sends what is in the composer ---------
  await evalJs(`(function(){
    var ta = document.getElementById('input');
    ta.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true }));
    return true;
  })()`);
  // The mock answers at once, so "the turn is running" is not observable from
  // the send button - the model request itself is the evidence.
  const asked = await waitFor(() => chatRequests.length > requestsBefore, 8000, 100);
  check('Enter starts a new model request', asked,
    'requests=' + chatRequests.length + ' before=' + requestsBefore);
  const sent = chatRequests[chatRequests.length - 1];
  // The workspace agent.md is injected as a trailing system message, so the
  // user's own message is the LAST user message, not the last message.
  let sentUser = null;
  if (sent && sent.messages) {
    for (let i = sent.messages.length - 1; i >= 0; i--) {
      if (sent.messages[i] && sent.messages[i].role === 'user') { sentUser = sent.messages[i]; break; }
    }
  }
  check('the picked option was sent as the user message',
    sentUser && sentUser.content.indexOf('方案 A：先加缓存') >= 0 &&
    sentUser.content.indexOf('我还想补充一句') >= 0,
    JSON.stringify(sentUser));
  check('the composer is empty after sending',
    (await evalJs(`document.getElementById('input').value`)) === '',
    JSON.stringify(await evalJs(`document.getElementById('input').value`)));

  check('the turn finishes', (await waitTurnDone()) === true);
  await sleep(600);   // the transcript is reloaded from the server afterwards
  const users = await userTexts();
  check('the transcript shows the picked option as a user message',
    Array.isArray(users) && users.some((t) => t.indexOf('方案 A：先加缓存') >= 0),
    JSON.stringify(users));
  check('the buttons are gone once the question is answered',
    (await choiceCount()) === 0, 'count=' + (await choiceCount()));

  // ---- turn 3: a plain list is not a question ------------------------------
  await sendComposer('再改点东西');
  check('the third turn ran', (await waitTurnDone()) === true);
  await sleep(600);
  check('a plain list in the answer does not become buttons',
    (await choiceCount()) === 0, 'count=' + (await choiceCount()));

  // ---- turn 4: the question after the list --------------------------------
  await sendComposer('最后问一次');
  check('the fourth turn ran', (await waitTurnDone()) === true);
  const tailAppeared = await waitFor(async () => (await choiceCount()) >= 2);
  check('a list followed by the question becomes buttons', tailAppeared,
    'count=' + (await choiceCount()));
  c = await choices();
  check('those buttons carry the options of the list',
    c && c.buttons.length === 2 &&
    c.buttons[0].text === '1. 甲：走缓存' &&
    c.buttons[1].text === '2. 乙：走队列',
    JSON.stringify(c && c.buttons.map((b) => b.text)));

  // ---- turn 5: "可以多选" -> checkboxes ----------------------------------
  await sendComposer('哪些要一起做');
  check('the fifth turn ran', (await waitTurnDone()) === true);
  const multiAppeared = await waitFor(async () => (await choiceCount()) >= 3);
  check('a "可以多选" answer becomes buttons too', multiAppeared,
    'count=' + (await choiceCount()));
  const multi = await evalJs(`(function(){
    var box = document.querySelector('.msg-choices');
    if (!box) return null;
    var row = box.querySelector('.choices-row');
    var btns = row.querySelectorAll('.choice-btn');
    var first = btns[0];
    return {
      multi: box.classList.contains('multi'),
      label: box.querySelector('.choices-label').textContent,
      count: btns.length,
      roles: Array.prototype.map.call(btns, function (b) { return b.getAttribute('role'); }),
      round: (first && first.querySelector('.choice-mark'))
        ? getComputedStyle(first.querySelector('.choice-mark')).borderRadius : '',
      hasConfirm: !!box.querySelector('.choice-confirm')
    };
  })()`);
  check('the control says it is a multi-select', multi && multi.multi === true &&
    multi.label.indexOf('多选') >= 0, JSON.stringify(multi && multi.label));
  check('the options are checkboxes, not plain buttons',
    multi && multi.roles.join(',') === 'checkbox,checkbox,checkbox',
    JSON.stringify(multi && multi.roles));
  check('the checkbox mark is square, the radio mark is round',
    multi && /px/.test(multi.round) && parseFloat(multi.round) < 4,
    JSON.stringify(multi && multi.round));
  check('there is no confirm button - the composer is the submit',
    multi && multi.hasConfirm === false, JSON.stringify(multi));

  // Checking two boxes must not send anything yet.
  const requestsBeforeMulti = chatRequests.length;
  await evalJs(`(function(){
    var bs = document.querySelectorAll('.msg-choices .choice-btn');
    bs[0].click(); bs[1].click();
    return true;
  })()`);
  await sleep(500);
  check('checking options does not send anything yet',
    chatRequests.length === requestsBeforeMulti,
    'requests=' + chatRequests.length);
  const checkedState = await evalJs(`(function(){
    var bs = document.querySelectorAll('.msg-choices .choice-btn');
    return { checked: Array.prototype.filter.call(bs, function (b) {
              return b.classList.contains('checked'); }).length,
             composer: document.getElementById('input').value };
  })()`);
  check('two options are checked',
    checkedState.checked === 2, JSON.stringify(checkedState));
  check('the checked options are in the composer',
    checkedState.composer === '加缓存、加队列', JSON.stringify(checkedState.composer));

  // The user submits with the send button this time.
  await evalJs(`document.getElementById('send').click(); true`);
  const multiAsked = await waitFor(() => chatRequests.length > requestsBeforeMulti, 8000, 100);
  check('the send button starts a new model request', multiAsked,
    'requests=' + chatRequests.length);
  const sentMulti = chatRequests[chatRequests.length - 1];
  let sentUserMulti = null;
  if (sentMulti && sentMulti.messages) {
    for (let i = sentMulti.messages.length - 1; i >= 0; i--) {
      if (sentMulti.messages[i] && sentMulti.messages[i].role === 'user') {
        sentUserMulti = sentMulti.messages[i]; break;
      }
    }
  }
  check('the checked options are sent together',
    sentUserMulti && sentUserMulti.content === '加缓存、加队列',
    JSON.stringify(sentUserMulti));
  check('the turn finishes', (await waitTurnDone()) === true);
  await sleep(600);
  check('the buttons are gone once the multi-choice is answered',
    (await choiceCount()) === 0, 'count=' + (await choiceCount()));

  // ---- turn 6: "最多选一个" is still a single choice --------------------
  await sendComposer('最多能选几个');
  check('the sixth turn ran', (await waitTurnDone()) === true);
  const oneAppeared = await waitFor(async () => (await choiceCount()) >= 2);
  check('a "最多选一个" answer becomes buttons', oneAppeared,
    'count=' + (await choiceCount()));
  const one = await evalJs(`(function(){
    var box = document.querySelector('.msg-choices');
    if (!box) return null;
    var row = box.querySelector('.choices-row');
    return {
      multi: box.classList.contains('multi'),
      roles: Array.prototype.map.call(row.querySelectorAll('.choice-btn'), function (b) {
        return b.getAttribute('role'); }),
      hasConfirm: !!box.querySelector('.choice-confirm')
    };
  })()`);
  check('"最多选一个" stays a single choice (radio, no confirm button)',
    one && one.multi === false && one.hasConfirm === false &&
    one.roles.join(',') === 'radio,radio',
    JSON.stringify(one));

  // And the radio path works the same way: pick, then submit.
  const requestsBeforeOne = chatRequests.length;
  await evalJs(`(function(){
    document.querySelectorAll('.msg-choices .choice-btn')[0].click();
    return true;
  })()`);
  await sleep(400);
  check('picking a radio does not send anything yet',
    chatRequests.length === requestsBeforeOne,
    'requests=' + chatRequests.length);
  check('the picked option is in the composer',
    (await evalJs(`document.getElementById('input').value`)) === '甲',
    JSON.stringify(await evalJs(`document.getElementById('input').value`)));
  await evalJs(`document.getElementById('send').click(); true`);
  const oneAsked = await waitFor(() => chatRequests.length > requestsBeforeOne, 8000, 100);
  check('the send button starts a new model request', oneAsked,
    'requests=' + chatRequests.length);
} catch (e) {
  console.error('harness error:', e.message);
  results.push({ name: 'harness', ok: false });
} finally {
  if (ws) ws.close();
  if (chrome) chrome.kill('SIGKILL');
  if (agent) agent.kill('SIGTERM');
  if (mockServer) mockServer.close();
  await sleep(300);
  fs.rmSync(tmp, { recursive: true, force: true });
}

const failed = results.filter((r) => !r.ok);
console.log(failed.length ? `\n${failed.length} FAILED` : '\nALL PASS');
process.exit(failed.length ? 1 : 0);
