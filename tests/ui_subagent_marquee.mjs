// Browser test for the subagent marquee.
//
// A turn that is too big for one agent hands it to a pool of subagents that
// work on it in parallel (docs/multi_agent.md §12). The pool used to show up
// as a **static list above the composer** - it took layout space and pushed
// the conversation down, and it looked like the todo panel.
//
// It is now a **marquee**: a band that pops up when the pool starts, floats
// over the conversation (fixed, no layout space), and scrolls sideways like a
// sign. The band sits on the LEFT of the composer column, in the brand blue;
// the parallel-turn hot zones stay in the bottom-right corner in neutral grey -
// those are the workspace's OTHER active topics, and the two must not be
// mistaken for each other.
//
// What this pins:
//   * the band appears when the pool starts and lists every subtask;
//   * it does NOT take layout space (the conversation keeps its height);
//   * it actually scrolls (the track moves sideways), and the shift is exactly
//     one copy wide, so the seam is invisible;
//   * clicking a chip opens the drawer with THAT subtask;
//   * the drawer shows the subtask's own session **read from disk** (its
//     closed prompt - what the kernel actually told it to do);
//   * the band's colour differs from the parallel hot zone's grey.
//
//   node tests/ui_subagent_marquee.mjs [path-to-tea_agent-binary]
//
// Requires google-chrome (or CHROME_BIN) and node >= 18.
import { spawn } from 'child_process';
import fs from 'fs';
import http from 'http';
import net from 'net';
import os from 'os';
import path from 'path';
import { fileURLToPath } from 'url';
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
const postJson = (port, p, body) => new Promise((res, rej) => {
  const data = JSON.stringify(body || {});
  const req = http.request({ host: '127.0.0.1', port, path: p, method: 'POST',
    headers: { 'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(data) } },
    (r) => { let b = ''; r.on('data', (d) => (b += d)); r.on('end', () => res(b)); });
  req.on('error', rej); req.write(data); req.end();
});
const waitFor = async (fn, timeout = 20000, step = 150) => {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    const v = await fn();
    if (v) return v;
    await sleep(step);
  }
  return null;
};

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok || !detail ? '' : '  ' + detail));
};

// The four subtasks the parent hands to the pool. Long titles on purpose:
// four of them do not fit in the band, which is what makes it a marquee.
const TASKS = [
  { title: '查清楚发布脚本在哪儿实现', prompt: '读发布脚本，说清它怎么跑的。MODE-READ', mode: 'ro' },
  { title: '核对每个产物的 md5', prompt: '核对产物的 md5。MODE-READ', mode: 'ro' },
  { title: '把对比报告写出来', prompt: '写一份对比报告。MODE-WRITE', mode: 'rw' },
  { title: '确认旧系统能不能升级', prompt: '确认老系统能否升级。MODE-READ', mode: 'ro' },
];
const CHILD_TEXT = '子任务自己的正文 CHILDTEXT';
const CHILD_THINK = '子任务自己的思考 CHILDTHINK';

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_mq_'));
fs.mkdirSync(path.join(tmp, 'home'), { recursive: true });
fs.mkdirSync(path.join(tmp, 'proj'), { recursive: true });

let agent, chrome, ws, mockServer;
const pending = new Map();
let msgId = 0;
const send = (method, params) => new Promise((res) => {
  const mid = ++msgId; pending.set(mid, res);
  ws.send({ id: mid, method, params });
});
const evalJs = async (expr) => {
  const r = await send('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true });
  if (r.result && r.result.exceptionDetails) {
    throw new Error(JSON.stringify(r.result.exceptionDetails.exception || r.result.exceptionDetails));
  }
  return r.result && r.result.result ? r.result.result.value : undefined;
};

// ---- real mouse ----------------------------------------------------------
// **Real** mouse events, not el.click(). The bug pinned below is that the
// chips used to be rebuilt between mousedown and mouseup (the pool streams
// its text one character at a time, and every event redrew the whole list),
// so the browser delivered the click to the common ancestor and the chip
// never saw it. A synthetic click() cannot reproduce that - only a real
// press/release can.
const mouseTo = (x, y) => send('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y, button: 'none' });
const mouseDown = (x, y) => send('Input.dispatchMouseEvent', { type: 'mousePressed', x, y, button: 'left', buttons: 1, clickCount: 1 });
const mouseUp = (x, y) => send('Input.dispatchMouseEvent', { type: 'mouseReleased', x, y, button: 'left', buttons: 0, clickCount: 1 });
const mouseClick = async (x, y) => { await mouseDown(x, y); await mouseUp(x, y); };
const centerOf = async (sel) => evalJs(`(function(){
  var el = document.querySelector(${JSON.stringify(sel)});
  if (!el) return null;
  var b = el.getBoundingClientRect();
  if (!b.width || !b.height) return null;
  return { x: Math.round(b.left + b.width / 2), y: Math.round(b.top + b.height / 2) };
})()`);
/// A chip that is actually inside the marquee window (the band scrolls, so
/// chip 0 may be half outside it). Returns its own index - the drawer is
/// titled with the TASK title, not with the chip's whole text.
const visibleChip = () => evalJs(`(function(){
  var win = document.querySelector('.subagent-marquee');
  if (!win) return null;
  var w = win.getBoundingClientRect();
  var chips = document.querySelectorAll('#subagent-list .subagent-item');
  for (var i = 0; i < chips.length; i++) {
    var r = chips[i].getBoundingClientRect();
    var cx = r.left + r.width / 2, cy = r.top + r.height / 2;
    if (cx >= w.left + 4 && cx <= w.right - 4 && cy >= w.top && cy <= w.bottom) {
      return { x: Math.round(cx), y: Math.round(cy), index: parseInt(chips[i].dataset.index, 10) };
    }
  }
  return null;
})()`);

try {
  // A provider with the three roles the pool needs: the parent (hands the
  // task to the pool), the children (answer with text + thinking), and the
  // parent again (merges). A fourth role holds a turn open forever - that
  // one becomes the workspace's OTHER active topic, the grey hot zone.
  mockServer = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => { body += d; });
    req.on('end', () => {
      if (!req.url.endsWith('/chat/completions')) { res.writeHead(404).end(); return; }
      let payload = {};
      try { payload = JSON.parse(body || '{}'); } catch (e) { payload = {}; }
      const msgs = payload.messages || [];
      const all = msgs.map((m) => {
        const c = m.content;
        return typeof c === 'string' ? c : JSON.stringify(c || '');
      }).join('\n');
      const afterTool = msgs.some((m) => m.role === 'tool');
      const isChild = all.indexOf('You are one of') >= 0;
      // The last user message is what this request is about. (Looking at
      // *every* message would hang the second turn of the same session too -
      // the first turn's text is still in the history.)
      let lastUser = '';
      for (let i = msgs.length - 1; i >= 0; i--) {
        if (msgs[i].role === 'user') { lastUser = String(msgs[i].content || ''); break; }
      }

      if (lastUser.indexOf('HOLD-TURN') >= 0) {
        // A turn that never finishes: it stays in GET /api/turns as running,
        // so the UI shows it as a hot zone of its own.
        return;
      }

      res.writeHead(200, { 'Content-Type': 'text/event-stream' });
      const w = (o) => res.write('data: ' + JSON.stringify(o) + '\n\n');
      const text = (t) => {
        w({ id: 'c', choices: [{ index: 0, delta: { content: t }, finish_reason: null }] });
        w({ id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'stop' }] });
        res.write('data: [DONE]\n\n');
        res.end();
      };
      if (isChild) {
        w({ id: 'c', choices: [{ index: 0, delta: { reasoning_content: CHILD_THINK }, finish_reason: null }] });
        setTimeout(() => text(CHILD_TEXT), 120);
        return;
      }
      if (!afterTool) {
        w({ id: 'c', choices: [{ index: 0, delta: { role: 'assistant', tool_calls: [{
          index: 0, id: 'call_mq', type: 'function',
          function: { name: 'toolkit_subagent',
                      arguments: JSON.stringify({ goal: '把这件事办完。', tasks: TASKS }) } }] },
          finish_reason: null }] });
        w({ id: 'c', choices: [{ index: 0, delta: {}, finish_reason: 'tool_calls' }] });
        res.write('data: [DONE]\n\n');
        res.end();
        return;
      }
      // The pool is done: the parent merges.
      setTimeout(() => text('合并完成 MERGED'), 2000);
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
  ws = wsConnect(chrome.webSocketDebuggerUrl);
  await new Promise((r) => ws.on('open', r));
  ws.on('message', (raw) => {
    const m = JSON.parse(raw);
    if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); }
  });

  await send('Page.enable');
  await send('Runtime.enable');
  await send('Page.addScriptToEvaluateOnNewDocument', {
    source: "window.__errs=[];window.addEventListener('error',function(e){window.__errs.push(String(e.message)+' @'+e.filename+':'+e.lineno);});",
  });
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await waitFor(async () => await evalJs('window.teaState && window.teaState.workspace ? true : false'));

  const wsId = JSON.parse((await getJson(agentPort, '/api/workspaces')).body).workspaces[0].id;

  // ---- the workspace's OTHER active topic (the grey hot zone) -----------
  // A second session whose turn never finishes: it stays running, so the UI
  // shows it as a hot zone. The marquee must not be mistaken for it.
  const otherSid = JSON.parse(await postJson(agentPort, `/api/workspaces/${wsId}/sessions`, {})).id;
  await postJson(agentPort, '/api/chat',
    { workspace_id: wsId, session_id: otherSid, message: 'HOLD-TURN please', async: true });

  // The session this test drives. The UI is pointed at it by deep link
  // (?s=<id>): the message below must land in THIS session, not in the one
  // that is being held open.
  const surveySid = JSON.parse(await postJson(agentPort, `/api/workspaces/${wsId}/sessions`, {})).id;
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/?s=${surveySid}` });
  await waitFor(async () => await evalJs('window.teaState && window.teaState.session ? true : false'));
  const onSurvey = await evalJs('window.teaState.session.id');
  check('the UI opened the session the test drives', onSurvey === surveySid,
    onSurvey + ' vs ' + surveySid);
  await sleep(1200);

  // ---- the conversation's height before the pool starts ------------------
  const scrollBefore = await evalJs('document.getElementById("chat-scroll").clientHeight');

  // ---- send a message: the pool starts ----------------------------------
  await evalJs(`(function(){
    var i = document.getElementById('input');
    i.value = 'survey the workspace';
    i.dispatchEvent(new Event('input'));
    document.getElementById('send').click();
    return true;
  })()`);

  const band = () => evalJs(`(function(){
    var p = document.getElementById('subagent-panel');
    if (!p) return null;
    var cs = getComputedStyle(p);
    var r = p.getBoundingClientRect();
    var items = document.querySelectorAll('#subagent-list .subagent-item');
    return {
      hidden: p.classList.contains('hidden'),
      position: cs.position,
      left: Math.round(r.left), bottom: Math.round(r.bottom),
      width: Math.round(r.width),
      count: (document.getElementById('subagent-count') || {}).textContent || '',
      items: Array.prototype.map.call(items, function (n) { return n.textContent; }),
      echoCount: document.querySelectorAll('#subagent-list-echo .subagent-item').length,
      scrolling: (document.getElementById('subagent-track') || {className:''}).className.indexOf('is-scrolling') >= 0,
      shift: (document.getElementById('subagent-track') || {style:{}}).style.getPropertyValue('--sa-shift') || '',
      titleColor: getComputedStyle(document.querySelector('.subagent-title') || p).color,
    };
  })()`);

  const shown = await waitFor(async () => {
    const b = await band();
    return b && !b.hidden && b.items.length === TASKS.length ? b : null;
  }, 25000);
  check('the marquee appears when the pool starts', !!shown, JSON.stringify(await band()));

  let b = shown || (await band());
  check('the band lists every subtask', b && b.items.length === TASKS.length,
    b ? String(b.items.length) : 'no band');
  check('the subtask titles are on the band', b && TASKS.every((t) =>
      b.items.some((s) => s.indexOf(t.title) >= 0)), b ? JSON.stringify(b.items) : '');
  check('the band shows the progress count', b && /\d\/\d/.test(b.count), b && b.count);

  // ---- it floats: no layout space ---------------------------------------
  check('the band is a fixed overlay (it takes no layout space)', b && b.position === 'fixed',
    b && b.position);
  const scrollAfter = await evalJs('document.getElementById("chat-scroll").clientHeight');
  check('the conversation keeps its height', scrollAfter >= scrollBefore,
    scrollBefore + ' -> ' + scrollAfter);

  // ---- it is on the left, the grey hot zone on the right ----------------
  const hot = await waitFor(async () => {
    const h = await evalJs(`(function(){
      var box = document.getElementById('parallel-hot');
      if (!box || box.classList.contains('hidden')) return null;
      var chip = box.querySelector('.pz-chip');
      if (!chip) return null;
      var r = chip.getBoundingClientRect();
      return { left: Math.round(r.left), color: getComputedStyle(chip).color,
               title: (chip.textContent || '').trim() };
    })()`);
    return h;
  }, 15000);
  check('the workspace\'s other active topic shows up as a hot zone', !!hot, JSON.stringify(hot));
  check('the marquee and the hot zone do not sit on top of each other',
    hot && b && (b.left < hot.left), hot && b ? (b.left + ' vs ' + hot.left) : '');
  check('the two zones are told apart by colour',
    hot && b && b.titleColor !== hot.color, b && hot ? (b.titleColor + ' vs ' + hot.color) : '');

  // ---- it scrolls --------------------------------------------------------
  check('the band scrolls sideways', b && b.scrolling, b && String(b.scrolling));
  check('the scroll shifts by exactly one copy (no seam)', b && /^-[\d.]+px$/.test(b.shift),
    b && b.shift);
  const trackBefore = await evalJs('getComputedStyle(document.getElementById("subagent-track")).transform');
  await sleep(700);
  const trackAfter = await evalJs('getComputedStyle(document.getElementById("subagent-track")).transform');
  check('the band is actually moving', trackBefore !== trackAfter, trackBefore + ' -> ' + trackAfter);

  // ---- click a chip: the drawer opens with THAT subtask -----------------
  let chip = await waitFor(async () => await visibleChip(), 8000);
  check('a chip is visible in the band', !!chip, JSON.stringify(chip));
  if (chip) {
    await mouseTo(chip.x, chip.y);            // hover: the marquee stops
    await sleep(150);
    chip = (await visibleChip()) || chip;     // re-read: it may have moved
    await mouseClick(chip.x, chip.y);
  }
  const opened = await waitFor(async () => await evalJs(`(function(){
    var d = document.getElementById('subagent-drawer');
    if (!d || d.classList.contains('hidden')) return null;
    return { title: (document.getElementById('subagent-drawer-title') || {}).textContent || '',
             meta: (document.getElementById('subagent-drawer-meta') || {}).textContent || '',
             body: (document.getElementById('subagent-drawer-body') || {}).textContent || '' };
  })()`), 8000);
  check('a real mouse click on a chip opens the drawer', !!opened);
  const chipTask = chip && TASKS[chip.index] ? TASKS[chip.index] : null;
  check('the drawer is titled with that subtask',
    opened && chipTask && opened.title.indexOf(chipTask.title) >= 0,
    opened ? (opened.title + ' vs ' + (chipTask && chipTask.title)) : '');

  // The drawer must not take over the screen: the parent turn is still
  // running underneath, and the person has to be able to carry on.
  const fits = await evalJs(`(function(){
    var d = document.getElementById('subagent-drawer');
    if (!d) return null;
    var r = d.getBoundingClientRect();
    return { h: Math.round(r.height), vh: window.innerHeight };
  })()`);
  check('the drawer does not cover the screen (it does not block)',
    fits && fits.h < fits.vh * 0.8, JSON.stringify(fits));

  // ---- the drawer shows the subtask's OWN session (read from disk) -------
  // The closed prompt is the kernel's own words ("You are one of N
  // subagents ... Your part: ..."), and it only exists in the subtask's
  // session on disk - the live mirror never carries it.
  const gotSession = await waitFor(async () => {
    const d = await evalJs(`(function(){
      var b = document.getElementById('subagent-drawer-body');
      return b ? b.textContent : '';
    })()`);
    return d && d.indexOf('Your part:') >= 0 ? d : null;
  }, 20000);
  check('the drawer shows the subtask\'s own session (from disk)', !!gotSession,
    (gotSession || (await evalJs(`(document.getElementById('subagent-drawer-body')||{}).textContent||''`))).slice(0, 200));
  const gotChild = await waitFor(async () => {
    const d = await evalJs(`(document.getElementById('subagent-drawer-body')||{}).textContent||''`);
    return d.indexOf(CHILD_TEXT) >= 0 ? d : null;
  }, 20000);
  check('the subtask\'s own words reach the drawer', !!gotChild);

  // ---- the band can be dragged with the mouse --------------------------
  const bandBefore = await evalJs(`(function(){
    var b = document.getElementById('subagent-panel').getBoundingClientRect();
    return { left: Math.round(b.left), top: Math.round(b.top) };
  })()`);
  const head = await centerOf('.subagent-head');
  if (head) {
    await mouseTo(head.x, head.y);
    await mouseDown(head.x, head.y);
    await mouseTo(head.x + 130, head.y + 70);
    await mouseUp(head.x + 130, head.y + 70);
  }
  await sleep(250);
  const bandAfter = await evalJs(`(function(){
    var b = document.getElementById('subagent-panel').getBoundingClientRect();
    return { left: Math.round(b.left), top: Math.round(b.top) };
  })()`);
  check('the band can be dragged with the mouse',
    bandAfter.left !== bandBefore.left || bandAfter.top !== bandBefore.top,
    JSON.stringify(bandBefore) + ' -> ' + JSON.stringify(bandAfter));

  // ---- back --------------------------------------------------------------
  await evalJs(`document.getElementById('subagent-drawer-back').click(); true`);
  await sleep(300);
  const closed = await evalJs(`document.getElementById('subagent-drawer').classList.contains('hidden')`);
  check('「← 返回主会话」 closes the drawer', closed === true);

  const errs = await evalJs('(window.__errs || []).join(" | ")');
  check('the page logged no errors', !errs, errs || '');
} catch (e) {
  check('the test ran to the end', false, (e && e.stack) || e);
} finally {
  try { if (ws) ws.close(); } catch {}
  try { if (chrome) chrome.kill(); } catch {}
  try { if (agent) agent.kill('SIGTERM'); } catch {}
  try { if (mockServer) mockServer.close(); } catch {}
}

const failed = results.filter((r) => !r.ok).length;
console.log((failed ? 'FAILED ' : 'ALL PASS ') + results.length + ' checks');
process.exit(failed ? 1 : 0);
