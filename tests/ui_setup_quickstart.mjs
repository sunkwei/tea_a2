// Browser test for the first-run quick setup ("选提供商，粘贴 key，点确定").
//
// The contract pinned here:
//   * a fresh install (no provider.yaml) opens the upload gate, and that gate
//     offers the quick channel: a provider select filled from
//     GET /api/config/quickstart (DeepSeek, MiniMax, Xiaomi MiMo, Aliyun
//     Bailian, Tencent Hunyuan, opencode Go, opencode Zen, Ollama Cloud, ...), a password field
//     for the key, and a "确定" button, with the cursor already in the key field;
//   * picking another provider changes the hint and the key placeholder, so the
//     dialog says which key shape it wants and where the key comes from;
//   * the full-upload path (drop zone + paste box) is still there;
//   * an empty key is refused in place and nothing is written;
//   * a key the provider rejects pops an error in the dialog, nothing is
//     written, and the dialog stays open so another provider or another key
//     can be tried;
//   * a key the provider accepts writes provider.yaml from the models the
//     provider listed (DeepSeek, deepseek-flash first) and the page reloads
//     into a working, configured UI: the gate is gone, the status pill says
//     已连接, the model chip shows the model;
//   * the same dialog with Xiaomi MiMo: a Token Plan key (tp-...) gets the
//     plan console link and defaults to mimo-v2.6-flash.
//
// The key check happens server-side against {api_url}/models, and a browser
// test must not call the real provider: the test points the request at a
// local mock by intercepting the page's own POST (CDP Fetch.requestPaused) and
// adding `api_url` to the JSON body - the UI itself never sends one.
//
//   node tests/ui_setup_quickstart.mjs [path-to-tea_agent-binary]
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
const KEY = 'sk-good-ui-quickstart-' + Date.now();
const MIMO_KEY = 'tp-good-ui-mimo-' + Date.now();

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const results = [];
const check = (name, ok, detail) => {
  results.push({ name, ok });
  console.log((ok ? 'PASS ' : 'FAIL ') + name + (ok || !detail ? '' : '  ' + detail));
};

// ---- the mock provider: GET {api_url}/models -------------------------------
// A key containing "good" is accepted; anything else is a 401 (the "key was
// rejected" path the dialog has to show).
const MOCK_MODELS = {
  object: 'list',
  data: [
    { id: 'mock-base', object: 'model', context_length: 32000,
      supported_parameters: ['tools'] },
    { id: 'deepseek-flash', object: 'model', context_length: 128000,
      max_completion_tokens: 8192, supported_parameters: ['tools', 'reasoning'] },
    { id: 'deepseek-chat', object: 'model', context_length: 128000 },
    { id: 'MiniMax-M3.1-Flash', object: 'model' },
    { id: 'mimo-v2.6-flash', object: 'model' },
    { id: 'mimo-v2.6-pro', object: 'model' },
  ],
};
const mock = http.createServer((req, res) => {
  const auth = String(req.headers.authorization || '');
  if ((req.url || '').endsWith('/models')) {
    const ok = auth.startsWith('Bearer ') && auth.indexOf('good') >= 0;
    res.writeHead(ok ? 200 : 401, { 'Content-Type': 'application/json' });
    res.end(JSON.stringify(ok ? MOCK_MODELS : { error: { message: 'invalid api key' } }));
    return;
  }
  res.writeHead(404, { 'Content-Type': 'application/json' });
  res.end('{}');
});
await new Promise((r) => mock.listen(0, '127.0.0.1', r));
const MOCK_URL = `http://127.0.0.1:${mock.address().port}/v1`;

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'tea_quickstart_ui_'));
const home = path.join(tmp, 'home');
const proj = path.join(tmp, 'proj');
fs.mkdirSync(home, { recursive: true });
fs.mkdirSync(proj, { recursive: true });
const configPath = path.join(home, 'provider.yaml');

let agent, chrome, ws;
try {
  const agentPort = await freePort();
  agent = spawn(BIN, ['--tea-home', home, '--port', String(agentPort), '--no-console',
    '--log-file', path.join(home, 'logs', 'tea_agent.log'),
    '--workspace', proj], { stdio: 'ignore' });

  for (let i = 0; i < 100; i++) {
    try { if ((await getJson(agentPort, '/api/health')).status === 200) break; } catch {}
    await sleep(150);
  }

  chrome = await acquireBrowser(tmp, 'chrome', { windowSize: '1100,1000' });

  const target = { webSocketDebuggerUrl: chrome.webSocketDebuggerUrl };
  if (!target) throw new Error('no chrome page target');

  ws = wsConnect(target.webSocketDebuggerUrl);
  await new Promise((r) => ws.on('open', r));
  let id = 0;
  const pending = new Map();
  const send = (method, params) => new Promise((res) => {
    const mid = ++id; pending.set(mid, res);
    ws.send({ id: mid, method, params });
  });
  ws.on('message', (raw) => {
    const msg = JSON.parse(raw);
    if (msg.id && pending.has(msg.id)) { pending.get(msg.id)(msg); pending.delete(msg.id); return; }
    // Point the page's quickstart POST at the local mock: add `api_url` to the
    // JSON body (the UI does not send one). Everything else passes through.
    if (msg.method === 'Fetch.requestPaused') {
      const p = msg.params || {};
      const req = p.request || {};
      if (req.method === 'POST' && typeof req.postData === 'string') {
        let body = {};
        try { body = JSON.parse(req.postData); } catch {}
        body.api_url = MOCK_URL;
        send('Fetch.continueRequest', {
          requestId: p.requestId,
          postData: Buffer.from(JSON.stringify(body), 'utf8').toString('base64'),
        });
      } else {
        send('Fetch.continueRequest', { requestId: p.requestId });
      }
    }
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
  await send('Fetch.enable', {
    patterns: [{ urlPattern: '*api/config/quickstart*', requestStage: 'Request' }],
  });
  await send('Page.navigate', { url: `http://127.0.0.1:${agentPort}/` });
  await sleep(1800);

  // The config dialog is opened from 设置 (there is no wall over the app).
  await evalJs(`(function(){
    var b = Array.prototype.filter.call(document.querySelectorAll('.nav-row'),
      function (x) { return x.dataset.view === 'settings'; })[0];
    if (b) b.click();
    return true;
  })()`);
  await sleep(700);
  await evalJs(`document.getElementById('setup-config').click(); true`);
  await sleep(900);

  const gate = await evalJs(`(function(){
    var d = document.getElementById('dialog');
    var sel = document.getElementById('setup-provider');
    var key = document.getElementById('setup-key');
    var btn = document.getElementById('setup-quick-apply');
    return {
      open: !document.getElementById('overlay').classList.contains('hidden'),
      text: d.textContent,
      hasSelect: !!sel,
      options: sel ? Array.prototype.map.call(sel.options, function (o) { return o.textContent; }) : [],
      optionIds: sel ? Array.prototype.map.call(sel.options, function (o) { return o.value; }) : [],
      hasKey: !!key,
      keyType: key ? key.type : '',
      keyPlaceholder: key ? key.placeholder : '',
      hasQuickBtn: !!btn,
      quickBtnText: btn ? btn.textContent : '',
      hint: (document.getElementById('setup-quick-hint') || {}).textContent || '',
      focused: document.activeElement ? document.activeElement.id : '',
      hasDropZone: !!document.querySelector('#dialog .setup-drop'),
      hasPasteBox: !!document.getElementById('setup-yaml')
    };
  })()`);
  check('the config dialog opens from the settings page', gate && gate.open === true, JSON.stringify(gate));
  check('the gate still asks for provider.yaml', gate && gate.text.indexOf('provider.yaml') >= 0,
    JSON.stringify(gate && gate.text.slice(0, 80)));
  check('the quick channel is offered', gate && gate.text.indexOf('快捷开始：选提供商，粘贴 API key') >= 0,
    JSON.stringify(gate && gate.text.slice(0, 220)));
  check('the provider select is filled from the server list',
    gate && (gate.options || []).length >= 7, JSON.stringify(gate && gate.options));
  const names = (gate && gate.options || []).join('|');
  const ids = (gate && gate.optionIds || []).join('|');
  check('the well-known providers are all listed',
    ['deepseek', 'minimax', 'mimo', 'aliyun', 'tencent', 'opencode', 'opencode-zen', 'baidu',
     'ollama']
      .every((x) => ids.split('|').indexOf(x) >= 0), ids);
  check('the list names DeepSeek, MiniMax, MiMo, Bailian, Hunyuan, opencode and Ollama Cloud',
    names.indexOf('DeepSeek') >= 0 && names.indexOf('MiniMax') >= 0
      && names.indexOf('MiMo') >= 0 && names.indexOf('百炼') >= 0
      && names.indexOf('混元') >= 0 && names.indexOf('opencode Go') >= 0
      && names.indexOf('opencode Zen') >= 0 && names.indexOf('千帆') >= 0
      && names.indexOf('Ollama Cloud') >= 0, names);
  check('the default choice is DeepSeek and its hint says so',
    gate && gate.hint.indexOf('DeepSeek') >= 0 && gate.keyPlaceholder.indexOf('sk-') === 0,
    JSON.stringify(gate && [gate.hint, gate.keyPlaceholder]));
  check('the hint says the key is checked first',
    gate && gate.hint.indexOf('校验') >= 0 && gate.hint.indexOf('模型') >= 0,
    JSON.stringify(gate && gate.hint));
  check('the key field is a password field',
    gate && gate.hasKey === true && gate.keyType === 'password',
    JSON.stringify(gate && gate.keyType));
  check('there is a confirm button', gate && gate.hasQuickBtn === true
    && gate.quickBtnText.indexOf('确定') >= 0, JSON.stringify(gate && gate.quickBtnText));
  check('the cursor starts in the key field (fastest path)',
    gate && gate.focused === 'setup-key', JSON.stringify(gate && gate.focused));
  check('the full upload path is still available',
    gate && gate.hasDropZone === true && gate.hasPasteBox === true, JSON.stringify(gate));

  // Picking another provider says what it wants: MiniMax takes an M Plan key
  // (sk-cp-...) and the hint points at its console.
  const switched = await evalJs(`(function(){
    var sel = document.getElementById('setup-provider');
    sel.value = 'minimax';
    sel.dispatchEvent(new Event('change'));
    var key = document.getElementById('setup-key');
    var hint = document.getElementById('setup-quick-hint');
    return { hint: hint ? hint.textContent : '', placeholder: key ? key.placeholder : '' };
  })()`);
  check('picking MiniMax explains its key',
    switched && switched.hint.indexOf('MiniMax') >= 0, JSON.stringify(switched));
  check('the key placeholder follows the provider',
    switched && switched.placeholder.indexOf('sk-cp-') === 0, JSON.stringify(switched));
  // Xiaomi MiMo takes a pay-as-you-go key (sk-...) or a Token Plan key (tp-...).
  const mimo = await evalJs(`(function(){
    var sel = document.getElementById('setup-provider');
    sel.value = 'mimo';
    sel.dispatchEvent(new Event('change'));
    var key = document.getElementById('setup-key');
    var hint = document.getElementById('setup-quick-hint');
    return { hint: hint ? hint.textContent : '', placeholder: key ? key.placeholder : '' };
  })()`);
  check('picking MiMo explains its two key shapes',
    mimo && mimo.hint.indexOf('MiMo') >= 0, JSON.stringify(mimo));
  check('the MiMo placeholder names both key shapes',
    mimo && mimo.placeholder.indexOf('sk-') >= 0 && mimo.placeholder.indexOf('tp-') >= 0,
    JSON.stringify(mimo));
  await evalJs(`(function(){
    var sel = document.getElementById('setup-provider');
    sel.value = 'deepseek';
    sel.dispatchEvent(new Event('change'));
    return true;
  })()`);
  const back = await evalJs(`(function(){
    var key = document.getElementById('setup-key');
    var hint = document.getElementById('setup-quick-hint');
    return { hint: hint ? hint.textContent : '', placeholder: key ? key.placeholder : '' };
  })()`);
  check('switching back restores the DeepSeek hint',
    back && back.hint.indexOf('DeepSeek') >= 0 && back.placeholder.indexOf('sk-') === 0,
    JSON.stringify(back));

  // An empty key must be refused in place, without writing anything.
  await evalJs(`document.getElementById('setup-quick-apply').click(); true`);
  await sleep(500);
  const empty = await evalJs(`(function(){
    var e = document.getElementById('setup-error');
    return { open: !document.getElementById('overlay').classList.contains('hidden'),
             error: e ? e.textContent : '' };
  })()`);
  check('an empty key is refused in the dialog',
    empty && empty.open === true && empty.error.indexOf('API key') >= 0, JSON.stringify(empty));
  check('the refusal wrote no file', !fs.existsSync(configPath), configPath);

  // A key the provider rejects: the error is shown in the dialog and the
  // dialog stays open so the user can pick another provider or retype the key.
  await evalJs(`(function(){
    var k = document.getElementById('setup-key');
    k.value = 'sk-bad-key-0000';
    k.dispatchEvent(new Event('input'));
    document.getElementById('setup-quick-apply').click();
    return true;
  })()`);
  await sleep(1500);
  const bad = await evalJs(`(function(){
    var e = document.getElementById('setup-error');
    return { open: !document.getElementById('overlay').classList.contains('hidden'),
             error: e ? e.textContent : '',
             stillThere: !!document.getElementById('setup-key'),
             focused: document.activeElement ? document.activeElement.id : '' };
  })()`);
  check('a rejected key shows an error in the dialog',
    bad && bad.error.indexOf('配置失败') >= 0 && bad.error.indexOf('rejected') >= 0,
    JSON.stringify(bad));
  check('the dialog stays open for another try',
    bad && bad.open === true && bad.stillThere === true, JSON.stringify(bad));
  check('the key field gets the focus back', bad && bad.focused === 'setup-key',
    JSON.stringify(bad && bad.focused));
  check('a rejected key writes no file', !fs.existsSync(configPath), configPath);

  // Re-enter a good key and press Enter (the documented fast path).
  await evalJs(`(function(){
    var k = document.getElementById('setup-key');
    k.value = '${KEY}';
    k.dispatchEvent(new Event('input'));
    k.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true }));
    return true;
  })()`);
  await sleep(3500);

  check('provider.yaml was written', fs.existsSync(configPath), configPath);
  const text = fs.existsSync(configPath) ? fs.readFileSync(configPath, 'utf8') : '';
  check('the file carries the pasted key', text.indexOf(KEY) >= 0, text.slice(0, 200));
  check('the file points at the provider that was asked',
    text.indexOf(MOCK_URL) >= 0, text.slice(0, 300));
  // No default_model: key - the FIRST model in the list is the default.
  check('the first model in the file is deepseek-flash',
    text.indexOf('models:') >= 0
      && text.indexOf('deepseek-flash:') < text.indexOf('deepseek-chat:'), text.slice(-600));
  check('the model list came from the provider answer',
    text.indexOf('mock-base:') >= 0 && text.indexOf('max_context_tokens: 128000') >= 0,
    text.slice(-600));
  check('the file carries no default_model: key',
    !/^\s*default_model:/m.test(text), text.slice(0, 400));
  check('the file only declares the chosen provider',
    text.indexOf('deepseek:') >= 0 && text.indexOf('minimax:') < 0, text.slice(0, 200));

  const after = await evalJs(`({
    gate: !!document.querySelector('#dialog .setup'),
    overlay: !document.getElementById('overlay').classList.contains('hidden'),
    overlayClass: document.getElementById('overlay').className,
    dialogHtml: document.getElementById('dialog').innerHTML.slice(0, 300),
    status: document.getElementById('status-text').textContent,
    model: document.getElementById('model-chip-text').textContent,
    url: location.href
  })`);
  check('the page reloaded', after && after.url.indexOf(`:${agentPort}/`) >= 0,
    JSON.stringify(after && after.url));
  check('the setup gate is gone', after && after.gate === false,
    JSON.stringify(after && [after.gate, after.overlayClass, after.dialogHtml]));
  check('no dialog is left blocking the UI',
    after && after.overlay === false, JSON.stringify(after && [after.overlayClass, after.dialogHtml]));
  check('the status pill says 已连接', after && after.status.indexOf('已连接') >= 0,
    JSON.stringify(after && after.status));
  check('the model chip shows the quick-start model',
    after && after.model.indexOf('deepseek-flash') >= 0, JSON.stringify(after && after.model));

  const health = JSON.parse((await getJson(agentPort, '/api/health')).body);
  check('the server is configured',
    health.config_loaded === true && health.provider === 'deepseek'
      && health.model === 'deepseek-flash', JSON.stringify(health));

  // The same dialog, now with the MiMo channel: a Token Plan key (tp-...).
  await evalJs(`(function(){
    var b = Array.prototype.filter.call(document.querySelectorAll('.nav-row'),
      function (x) { return x.dataset.view === 'settings'; })[0];
    if (b) b.click();
    return true;
  })()`);
  await sleep(700);
  await evalJs(`document.getElementById('setup-config').click(); true`);
  await sleep(900);
  await evalJs(`(function(){
    var sel = document.getElementById('setup-provider');
    sel.value = 'mimo';
    sel.dispatchEvent(new Event('change'));
    var k = document.getElementById('setup-key');
    k.value = '${MIMO_KEY}';
    k.dispatchEvent(new Event('input'));
    k.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true }));
    return true;
  })()`);
  await sleep(3500);
  const mimoText = fs.existsSync(configPath) ? fs.readFileSync(configPath, 'utf8') : '';
  check('the MiMo key is in the file', mimoText.indexOf(MIMO_KEY) >= 0, mimoText.slice(0, 300));
  check('the MiMo default model is mimo-v2.6-flash',
    mimoText.indexOf('models:') >= 0
      && mimoText.indexOf('mimo-v2.6-flash:') < mimoText.indexOf('mimo-v2.6-pro:'),
    mimoText.slice(-600));
  check('a Token Plan key gets the plan console link',
    mimoText.indexOf('plan-manage') >= 0, mimoText.slice(-600));
  check('the MiMo reasoning is echoed back to the provider',
    mimoText.indexOf('reasoning_content: keep') >= 0, mimoText.slice(-600));
  const mimoHealth = JSON.parse((await getJson(agentPort, '/api/health')).body);
  check('the server is on MiMo now',
    mimoHealth.config_loaded === true && mimoHealth.provider === 'mimo'
      && mimoHealth.model === 'mimo-v2.6-flash', JSON.stringify(mimoHealth));

  // 更新 / 重置 provider 之后，浏览器里记着的「当前模型」可能已经不在新的模型列表里
  // （模型被删了，或者配置换成了别家）。顶栏「思考强度」和「角色」之间那个模型按钮
  // 不能还留着一个不存在的名字：下一次加载 provider 清单时要落到服务端当前的模型。
  await evalJs(`(function(){
    var k = 'tea_agent_ui_v1';
    var o = {};
    try { o = JSON.parse(localStorage.getItem(k) || '{}') || {}; } catch (e) {}
    o.model = { provider: 'deepseek', model: 'gone-model-xyz' };
    localStorage.setItem(k, JSON.stringify(o));
    return true;
  })()`);
  await send('Page.reload');
  await sleep(2500);
  const stale = await evalJs(`({
    chip: document.getElementById('model-chip-text').textContent,
    stored: (function(){
      try { return JSON.parse(localStorage.getItem('tea_agent_ui_v1') || '{}').model; }
      catch (e) { return null; }
    })()
  })`);
  check('a stale stored model falls back to the server current model',
    stale && stale.chip.indexOf('mimo-v2.6-flash') >= 0, JSON.stringify(stale));
  check('the stale model is not left in localStorage',
    stale && stale.stored && stale.stored.model === 'mimo-v2.6-flash',
    JSON.stringify(stale));
} catch (e) {
  console.error('harness error:', e.message);
  results.push({ name: 'harness', ok: false });
} finally {
  if (ws) ws.close();
  if (chrome) chrome.kill('SIGKILL');
  if (agent) agent.kill('SIGTERM');
  try { mock.close(); } catch {}
  await sleep(300);
  fs.rmSync(tmp, { recursive: true, force: true });
}

const failed = results.filter((r) => !r.ok);
console.log(failed.length ? `\n${failed.length} FAILED` : '\nALL PASS');
process.exit(failed.length ? 1 : 0);
