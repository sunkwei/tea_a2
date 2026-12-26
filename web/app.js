/* TEA AGENT — 离线单页 UI（原生 ES2020，经典脚本；无构建、无外部请求） */
(function () {
  'use strict';

  /* ---------- 1) 状态与本地持久化 ---------- */
  var LS_KEY = 'tea_agent_ui_v1';
  /// The optional task server (sched/task_server.py). It keeps the task queue;
  /// this server does not know about it. Empty => no task events, and the page
  /// works exactly as before.
  var DEFAULT_TASK_SERVER = 'http://127.0.0.1:8283';
  var API_BASE = new URL('.', document.baseURI).href; // 相对页面目录，兼容任意挂载前缀
  var VIEWS = ['chat', 'files', 'shell', 'memory', 'logs', 'settings'];
  /// 侧栏里收在「更多」折叠组下的页签（默认不展开，点「更多」才露出）。
  var VIEWS_UNDER_MORE = ['shell', 'memory', 'logs', 'settings'];
  var VIEW_LABEL = { chat: '对话', files: '文件', shell: '终端', memory: '记忆', logs: '日志', settings: '设置' };
  /// 哪些页签要经过模型才能用。对话要模型，文件/记忆/日志也要（它们的内容
  /// 来自 agent 的运行）。**终端**和**设置**不要：终端就是这台机器的 shell，
  /// 设置里正好能配置 provider.yaml。所以没有 provider.yaml 时，前四个置灰，
  /// 后两个照常——设备照样能用，不是死的。
  var VIEWS_NEEDING_MODEL = { chat: 1, files: 1, memory: 1, logs: 1 };
  function viewNeedsModel(view) { return !!VIEWS_NEEDING_MODEL[view]; }

  var taskServerInput = null;   // the optional task server's address (settings)

  var state = {
    view: 'chat', health: null, providers: null, tools: null, indexPath: '',
    /// 选项控件（radio/checkbox）选中的内容：
    /// { key: 这批选项的标识, multi: bool, texts: [选中的项], staged: 写进输入框的那段 }
    choice: null,
    // 没有 provider.yaml：服务端起来了，但还没有模型。对话/文件/记忆/日志因此
    // 不可用，**终端**和**设置**照常（终端不经过模型；设置里正好能配置它）。
    setupMode: false,
    // 订阅额度（provider 声明 supports_usage 时才有）
    usage: null, usageError: '', usageAt: 0,
    workspaces: [], workspace: null, sessions: [], session: null, messages: [],
    /// 当前工作区的累计 token 用量（GET /api/workspaces/{id}/tokens）：
    /// { workspace_id, prompt_tokens, cached_tokens, completion_tokens, ... }。
    /// 每个会话（轮次）结束后重新拉一次。
    wsTokens: null,
    /// 这个会话的前 N 条消息已经折成摘要（模型看到的是摘要，UI 里还是全文）。
    summaryUpto: 0, summaryBytes: 0,
    model: null, models: [], modelMenu: false,
    live: null, liveNode: null, liveView: null, liveFrame: 0, liveRenderFallback: 0,
    liveMdAt: 0,        // 上一次重渲染「正在增长的段落」的时间（节流用）
    streaming: false, stopping: false, abort: null, stopTimer: null,
    attachments: [],
    queue: [], queueRestore: [], queueDone: {},
    /// 插话时机：一轮还在跑时，新消息什么时候生效。
    /// 'after' = 等这轮结束（默认：这一轮跑完后它开**新一轮**）；
    /// 'now' = 立即插入（插到正在跑的这一轮，下一次工具调用之前生效）。
    insertMode: 'after',
    /// 这一轮结束时，队列里的下一条消息接手了（turn_handover）：跟上新一轮。
    handover: null,
    sidebarHidden: false,
    ended: false, streamError: null, expanded: {}, stickBottom: true,
    trajectory: [], trajFull: {}, lastTrajectoryId: null,
    /// 上一轮被中断/失败时的状态（服务端从轨迹与会话历史里恢复出来的）：
    /// { state: 'interrupted'|'failed', error, steps, pending_message, ... }。
    /// null = 上一轮正常结束，没有要提醒的事。
    recovered: null,
    access: null,                                    // 文件访问范围（受限工作区 / 全局）
    stats: null, liveTokens: 0, liveStartAt: 0, metricsTimer: null,
    turnStartAt: 0, turnSteps: 0, mdBase: '',
    turnSeq: 0, attachRetries: 0,
    /// 每次 openSession 递增。开场会话的请求是异步的（而且 loadSessions 会自动打开
    /// 最近一个），用户点的那一下可能和自动打开撞在一起：晚到的旧请求如果把
    /// state.session/live 改回去，屏幕就会出现"刚接上的直播气泡又没了"。只有最后一次
    /// openSession 的结果算数。
    sessionEpoch: 0,
    /// 用户按了「＋ 新建会话」：这个标签页要的是草稿，不是"最近更新的那个会话"。
    /// loadSessions() 不能在后台把它替换成 sessions[0]（正在跑的那一轮结束后就会
    /// 触发一次刷新）。
    draft: false,
    // 你主动离开了哪个会话的轮次（它还在服务端跑）：别又把人拽回去
    detached: null,
    /// 服务端正在跑的轮次，按 session id 索引（GET /api/chat/turns）。侧栏据此
    /// 标出「进行中」，改名/删除也据此禁用——那些操作会被 worker 覆盖掉。
    running: {},
    /// 选中的分叉点：{ sid, mid, ord, preview }。下一条消息先 POST /fork 建一个
    /// 从这条轮次分出去的新会话，再发进那个会话；当前会话不动。null = 未选。
    fork: null,
    files: { dir: '', entries: [], path: null, content: '', original: '', truncated: false, readOnly: false, preview: false, size: 0, search: null },
    /// 侧栏里的历史搜索（对话 + 轨迹）。null = 没在搜。
    sessionSearch: null,
    /// 会话列表里子 agent 树的展开状态（key 见 sessOpenValue）：
    /// "p:<父主题id>" 主题展开子 agent；"r:<父主题id>|<run id>" 一次 subagent 展开。
    sessOpen: {},
    memory: [], memoryLimits: null, memoryEvicted: [], logsTimer: null, logsAutoScroll: true,
    // 主题页（knowledge/）：每页一个主题，agent 写、人也能改。
    knowledge: [], knowledgeCurrent: '', knowledgeOriginal: null,
    /// 当前会话的任务列表（todo）：agent 用 toolkit_todo 维护，SSE 的 todo 事件
    /// 实时推送。done/total 用于「3/7」这样的进度显示。
    todos: [], todoDone: 0, todoTotal: 0, todoCollapsed: false,
    /// 上一轮结束时没做完的步骤（计划已关掉，下一轮会接着做）。
    todoCarry: [],
    /// 这一轮被拆开的子任务（toolkit_subagent）。内核发 subagent 事件，这里
    /// 按 phase 更新每个子任务的状态：标题 + ro/rw + 状态点 + 秒数。
    subagents: [],
    /// 抽屉里正在看的那个子任务（state.subagents 的下标）；-1 = 没打开。
    /// 打开时父轮次照跑：它的气泡、滚动位置、输入框都原样留在下面。
    subagentOpen: -1,
    /// 浮窗被拖到哪儿了（{left, top}）。null = 还贴着对话列的锚点。
    /// 拖过之后不再被锚点拽回去（不然每来一个 SSE 事件就被拉回原处）。
    subagentPos: null,
    /// 本会话产出的文件（工具写出的文档、生成的图表/视频等）。agent 每发现一个新
    /// 文件就发一个 artifacts 事件；这里按 turn 分组，只在这一轮的**最终回答**下面
    /// 列出下载链接。
    artifacts: [], artifactsTruncated: false,
    // 「销毁」的预览结果（GET /api/destroy）：tea home + 每个工作区的
    // .tea_agent_run。只在打开确认框时取一次，不缓存。
    destroy: null,
    // 工作区级 system prompt（.tea_agent_run/system_prompt.md）。custom=false
    // 表示没有覆盖、实际用的是 defaultPrompt；编辑框始终显示 current（当前真正
    // 在用的提示词），保存后下一轮请求就生效。
    systemPrompt: {
      content: '', current: '', custom: false, path: '',
      defaultPrompt: '', defaultSource: 'builtin', maxBytes: 0,
      effectiveBytes: 0, estimatedTokens: 0, loading: false, touched: false
    },
    // 角色：这个工作区的「阶段档案」。list 是全部角色，current 是工作区当前
    // 指向的那个（切换从下一轮生效），selected 是设置页里正在编辑的那个。
    roles: {
      list: [], current: '', currentExists: false, errors: [], dir: '',
      // files: the ids that are real files of this workspace. The built-in
      // roles are templates in the program - they are not files until they
      // are copied.
      files: [],
      selected: '', content: '', original: '', loading: false, touched: false
    }
  };

  /// 本标签页正在看的主题。**sessionStorage** 而不是 localStorage：两个窗口各自
  /// 记住自己的主题，另开一个窗口看别的主题不会被这一边覆盖掉。
  var TAB_KEY = 'tea_agent_tab_v1';
  var TOPIC_PARAM = 's';

  function saveLS() {
    try {
      // 只存"跨标签页共享的偏好"。当前会话属于**这个标签页**（见 setTabSession），
      // 写进 localStorage 会让最后关闭/最后刷新的窗口决定所有窗口看什么。
      localStorage.setItem(LS_KEY, JSON.stringify({
        view: state.view, workspace_id: state.workspace ? state.workspace.id : null,
        model: state.model, task_server: taskServerInput ? taskServerInput.value.trim() : undefined,
        logs_autoscroll: state.logsAutoScroll, sidebar_hidden: state.sidebarHidden,
        insert_mode: state.insertMode
      }));
    } catch (e) { /* 隐私模式下忽略 */ }
  }
  function loadLS() {
    try { return JSON.parse(localStorage.getItem(LS_KEY) || '{}') || {}; } catch (e) { return {}; }
  }
  function tabSession() {
    try { return sessionStorage.getItem(TAB_KEY) || ''; } catch (e) { return ''; }
  }
  function setTabSession(sid) {
    try {
      if (sid) sessionStorage.setItem(TAB_KEY, sid); else sessionStorage.removeItem(TAB_KEY);
    } catch (e) { /* 隐私模式下忽略 */ }
  }
  /// 主题的地址：`?s=<session_id>`。刷新、收藏、贴给另一个浏览器，打开的都是同一个
  /// 会话——而不是"索引里最近更新的那个"。两个窗口各带各的 `?s=`，互不干扰。
  function topicFromUrl() {
    try {
      var raw = new URLSearchParams(window.location.search).get(TOPIC_PARAM);
      return raw ? String(raw).trim() : '';
    } catch (e) { return ''; }
  }
  function setTopicUrl(sid) {
    var base = window.location.pathname;
    var next = base + (sid ? '?' + TOPIC_PARAM + '=' + encodeURIComponent(sid) : '');
    if (next === base + window.location.search) return;
    try { window.history.replaceState(null, '', next); } catch (e) { /* file:// 下忽略 */ }
  }

  // Debug handle for the browser tests: they assert on real state, not on a
  // DOM that could lag behind. Harmless in production (same closure, no I/O).
  try { window.teaState = state; } catch (e) { /* ignore */ }

  /* ---------- 2) 通用小工具 ---------- */
  function $(id) { return document.getElementById(id); }
  /// Cut a string to `n` characters without splitting a character.
  /// String.slice() counts UTF-16 units, so it can cut an emoji (or any
  /// character outside the BMP) in half - and a lone surrogate that is sent to
  /// the server comes back as a broken character.
  function clipChars(text, n) {
    var s = String(text == null ? '' : text);
    if (s.length <= n) return s;
    var chars = Array.from ? Array.from(s) : s.split('');
    if (chars.length <= n) return s;
    return chars.slice(0, n).join('');
  }

  function el(tag, cls, text) {
    var n = document.createElement(tag);
    if (cls) n.className = cls;
    if (text != null) n.textContent = String(text);
    return n;
  }
  function clear(node) { while (node.firstChild) node.removeChild(node.firstChild); }
  /// 当前那个选项控件的「重画勾选状态」函数：输入框被改动时要跟着变。
  var choicePaint = null;
  function btn(cls, text, fn) { var b = el('button', cls, text); b.type = 'button'; b.onclick = fn; return b; }
  var ESC_MAP = { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' };
  function esc(s) { return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) { return ESC_MAP[c]; }); }
  function apiUrl(p) { return API_BASE + String(p).replace(/^\/+/, ''); }

  /// A number with at least two digits: "07".
  function pad2(x) { return (x < 10 ? '0' : '') + x; }
  /// The server's own error text: error.message, then error.code, then the
  /// status line. `messageOnly` drops the code (the ASR route reports it).
  function errorText(data, status, messageOnly) {
    if (data && data.error) {
      var m = messageOnly ? data.error.message : (data.error.message || data.error.code);
      if (m) return m;
    }
    return 'HTTP ' + status;
  }
  /// A JSON answer. A failed request throws the server's own error text.
  function readJson(res, messageOnly) {
    return res.text().then(function (t) {
      var data = null;
      try { data = t ? JSON.parse(t) : null; } catch (e) { data = null; }
      if (!res.ok) {
        var err = new Error(errorText(data, res.status, messageOnly));
        err.status = res.status;
        throw err;
      }
      return data;
    });
  }
  /// The error of a failed request whose body is not JSON (a proxy answers
  /// with HTML, say): the first `limit` characters of the body.
  function throwError(res, limit) {
    return res.text().then(function (t) {
      var msg = 'HTTP ' + res.status;
      try {
        var j = JSON.parse(t);
        if (j && j.error && (j.error.message || j.error.code)) msg = j.error.message || j.error.code;
      } catch (e) { if (t) msg = t.slice(0, limit); }
      throw new Error(msg);
    });
  }
  function api(p, opts) {
    opts = opts || {};
    var init = { method: opts.method || 'GET' };
    if (opts.body !== undefined) { init.headers = { 'Content-Type': 'application/json' }; init.body = JSON.stringify(opts.body); }
    return fetch(apiUrl(p), init).then(function (r) {
      return readJson(r).then(function (data) {
        // 任何一个成功请求都证明服务活着：如果状态灯正处于「未连接」，立刻复核一次，
        // 而不是等下一次轮询（用户可能刚重启了服务端）。
        if (String(p).indexOf('api/health') !== 0) noteRequestOk();
        return data;
      });
    });
  }
  function fmtBytes(n) {
    if (n == null) return '';
    if (n < 1024) return n + ' B';
    if (n < 1048576) return (n / 1024).toFixed(1) + ' KB';
    return (n / 1048576).toFixed(1) + ' MB';
  }
  function fmtMs(ms) { return ms == null ? '' : (ms < 1000 ? ms + ' ms' : (ms / 1000).toFixed(1) + ' s'); }
  /// 超时上限的写法：秒级的东西写秒，分钟级的写分钟（180000 ms -> 3 m）。
  function fmtLimit(ms) {
    if (!ms) return '';
    if (ms < 60000) return Math.round(ms / 1000) + ' s';
    return Math.round(ms / 60000) + ' m';
  }
  /// 墙上时钟（本地时区）：几点几分几秒。工具行的「启动于」用它。
  function fmtClockSec(iso) {
    if (!iso) return '';
    var d = new Date(iso);
    if (isNaN(d.getTime())) return '';
    return pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }
  /// 一次工具调用的时间：什么时候开始、用了多久、上限是多少。
  /// started_at 是服务端给的 ISO 串（UTC），换算成时间戳后浏览器就能自己
  /// 走秒针 —— 服务端只在开始和结束时说话，中间那段是空的。
  function toolTiming(tc, result) {
    var startedAt = (result && result.started_at) || (tc && tc.started_at) || '';
    var timeoutMs = num((result && result.timeout_ms != null) ? result.timeout_ms
                                                           : (tc && tc.timeout_ms));
    var elapsedMs = (result && result.elapsed_ms != null) ? num(result.elapsed_ms) : null;
    var startedMs = startedAt ? Date.parse(startedAt) : 0;
    if (!startedMs || isNaN(startedMs)) startedMs = 0;
    return { startedAt: startedAt, startedMs: startedMs, timeoutMs: timeoutMs, elapsedMs: elapsedMs };
  }
  /// 正在跑的工具：已用多久 = 现在 - 开始。（服务端给的 elapsed 只在结束时才有。）
  function liveElapsed(timing) {
    if (!timing.startedMs) return 0;
    var ms = Date.now() - timing.startedMs;
    return ms > 0 ? ms : 0;
  }
  function fmtTime(iso) {
    if (!iso) return '';
    var d = new Date(iso);
    if (isNaN(d.getTime())) return String(iso);
    return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
      pad2(d.getHours()) + ':' + pad2(d.getMinutes());
  }
  // 会话索引里的相对时间；超过一周就退回日期，避免「37 天前」这种噪音。
  function fmtRelTime(iso) {
    if (!iso) return '';
    var t = Date.parse(iso);
    if (isNaN(t)) return String(iso);
    var diff = Math.floor((Date.now() - t) / 1000);
    if (diff < 0) diff = 0;
    if (diff < 60) return '刚刚';
    if (diff < 3600) return Math.floor(diff / 60) + ' 分钟前';
    if (diff < 86400) return Math.floor(diff / 3600) + ' 小时前';
    if (diff < 172800) return '昨天';
    if (diff < 604800) return Math.floor(diff / 86400) + ' 天前';
    return fmtTime(iso).slice(0, 10);
  }
  var toastTimer = null;
  // ms：默认 2.2 秒。要紧的话（工作区写不进去、索引没保存）留久一点，
  // 不然它一闪而过，等用户看清已经没了。
  function toast(msg, ms) {
    var t = $('toast');
    t.textContent = msg; t.classList.remove('hidden');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { t.classList.add('hidden'); }, ms || 2200);
  }
  function legacyCopy(text) {
    try {
      var ta = document.createElement('textarea');
      ta.value = text; ta.style.position = 'fixed'; ta.style.opacity = '0';
      document.body.appendChild(ta); ta.select();
      var ok = document.execCommand('copy');
      document.body.removeChild(ta); return ok;
    } catch (e) { return false; }
  }
  function copyText(text, b) {
    var done = function (ok) {
      b.textContent = ok ? '已复制' : '复制失败';
      setTimeout(function () { b.textContent = '复制'; }, 1200);
    };
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () { done(true); }, function () { done(legacyCopy(text)); });
    } else done(legacyCopy(text));
  }

  /* ---------- 3) Markdown 渲染（先转义再解析，绝不注入原始 HTML） ----------
     renderMarkdown 先把整段源文本转义，之后所有内联处理都只在这份转义文本上做，
     所以原文里的 <script> / <img onerror> 永远只会变成可见文本。图片与链接另外
     做协议白名单：只有 http(s)、mailto、页内锚点和工作区相对路径能进入 src/href。 */
  var ESC_INV = { '&amp;': '&', '&lt;': '<', '&gt;': '>', '&quot;': '"', '&#39;': "'" };
  function unesc(s) { return String(s).replace(/&(amp|lt|gt|quot|#39);/g, function (m) { return ESC_INV[m]; }); }
  function safeHref(raw, isImage) {
    var s = String(raw == null ? '' : raw).trim();
    if (!s) return '';
    if (/^https?:\/\//i.test(s)) return s;
    if (!isImage && /^mailto:/i.test(s)) return s;
    if (!isImage && s.charAt(0) === '#') return s;
    if (/^[a-z][a-z0-9+.\-]*:/i.test(s)) return '';      // javascript:、data:、vbscript: …
    if (s.indexOf('//') === 0) return '';                // 协议相对 URL 指向外部主机
    return s;                                            // 工作区相对路径
  }
  function rawAssetUrl(rel) {
    if (!state.workspace) return '';
    var clean = unesc(rel).replace(/^\.\//, '').replace(/^\/+/, '');
    if (!clean) return '';
    if (state.mdBase && !/^\.\.\//.test(clean)) clean = state.mdBase.replace(/\/+$/, '') + '/' + clean;
    return apiUrl('api/workspaces/' + encodeURIComponent(state.workspace.id) +
      '/raw?path=' + encodeURIComponent(clean));
  }
  function mdImage(alt, src) {
    var href = safeHref(src, true);
    if (!href) return alt;
    var url = /^https?:\/\//i.test(href) ? href : rawAssetUrl(href);
    if (!url) return alt;
    var cap = alt ? '<span class="md-cap">' + alt + '</span>' : '';
    return '<span class="md-figure"><img src="' + url + '" alt="' + alt + '"' +
      (alt ? ' title="' + alt + '"' : '') + ' loading="lazy" referrerpolicy="no-referrer">' + cap + '</span>';
  }
  function mdLink(label, href) {
    var h = safeHref(href, false);
    var url = '#';
    if (h) {
      if (/^(https?:|mailto:|#)/i.test(h) || h.charAt(0) === '/') url = h;
      else url = rawAssetUrl(h) || '#';
    }
    return '<a href="' + url + '" target="_blank" rel="noopener noreferrer">' + label + '</a>';
  }
  // 表格：| a | b | 加一行 | --- | :---: | 分隔，分隔行决定每列对齐。
  function mdCells(line) {
    var s = String(line).trim();
    if (s.charAt(0) === '|') s = s.slice(1);
    if (s.charAt(s.length - 1) === '|') s = s.slice(0, -1);
    return s.split('|').map(function (c) { return c.trim(); });
  }
  function mdAlign(cell) {
    var left = cell.charAt(0) === ':', right = cell.charAt(cell.length - 1) === ':';
    if (left && right) return 'center';
    if (right) return 'right';
    if (left) return 'left';
    return '';
  }
  function isMdTableSep(line) {
    if (String(line).indexOf('|') < 0) return false;
    var cells = mdCells(line);
    if (!cells.length) return false;
    for (var i = 0; i < cells.length; i++) if (!/^:?-{2,}:?$/.test(cells[i])) return false;
    return true;
  }
  function isMdTableStart(lines, i) {
    return i + 1 < lines.length && String(lines[i]).indexOf('|') >= 0 && isMdTableSep(lines[i + 1]);
  }
  function inlineMd(t) {
    return t.split(/(`[^`]+`)/g).map(function (p) {
      if (p.length > 1 && p.charAt(0) === '`' && p.charAt(p.length - 1) === '`') {
        return '<code class="md-inline">' + p.slice(1, -1) + '</code>';
      }
      var s = p.replace(/!\[([^\]\n]*)\]\(([^)\s]+)\)/g, function (m, alt, src) { return mdImage(alt, src); });
      s = s.replace(/\[([^\]\n]+)\]\(([^)\s]+)\)/g, function (m, label, href) { return mdLink(label, href); });
      s = s.replace(/\*\*([^*\n]+)\*\*/g, '<strong>$1</strong>')
        .replace(/(^|[\s(（])\*([^*\n]+)\*/g, '$1<em>$2</em>')
        .replace(/(^|[\s(（])_([^_\n]+)_/g, '$1<em>$2</em>')
        .replace(/~~([^~\n]+)~~/g, '<del>$1</del>');
      return s;
    }).join('');
  }
  function codeBlock(lang, lines) {
    return '<div class="code-block"><div class="code-banner"><span class="lang">' +
      esc((lang || '代码').toLowerCase()) + '</span><button class="code-copy" type="button">复制</button></div>' +
      '<pre><code>' + lines.join('\n') + '</code></pre></div>';
  }
  /* ---------- 公式（内置 KaTeX）----------
     模型用 LaTeX 写公式：$...$ / \(...\) 行内，$$...$$ / \[...\] 块级。
     公式必须在 esc 和 markdown 解析之前抽出来，换成占位符：
       * esc 会把 & < > 改成实体，KaTeX 要的是原始 TeX；
       * inlineMd 会把 * 和 _ 当成强调标记（$a*b*c$ 里的 * 会被吃掉）。
     代码块和行内代码里的 $ 不当公式（shell 里太常见）。整块 html 拼好之后再把
     占位符换回 KaTeX 的输出。没闭合的定界符保持原文（流式回答时常见）。
  */
  var MATH_TOKEN_OPEN = '\uE000', MATH_TOKEN_CLOSE = '\uE001';
  var MATH_TOKEN_RE = /\uE000(\d+)\uE001/g;
  function katexRender(tex, display) {
    try {
      if (typeof katex !== 'undefined' && katex && katex.renderToString) {
        return katex.renderToString(tex, {
          displayMode: !!display, throwOnError: false, strict: 'ignore',
        });
      }
    } catch (e) { /* fall through to the source text */ }
    return null;
  }
  /// 把公式抽成占位符：返回 { text, items }；items[i] 是第 i 个占位符的 HTML。
  function extractMath(src) {
    var items = [], out = '', i = 0, n = src.length;
    function eol(p) { var q = src.indexOf('\n', p); return q < 0 ? n : q; }
    function add(tex, display) {
      var html = katexRender(tex, display);
      if (html == null) return false;
      out += MATH_TOKEN_OPEN + items.length + MATH_TOKEN_CLOSE;
      items.push(html);
      return true;
    }
    while (i < n) {
      // 行首：围栏代码块整块原样跳过（里面没有公式）
      if (i === 0 || src.charAt(i - 1) === '\n') {
        var le = eol(i), line = src.slice(i, le);
        var fm = line.match(/^\s*(```+|~~~+)\s*([^\s`]*)\s*$/);
        if (fm) {
          out += line; i = le;
          if (i < n) { out += '\n'; i++; }
          var marker = fm[1].charAt(0);
          while (i < n) {
            var le2 = eol(i), line2 = src.slice(i, le2);
            out += line2; i = le2;
            if (i < n) { out += '\n'; i++; }
            var cm = line2.match(/^\s*(```+|~~~+)\s*$/);
            if (cm && cm[1].charAt(0) === marker) break;
          }
          continue;
        }
      }
      var c = src.charAt(i);
      // 行内代码：`...` 里原样保留
      if (c === '`') {
        var j = i;
        while (j < n && src.charAt(j) === '`') j++;
        var ticks = src.slice(i, j);
        var close = src.indexOf(ticks, j);
        if (close >= 0) { out += src.slice(i, close + ticks.length); i = close + ticks.length; }
        else { out += ticks; i = j; }
        continue;
      }
      // 反斜杠定界符 \( \) 行内，\[ \] 块级；\$ 是字面美元
      if (c === '\\') {
        var nx = src.charAt(i + 1);
        if (nx === '(') {
          var e1 = src.indexOf('\\)', i + 2);
          if (e1 >= 0 && add(src.slice(i + 2, e1), false)) { i = e1 + 2; continue; }
        } else if (nx === '[') {
          var e2 = src.indexOf('\\]', i + 2);
          if (e2 >= 0 && add(src.slice(i + 2, e2), true)) { i = e2 + 2; continue; }
        } else if (nx === '$') {
          out += '\\$'; i += 2; continue;
        }
        out += c; i++; continue;
      }
      if (c === '$') {
        if (src.charAt(i + 1) === '$') {
          // 块级 $$...$$，可跨行
          var d = src.indexOf('$$', i + 2);
          if (d > i + 1 && add(src.slice(i + 2, d), true)) { i = d + 2; continue; }
          out += '$$'; i += 2; continue;
        }
        // 行内 $...$：开 $ 后不能是空白，闭 $ 前不能是空白、后不能是数字
        // （这样 "$100 和 $200" 这种金额还是普通文字）
        var endLine = eol(i), k = i + 1, matched = -1;
        if (k < n && !/\s/.test(src.charAt(k))) {
          while (k < endLine) {
            if (src.charAt(k) === '$') {
              var prevc = src.charAt(k - 1), nextc = src.charAt(k + 1);
              if (!/\s/.test(prevc) && !/[0-9]/.test(nextc)) {
                if (add(src.slice(i + 1, k), false)) matched = k;
                break;
              }
            }
            k++;
          }
        }
        if (matched >= 0) { i = matched + 1; continue; }
        out += '$'; i++; continue;
      }
      out += c; i++;
    }
    return { text: out, items: items };
  }
  function renderMarkdown(src) {
    var mt = extractMath(src == null ? '' : String(src));
    var lines = esc(mt.text).split('\n');
    var out = [], i = 0;
    var isUl = function (s) { return /^\s*[-*+]\s+/.test(s); };
    var isOl = function (s) { return /^\s*\d+[.)]\s+/.test(s); };
    // 注意：src 会先整体转义，所以引用符号到这里已经是 `&gt;`。
    var isQ = function (s) { return /^\s*(?:&gt;|>)\s?/.test(s); };
    var isHr = function (s) { return /^\s*(-{3,}|\*{3,}|_{3,})\s*$/.test(s); };
    while (i < lines.length) {
      var line = lines[i], m;
      // 围栏代码块
      if ((m = line.match(/^\s*(```+|~~~+)\s*([^\s`]*)\s*$/))) {
        var marker = m[1].charAt(0), buf = [];
        i++;
        while (i < lines.length) {
          var f2 = lines[i].match(/^\s*(```+|~~~+)\s*$/);
          if (f2 && f2[1].charAt(0) === marker) { i++; break; }
          buf.push(lines[i]); i++;
        }
        out.push(codeBlock(m[2], buf));
        continue;
      }
      if (!line.trim()) { i++; continue; }
      if ((m = line.match(/^(#{1,6})\s+(.*)$/))) {                       // 标题
        out.push('<h' + m[1].length + '>' + inlineMd(m[2].trim()) + '</h' + m[1].length + '>'); i++; continue;
      }
      if (isHr(line)) { out.push('<hr>'); i++; continue; }               // 分隔线
      if (isQ(line)) {                                                   // 引用
        var q = [];
        while (i < lines.length && isQ(lines[i])) { q.push(lines[i].replace(/^\s*(?:&gt;|>)\s?/, '')); i++; }
        out.push('<blockquote>' + inlineMd(q.join('<br>')) + '</blockquote>'); continue;
      }
      if (isUl(line)) {                                                  // 无序列表
        var ul = [];
        while (i < lines.length && isUl(lines[i])) { ul.push('<li>' + inlineMd(lines[i].replace(/^\s*[-*+]\s+/, '')) + '</li>'); i++; }
        out.push('<ul>' + ul.join('') + '</ul>'); continue;
      }
      if (isOl(line)) {                                                  // 有序列表
        var ol = [], first = parseInt(line.match(/^\s*(\d+)/)[1], 10);
        while (i < lines.length && isOl(lines[i])) { ol.push('<li>' + inlineMd(lines[i].replace(/^\s*\d+[.)]\s+/, '')) + '</li>'); i++; }
        out.push('<ol' + (first > 1 ? ' start="' + first + '"' : '') + '>' + ol.join('') + '</ol>'); continue;
      }
      if (isMdTableStart(lines, i)) {                                     // 表格
        var head = mdCells(lines[i]), aligns = mdCells(lines[i + 1]).map(mdAlign), rows = [];
        i += 2;
        while (i < lines.length && lines[i].trim() && lines[i].indexOf('|') >= 0) {
          rows.push(mdCells(lines[i])); i++;
        }
        var alignAttr = function (idx) {
          return aligns[idx] ? ' style="text-align:' + aligns[idx] + '"' : '';
        };
        var thead = '<thead><tr>';
        head.forEach(function (c, k) { thead += '<th' + alignAttr(k) + '>' + inlineMd(c) + '</th>'; });
        thead += '</tr></thead>';
        var tbody = '<tbody>';
        rows.forEach(function (r) {
          tbody += '<tr>';
          head.forEach(function (c, k) {
            tbody += '<td' + alignAttr(k) + '>' + inlineMd(r[k] == null ? '' : r[k]) + '</td>';
          });
          tbody += '</tr>';
        });
        tbody += '</tbody>';
        out.push('<div class="md-table-wrap"><table class="md-table">' + thead + tbody + '</table></div>');
        continue;
      }
      var p = [];                                                        // 段落（保留换行）
      while (i < lines.length && lines[i].trim() && !/^\s*(```+|~~~+)/.test(lines[i]) &&
        !/^(#{1,6})\s+/.test(lines[i]) && !isQ(lines[i]) && !isUl(lines[i]) && !isOl(lines[i]) &&
        !isHr(lines[i]) && !isMdTableStart(lines, i)) {
        p.push(lines[i]); i++;
      }
      out.push('<p>' + inlineMd(p.join('<br>')) + '</p>');
    }
    var html = out.join('');
    if (mt.items.length) {
      html = html.replace(MATH_TOKEN_RE, function (m, k) { return mt.items[Number(k)]; });
    }
    return html;
  }

  /* ---------- 4) 对话渲染 ---------- */
  var TOOL_META = {
    toolkit_exec: { title: '执行命令', icon: 'term' },
    toolkit_file: { title: '文件操作', icon: 'file' }
  };
  var ICONS = {
    term: '<svg viewBox="0 0 16 16"><path d="M2.6 3.4h10.8v9.2H2.6z"/><path d="M5 7l1.6 1.6L5 10.2M8.4 10.4h3"/></svg>',
    file: '<svg viewBox="0 0 16 16"><path d="M4 2.4h5l3 3v8.2H4z"/><path d="M9 2.4v3h3"/></svg>',
    gear: '<svg viewBox="0 0 16 16"><circle cx="8" cy="8" r="2"/><path d="M8 2.4v2M8 11.6v2M2.4 8h2M11.6 8h2"/></svg>',
    spark: '<svg viewBox="0 0 16 16"><path d="M8 2.6l1.3 3.2 3.2 1.2-3.2 1.3L8 11.5 6.7 8.3 3.5 7l3.2-1.2z"/></svg>',
    check: '<svg viewBox="0 0 16 16"><path d="M3.4 8.4l3 3 6.2-6.6"/></svg>',
    cross: '<svg viewBox="0 0 16 16"><path d="M4.2 4.2l7.6 7.6M11.8 4.2l-7.6 7.6"/></svg>',
    stop: '<svg viewBox="0 0 16 16"><rect x="4.4" y="4.4" width="7.2" height="7.2" rx="1"/></svg>',
    traj: '<svg viewBox="0 0 16 16"><path d="M3.2 4h3.2v3.2H3.2zM9.6 8.8h3.2V12H9.6z"/><path d="M6.4 5.6h3.2v4.8"/></svg>'
  };
  function toolSummary(args) {
    args = args || {};
    if (typeof args === 'string') return args;
    if (args.command) return String(args.command);
    if (args.path) return [args.op || args.action || args.operation || '', args.path].join(' ').trim();
    if (!Object.keys(args).length) return '';
    try { return clipChars(JSON.stringify(args), 160); } catch (e) { return ''; }
  }
  function toolIconSvg(name, status) {
    if (status === 'running') return '<span class="spinner"></span>';
    if (status === 'ok') return ICONS.check;                       // 成功 → 对勾
    if (status === 'fail') return ICONS.cross;                     // 失败 → 叉号
    if (status === 'cancelled') return ICONS.stop;                 // 被中断 → 方块
    return ICONS[(TOOL_META[name] || {}).icon || 'gear'];
  }
  function toolRowView(tc, result, key, running) {
    var meta = TOOL_META[tc.name] || { title: tc.name || '工具', icon: 'gear' };
    // An interrupted tool is neither a success nor a failure: it was stopped
    // half-way, and the row says so.
    var status = running ? 'running'
      : (result ? (result.cancelled ? 'cancelled' : (result.ok === false ? 'fail' : 'ok')) : 'idle');
    var timing = toolTiming(tc, result);
    var row = el('div', 'tool-row');
    row.dataset.key = key;
    if ((key in state.expanded) ? state.expanded[key] : (status === 'running')) row.classList.add('open');

    var line = el('div', 'tool-line');
    var ic = el('span', 'tool-icon' + (status === 'ok' ? ' ok'
      : status === 'fail' ? ' fail' : status === 'cancelled' ? ' stop' : ''));
    ic.innerHTML = toolIconSvg(tc.name, status);
    line.appendChild(ic);
    line.appendChild(el('span', 'tool-title', meta.title));
    line.appendChild(el('span', 'dot'));
    line.appendChild(el('span', 'tool-summary', toolSummary(tc.arguments)));
    // 时间：跑着的工具自己走秒针（服务端只在开始和结束时说话），
    // 跑完的就是服务端量的那个数。
    if (status === 'cancelled') line.appendChild(el('span', 'tool-time', '已中断'));
    else if (running && timing.startedMs) {
      var t = el('span', 'tool-time');
      t.appendChild(el('span', 'tool-state', '运行中'));
      t.appendChild(el('span', 'tool-sep', ' · '));
      var used = el('span', 'tool-elapsed', fmtMs(liveElapsed(timing)));
      used.setAttribute('data-started-at', String(timing.startedMs));
      t.appendChild(used);
      if (timing.timeoutMs) {
        t.appendChild(el('span', 'tool-sep', ' · '));
        t.appendChild(el('span', 'tool-limit', '上限 ' + fmtLimit(timing.timeoutMs)));
      }
      line.appendChild(t);
      startToolTimer();
    }
    else if (result && result.elapsed_ms != null) line.appendChild(el('span', 'tool-time', fmtMs(result.elapsed_ms)));
    else if (status === 'running') line.appendChild(el('span', 'tool-time', '运行中'));
    line.appendChild(el('span', 'chev', '›'));
    row.appendChild(line);
    // 悬浮时给出完整的三件事：什么时候开始、用了多久、上限是多少。
    if (timing.startedAt || timing.timeoutMs) {
      row.title = '启动于 ' + (fmtClockSec(timing.startedAt) || '—') +
        ' · 已用 ' + fmtMs(running && timing.startedMs ? liveElapsed(timing) : (timing.elapsedMs || 0)) +
        (timing.timeoutMs ? ' · 超时 ' + fmtLimit(timing.timeoutMs) : '');
    }

    var panel = el('div', 'tool-panel'), kv1 = el('div', 'kv'), kv2 = el('div', 'kv');
    var input = '';
    try { input = JSON.stringify(tc.arguments || {}, null, 2); } catch (e) { input = String(tc.arguments); }
    kv1.appendChild(el('div', 'k', '输入'));
    kv1.appendChild(el('div', 'v', input));
    var outText = result ? (result.output == null ? '' : String(result.output)) : (status === 'running' ? '等待输出…' : '');
    if (status === 'fail' && result && result.output == null) outText = '';
    if (result && result.truncated) outText += '\n…（输出已截断）';
    kv2.appendChild(el('div', 'k', '输出'));
    kv2.appendChild(el('div', 'v', outText));
    panel.appendChild(kv1); panel.appendChild(kv2);
    // 耗时：什么时候开始、用了多久、上限是多少。工具跑得久的时候，
    // 这三件事是唯一能回答「它还活着吗」的证据。
    if (timing.startedAt || timing.timeoutMs) {
      var kv3 = el('div', 'kv');
      kv3.appendChild(el('div', 'k', '耗时'));
      var tv = el('div', 'v');
      tv.appendChild(el('span', null, '启动 ' + (fmtClockSec(timing.startedAt) || '—')));
      if (timing.startedMs) {
        tv.appendChild(el('span', null, ' · 已用 '));
        var used2 = el('span', 'tool-elapsed',
                       fmtMs(running ? liveElapsed(timing) : (timing.elapsedMs || 0)));
        if (running) {
          used2.setAttribute('data-started-at', String(timing.startedMs));
          startToolTimer();
        }
        tv.appendChild(used2);
      } else if (timing.elapsedMs != null) {
        tv.appendChild(el('span', null, ' · 已用 ' + fmtMs(timing.elapsedMs)));
      }
      tv.appendChild(el('span', null, timing.timeoutMs ? ' · 超时 ' + fmtLimit(timing.timeoutMs) : ' · 无超时'));
      kv3.appendChild(tv);
      panel.appendChild(kv3);
    }
    row.appendChild(panel);
    return row;
  }
  function reasoningRow(text, key, expand) {
    var row = el('div', 'tool-row reasoning');
    row.dataset.key = key;
    if ((key in state.expanded) ? state.expanded[key] : expand) row.classList.add('open');
    var line = el('div', 'tool-line');
    var ic = el('span', 'tool-icon');
    ic.innerHTML = ICONS.spark;
    line.appendChild(ic);
    line.appendChild(el('span', 'tool-title', '深度思考'));
    line.appendChild(el('span', 'dot'));
    line.appendChild(el('span', 'tool-summary pulse', text.length + ' 字'));
    line.appendChild(el('span', 'chev', '›'));
    row.appendChild(line);
    row.appendChild(el('div', 'reason-panel', text));
    return row;
  }

  /* ---------- 4a) 正在跑的工具：秒针自己走 ----------
     服务端只在工具开始和结束时报两次，中间那几十秒是空的。界面上的
     「已用」必须自己走，否则用户盯着一个不动的数字，只能猜它是不是卡住了。 */
  var toolTimer = 0;
  function startToolTimer() {
    if (toolTimer) return;
    toolTimer = setInterval(tickToolElapsed, 500);
  }
  function stopToolTimer() {
    if (toolTimer) { clearInterval(toolTimer); toolTimer = 0; }
  }
  function tickToolElapsed() {
    var nodes = document.querySelectorAll('.tool-elapsed[data-started-at]');
    if (!nodes.length) { stopToolTimer(); return; }
    var now = Date.now();
    for (var i = 0; i < nodes.length; i++) {
      var el2 = nodes[i];
      var started = Number(el2.getAttribute('data-started-at')) || 0;
      if (!started) continue;
      var ms = now - started;
      if (ms < 0) ms = 0;
      var text = fmtMs(ms);
      if (el2.textContent !== text) el2.textContent = text;
    }
  }

  /* ---------- 4b) 轨迹：每一轮的结构化审计记录 ----------
     后端在 <workspace>/.tea_agent_run/trajectories/<session>.jsonl 里一轮一行，
     记录模型迭代、工具调用（参数+实际输出）、压缩动作与工具真实回报的文件变更。
     折叠时只显示摘要（步数 / 耗时 / tokens）；展开才按 turn_id 拉完整记录，
     所以一个会话有多少轮都不会把页面拖慢。数据全部来自后端，UI 不做推测。 */
  function fmtSecSpaced(ms) {
    return fmtSec(ms, '', true);
  }
  function trajKindLabel(kind) {
    if (kind === 'model') return '模型';
    if (kind === 'tool') return '工具';
    if (kind === 'compaction') return '压缩';
    return String(kind || '步骤');
  }
  function fmtTrajSummary(t) {
    var parts = [];
    if (t.steps != null) parts.push(num(t.steps) + ' 步');
    if (t.elapsed_ms != null) parts.push(fmtSecSpaced(t.elapsed_ms));
    var u = t.usage || {}, tok = num(u.total_tokens);
    if (!tok) tok = num(u.prompt_tokens) + num(u.completion_tokens);
    if (tok) parts.push((u.estimated ? '≈' : '') + fmtTokens(tok) + ' tok');
    if (num(t.files_changed)) parts.push(num(t.files_changed) + ' 文件');
    return parts.join(' · ');
  }
  function trajStepView(step) {
    var li = el('div', 'traj-step ' + (step.kind || 'other'));
    var head = el('div', 'traj-step-head');
    head.appendChild(el('span', 'traj-idx', '#' + (num(step.index) + 1)));
    head.appendChild(el('span', 'traj-kind', trajKindLabel(step.kind)));
    if (step.name) head.appendChild(el('span', 'traj-name', step.name));
    head.appendChild(el('span', 'traj-ms', fmtMs(num(step.elapsed_ms))));
    if (step.kind === 'model') {
      head.appendChild(el('span', 'traj-info',
        '推理 ' + num(step.reasoning_chars) + ' 字 · 正文 ' + num(step.content_chars) + ' 字'));
      var tk = step.tokens || {};
      var tok = (step.usage_estimated ? '≈' : '') + fmtTokens(num(tk.prompt)) + ' → ' +
        fmtTokens(num(tk.completion)) + ' tok';
      if (num(tk.cached)) tok += ' · 缓存 ' + fmtTokens(num(tk.cached));
      head.appendChild(el('span', 'traj-tok', tok));
      if (num(step.ttft_ms)) head.appendChild(el('span', 'traj-tok', '首字 ' + fmtMs(num(step.ttft_ms))));
    } else if (step.kind === 'compaction') {
      head.appendChild(el('span', 'traj-info',
        '覆盖 ' + num(step.covered_messages) + ' 条消息 · 摘要 ' + fmtBytes(num(step.summary_bytes))));
    } else {
      var flags = [];
      if (step.exit_code != null) flags.push('exit ' + step.exit_code);
      if (step.truncated) flags.push('输出已截断');
      if (step.output_filter && step.output_filter !== 'none') {
        flags.push('过滤 ' + step.output_filter +
          (num(step.dropped_lines) ? ' -' + num(step.dropped_lines) + ' 行' : ''));
      }
      if (flags.length) head.appendChild(el('span', 'traj-flags', flags.join(' · ')));
    }
    li.appendChild(head);
    if (step.kind === 'tool') {
      if (step.arguments) li.appendChild(el('div', 'traj-args', step.arguments));
      if (step.output) li.appendChild(el('pre', 'traj-out', step.output));
      if (step.output_truncated) li.appendChild(el('div', 'traj-note', '输出已按轨迹上限截断'));
    }
    return li;
  }
  function trajFilesView(files) {
    var box = el('div', 'traj-files');
    box.appendChild(el('div', 'traj-files-title', '本轮改动'));
    files = files || [];
    if (!files.length) {
      box.appendChild(el('div', 'traj-note', '没有工具报告文件改动'));
      return box;
    }
    files.forEach(function (f) {
      var row = el('div', 'traj-file');
      row.appendChild(el('span', 'traj-op ' + (f.op || ''), f.op || '?'));
      if (f.path) row.appendChild(el('span', 'traj-path', f.path + (f.dest ? ' → ' + f.dest : '')));
      else if (f.command) row.appendChild(el('code', 'traj-cmd', f.command));
      var meta = [];
      if (f.op !== 'exec' && f.op !== 'delete') {
        if (f.bytes != null) meta.push(fmtBytes(num(f.bytes)));
        if (f.size != null) meta.push('共 ' + fmtBytes(num(f.size)));
      }
      if (f.exit_code != null) meta.push('exit ' + f.exit_code);
      if (f.ok === false) meta.push('失败');
      if (meta.length) row.appendChild(el('span', 'traj-file-meta', meta.join(' · ')));
      box.appendChild(row);
    });
    return box;
  }
  function renderTrajPanel(panel, turn) {
    clear(panel);
    var head = el('div', 'traj-head');
    var bits = [];
    if (turn.provider) bits.push(turn.provider);
    if (turn.model) bits.push(turn.model);
    bits.push(num(turn.iterations) + ' 轮迭代');
    if (turn.started_at) bits.push(fmtTime(turn.started_at));
    head.appendChild(el('span', 'traj-sum', bits.join(' · ')));
    head.appendChild(el('span', 'traj-id', turn.turn_id || ''));
    panel.appendChild(head);
    if (turn.error) {
      panel.appendChild(el('div', 'traj-error', turn.error + (turn.detail ? '\n' + turn.detail : '')));
    }
    var steps = turn.steps || [];
    if (!steps.length) panel.appendChild(el('div', 'traj-note', '没有步骤记录（可能仍在进行中）'));
    steps.forEach(function (s) { panel.appendChild(trajStepView(s)); });
    panel.appendChild(trajFilesView(turn.files_changed));
  }
  // 这一轮还在跑吗？只有服务端说它还活着才算数。
  // 进程被杀、断电、被重启留下的那一轮，轨迹永远停在 partial（没有收尾记录），
  // 界面不能一直给它写「进行中」——那是在骗人。
  function trajTurnIsLive(turn) {
    if (!turn || !turn.turn_id) return false;
    var sid = state.session && state.session.id;
    var live = sid && state.running ? state.running[sid] : null;
    if (live && live.turn_id === turn.turn_id) return true;
    // 本机正在流式输出时，最新那一轮就是正在跑的那一轮（服务端还没来得及刷新）。
    var turns = state.trajectory || [];
    return !!(state.streaming && turns.length && turns[0] && turns[0].turn_id === turn.turn_id);
  }
  /// 上一轮被中断/失败时的提示条。
  ///
  /// 服务端从轨迹文件与会话记录里把那一轮的状态恢复出来了（进程重启、
  /// 断电、provider 报错之后，界面自己看不出发生了什么）。这里把它说清楚：
  /// 哪一轮、怎么了、做到哪一步。「重新问一次」只把那句没被回答的话放回
  /// 输入框——重跑是人的决定，不是程序的决定（那一轮可能已经做了一半）。
  function recoveryNotice(info) {
    if (!info) return null;
    var text = '';
    if (info.state === 'interrupted') {
      text = '上一轮被中断了（进程重启/崩溃，或连接在这一轮中途断了）：' +
             '做到 ' + num(info.steps || 0) + ' 步就停了，已完成的部分在下面的轨迹里。';
    } else if (info.state === 'failed') {
      text = '上一轮失败了：' + (info.error || '（没有更多细节）');
    } else {
      return null;
    }
    var node = el('div', 'msg-notice recovery-notice');
    node.appendChild(el('span', 'recovery-text', text));
    if (info.pending_message) {
      node.appendChild(btn('recovery-again', '重新问一次', function () {
        var ta = $('input');
        ta.value = info.pending_message;
        ta.focus();
        if (typeof autoGrow === 'function') autoGrow();
      }));
    }
    return node;
  }
  function trajectoryRow(turn, key) {
    var row = el('div', 'tool-row traj-row');
    row.dataset.key = key;
    row.dataset.turnId = turn.turn_id || '';
    if (key in state.expanded && state.expanded[key]) row.classList.add('open');
    var line = el('div', 'tool-line');
    var ic = el('span', 'tool-icon');
    ic.innerHTML = ICONS.traj;
    line.appendChild(ic);
    line.appendChild(el('span', 'tool-title', '轨迹'));
    line.appendChild(el('span', 'dot'));
    line.appendChild(el('span', 'tool-summary', fmtTrajSummary(turn)));
    if (turn.cancelled) line.appendChild(el('span', 'traj-badge stop', '已中断'));
    else if (turn.repeated_output) line.appendChild(el('span', 'traj-badge', '重复输出'));
    else if (turn.ok === false) {
      var isLive = trajTurnIsLive(turn);
      var badge = el('span', 'traj-badge', turn.partial ? (isLive ? '进行中' : '未完成') : '失败');
      if (turn.partial && !isLive) {
        badge.title = '这一轮没有跑完（进程被中断、断电，或被重启）——不会再有人接着它跑了。';
      }
      line.appendChild(badge);
    }
    line.appendChild(el('span', 'chev', '›'));
    row.appendChild(line);
    row.appendChild(el('div', 'tool-panel traj-panel'));
    // 重新渲染时如果这一行本来就是展开的，面板要立即有内容（命中缓存时不发请求）。
    if (row.classList.contains('open')) loadTrajectoryPanel(row);
    return row;
  }
  function loadTrajectoryPanel(row) {
    var id = row.dataset.turnId;
    if (!id) return;
    var panel = row.querySelector('.traj-panel');
    if (!panel || panel.dataset.loaded === '1') return;
    var cached = state.trajFull[id];
    if (cached) { renderTrajPanel(panel, cached); panel.dataset.loaded = '1'; return; }
    panel.textContent = '载入中…';
    api('api/turns/' + encodeURIComponent(id) + '/trajectory').then(function (turn) {
      state.trajFull[id] = turn;
      renderTrajPanel(panel, turn);
      panel.dataset.loaded = '1';
    }, function (e) {
      panel.textContent = '轨迹加载失败：' + e.message;
    });
  }
  function loadTrajectories() {
    if (!state.workspace || !state.session) { state.trajectory = []; return Promise.resolve(); }
    var sid = state.session.id;
    // 顺带刷新「谁还在跑」：轨迹行要靠它分清「进行中」和「未完成」。
    return Promise.all([
      api('api/sessions/' + encodeURIComponent(sid) + '/trajectory').then(function (turns) {
        if (state.session && state.session.id === sid) state.trajectory = turns || [];
      }, function () { state.trajectory = []; }),
      refreshRunning()
    ]).then(function () { return null; });
  }
  // 把「第 N 轮」挂到该轮最后一条 assistant 消息上。从最新的一端对齐，
  // 这样即使早期轮次没有轨迹（比如功能上线前），最近几轮仍然能正确对应。
  function attachTrajectories() {
    var turns = state.trajectory || [];
    if (!turns.length || !state.messages.length) return;
    var userIdx = [];
    state.messages.forEach(function (m, i) { if (m.role === 'user') userIdx.push(i); });
    if (!userIdx.length) return;
    var newestUsers = userIdx.slice().reverse();
    for (var j = 0; j < turns.length && j < newestUsers.length; j++) {
      var start = newestUsers[j];
      var end = j === 0 ? state.messages.length : newestUsers[j - 1];
      for (var i = end - 1; i >= start; i--) {
        if (state.messages[i].role === 'assistant') { state.messages[i].trajectory = turns[j]; break; }
      }
    }
  }
  /* ---------- 4c) 并行中的轮次（右下角的热区 + 悬停浮层） ----------
   *
   * 一个工作区里可以同时跑好几轮——不同的会话就是不同的 agent。子 agent
   * 各自是一个会话，所以它们的轨迹**不在**父会话的轨迹里：这个浮层是它们
   * 唯一的去处（谁在跑、跑到哪一步）。
   *
   * 形态（2026-11-20 定）：右下角、输入框上方，**一个进行中的轮次一个热区**
   * （最多四个，其余合并成「+N」）；悬停 180ms 弹出浮层，点「关闭」收回。
   * 热区是 fixed 的浮块，**不占对话区的布局**——原来那条横幅把当前会话
   * 压掉了 150px。
   *
   * 只列**进行中**的轮次：跑完/失败/被中断的立刻消失（1.6.1 那套「结束后
   * 再留一分钟」已取消，所以子 agent 最后说了什么，只在它还跑着时看得见）。
   *
   * 数据只读服务端已有的东西：GET /api/turns（最近的轮次句柄）、
   * GET /api/turns/{id}/events（事件流：先回放再直播）。**后端一个字都不用改。**
   */
  var parallel = {
    turns: [],        // 服务端最近的几轮（句柄，最新在前）
    streams: {},      // turn id -> EventSource
    text: {},         // turn id -> 这一轮已经说出口的字
    logs: {},         // turn id -> [{cls, text}]（这一轮的过程）
    chips: {},        // turn id -> {el, text, title, over}
    card: null,       // 浮层里那一张卡片（只有一个浮层，所以最多一张）
    open: null,       // null | turn_id | '+more'
    stuck: {},        // turn id -> 日志要不要贴着最新一行
    titles: {},       // session id -> 标题（侧栏还不认识时我们自己取）
    asked: {},        // session id -> true（问过标题了，别再问）
    moreEl: null,     // 「+N」那个热区
    enterTimer: 0, popTimer: 0, raf: 0,
    leftAt: 0,        // 上一次离开热区的时间（350ms 内回来就立刻弹）
    timerMs: 0, timer: null
  };

  /// 一个轮次都没有时的心跳：慢一点，但不停；有东西时快一点。
  var PARALLEL_IDLE_MS = 6000;
  var PARALLEL_BUSY_MS = 2000;
  /// 悬停多久才弹：鼠标扫过桌面不该弹。
  var PARALLEL_ENTER_MS = 180;
  /// 离开之后 350ms 内又回到同一个热区 = 想接着看，不再等那 180ms。
  var PARALLEL_LEAVE_MS = 350;
  /// 热区最多几个：再多就合并成「+N」（竖着堆到半屏高不是好主意）。
  var PARALLEL_MAX_CHIPS = 4;
  /// 流式文字最多 10 次/秒 重画（四个子 agent 同时流式时别把主线程占满）。
  var PARALLEL_TEXT_MS = 100;

  function parallelTitle(turn) {
    // 会话的标题就是它的第一句话——子 agent 的任务就写在里面。
    var sid = turn.session_id || '';
    var title = parallel.titles[sid] || '';
    if (!title) {
      var list = state.sessions || [];
      for (var i = 0; i < list.length; i++) {
        if (list[i] && list[i].id === sid) { title = list[i].title || ''; break; }
      }
    }
    if (title && title !== '新会话') return title;
    // 侧栏还不认识这个会话（或者标题还是占位符）：自己去会话索引里取一次
    // 标题——很轻，只拿列表。下一轮渲染就用上真名字了。
    parallelAskTitle(sid);
    return '轮次 ' + String(turn.turn_id || '').slice(0, 8);
  }

  /// 会话索引里的一次查询：编排器刚建的会话，侧栏还没来得及认。
  function parallelAskTitle(sid) {
    if (!sid || parallel.asked[sid]) return;
    if (!state.workspace) return;
    parallel.asked[sid] = true;
    var wid = state.workspace.id;
    api('api/workspaces/' + encodeURIComponent(wid) + '/sessions').then(function (d) {
      (d.sessions || []).forEach(function (s) {
        if (s && s.id && s.title) parallel.titles[s.id] = s.title;
      });
      parallelSync();
    }, function () {});
  }

  function parallelStateLabel(kind) {
    if (kind === 'running') return '进行中';
    if (kind === 'done') return '完成';
    if (kind === 'failed') return '失败';
    if (kind === 'stopped') return '已停';
    if (kind === 'budget') return '到预算';
    if (kind === 'interrupted') return '被中断';
    return String(kind || '');
  }

  /// 这个工作区里**正在跑**的、除了当前会话之外的那些轮次（最新在前）。
  /// 屏幕上的这一轮在对话里，不该在这里再出现一次。
  function parallelList() {
    var wid = state.workspace && state.workspace.id;
    var mine = state.session && state.session.id;
    var out = [];
    (parallel.turns || []).forEach(function (t) {
      if (!t || !t.turn_id) return;
      if (t.state !== 'running') return;             // 结束即消失
      if (wid && t.workspace_id && t.workspace_id !== wid) return;
      if (mine && t.session_id === mine) return;
      out.push(t);
    });
    return out;
  }

  function currentParallelTurn(id) {
    var list = parallel.turns || [];
    for (var i = 0; i < list.length; i++) {
      if (list[i] && list[i].turn_id === id) return list[i];
    }
    return null;
  }

  function refreshParallel() {
    if (!state.workspace) { parallelHideDom(); return Promise.resolve([]); }
    return api('api/turns').then(function (d) {
      parallel.turns = (d && d.turns) || [];
      parallelSync();
      return parallel.turns;
    }, function () { return []; });
  }

  /// 轮询到新句柄之后：重画热区、维护事件流、必要时收起浮层。
  function parallelSync() {
    if (!state.workspace) { parallelHideDom(); return; }
    var list = parallelList();
    var shown = list.slice(0, PARALLEL_MAX_CHIPS);   // 最新的几个（数组最新在前）
    var rest = list.length - shown.length;
    var ids = {};
    list.forEach(function (t) { ids[t.turn_id] = true; });
    // 走掉的轮次：它的过程与卡片都不该再占内存。
    Object.keys(parallel.logs).forEach(function (id) { if (!ids[id]) delete parallel.logs[id]; });
    Object.keys(parallel.text).forEach(function (id) { if (!ids[id]) delete parallel.text[id]; });
    Object.keys(parallel.stuck).forEach(function (id) { if (!ids[id]) delete parallel.stuck[id]; });
    // 打开的那一轮已经结束：立刻收起（没有「完成」态可看）。
    if (parallel.open && parallel.open !== '+more' && !ids[parallel.open]) closePop();
    if (state.view === 'chat') renderHot(shown, rest);
    if (parallel.open && parallel.open !== '+more') {
      var still = currentParallelTurn(parallel.open);
      if (still && still.state === 'running') parallelPopFill(still);
      else closePop();
    }
    // 事件流：跑着的轮次各挂一条（先回放，再直播）。不在热区里的也挂着——
    // 热区腾出位置时它的过程已经在手上了，不用等回放。
    list.forEach(openParallelStream);
    Object.keys(parallel.streams).forEach(function (id) {
      if (!ids[id]) closeParallelStream(id);
    });
    parallelTimer(list.length ? PARALLEL_BUSY_MS : PARALLEL_IDLE_MS);
    parallelPlace();
  }

  /// 热区与浮层都不该再出现（没有 workspace、或者一个进行中的轮次都没有）。
  function parallelHideDom() {
    closePop();
    clearHot();
  }

  function clearHot() {
    var box = $('parallel-hot');
    if (box) { box.classList.add('hidden'); clear(box); }
    parallel.chips = {};
    parallel.moreEl = null;
  }

  /// 换页面：热区只在对话页出现。离开时**保留**已抓到的数据（回来立刻就有），
  /// 只是把浮块藏起来。
  function parallelOnView(name) {
    if (name === 'chat') { parallelSync(); subagentSync(); return; }
    closePop();
    var box = $('parallel-hot');
    if (box) box.classList.add('hidden');
    // 子 agent 的跑马灯也只在对话页出现（数据留着，回来立刻就有）。
    var sbox = $('subagent-panel');
    if (sbox) sbox.classList.add('hidden');
  }

  /// 热区：一个进行中的轮次一个，最新那个贴着输入框（最下面）。
  function renderHot(shown, rest) {
    var box = $('parallel-hot');
    if (!box) return;
    if (!shown.length) { parallelHideDom(); return; }
    box.classList.remove('hidden');
    // 数组最新在前，热区最新在最下 —— 反过来排（「+N」因此自然落在最上面，
    // 它代表的是更早的那些）。
    var order = shown.slice().reverse();
    var want = {};
    order.forEach(function (t) { want[t.turn_id] = true; });
    Object.keys(parallel.chips).forEach(function (id) { if (!want[id]) removeChip(id); });
    order.forEach(function (t, i) {
      var entry = parallelChip(t);
      // 顺序不对才动 DOM（insertBefore 不重建节点，事件流写的行还在）。
      if (box.children[i] !== entry.el) box.insertBefore(entry.el, box.children[i] || null);
    });
    if (rest > 0) {
      var more = parallelMoreChip();
      more.textContent = '+' + rest;
      if (box.children[0] !== more) box.insertBefore(more, box.children[0] || null);
    } else if (parallel.moreEl && parallel.moreEl.parentNode) {
      parallel.moreEl.parentNode.removeChild(parallel.moreEl);
    }
  }

  /// 一个热区。**原地更新**：标题变了才写文字、才量宽度。
  function parallelChip(turn) {
    var id = turn.turn_id || '';
    var entry = parallel.chips[id];
    if (!entry) {
      var chip = el('button', 'pz-chip');
      chip.type = 'button';
      chip.dataset.turnId = id;
      var title = el('span', 'pz-title');
      var text = el('span', 'pz-title-text');
      title.appendChild(text);
      chip.appendChild(el('span', 'pz-spin', '⟳'));
      chip.appendChild(title);
      chip.onmouseenter = function () { parallelHover(id); };
      chip.onmouseleave = parallelUnhover;
      // 新轮次：脉一下，让人注意到右下来了东西。
      chip.classList.add('is-new');
      chip.addEventListener('animationend', function () { chip.classList.remove('is-new'); });
      entry = { el: chip, text: text, title: '', over: false };
      parallel.chips[id] = entry;
    }
    var name = parallelTitle(turn);
    if (entry.title !== name) {
      entry.title = name;
      entry.text.textContent = name;
      entry.text.classList.remove('is-over');
      // 只在标题变化时量一次：窗口写死 5em，超了才滚（每次都量会白摆一次布局）。
      requestAnimationFrame(function () {
        var win = entry.text.parentNode;
        if (!win || !entry.text.isConnected) return;
        if (entry.text.offsetWidth > win.clientWidth + 1) entry.text.classList.add('is-over');
      });
    }
    return entry;
  }

  function removeChip(id) {
    var entry = parallel.chips[id];
    if (entry && entry.el.parentNode) entry.el.parentNode.removeChild(entry.el);
    delete parallel.chips[id];
  }

  /// 「+N」：编号比它大的热区都是更早的轮次，悬停只列标题（过程要在各自的
  /// 会话里看，这里不摊开——否则又变成占满屏幕的那块面板）。
  function parallelMoreChip() {
    if (!parallel.moreEl) {
      var chip = el('button', 'pz-chip pz-more');
      chip.type = 'button';
      chip.onmouseenter = function () { parallelHover('+more'); };
      chip.onmouseleave = parallelUnhover;
      parallel.moreEl = chip;
    }
    return parallel.moreEl;
  }

  /// 悬停 180ms 才弹。**打开之后不因鼠标离开而收起**——要能读 6-7 行、
  /// 要能点「展开」翻日志；收起只有三条路：「关闭」、点浮层外、悬停另一个热区。
  function parallelHover(key) {
    if (parallel.open === key) return;
    clearTimeout(parallel.enterTimer);
    // 刚离开不久又回来（350ms 内）= 想接着看，不再等那 180ms。
    var wait = (Date.now() - parallel.leftAt < PARALLEL_LEAVE_MS) ? 0 : PARALLEL_ENTER_MS;
    parallel.enterTimer = setTimeout(function () {
      parallel.enterTimer = 0;
      parallelOpen(key);
    }, wait);
  }
  function parallelUnhover() {
    clearTimeout(parallel.enterTimer);
    parallel.enterTimer = 0;
    parallel.leftAt = Date.now();
  }

  function parallelOpen(key) {
    var pop = $('parallel-pop');
    if (!pop || parallel.open === key) return;
    if (key === '+more') {
      parallel.open = '+more';
      parallel.card = null;
      renderMorePop();
    } else {
      var turn = currentParallelTurn(key);
      if (!turn || turn.state !== 'running') return;   // 刚跑完的：不弹了
      parallel.open = key;
      parallelPopRender(turn, true);
    }
    pop.classList.remove('hidden');
    parallelPlace();
  }

  function closePop() {
    if (parallel.popTimer) { clearTimeout(parallel.popTimer); parallel.popTimer = 0; }
    parallel.open = null;
    parallel.card = null;
    var pop = $('parallel-pop');
    if (pop) { pop.classList.add('hidden'); clear(pop); }
  }

  /// 「+N」的浮层：只有标题（早的在前）。
  function renderMorePop() {
    var pop = $('parallel-pop');
    if (!pop) return;
    clear(pop);
    var head = el('div', 'pz-head');
    head.appendChild(el('span', 'pz-name', '还有 ' +
      Math.max(0, parallelList().length - PARALLEL_MAX_CHIPS) + ' 个在跑'));
    head.appendChild(btn('pz-close', '关闭', closePop));
    var list = el('ul', 'pz-more-list');
    parallelList().slice(PARALLEL_MAX_CHIPS).reverse().forEach(function (t) {
      list.appendChild(el('li', 'pz-more-item', parallelTitle(t)));
    });
    pop.appendChild(head);
    pop.appendChild(list);
  }

  /// 浮层里的那张卡片。**原地更新**：每两秒刷一次句柄，若每次都重建 DOM，
  /// 事件流写进去的行就落到了已经脱离页面的节点上——面板会一直是空的。
  function parallelPopRender(turn, fresh) {
    var pop = $('parallel-pop');
    if (!pop) return;
    var id = turn.turn_id || '';
    if (fresh || !parallel.card || parallel.card.id !== id) {
      clear(pop);
      var head = el('div', 'pz-head');
      var name = el('span', 'pz-name', '');
      head.appendChild(name);
      head.appendChild(btn('pz-close', '关闭', closePop));
      var card = el('div', 'parallel-card');
      card.dataset.turnId = id;
      var chead = el('div', 'parallel-card-head');
      var state = el('span', 'parallel-state', '');
      var elapsed = el('span', 'parallel-elapsed', '');
      var toggle = btn('parallel-toggle', '展开', function () {
        if (!parallel.card) return;
        parallel.card.big = !parallel.card.big;
        var t = currentParallelTurn(parallel.card.id);
        if (t) parallelPopFill(t);
        parallelPlace();
      });
      chead.appendChild(state);
      chead.appendChild(elapsed);
      chead.appendChild(toggle);
      var log = el('div', 'parallel-log');
      log.addEventListener('scroll', function () {
        if (!parallel.card || parallel.card.log !== log) return;
        // 用户自己往上翻了：别再把他拽回最新一行。
        parallel.stuck[parallel.card.id] =
          log.scrollHeight - log.scrollTop - log.clientHeight < 8;
      });
      card.appendChild(chead);
      card.appendChild(log);
      pop.appendChild(head);
      pop.appendChild(card);
      parallel.card = { id: id, name: name, state: state, elapsed: elapsed,
                        toggle: toggle, log: log, shown: 0, textRow: null, big: false };
      parallel.stuck[id] = true;       // 刚打开：先给最新的几行
    }
    parallelPopFill(turn);
  }

  /// 卡片头（状态/时长/展开）+ 过程（新行追加，旧的画过不重画）。
  function parallelPopFill(turn) {
    var entry = parallel.card;
    if (!entry || entry.id !== (turn.turn_id || '')) return;
    var id = entry.id;
    var name = parallelTitle(turn);
    if (entry.name.textContent !== name) entry.name.textContent = name;
    entry.state.textContent = parallelStateLabel(turn.state);
    entry.state.className = 'parallel-state parallel-state-' + (turn.state || 'running');
    entry.elapsed.textContent = turn.elapsed_ms ? fmtMs(turn.elapsed_ms) : '';
    entry.toggle.textContent = entry.big ? '收起' : '展开';
    entry.log.className = 'parallel-log' + (entry.big ? ' big' : '');
    var lines = parallel.logs[id] || [];
    for (var i = entry.shown; i < lines.length; i++) {
      entry.log.appendChild(el('div', lines[i].cls, lines[i].text));
    }
    entry.shown = lines.length;
    var said = parallel.text[id];
    if (said) {
      if (!entry.textRow) { entry.textRow = el('div', 'parallel-text'); entry.log.appendChild(entry.textRow); }
      if (entry.textRow.textContent !== said) entry.textRow.textContent = said;
    }
    // 贴底：默认给最后几行（否则跑了 20 分钟的轮次只会看到第一条工具调用）。
    if (parallel.stuck[id] !== false) entry.log.scrollTop = entry.log.scrollHeight;
  }

  /// 流式文字与日志行合并成 ~10 次/秒 重画；没打开的那一轮一个 DOM 都不碰。
  function parallelPopSoon() {
    if (parallel.popTimer) return;
    parallel.popTimer = setTimeout(function () {
      parallel.popTimer = 0;
      if (!parallel.open || parallel.open === '+more') return;
      var turn = currentParallelTurn(parallel.open);
      if (turn) parallelPopFill(turn);
    }, PARALLEL_TEXT_MS);
  }

  /// 轮询的节奏：有轮次时快一点（2 秒），没有时慢一点（6 秒）。
  /// **不能停**——停了就听不见「又有一轮跑起来了」，热区会一直不出现。
  function parallelTimer(ms) {
    if (parallel.timer && parallel.timerMs === ms) return;
    if (parallel.timer) { clearInterval(parallel.timer); parallel.timer = null; }
    parallel.timerMs = ms;
    parallel.timer = setInterval(function () {
      if (document.hidden) return;      // 看不见的时候不折腾服务端
      refreshParallel();
    }, ms);
  }

  function openParallelStream(turn) {
    var id = turn.turn_id;
    if (!id || parallel.streams[id]) return;
    var es;
    try {
      es = new EventSource(apiUrl('api/turns/' + encodeURIComponent(id) + '/events?since=0'));
    } catch (e) { return; }
    parallel.streams[id] = es;
    es.onmessage = function (ev) {
      var frame = null;
      try { frame = JSON.parse(ev.data); } catch (e) { return; }
      parallelFrame(id, frame);
    };
    es.onerror = function () {
      // 这一轮结束了（服务端把流关了），或者服务端没了。
      closeParallelStream(id);
    };
  }

  function closeParallelStream(id) {
    var es = parallel.streams[id];
    if (!es) return;
    try { es.close(); } catch (e) { /* 已经断了 */ }
    delete parallel.streams[id];
  }

  /// 一帧事件 → 浮层上的一行。
  function parallelLine(id, cls, text) {
    if (!parallel.logs[id]) parallel.logs[id] = [];
    parallel.logs[id].push({ cls: cls, text: text });
    if (parallel.open === id) parallelPopSoon();
  }

  function parallelFrame(id, frame) {
    var type = (frame && frame.type) || '';
    if (type === 'content_delta' || type === 'reasoning_delta') {
      parallel.text[id] = (parallel.text[id] || '') + (frame.text || '');
      if (parallel.open === id) parallelPopSoon();
      return;
    }
    if (type === 'tool_call') {
      parallelLine(id, 'parallel-line parallel-tool',
                  '· ' + (frame.name || '工具') + parallelArgs(frame.arguments));
    } else if (type === 'tool_result') {
      parallelLine(id, 'parallel-line parallel-result' + (frame.ok === false ? ' bad' : ''),
                   (frame.ok === false ? '✗ ' : '✓ ') + (frame.name || '') +
                   (frame.elapsed_ms ? '（' + fmtMs(frame.elapsed_ms) + '）' : ''));
    } else if (type === 'done') {
      parallelLine(id, 'parallel-line parallel-done', '这一轮结束了');
      loadWorkspaceTokens();
    } else if (type === 'error') {
      parallelLine(id, 'parallel-line parallel-error', frame.message || '出错了');
      loadWorkspaceTokens();
    } else if (type === 'stopped') {
      parallelLine(id, 'parallel-line parallel-warn', '被停下了');
      loadWorkspaceTokens();
    } else if (type === 'budget') {
      parallelLine(id, 'parallel-line parallel-warn', '到预算了');
      loadWorkspaceTokens();
    }
  }

  function parallelArgs(args) {
    if (!args) return '';
    // 参数有的是字符串（有的是对象）——两种都要能读。
    var text = (typeof args === 'string') ? args : JSON.stringify(args);
    if (text.length > 80) text = text.slice(0, 80) + '…';
    return ' ' + text;
  }

  /// 锚点：**发送按钮的右缘 + composer 的顶边**。宽屏上对话列是居中的
  /// （max-width 780/1040），锚视口右下角的话热区会孤零零飘在空白里；
  /// 锚发送按钮则和输入框那一列在同一条线上，窄屏也不会贴到屏幕边缘。
  function parallelAnchor() {
    var wrap = document.querySelector('.composer-wrap');
    var col = wrap ? wrap.querySelector('.chat-col') : null;
    var send = $('send');
    if (!col) return null;
    var r = col.getBoundingClientRect();
    if (!r.width && !r.height) return null;      // 不在对话页 / 被隐藏
    var s = send ? send.getBoundingClientRect() : null;
    // 发送按钮拿不到（被隐藏）时退回对话列的内边距内侧。
    var rightEdge = (s && s.width) ? s.right : (r.right - 24);
    return {
      right: Math.max(8, window.innerWidth - rightEdge),
      bottom: Math.max(8, window.innerHeight - r.top + 12)
    };
  }

  /// 定位：热区贴右下；浮层贴在热区上方一行，太高就夹回视口。
  /// 用 right + 写死的 width —— left + max-width 会把浮层压成一列单字
  /// （和 .turn-tip 同一个坑，见 showTurnTip 的注释）。
  function parallelPlace() {
    var a = parallelAnchor();
    var box = $('parallel-hot');
    if (!a || !box) return;
    box.style.right = a.right + 'px';
    box.style.bottom = a.bottom + 'px';
    var pop = $('parallel-pop');
    if (!pop || pop.classList.contains('hidden')) return;
    // 浮层要落在**整摞热区**的上面，不是某一个热区的上面——否则它会盖住
    // 上面那几个热区，鼠标就没法移到它们上面去切换。
    var stack = box.offsetHeight || 30;
    // 窗口不高时（远端桌面、小窗口）先压浮层的高度：从热区顶到**顶栏下缘**
    // 就这么多地方，50vh 硬顶会让浮层压到顶栏上，连会话名都看不见。
    var bar = document.getElementById('topbar');
    var ceil = (bar ? bar.getBoundingClientRect().bottom : 0) + 8;
    var avail = Math.max(96, window.innerHeight - a.bottom - stack - 4 - ceil);
    pop.style.maxHeight = Math.min(Math.round(window.innerHeight * 0.5), avail) + 'px';
    var h = pop.offsetHeight;
    var bottom = a.bottom + stack + 4;                  // 整摞热区上方
    var limit = window.innerHeight - h - ceil;          // 再兜一次底（不压顶栏）
    pop.style.right = a.right + 'px';                   // 右缘和热区对齐
    pop.style.bottom = Math.max(8, Math.min(bottom, limit)) + 'px';
  }

  /// 同一帧里的多次请求合并成一次（resize 会连着来好几下）。
  function parallelPlaceSoon() {
    if (parallel.raf) return;
    parallel.raf = requestAnimationFrame(function () {
      parallel.raf = 0;
      parallelPlace();
    });
  }

  /* ---------- 4a-1) 流式渲染的成本 ----------
     一段回答在流式期间是「一个 md 块，text 一直在长」。以前每来一个 delta 就把
     整块重新跑一遍 markdown 解析、再 innerHTML 换掉：单次成本随回答长度线性增长，
     整轮下来就是 O(n²)——回答越长越卡，Firefox 尤其明显（它会直接提示
     「此网页拖慢了您的 firefox」，鼠标也跟着卡）。三个改动：
       * mdBlockHtml()：块级缓存。结构变化导致整块重建时，没变过的段落不用重解析。
       * 纯文本快路径：只有一段普通文字时直接改文本节点，不重跑 markdown、不重建
         DOM（光标动画也不会被重启）。
       * 节流：带 markdown 的段落最多每 100ms 重渲染一次；本轮结束时一定补上最终
         文本，所以不会少显示内容。
  */
  var MD_RENDER_MS = 100;
  var MD_INLINE_MARKERS = /[*_`\[\]()!~$\\]/;
  /// 这段文字会不会被 markdown 改写？不会的话就能当成纯文本直接写进文本节点。
  function isPlainText(t) {
    if (!t) return true;
    if (MD_INLINE_MARKERS.test(t)) return false;
    if (t.indexOf('\n') >= 0) return false;
    if (/^\s*(#|[-+>]\s|\d+[.)]\s)/.test(t)) return false;
    return true;
  }
  /// 渲染结果里只有一个 <p>、且里面只有一个文本节点 => 可以直接改这个节点。
  function plainTextNode(mdEl) {
    if (!mdEl) return null;
    var ps = mdEl.querySelectorAll('p');
    if (ps.length !== 1) return null;
    var p = ps[0];
    if (p.childNodes.length !== 1) return null;
    var n = p.firstChild;
    return (n && n.nodeType === 3) ? n : null;
  }
  /// 段落渲染结果的缓存（挂在块对象上：流式期间块是同一个，只是 text 在长）。
  function mdBlockHtml(b) {
    if (b._mdText === b.text) return b._mdHtml;
    var html = renderMarkdown(b.text || '');
    b._mdText = b.text;
    b._mdHtml = html;
    return html;
  }
  function assistantNode(msg, outputs, keyPrefix, isLive) {
    var wrap = el('div', 'msg assistant' + (isLive ? ' streaming' : ''));
    if (isLive) wrap.dataset.live = '1';
    // 轨迹行默认折叠，放在最前面：先看到「这一轮做了什么」再看正文。
    if (msg.trajectory && !isLive) {
      wrap.appendChild(trajectoryRow(msg.trajectory, keyPrefix + ':traj'));
    }
    if (msg.reasoning) wrap.appendChild(reasoningRow(msg.reasoning, keyPrefix + ':reason', isLive && !msg.content));
    var blocks = msg.blocks;
    if (!blocks) {
      blocks = [];
      if (msg.content) blocks.push({ type: 'md', text: msg.content });
      (msg.tool_calls || []).forEach(function (tc) { blocks.push({ type: 'tool', tc: tc }); });
    }
    blocks.forEach(function (b, idx) {
      if (b.type === 'md') {
        if (!b.text) return;
        var md = el('div', 'md');
        md.innerHTML = mdBlockHtml(b);
        if (isLive && !state.ended && idx === blocks.length - 1) md.appendChild(el('span', 'stream-caret'));
        wrap.appendChild(md);
      } else if (b.type === 'notice') {
        // 重试提示带着倒计时：文本每次重画都按剩下的时间重算，DOM 里另存一份
        // 数据（data-retry），这样秒针只改文字、不用重画整块对话。
        var notice = el('div', 'msg-notice', b.retry ? retryNoticeText(b.retry) : b.text);
        if (b.retry) notice.setAttribute('data-retry', JSON.stringify(b.retry));
        wrap.appendChild(notice);
      } else {
        var tc = b.tc;
        wrap.appendChild(toolRowView(tc, outputs[tc.id] || null, keyPrefix + ':t:' + tc.id, tc.status === 'running' && !outputs[tc.id]));
      }
    });
    return wrap;
  }
  /// A user bubble: text plus any attached images. Optimistic (just-sent)
  /// messages carry a data URL; reloaded ones carry a workspace path served by
  /// the /raw route.
  /* ---------- 本轮产出（下载链接） ----------
     工具写出的文档、渲染出的图表/视频，都记在会话的 artifacts 里（带 turn 编号）。
     只在这一轮的最终回答下面列出来：会话里攒了 50 个文件也不该铺满屏幕。 */
  var ARTIFACT_LABEL = {
    image: '图片', video: '视频', audio: '音频', document: '文档',
    data: '数据', archive: '压缩包', other: '文件'
  };
  function artifactIcon(kind) {
    if (kind === 'image') return '▣';
    if (kind === 'video') return '▶';
    if (kind === 'audio') return '♪';
    if (kind === 'document') return '▤';
    if (kind === 'data') return '▦';
    if (kind === 'archive') return '▧';
    return '▢';
  }
  function downloadUrl(path, inline) {
    return apiUrl('api/workspaces/' + encodeURIComponent(state.workspace.id) +
      '/download?path=' + encodeURIComponent(path) + (inline ? '&inline=1' : ''));
  }
  /// 把工作区里的一个文件存到本地。
  function downloadWorkspaceFile(path) {
    var a = document.createElement('a');
    a.href = downloadUrl(path, false);
    a.setAttribute('download', '');
    a.click();
  }
  /// 这一轮的产出：turn 为 0（导入的历史记录）时按「全部」处理，但只在最后一条
  /// 助手消息下显示一次。
  function artifactsForTurn(turn) {
    return (state.artifacts || []).filter(function (a) {
      if (!a || !a.path) return false;
      return turn > 0 ? (a.turn || 0) === turn : true;
    });
  }
  function currentTurnNumber() {
    var n = 0;
    state.messages.forEach(function (m) { if (m.role === 'user') n++; });
    return n;
  }
  /// How many rows are shown before the list folds itself away. A turn that
  /// produced 40 screenshots should not push the conversation off the screen.
  var ARTIFACT_PREVIEW = 5;
  function artifactStrip(items, opts) {
    if (!items.length) return null;
    opts = opts || {};
    var box = el('div', 'artifacts');
    var head = el('div', 'artifacts-head');
    head.appendChild(el('span', 'a-title', '本轮产出'));
    head.appendChild(el('span', 'a-count', items.length + ' 个文件'));
    var toggle = null;
    if (items.length > ARTIFACT_PREVIEW) {
      toggle = btn('a-toggle', '展开全部 ' + items.length + ' 个', function () {
        var open = box.classList.toggle('open');
        toggle.textContent = open ? '收起' : '展开全部 ' + items.length + ' 个';
      });
      head.appendChild(toggle);
    }
    box.appendChild(head);
    var list = el('ul', 'artifacts-list');
    items.forEach(function (a) {
      var li = el('li', 'artifact');
      var kind = a.kind || 'other';
      li.appendChild(el('span', 'a-ico ' + kind, artifactIcon(kind)));
      var name = el('span', 'a-name', String(a.path).split('/').pop());
      name.title = a.path;
      li.appendChild(name);
      li.appendChild(el('span', 'a-meta',
        (ARTIFACT_LABEL[kind] || '文件') + ' · ' + fmtBytes(a.bytes || 0)));
      var link = document.createElement('a');
      link.className = 'a-dl';
      link.href = downloadUrl(a.path, false);
      link.setAttribute('download', '');
      link.textContent = '下载';
      link.title = '下载 ' + a.path;
      li.appendChild(link);
      // 图片和视频可以直接在浏览器里预览，省一次下载。
      if (kind === 'image' || kind === 'video' || kind === 'audio') {
        var view = btn('a-view', '查看', function () {
          if (kind === 'image') { openImageViewer(downloadUrl(a.path, true), a.path); return; }
          window.open(downloadUrl(a.path, true), '_blank', 'noopener');
        });
        view.title = '在浏览器里打开 ' + a.path;
        li.appendChild(view);
      }
      list.appendChild(li);
    });
    box.appendChild(list);
    if (items.length > ARTIFACT_PREVIEW) box.classList.add('folded');
    if (opts.truncated) {
      box.appendChild(el('div', 'a-note', '文件太多，只列出了部分；完整清单见会话目录'));
    }
    return box;
  }

  /* ---------- 选择控件：AI 在最终回答里提出选项时，给一排可点的按钮 ----------
     模型问「选哪个」时（"两个方案，请挑一个：1. … 2. …"），纯文本要用户
     自己抄一遍。这里把**同一批选项**再摆成按钮：点一下就等于替用户回了那
     一句，这一轮接着往下走。

     认法很窄是有意的：认错了比没有更糟（正文里的清单被当成选项，用户一点
     就是替他做了个决定）。要同时满足：
       ① 选项是消息**末尾**的一段连续列表（2~8 条、每条一行、不长、顶格）；
       ② 紧挨着列表的那句在问「选哪个」——以冒号/问号收尾，且带
          请选择/挑一个/回复/要哪个/which/choose 这类口气。
     认不出就不给按钮（用户照旧手打）。 */
  var CHOICE_MAX_ITEMS = 8;
  var CHOICE_MAX_ITEM_LEN = 120;
  var CHOICE_CUE_MAX = 80;
  var CHOICE_TAIL_MAX = 40;
  var CHOICE_ITEM_RE = /^(\s{0,3})((?:[-*+]|\d{1,2}[.)、]|[A-H][.)]|[（(]\d{1,2}[）)]|[①-⑩]))\s+(.+?)\s*$/;
  var CHOICE_CUE_RE = /(请选择|请选|选一下|选一个|选哪个|挑一下|挑一个|挑哪个|回复|回哪个|要哪个|想要哪个|哪个方案|哪一种|哪一项|which\s+one|choose|pick\s+one|select\s+one|option\s+[a-z0-9])/i;
  // 「可以多选」和「选一个」是两件事：单选点一下就回那句；多选要勾几项再一起回。
  var CHOICE_MULTI_RE = /(可多选|可以多选|能多选|多选|可选多个|选择多个|挑多个|最多选|最多能选|多个都行|all that apply|select multiple|multiple)/i;

  /// 这句话是不是在问「选哪个」：以冒号/问号收尾，且带「选择/挑/回复/哪个」这类口气。
  function isChoiceCue(line, maxLen) {
    if (!line) return false;
    var t = line.trim();
    if (!t || t.length > (maxLen || CHOICE_CUE_MAX)) return false;
    if (!/[：:？?]\s*$/.test(t)) return false;
    return CHOICE_CUE_RE.test(t);
  }

  /// 一条助手消息的正文（落盘的消息只有 content；流式冻结下来的带 blocks）。
  function assistantText(m) {
    if (!m) return '';
    if (m.content) return m.content;
    if (m.blocks && m.blocks.length) {
      var parts = [];
      m.blocks.forEach(function (b) { if (b && b.type === 'md' && b.text) parts.push(b.text); });
      return parts.join('\n');
    }
    return '';
  }

  /// 从一条回答里认出「模型给的选项」。认不出返回 null。
  function parseChoiceOptions(text) {
    if (!text) return null;
    var lines = String(text).replace(/\r\n?/g, '\n').split('\n');
    // 围栏代码块里的行不算（那是代码，不是选项）。
    var inFence = false, fenced = [];
    lines.forEach(function (ln) {
      if (/^\s*(```|~~~)/.test(ln)) { inFence = !inFence; fenced.push(true); return; }
      fenced.push(inFence);
    });
    while (lines.length && !lines[lines.length - 1].trim()) lines.pop();
    if (lines.length < 2) return null;

    /// 从 endIdx 往上收一段连续的列表行。缩进不一致说明有子项，那不是一组选项。
    function scanList(endIdx) {
      var items = [], indent = null;
      for (var i = endIdx; i >= 0; i--) {
        if (fenced[i]) break;
        var m = lines[i].match(CHOICE_ITEM_RE);
        if (!m) break;
        if (indent === null) indent = m[1];
        else if (m[1] !== indent) break;
        items.unshift({ marker: m[2], text: m[3] });
      }
      return { items: items, start: endIdx - items.length + 1 };
    }
    /// 列表上面最近的一句（空行不算）——问句通常在那儿。
    function leadAbove(startIdx) {
      for (var b = startIdx - 1; b >= 0; b--) {
        if (lines[b].trim()) return lines[b].trim();
      }
      return '';
    }

    var end = lines.length - 1;
    var cand = scanList(end);
    var cue = leadAbove(cand.start);
    // 另一种排法：列表在前、问句在后（"1. … 2. …\n你选哪个？"）。
    if (cand.items.length < 2 && end >= 1) {
      var alt = scanList(end - 1);
      var tail = lines[end].trim();
      if (alt.items.length >= 2 && isChoiceCue(tail, CHOICE_TAIL_MAX)) {
        cand = alt;
        cue = tail;
      }
    }
    if (cand.items.length < 2 || cand.items.length > CHOICE_MAX_ITEMS) return null;
    for (var k = 0; k < cand.items.length; k++) {
      if (!cand.items[k].text || cand.items[k].text.length > CHOICE_MAX_ITEM_LEN) return null;
    }
    if (!isChoiceCue(cue)) return null;
    var out = [];
    for (var q = 0; q < cand.items.length; q++) {
      var it = cand.items[q];
      // 列表符号不进按钮（"- 用 Redis" 显示成 "用 Redis"），但编号/字母留着：
      // 模型常说「回复 A 或 B」，字母是它自己给的对应关系。
      var marker = (it.marker === '-' || it.marker === '*' || it.marker === '+') ? '' : it.marker + ' ';
      out.push({
        text: it.text,
        label: marker + it.text.replace(/\*\*|__|`/g, '').replace(/\s+/g, ' ').trim()
      });
    }
    // 单选还是多选？看问句那口气：出现「可多选/最多选两项…」就是多选。
    // 只看列表上方那两行 + 问句 + 选项本身，远处正文里的「多选」不算。
    var ctx = lines.slice(Math.max(0, cand.start - 2), cand.start).join('\n') + '\n' + cue + '\n';
    for (var z = 0; z < cand.items.length; z++) ctx += cand.items[z].text + '\n';
    // 「最多选**一个**」「只能选一个」说的还是单选：先把这类说法摘掉，
    // 别让「最多选」这三个字把它判成多选（否则给 radio 弹出一排 checkbox）。
    var ctx1 = ctx.replace(/最多(?:能)?选\s*[一1]\s*(?:个|项|条)?/g, '')
                   .replace(/只(?:能|可以)?选\s*[一1]\s*(?:个|项|条)?/g, '');
    // 明说「单选」时，以它为准。
    var single = /单选|one\s+choice|only\s+one/i.test(ctx);
    var multi = !single && CHOICE_MULTI_RE.test(ctx1);
    return { options: out, multi: multi };
  }

  /// 一排可点的选项按钮。
  ///   单选（默认）：radio —— 点一下是**选中**（不是发送）：选中的内容写进
  ///     输入框，用户按回车/点「发送」才发出这一轮。
  ///   多选（问句里说「可多选」）：checkbox —— 勾几项都行，同样只写进输入框。
  /// 表单控件只管取值；「提交」是用户自己的动作。
  function choiceControl(options, multi) {
    var box = el('div', 'msg-choices');
    if (multi) box.classList.add('multi');
    box.appendChild(el('span', 'choices-label',
                        multi ? '可多选（选完按回车）：' : '选一个（选完按回车）：'));
    var row = el('div', 'choices-row');
    // 这批选项的标识：换了问题（选项文字不同）就重来，别把上一题的勾带过来。
    var key = options.map(function (o) { return o.text; }).join('\u0001');
    var sel = state.choice;
    var picked = (sel && sel.key === key && sel.multi === multi) ? sel.texts.slice() : [];
    var items = [];
    options.forEach(function (opt) {
      var b = el('button', 'choice-btn');
      b.type = 'button';
      b.appendChild(el('span', 'choice-mark'));
      b.appendChild(document.createTextNode(opt.label));
      b.setAttribute('role', multi ? 'checkbox' : 'radio');
      var on = picked.indexOf(opt.text) >= 0;
      if (on) b.classList.add('checked');
      b.setAttribute('aria-checked', on ? 'true' : 'false');
      b.title = (multi ? '勾上这项：' : '选这项：') + opt.text;
      b.setAttribute('aria-label', '选择：' + opt.label);
      b.onclick = function () {
        if (multi) {
          var at = picked.indexOf(opt.text);
          if (at >= 0) picked.splice(at, 1); else picked.push(opt.text);
        } else {
          picked = [opt.text];      // radio：只有一个，另一个自动取消
        }
        stageChoice(key, picked, multi);
        paint();
      };
      items.push({ btn: b, text: opt.text });
      row.appendChild(b);
    });
    box.appendChild(row);
    /// 勾选状态变了：radio 取消另一个、checkbox 增减对勾。
    function paint() {
      items.forEach(function (it) {
        var on = picked.indexOf(it.text) >= 0;
        it.btn.classList.toggle('checked', on);
        it.btn.setAttribute('aria-checked', on ? 'true' : 'false');
      });
    }
    /// 忘掉这个选择（输入框里那段被改了，或者已经发出去了）：对勾一起去掉。
    function forget() {
      picked = [];
      paint();
    }
    choicePaint = forget;           // 输入框被改动时要把对勾去掉
    return box;
  }

  /// 把选中的内容写进输入框 —— **不发送**。用户按回车/点「发送」才发出去。
  /// 换了一个选项时，上一次写进去的那段被换成新的（不是追加两段）；
  /// 用户自己写的那部分原样留着。
  function stageChoice(key, texts, multi) {
    var ta = $('input');
    var sel = state.choice;
    if (!sel || sel.key !== key || sel.multi !== multi) {
      sel = state.choice = { key: key, multi: multi, texts: [], staged: null };
    }
    var cur = ta.value;
    if (sel.staged) {
      // 上一段还在原位就把它摘掉（位置对不上 —— 用户动过它 —— 就别乱动，
      // 剩下的当成用户自己写的）。
      if (cur.substr(sel.staged.start, sel.staged.text.length) === sel.staged.text) {
        cur = cur.slice(0, sel.staged.start) + cur.slice(sel.staged.start + sel.staged.text.length);
      } else {
        sel.staged = null;
      }
    }
    sel.texts = texts;
    var joined = multi ? texts.join('、') : (texts[0] || '');
    var rest = cur.replace(/^\s+/, '').replace(/\s+$/, '');
    var next = joined ? (joined + (rest ? ' ' + rest : '')) : rest;
    ta.value = next;
    sel.staged = joined ? { text: joined, start: 0 } : null;
    autoGrow();
    ta.focus();
    try { ta.setSelectionRange(next.length, next.length); } catch (e) { /* 老浏览器没有 */ }
  }

  /// 选中的内容已经发出去了（或用户改了输入框把它删了）：忘掉这个选择。
  function clearChoice() {
    state.choice = null;
    if (choicePaint) choicePaint();
  }

  function userNode(m) {
    var node = el('div', 'msg user');
    if (m.content) node.appendChild(el('div', null, m.content));
    if (m.images && m.images.length) {
      var strip = el('div', 'msg-images');
      m.images.forEach(function (img) {
        var src = img.dataUrl;
        if (!src && img.path && state.workspace) {
          src = apiUrl('api/workspaces/' + encodeURIComponent(state.workspace.id) +
            '/raw?path=' + encodeURIComponent(img.path));
        }
        if (!src) return;
        var node2 = document.createElement('img');
        node2.src = src;
        node2.alt = '图片';
        // 缩略图只是索引：双击（或回车）按原图尺寸打开。单击不动，避免误触。
        node2.classList.add('zoomable');
        node2.tabIndex = 0;
        node2.title = '双击查看原图';
        node2.setAttribute('role', 'button');
        node2.ondblclick = function (e) {
          e.preventDefault();
          openImageViewer(src, '图片');
        };
        node2.onkeydown = function (e) {
          if (e.key === 'Enter' || e.key === ' ') {
            e.preventDefault();
            openImageViewer(src, '图片');
          }
        };
        strip.appendChild(node2);
      });
      if (strip.childNodes.length) node.appendChild(strip);
    }
    return node;
  }

  /* ---------- 图片查看器（双击缩略图看原图） ---------- */
  // 缩略图受 240x180 限制，看不清截图里的文字。双击后按**原图像素尺寸**显示
  // （width/height:auto + max-*:none），比视口大就滚动查看——缩放会让 1px 的
  // 分隔线糊掉，而看截图时那正是要找的东西。
  var imageViewer = { open: false };
  function openImageViewer(src, alt) {
    var box = $('image-viewer');
    var img = $('image-viewer-img');
    if (!box || !img || !src) return;
    box.classList.remove('hidden');
    imageViewer.open = true;
    img.src = src;
    img.alt = alt || '图片';
    $('image-viewer-meta').textContent = '加载中…';
    var describe = function () {
      if (!img.naturalWidth) return;
      var box = $('image-viewer');
      // 原图比视口大时不缩放（缩了就看不清 1px 的线），而是允许滚动，并把这件事说出来。
      var big = img.naturalWidth > box.clientWidth || img.naturalHeight > box.clientHeight;
      var meta = $('image-viewer-meta');
      meta.textContent = img.naturalWidth + ' × ' + img.naturalHeight + ' px · 原图尺寸' +
        (big ? ' · 可滚动查看' : '') + ' · 点击背景或按 Esc 关闭';
      meta.classList.toggle('large', big);
    };
    if (img.complete && img.naturalWidth) describe();
    else img.onload = describe;
    // 打开前把焦点放到图片上，Esc 才收得到（键盘用户从缩略图进来）。
    setTimeout(function () { img.focus(); }, 0);
  }
  function closeImageViewer() {
    if (!imageViewer.open) return false;
    var box = $('image-viewer');
    var img = $('image-viewer-img');
    box.classList.add('hidden');
    imageViewer.open = false;
    img.onload = null;
    img.removeAttribute('src');   // 释放可能很大的原图
    return true;
  }

  /* ---------- 产出文件（artifacts） ---------- */
  function setArtifacts(items, truncated) {
    state.artifacts = (items || []).filter(function (a) { return a && a.path; });
    state.artifactsTruncated = !!truncated;
    renderChat();
  }

  /* ---------- 4a) 任务列表（todo） ----------
     复杂任务由 agent 用 toolkit_todo 分解成阶段；这里只负责呈现和让人手动勾选。
     数据来自三处：打开会话时的 session.todos、SSE 的 todo 事件、以及本地勾选后的
     PUT 响应，三者都走 setTodos()，所以看到的状态永远是同一份。 */
  function setTodos(items, opts) {
    opts = opts || {};
    state.todos = (items || []).filter(function (t) { return t && String(t.text || '').trim(); });
    var done = 0;
    state.todos.forEach(function (t) { if (t.status === 'done') done++; });
    state.todoDone = done;
    state.todoTotal = state.todos.length;
    // 同步侧栏里的「3/7」：不改会话文件，只更新内存里的那份索引。
    if (state.session) {
      state.sessions.forEach(function (s) {
        if (s.id === state.session.id) {
          s.todo_total = state.todoTotal;
          s.todo_done = state.todoDone;
        }
      });
      if (!opts.noSidebar) renderSessions();
    }
    // 新任务开始（还有没做完的）就展开：进度是这一轮的重点，不该藏在折叠里。
    if (!opts.keepCollapsed && state.todos.length && done < state.todos.length) {
      state.todoCollapsed = false;
    }
    renderTodos();
  }
  /// 还没做完的步骤有几个（做完了的不算）。
  function todoUnfinished(items) {
    var n = 0;
    (items || []).forEach(function (t) { if (t && t.status !== 'done') n++; });
    return n;
  }
  /// 上一轮留下的步骤：计划在回合结束时关掉了，但这些步骤还在，下一轮会接着做。
  function setTodoCarry(items) {
    state.todoCarry = (items || []).filter(function (t) { return t && String(t.text || '').trim(); });
    renderTodos();
  }
  function renderTodos() {
    var panel = $('todo-panel');
    if (!panel) return;
    // 全部做完就不再占地方了：任务面板贴在输入框上方，一整列删除线既占地方又没有
    // 下一步可看。做完就收起来，下一轮不再显示（侧栏的「6/6」和会话里的记录还在，
    // 想看历史随时能翻会话）。
    var allDone = state.todoTotal > 0 && state.todoDone === state.todoTotal;
    // 面板在没有计划、但上一轮留下了步骤时也要露出来：那是「还剩什么」的唯一入口。
    panel.classList.toggle('hidden',
      (!state.todos.length || allDone) && !state.todoCarry.length);
    panel.classList.toggle('collapsed', !!state.todoCollapsed);
    $('todo-head').setAttribute('aria-expanded', state.todoCollapsed ? 'false' : 'true');
    $('todo-count').textContent = state.todoDone + '/' + state.todoTotal;
    $('todo-count').classList.toggle('all-done',
      state.todoTotal > 0 && state.todoDone === state.todoTotal);
    var pct = state.todoTotal ? Math.round(state.todoDone * 100 / state.todoTotal) : 0;
    $('todo-bar').style.width = pct + '%';
    $('todo-bar').parentNode.title = '已完成 ' + state.todoDone + ' / ' + state.todoTotal +
      '（' + pct + '%）';
    var list = $('todo-list');
    clear(list);
    state.todos.forEach(function (t, i) {
      var li = el('li', 'todo-item ' + (t.status || 'pending'));
      var mark = el('span', 'todo-mark',
        t.status === 'done' ? '✓' : (t.status === 'active' ? '●' : '○'));
      mark.setAttribute('aria-hidden', 'true');
      li.appendChild(mark);
      li.appendChild(el('span', 'todo-text', t.text));
      li.title = t.status === 'done' ? '已完成（点击改回未完成）'
        : (t.status === 'active' ? '进行中（点击标记完成）' : '未开始（点击标记完成）');
      li.tabIndex = 0;
      li.setAttribute('role', 'checkbox');
      li.setAttribute('aria-checked', t.status === 'done' ? 'true' : 'false');
      var toggle = function () { toggleTodo(i); };
      li.onclick = toggle;
      li.onkeydown = function (e) {
        if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); toggle(); }
      };
      list.appendChild(li);
    });
    // 上一轮留下的步骤
    var left = $('todo-left');
    if (left) {
      left.classList.toggle('hidden', !state.todoCarry.length);
      if (state.todoCarry.length) {
        var box = $('todo-left-text');
        clear(box);
        box.appendChild(el('span', null, '上一轮结束时还有 ' + todoUnfinished(state.todoCarry) +
          ' 个步骤没做完（下一轮会接着做）：'));
        state.todoCarry.forEach(function (t, i) {
          var step = el('span', 'todo-left-step ' + (t.status || 'pending'), t.text);
          step.title = t.status === 'done' ? '已完成（点击改回未完成）' : '未完成（点击标记完成）';
          step.onclick = function () { toggleCarry(i); };
          box.appendChild(step);
        });
      }
    }
  }

  /* ---------- 子 agent（toolkit_subagent） ----------
     一轮里被拆开的子任务：每个一行，标题 + ro/rw + 状态点 + 秒数。
     数据来自内核的 subagent 事件（phase=plan/start/tool/result/done），
     跟着 SSE 走，不打断正在生成的回答。正文流不转发（四个子 agent 的
     token 同时灌一个气泡没法读），要看正文去它自己的会话。 */
  function subagentByIndex(index) {
    for (var i = 0; i < state.subagents.length; i++) {
      if (state.subagents[i].index === index) return state.subagents[i];
    }
    return null;
  }
  /// 一个 subagent 事件：按 phase 更新对应子任务的状态。
  ///
  /// 事件都带着子任务的 index（还有它自己的会话 id），所以这里按 index 找
  /// 那一条，把它的状态、正文、思考、工具调用都攒起来。攒下来的东西就是
  /// 「点开卡片看到的实时会话」——父轮次的 SSE 里转发过来的，不用另开通道。
  function setSubagents(ev) {
    if (ev.phase === 'plan') {
      // 任务定了：先把清单铺出来，每个都还是「未开始」。
      var list = ev.tasks || [];
      state.subagents = list.map(function (t) {
        return {
          index: t.index,
          title: t.title || '',
          mode: t.mode || 'rw',
          status: 'pending',
          elapsed_ms: 0,
          chars: 0,
          session_id: '',
          // 子任务自己说的话（正文 / 思考）和它的工具调用。
          content: '',
          reasoning: '',
          tools: [],
          error: '',
          // 它自己那一整段会话（磁盘上那份）：闭包提示词 + 它自己的回答。
          // 抽屉里的「实时」是这一轮转发过来的镜像；这份是它自己的会话。
          session_msgs: null
        };
      });
    } else if (ev.phase === 'start') {
      var one = subagentByIndex(ev.index);
      if (one) { one.status = 'running'; one.session_id = ev.session_id || ''; }
      // 会话 id 是这一条才到的，抽屉里的「打开完整会话」等它：重画一次。
      if (state.subagentOpen === ev.index) scheduleSubagentRender();
    } else if (ev.phase === 'delta') {
      // 子任务自己的一个字（一段思考）。攒起来：展开时能逐字看到它在干什么。
      var d = subagentByIndex(ev.index);
      if (d) {
        if (ev.kind === 'reasoning') d.reasoning += (ev.text || '');
        else d.content += (ev.text || '');
        if (state.subagentOpen === ev.index) scheduleSubagentRender();
      }
    } else if (ev.phase === 'tool') {
      // 一次工具调用：先记下调用（stage=call），结果回来时（stage=result）
      // 把这一行标成成功或失败。
      var tl = subagentByIndex(ev.index);
      if (tl) {
        if (!tl.tools) tl.tools = [];
        if (ev.stage === 'call') {
          tl.tools.push({
            name: ev.name || '', args: ev.args || '', id: ev.id || '',
            ok: null, elapsed_ms: 0
          });
        } else if (ev.stage === 'result') {
          var hit = null;
          for (var i = tl.tools.length - 1; i >= 0; i--) {
            if (ev.id && tl.tools[i].id === ev.id) { hit = tl.tools[i]; break; }
          }
          if (!hit) hit = tl.tools[tl.tools.length - 1];
          if (hit) {
            hit.ok = ev.ok !== false;
            hit.elapsed_ms = ev.elapsed_ms || 0;
          }
        }
        if (state.subagentOpen === ev.index) scheduleSubagentRender();
      }
    } else if (ev.phase === 'final') {
      // 子任务自己收尾了（转发过来的 done/stopped 改名而来）。
      var f = subagentByIndex(ev.index);
      if (f) {
        if (ev.content && !f.content) f.content = ev.content;
        if (ev.cancelled) f.status = 'cancelled';
        if (state.subagentOpen === ev.index) scheduleSubagentRender();
      }
    } else if (ev.phase === 'error') {
      var er = subagentByIndex(ev.index);
      if (er) er.error = ev.message || '子任务出错';
    } else if (ev.phase === 'result') {
      // 跑完了：它自己那个会话的内容这时才是全的，重读一次。
      var rf = subagentByIndex(ev.index);
      if (rf) loadSubagentSession(rf, true);
      var r = subagentByIndex(ev.index);
      if (r) {
        r.status = ev.cancelled ? 'cancelled' : (ev.ok ? 'done' : 'failed');
        r.elapsed_ms = ev.elapsed_ms || 0;
        r.chars = ev.chars || 0;
        r.artifacts = ev.artifacts || [];
        if (state.subagentOpen === ev.index) scheduleSubagentRender();
      }
    } else if (ev.phase === 'done') {
      // 池子空了：还没报结果的（没跑起来的）算没跑成。
      state.subagents.forEach(function (t) {
        if (t.status === 'pending' || t.status === 'running') t.status = 'skipped';
      });
    }
    renderSubagents();
  }
  /// 跑马灯上的一枚：状态点 + 标题 + ro/rw + 秒数。
  ///
  /// data-index 是它自己的号：跑马灯的**回卷副本**也是真牌子（点哪一枚都
  /// 展开那一个），所以点击用事件委托读这个属性，而不是给每个节点挂 onclick
  /// （副本是克隆出来的，onclick 不会跟着克隆走）。
  function subagentItem(t) {
    var li = el('li', 'subagent-item');
    var mark = el('span', 'subagent-mark');
    mark.setAttribute('aria-hidden', 'true');
    li.appendChild(mark);
    li.appendChild(el('span', 'subagent-text'));
    li.appendChild(el('span', 'subagent-mode'));
    // 秒数**始终占位**（宽度写死）：否则它一出现，牌子就变宽，跑马灯的
    // 位移量跟着变，整条会跳一下。
    li.appendChild(el('span', 'subagent-time'));
    updateSubagentItem(li, t);
    return li;
  }

  /// 把一枚牌子更新成某个子任务现在的样子——**原地改，不换节点**。
  ///
  /// 这一条是「点牌子没反应」的根因：以前每来一个事件就把整个列表 clear()
  /// 重建一遍（子任务是**逐字**来的，delta 一字一个），mousedown 与 mouseup
  /// 于是落在两个不同的节点上，浏览器把 click 派发给它们的共同祖先，
  /// closest('.subagent-item') 落空 —— 看着像点了没反应。
  function updateSubagentItem(li, t) {
    if (!li || !t) return;
    var status = t.status || 'pending';
    var cls = 'subagent-item ' + status;
    if (li.className !== cls) li.className = cls;
    if (li.dataset.index !== String(t.index)) li.dataset.index = String(t.index);
    var mark = li.children[0];
    var text = li.children[1];
    var mode = li.children[2];
    var time = li.children[3];
    var glyph = status === 'done' ? '\u2713' :
      (status === 'failed' ? '\u2715' :
      (status === 'running' ? '\u25cf' :
      (status === 'cancelled' ? '\u2013' : '\u25cb')));
    if (mark.textContent !== glyph) mark.textContent = glyph;
    if (text.textContent !== t.title) text.textContent = t.title;
    var m = t.mode === 'ro' ? 'ro' : 'rw';
    if (mode.textContent !== m) mode.textContent = m;
    var secs = t.elapsed_ms ? (t.elapsed_ms / 1000).toFixed(1) + 's' : '';
    if (time.textContent !== secs) time.textContent = secs;
    var tip = t.title + '（' + (t.mode === 'ro' ? '只读' : '读写') + '）';
    if (status === 'done') tip += '：完成';
    else if (status === 'failed') tip += '：失败';
    else if (status === 'cancelled') tip += '：被取消';
    else if (status === 'running') tip += '：进行中';
    else if (status === 'skipped') tip += '：没跑起来';
    tip += '（点开看它这一轮在说什么）';
    li.title = tip;
  }

  /// 跑马灯的排布：一份真的 + 若干份回卷的副本。
  ///
  /// 副本是**跑马灯能无缝接上**的前提：整条横着滚，滚过一份的宽度就接上
  /// 下一份，中间不留白。副本跟真牌子一模一样（点哪一枚都展开那一个），
  /// 只是对读屏软件隐藏（aria-hidden），免得同一批任务被念两遍。
  function renderSubagents() {
    var panel = $('subagent-panel');
    if (!panel) return;
    var list = $('subagent-list');
    var echo = $('subagent-list-echo');
    if (!list) return;
    // 真牌子：只增删、只改内容，**不重建**（重建 = 牌子点不动，见 updateSubagentItem）。
    while (list.children.length > state.subagents.length) list.removeChild(list.lastChild);
    state.subagents.forEach(function (t, i) {
      var li = list.children[i];
      if (!li) { li = subagentItem(t); list.appendChild(li); }
      else updateSubagentItem(li, t);
    });
    if (echo) {
      // 回卷副本：份数由 subagentFit 管（那边才知道要几份才够宽），这里只改内容。
      var n = state.subagents.length;
      for (var i = 0; i < echo.children.length && n; i++) {
        updateSubagentItem(echo.children[i], state.subagents[i % n]);
      }
    }
    var done = 0;
    state.subagents.forEach(function (t) {
      // skipped 也算「有结果了」：池子被取消时没跑起来的那些就是 skipped，
      // 不数它们的话计数永远停在 0/N，看着像卡住了。
      if (t.status === 'done' || t.status === 'failed' || t.status === 'cancelled' ||
          t.status === 'skipped') done++;
    });
    var count = $('subagent-count');
    if (count) count.textContent = done + '/' + state.subagents.length;
    // 先亮再量：隐藏时（display:none）量出来的宽度是 0。
    subagentSync();
    subagentFit();
  }

  /// 跑马灯的几何：滚多远、滚多宽。
  ///
  /// 一份内容有多宽（C），窗口有多宽（W）：滚一整份 C 就接上下一份，所以
  /// 位移量必须是 **C**，不是窗口宽——差一点也不接缝（百分比是按整条算的，
  /// 不对）。窗口装不下一份时，回卷的副本要加到足够长（K 份），滚到最后
  /// 一份也不会露出空白。
  function subagentFit() {
    var track = $('subagent-track');
    var list = $('subagent-list');
    var echo = $('subagent-list-echo');
    var win = document.querySelector('.subagent-marquee');
    if (!track || !list || !echo || !win) return;
    // 一份内容有多宽：**逐项量**（宽 + 右外边距）。scrollWidth 不可靠 ——
    // flex 容器最后一项的外边距算不算进去，各家浏览器不一样。
    var one = 0;
    for (var i = 0; i < list.children.length; i++) {
      var it = list.children[i];
      var mr = parseFloat(getComputedStyle(it).marginRight) || 0;
      one += it.offsetWidth + mr;
    }
    if (!one || !state.subagents.length) {
      track.classList.remove('is-scrolling');
      return;
    }
    var w = win.clientWidth || 1;
    // 总共要几份才够：滚到最后时，窗口里还得有一份的内容（1 + W/C）。
    var need = Math.max(2, Math.ceil(1 + w / one));
    var want = state.subagents.length * (need - 1);
    while (echo.children.length < want) {
      echo.appendChild(subagentItem(state.subagents[echo.children.length % state.subagents.length]));
    }
    while (echo.children.length > want) echo.removeChild(echo.lastChild);
    track.style.setProperty('--sa-shift', (-one) + 'px');
    // 速度恒定：一份越宽，跑完一份的时间越长（不然快的快、慢的慢）。
    track.style.setProperty('--sa-dur', Math.max(12, Math.min(60, one / 30)) + 's');
    // 只在「该不该滚」变了时才动这个类 —— 去掉再加会让 CSS 动画从头开始，
    // 每来一个 SSE 事件（正文字幕）整条就跳回起点。
    var scroll = state.subagents.length > 1;
    if (scroll !== track.classList.contains('is-scrolling')) {
      track.classList.toggle('is-scrolling', scroll);
    }
  }

  /// 跑马灯的锚点：对话列的**左**缘 + composer 的顶边。
  ///
  /// 右下角那摞灰色胶囊是「同工作区的其它活跃主题」（并行轮次），跑马灯是
  /// 「这一轮拆出来的子 agent 池」——位置分左右、颜色分蓝灰，两眼分得开。
  function subagentAnchor() {
    var wrap = document.querySelector('.composer-wrap');
    var col = wrap ? wrap.querySelector('.chat-col') : null;
    if (!col) return null;
    var r = col.getBoundingClientRect();
    if (!r.width && !r.height) return null;      // 不在对话页 / 被隐藏
    return {
      left: Math.max(8, Math.round(r.left + 24)),
      bottom: Math.max(8, Math.round(window.innerHeight - r.top + 12))
    };
  }

  function subagentPlace() {
    var box = $('subagent-panel');
    if (!box) return;
    // 拖过的位置说了算：不然每来一个 SSE 事件就被拽回锚点，等于拖不动。
    var p = state.subagentPos;
    if (p) {
      var w = box.offsetWidth || 0;
      var h = box.offsetHeight || 0;
      var left = Math.min(Math.max(4, p.left), Math.max(4, window.innerWidth - w - 4));
      var top = Math.min(Math.max(4, p.top), Math.max(4, window.innerHeight - h - 4));
      state.subagentPos = { left: left, top: top };
      box.style.left = left + 'px';
      box.style.top = top + 'px';
      box.style.bottom = 'auto';
    } else {
      var a = subagentAnchor();
      if (!a) return;
      box.style.left = a.left + 'px';
      box.style.bottom = a.bottom + 'px';
      box.style.top = 'auto';
    }
    subagentDrawerPlace();
  }

  /// 抽屉（点开某个子任务的那块）贴在跑马灯**上方**：它只盖住一小块，
  /// 不像从前那样从顶栏铺到底、把半个屏幕都盖住（那样父轮次还在跑，
  /// 人却什么都点不着 —— 看着就像卡住了）。
  function subagentDrawerPlace() {
    var box = $('subagent-drawer');
    var band = $('subagent-panel');
    if (!box || !band || box.classList.contains('hidden')) return;
    var b = band.getBoundingClientRect();
    var w = box.offsetWidth || 0;
    var h = box.offsetHeight || 0;
    var left = Math.min(Math.max(8, b.left), Math.max(8, window.innerWidth - w - 8));
    var top = b.top - h - 8;                       // 默认在带子上方
    if (top < 8) top = Math.min(window.innerHeight - h - 8, b.bottom + 8);
    box.style.left = left + 'px';
    box.style.top = Math.max(8, top) + 'px';
  }

  /* ---------- 浮窗的拖动 ----------
     按住带子上**不是牌子**的地方（标题、计数、空白）拖动；牌子留给点击。
     拖动时记下位置，之后锚点不再把它拽回去。 */
  var subagentDrag = null;
  function subagentDragStart(e) {
    if (e.button !== 0) return;
    var box = $('subagent-panel');
    if (!box) return;
    if (e.target && e.target.closest && e.target.closest('.subagent-item')) return;
    var r = box.getBoundingClientRect();
    subagentDrag = { dx: e.clientX - r.left, dy: e.clientY - r.top };
    box.classList.add('dragging');
    e.preventDefault();
  }
  function subagentDragMove(e) {
    if (!subagentDrag) return;
    var box = $('subagent-panel');
    var w = box.offsetWidth || 0;
    var h = box.offsetHeight || 0;
    var left = Math.min(Math.max(4, e.clientX - subagentDrag.dx), Math.max(4, window.innerWidth - w - 4));
    var top = Math.min(Math.max(4, e.clientY - subagentDrag.dy), Math.max(4, window.innerHeight - h - 4));
    state.subagentPos = { left: left, top: top };
    subagentPlace();
  }
  function subagentDragEnd() {
    if (!subagentDrag) return;
    var box = $('subagent-panel');
    if (box) box.classList.remove('dragging');
    subagentDrag = null;
  }
  var subagentPlaceRaf = 0;
  function subagentPlaceSoon() {
    if (subagentPlaceRaf) return;
    subagentPlaceRaf = requestAnimationFrame(function () {
      subagentPlaceRaf = 0;
      subagentPlace();
    });
  }
  var subagentFitRaf = 0;
  function subagentFitSoon() {
    if (subagentFitRaf) return;
    subagentFitRaf = requestAnimationFrame(function () {
      subagentFitRaf = 0;
      subagentFit();
    });
  }

  /// 只有「这一轮还在跑」且「人正在对话页」时才亮。
  function subagentSync() {
    var box = $('subagent-panel');
    if (!box) return;
    var show = state.subagents.length > 0 && state.view === 'chat';
    box.classList.toggle('hidden', !show);
    if (!show) return;
    subagentPlace();
  }

  /* ---------- 子 agent 的实时会话（抽屉） ----------
     点子 agent 那一行，抽屉从右边滑出来，盖在对话上面：父轮次还在跑，
     它的气泡、滚动位置、输入框都原样留在下面，回来时一点没动。
     「返回主会话」把它关掉。 */
  var subagentRenderTimer = null;
  function scheduleSubagentRender() {
    if (subagentRenderTimer) return;
    // 正文是逐字来的：重画 markdown 太频繁，攒 80ms 一次就够了。
    subagentRenderTimer = setTimeout(function () {
      subagentRenderTimer = null;
      renderSubagentDrawer();
    }, 80);
  }
  function openSubagent(index) {
    var one = subagentByIndex(index);
    if (!one) return;
    state.subagentOpen = index;
    renderSubagentDrawer();
    var box = $('subagent-drawer');
    if (box) box.classList.remove('hidden');
    subagentDrawerPlace();
    // 它自己的会话：展开要看的「会话内容」在这里（闭包提示词 + 它的回答）。
    loadSubagentSession(one, true);
  }

  /// 子 agent 自己的会话（磁盘上那份）。
  ///
  /// 抽屉顶上的工具调用和思考是这一轮**转发**过来的实时镜像；会话内容是它
  /// 自己那个会话里的东西：闭包提示词（它被派去做什么）和它的回答。
  /// 子会话是真落盘的（create_session 建了它，run_turn 一路存），所以直接
  /// 读它的会话 API —— 不必另开一条通道。
  function loadSubagentSession(one, force) {
    if (!one || !one.session_id) return;
    if (one.session_msgs && !force) return;
    api('api/sessions/' + encodeURIComponent(one.session_id)).then(function (d) {
      if (!d) return;
      one.session_msgs = d.messages || [];
      if (state.subagentOpen === one.index) scheduleSubagentRender();
    }, function () {});
  }
  function closeSubagent() {
    state.subagentOpen = -1;
    if (subagentRenderTimer) { clearTimeout(subagentRenderTimer); subagentRenderTimer = null; }
    var box = $('subagent-drawer');
    if (box) box.classList.add('hidden');
  }
  function renderSubagentDrawer() {
    var box = $('subagent-drawer');
    if (!box) return;
    var idx = state.subagentOpen;
    if (idx < 0) { box.classList.add('hidden'); return; }
    var one = subagentByIndex(idx);
    if (!one) { closeSubagent(); return; }
    var title = $('subagent-drawer-title');
    if (title) title.textContent = one.title || ('子任务 ' + (idx + 1));
    var meta = $('subagent-drawer-meta');
    if (meta) {
      var bits = [one.mode === 'ro' ? '只读' : '读写'];
      if (one.status === 'running') bits.push('进行中');
      else if (one.status === 'done') bits.push('完成');
      else if (one.status === 'failed') bits.push('失败');
      else if (one.status === 'cancelled') bits.push('被取消');
      if (one.elapsed_ms) bits.push((one.elapsed_ms / 1000).toFixed(1) + 's');
      if (one.session_id) bits.push(one.session_id);
      meta.textContent = bits.join(' · ');
    }
    // 抽屉是这一轮的实时镜像；子任务自己那一整段对话（闭包提示词、它的回答、
    // 它的轨迹）在它自己的会话里。给一条过去的路。
    var openBtn = $('subagent-drawer-open');
    if (openBtn) {
      openBtn.classList.toggle('hidden', !one.session_id);
      openBtn.onclick = function () {
        if (!one.session_id) return;
        // 故意开新标签页：父轮次还在抽屉底下跑，这个标签页得留着看它。子任务
        // 自己的会话在那边打开（?s=<id> 就是页面本来就认的深链）。弹窗被拦
        // 就退回当前标签页。
        var w = null;
        try {
          w = window.open(window.location.pathname + '?' + TOPIC_PARAM + '=' +
                          encodeURIComponent(one.session_id), '_blank');
        } catch (e) { w = null; }
        if (!w) openSession(one.session_id);
      };
    }
    var body = $('subagent-drawer-body');
    if (!body) return;
    var stick = body.scrollHeight - body.scrollTop - body.clientHeight < 40;
    clear(body);
    if (one.error) body.appendChild(el('div', 'subagent-drawer-error', one.error));
    // 工具调用：它在前面做了什么，比正文更能说明它在忙什么。
    if (one.tools && one.tools.length) {
      var tl = el('div', 'subagent-drawer-tools');
      one.tools.forEach(function (t) {
        var row = el('div', 'subagent-drawer-tool' +
          (t.ok === false ? ' bad' : (t.ok ? ' ok' : '')));
        row.appendChild(el('span', 'subagent-drawer-tool-name', t.name || '?'));
        if (t.args) row.appendChild(el('span', 'subagent-drawer-tool-args', t.args));
        if (t.ok !== null && t.ok !== undefined) {
          row.appendChild(el('span', 'subagent-drawer-tool-state',
            t.ok ? '\u2713' : '\u2715'));
        }
        if (t.elapsed_ms) {
          row.appendChild(el('span', 'subagent-drawer-tool-time',
            (t.elapsed_ms / 1000).toFixed(1) + 's'));
        }
        tl.appendChild(row);
      });
      body.appendChild(tl);
    }
    // 思考：折起来，要看再点开。
    if (one.reasoning) {
      var det = el('details', 'subagent-drawer-reason');
      det.appendChild(el('summary', null, '思考过程'));
      det.appendChild(el('pre', 'subagent-drawer-pre', one.reasoning));
      body.appendChild(det);
    }
    // 「派给它的活」：**只有磁盘上那个会话里才有**的东西 —— 内核写的那段
    // 闭包提示词（它被派去做什么）。实时镜像里没有它（转发过来的只有回答、
    // 思考和工具调用）。
    //
    // 它的回答**不在这里再画一遍**：下面「正文」那份就是（实时优先，落盘兜底）。
    // 两处都画，同一段话会出现两遍。
    var sessUser = [];
    var sessAnswer = '';
    if (one.session_msgs) {
      one.session_msgs.forEach(function (m) {
        if (!m || !m.role) return;
        if (m.role === 'user') sessUser.push(m);
        else if (m.role === 'assistant' && m.content && !sessAnswer) sessAnswer = m.content;
      });
    }
    if (sessUser.length) {
      var sess = el('div', 'subagent-drawer-session');
      sessUser.forEach(function (m) {
        var row = el('div', 'subagent-drawer-msg user');
        row.appendChild(el('div', 'subagent-drawer-msg-who', '派给它的活'));
        if (m.content) row.appendChild(el('div', 'subagent-drawer-msg-text', m.content));
        sess.appendChild(row);
      });
      body.appendChild(sess);
    }
    // 正文：它自己的回答（父模型最后拿到的那份结论）。实时镜像优先——它比
    // 落盘的更即时；还没说话时退回落盘的那份。
    var text = one.content || sessAnswer;
    if (!text) {
      body.appendChild(el('div', 'subagent-drawer-empty',
        one.status === 'running' ? '（正在跑，还没说话）' : '（它没有留下正文）'));
    } else {
      var md = el('div', 'subagent-drawer-md');
      md.innerHTML = renderMarkdown(text);
      body.appendChild(md);
    }
    if (stick) body.scrollTop = body.scrollHeight;
    // 内容长了（子任务还在跑）⇒ 高度变了，重新贴一次位置，别让它盖住带子。
    subagentDrawerPlace();
  }


  /// 勾掉上一轮留下的一个步骤：这一步把计划接了回来（用户接管了它），
  /// 下一轮就接着这份计划做。
  function toggleCarry(index) {
    if (!state.session || !state.workspace) return;
    var copy = state.todoCarry.slice();
    if (!copy[index]) return;
    copy[index] = { id: copy[index].id, text: copy[index].text,
                    status: copy[index].status === 'done' ? 'pending' : 'done' };
    api('api/sessions/' + encodeURIComponent(state.session.id) + '/todos',
      { method: 'PUT', body: { items: copy } }).then(function (d) {
        setTodos(d.items || [], { keepCollapsed: true });
        setTodoCarry(d.todo_carry || []);
      }, function (e) {
        toast('更新任务失败：' + e.message);
      });
  }
  /// 手动勾选一条：先本地更新（点完立刻有反馈），再把整份列表写回服务端。
  function toggleTodo(index) {
    if (!state.session || !state.workspace) return;
    var t = state.todos[index];
    if (!t) return;
    var copy = state.todos.slice();
    copy[index] = { id: t.id, text: t.text, status: t.status === 'done' ? 'pending' : 'done' };
    setTodos(copy, { keepCollapsed: true });
    api('api/sessions/' + encodeURIComponent(state.session.id) + '/todos',
      { method: 'PUT', body: { items: copy } }).then(function (d) {
        setTodos(d.items, { keepCollapsed: true });
      }, function (e) {
        toast('更新任务失败：' + e.message);
        if (state.session) openSession(state.session.id);
      });
  }

  /* ---------- 4b) 对话跳转索引（右侧轮次刻度） ----------
     一条用户消息 = 一个编号。悬停/聚焦弹出该条输入的前 64 个字符，点击滚到那一条；
     滚动时高亮当前视口所在的轮次。索引完全由 state.messages 推导，不额外请求服务端。 */
  var TURN_PREVIEW_CHARS = 64;
  var turnSpyFrame = 0;

  /// 取用户输入的前 64 个字符。先去掉行首空白，再按 Unicode 码点截断，避免把
  /// 表情切一半；换行折成空格，让 tip 保持紧凑。纯图片消息没有文字，给一个说明。
  function turnPreview(m) {
    var text = String(m && m.content != null ? m.content : '').replace(/\r\n?/g, '\n').replace(/^\s+/, '');
    var chars = Array.from ? Array.from(text) : text.split('');
    var cut = chars.length > TURN_PREVIEW_CHARS;
    var head = chars.slice(0, TURN_PREVIEW_CHARS).join('').replace(/\s+/g, ' ').trim();
    if (!head) return (m && m.images && m.images.length) ? '（图片消息）' : '（空消息）';
    return head + (cut ? '…' : '');
  }
  function turnList() {
    var out = [];
    for (var i = 0; i < state.messages.length; i++) {
      var m = state.messages[i];
      if (m && m.role === 'user') out.push({ mid: i, ord: out.length + 1, msg: m, preview: turnPreview(m) });
    }
    return out;
  }
  /// 选中的分叉点：下一条消息会先建一个从这一轮分出去的新会话，再发进去。
  /// 点同一编号、点 × 或按 Esc 都能取消——它只影响下一条消息。
  function clearForkPoint(silent) {
    if (!state.fork) return;
    state.fork = null;
    renderForkStrip();
    renderTurnIndex();
    if (!silent) toast('已取消分叉点');
  }
  function forkPointFor(sid, mid) {
    return state.fork && state.fork.sid === sid && state.fork.mid === mid ? state.fork : null;
  }
  function setForkPoint(t) {
    if (!state.session) return;
    state.fork = { sid: state.session.id, mid: t.mid, ord: t.ord, preview: t.preview };
    renderForkStrip();
    renderTurnIndex();
  }
  function renderForkStrip() {
    var strip = $('fork-strip');
    if (!strip) return;
    clear(strip);
    var f = state.fork;
    if (!f || !state.session || state.session.id !== f.sid) {
      strip.classList.add('hidden');
      updatePlaceholder();
      return;
    }
    strip.classList.remove('hidden');
    strip.appendChild(el('span', 'f-tag', '分叉点'));
    var text = el('span', 'f-text', '第 ' + f.ord + ' 条：' + f.preview);
    text.title = '下一条消息会写进一个从第 ' + f.ord + ' 条分出来的新会话；当前会话保持原样';
    strip.appendChild(text);
    var del = btn('f-cancel', '×', function () { clearForkPoint(); });
    del.title = '取消分叉点（也可以再点一次索引里的这个编号，或按 Esc）';
    del.setAttribute('aria-label', '取消分叉点');
    strip.appendChild(del);
    updatePlaceholder();
  }
  function hideTurnTip() {
    var tip = $('turn-tip');
    if (tip) tip.classList.add('hidden');
  }
  function showTurnTip(dot, ord, preview) {
    var tip = $('turn-tip');
    if (!tip) return;
    clear(tip);
    tip.appendChild(el('span', 'tip-idx', '第 ' + ord + ' 条' +
      (dot.classList.contains('fork') ? ' · 分叉点（再点取消）' : '')));
    tip.appendChild(el('span', 'tip-text', preview));
    tip.dataset.turn = String(ord);
    tip.classList.remove('hidden');
    var r = dot.getBoundingClientRect();
    if (!r.width && !r.height) { hideTurnTip(); return; }   // 索引条被窄屏隐藏时不该弹
    var top = r.top + r.height / 2;
    var h = tip.offsetHeight;
    // 贴边时把 tip 夹回视口，别让第一条/最后一条的提示被窗口切掉。
    top = Math.max(h / 2 + 8, Math.min(window.innerHeight - h / 2 - 8, top));
    // 用 right 而不是 left 定位：left + max-width 会让浏览器把「left 到视口右缘」
    // 当成可用宽度，索引条本来就贴着右边，提示会被压成一列单字。right 定位下宽度
    // 由 CSS 给定，锚在索引条左缘往左长。
    tip.style.left = 'auto';
    tip.style.right = (window.innerWidth - r.left + 10) + 'px';
    tip.style.top = top + 'px';
  }
  function updateActiveTurn() {
    var rail = $('turn-index');
    if (!rail || rail.classList.contains('hidden')) return;
    var dots = rail.querySelectorAll('.turn-dot');
    if (!dots.length) return;
    var active = dots.length - 1;
    if (!state.stickBottom) {
      // 视口顶部（留 24px 余量）之上最后一条用户消息就是「当前在读」的轮次。
      var s = $('chat-scroll');
      var base = s.getBoundingClientRect().top + 24;
      var nodes = $('messages').querySelectorAll('.msg.user');
      active = 0;
      for (var i = 0; i < nodes.length; i++) {
        if (nodes[i].getBoundingClientRect().top <= base) active = i;
        else break;
      }
    }
    for (var j = 0; j < dots.length; j++) dots[j].classList.toggle('active', j === active);
    rail.dataset.active = String(active + 1);
    var ad = dots[active];
    if (ad && rail.scrollHeight > rail.clientHeight) {
      var rt = rail.getBoundingClientRect(), ar = ad.getBoundingClientRect();
      if (ar.top < rt.top + 2) rail.scrollTop -= (rt.top + 2 - ar.top);
      else if (ar.bottom > rt.bottom - 2) rail.scrollTop += (ar.bottom - rt.bottom + 2);
    }
  }
  function scheduleTurnSpy() {
    if (turnSpyFrame) return;
    var raf = window.requestAnimationFrame || function (fn) { return setTimeout(fn, 16); };
    turnSpyFrame = raf(function () { turnSpyFrame = 0; updateActiveTurn(); });
  }
  function jumpToTurn(mid) {
    var s = $('chat-scroll');
    var node = $('messages').querySelector('.msg.user[data-mid="' + mid + '"]');
    if (!node) return;
    hideTurnTip();
    var top = node.getBoundingClientRect().top - s.getBoundingClientRect().top + s.scrollTop - 16;
    state.stickBottom = false;
    s.scrollTop = Math.max(0, top);
    updateActiveTurn();
    node.classList.add('turn-hit');
    setTimeout(function () { node.classList.remove('turn-hit'); }, 900);
  }
  function renderTurnIndex() {
    var rail = $('turn-index');
    if (!rail) return;
    var turns = turnList();
    clear(rail);
    hideTurnTip();
    if (turns.length < 2) {
      rail.classList.add('hidden');
      rail.removeAttribute('data-count');
      rail.removeAttribute('data-active');
      return;
    }
    rail.classList.remove('hidden');
    rail.dataset.count = String(turns.length);
    rail.setAttribute('aria-label', '对话跳转索引：共 ' + turns.length + ' 条用户消息');
    var sid = state.session ? state.session.id : null;
    turns.forEach(function (t) {
      var armed = !!forkPointFor(sid, t.mid);
      var dot = btn('turn-dot', String(t.ord), function () {
        jumpToTurn(t.mid);
        // 生成中按 Enter 只会排队，排队消息不携带分叉；这时只做跳转，避免
        // 让用户以为排进去的消息会进新会话。
        if (state.streaming) return;
        if (forkPointFor(sid, t.mid)) clearForkPoint(); else setForkPoint(t);
      });
      dot.classList.toggle('fork', armed);
      dot.setAttribute('aria-pressed', armed ? 'true' : 'false');
      dot.dataset.mid = String(t.mid);
      dot.dataset.turn = String(t.ord);
      dot.title = '第 ' + t.ord + ' 条：' + t.preview;
      dot.setAttribute('aria-label', '跳到第 ' + t.ord + ' 条：' + t.preview);
      dot.onmouseenter = function () { showTurnTip(dot, t.ord, t.preview); };
      dot.onmouseleave = hideTurnTip;
      dot.onfocus = function () { showTurnTip(dot, t.ord, t.preview); };
      dot.onblur = hideTurnTip;
      rail.appendChild(dot);
    });
    updateActiveTurn();
  }

  function renderChat() {
    var box = $('messages');
    // 整块重画会换掉思考面板，所以先记住用户把它放在哪：贴着底部（跟着最新
    // 输出走）还是自己往上滚了（在读旧内容）。重建后要接着这个状态。
    var oldReason = state.liveNode && state.liveNode.querySelector('.reasoning .reason-panel');
    var reasonFollow = !oldReason || panelAtBottom(oldReason);
    var reasonTop = oldReason ? oldReason.scrollTop : 0;
    clear(box);
    state.liveNode = null;
    state.liveView = null;
    if (!state.workspaces.length) { renderTurnIndex(); return; } // 空状态由添加工作区弹窗接管
    var outputs = {};
    state.messages.forEach(function (m) {
      if (m.role === 'tool' && m.tool_call_id) {
        outputs[m.tool_call_id] = { output: m.content, ok: m.ok !== false,
                                    cancelled: !!m.cancelled, elapsed_ms: m.elapsed_ms,
                                    started_at: m.started_at, timeout_ms: m.timeout_ms };
      }
    });
    // The final answer of the latest turn is the natural place for "here are the
    // files I produced": find that message first so the strip can be attached
    // after the loop (a turn can contain several assistant messages).
    var lastAssistant = -1;
    for (var k = state.messages.length - 1; k >= 0; k--) {
      if (state.messages[k] && state.messages[k].role === 'assistant') { lastAssistant = k; break; }
    }
    // 这一轮的最后一条回答还没被回答（它后面没有用户消息）→ 才给选择控件。
    var choicePending = false;
    if (lastAssistant >= 0) {
      choicePending = true;
      for (var cp = lastAssistant + 1; cp < state.messages.length; cp++) {
        if (state.messages[cp] && state.messages[cp].role === 'user') { choicePending = false; break; }
      }
    }
    // 子任务自己的会话：内核给它建了真会话，并把派它出来的父会话记在
    // subagent_parent 里。没有这条，用户进得去却回不来——会话列表是一份
    // 平铺的列表，看不出谁是谁的子任务。
    var parentId = state.session && state.session.subagent_parent;
    if (parentId) {
      var parent = null;
      for (var pi = 0; pi < (state.sessions || []).length; pi++) {
        if (state.sessions[pi].id === parentId) { parent = state.sessions[pi]; break; }
      }
      var pnote = el('div', 'msg-notice subagent-parent-notice');
      pnote.appendChild(el('span', 'subagent-parent-text',
        '这是子任务的会话' + (parent && parent.title ? '：' + parent.title : '')));
      pnote.appendChild(btn('subagent-parent-back', '← 返回父会话', function () {
        openSession(parentId);
      }));
      box.appendChild(pnote);
    }
    if (state.summaryUpto > 0) {
      // 早期消息已经折进摘要：模型看到的是摘要，这里还是全文，标一行免得误会。
      box.appendChild(el('div', 'msg-notice', state.summaryBytes > 0
        ? ('此会话的前 ' + num(state.summaryUpto) + ' 条消息已压缩为摘要（模型看到的是摘要）')
        : ('此会话的前 ' + num(state.summaryUpto) + ' 条消息已从模型的上下文里移除（没有摘要）')));
    }
    state.messages.forEach(function (m, i) {
      if (m.role === 'tool') return;                            // 工具消息只作为输出附加
      if (m.role === 'user') {
        var un = userNode(m);
        un.dataset.mid = String(i);
        box.appendChild(un);
      }
      else if (m.role === 'system') box.appendChild(el('div', 'msg system', m.content));
      else {
        var an = assistantNode(m, outputs, 'm' + i, false);
        box.appendChild(an);
        if (i === lastAssistant && !state.live) {
          // Only once the turn is over (no live bubble): while it runs, files are
          // still being produced and the list would jump around.
          var strip = artifactStrip(artifactsForTurn(currentTurnNumber()),
                                   { truncated: state.artifactsTruncated });
          if (strip) box.appendChild(strip);
          // AI 在这条最终回答里给了选项 → 同一批选项摆成按钮（点一下就回）。
          if (i === lastAssistant && !state.live && choicePending) {
            var parsed = parseChoiceOptions(assistantText(m));
            if (parsed) an.appendChild(choiceControl(parsed.options, parsed.multi));
          }
        }
      }
    });
    if (state.live) {
      state.liveNode = assistantNode(state.live, state.live.outputs, 'live', true);
      box.appendChild(state.liveNode);
      var liveReason = state.liveNode.querySelector('.reasoning .reason-panel');
      if (liveReason) {
        if (reasonFollow) scrollPanelBottom(liveReason);
        else liveReason.scrollTop = reasonTop;
      }
    }
    // 提示条放在**最后**：它说的是最后那一轮，放在顶上会被长对话卷出去，
    // 看不见——而看不见的提示等于没有提示。
    var notice = recoveryNotice(state.recovered);
    if (notice) box.appendChild(notice);
    if (state.streamError) box.appendChild(el('div', 'msg error', state.streamError));
    else if (!state.messages.length && !state.live) {
      var empty = el('div', 'chat-empty');
      empty.appendChild(el('div', 'big', state.session ? '还没有消息' : '开始一个新会话'));
      empty.appendChild(el('div', null, state.session ? '在下方输入内容开始对话。' : '直接输入内容，发送时会自动创建会话。'));
      box.appendChild(empty);
    }
    renderTurnIndex();
    renderForkStrip();
  }
  /// 流式渲染只在「结构」变化时才重建气泡；纯文字增长只更新最后一个段落。
  /// 以前每来一个 delta 就 assistantNode(...) 重建整个气泡：历史段落会被重新
  /// 跑一遍 markdown 解析，工具行也全部重建，于是一轮长回答的 DOM 工作量是
  /// O(段落数 × delta 数)。Firefox 的「此网页拖慢了您的 firefox」就是这么来的。
  function liveStructure(live) {
    var parts = [live.reasoning ? 'r' : '-'];
    for (var i = 0; i < live.blocks.length; i++) {
      var b = live.blocks[i];
      if (b.type === 'md') { parts.push(b.text ? 'md' : 'md0'); continue; }
      var tc = b.tc || {};
      var out = live.outputs && live.outputs[tc.id];
      parts.push('t:' + tc.id + ':' + (tc.status || '') + ':' +
        (out ? (out.ok === false ? 'fail' : 'ok') : '-') + ':' + (tc.started_at || ''));
    }
    parts.push(state.ended ? 'e' : 's');
    return parts.join('|');
  }
  /// Text of the last markdown block, plus how many markdown elements the block
  /// list should have produced - so an incremental update can tell whether the
  /// last .md element really is the block being streamed.
  function lastMdInfo(live) {
    var text = '';
    var rendered = 0;
    for (var i = 0; i < live.blocks.length; i++) {
      var b = live.blocks[i];
      if (b.type !== 'md') continue;
      if (b.text) { rendered++; text = b.text; }
    }
    return { text: text, rendered: rendered };
  }
  function lastBlockIsMd(live) {
    var n = live.blocks.length;
    return n > 0 && live.blocks[n - 1].type === 'md';
  }
  function buildLiveNode(live, reasonFollow, reasonTop) {
    var box = $('messages');
    var node = assistantNode(live, live.outputs, 'live', true);
    if (state.liveNode && state.liveNode.parentNode === box) box.replaceChild(node, state.liveNode);
    else box.appendChild(node);
    state.liveNode = node;
    var mds = node.querySelectorAll('.md');
    var info = lastMdInfo(live);
    var lastMd = mds.length ? mds[mds.length - 1] : null;
    state.liveView = {
      node: node,
      sig: liveStructure(live),
      mdEl: lastMd,
      mdRendered: info.rendered,
      mdText: info.text,
      mdPlain: plainTextNode(lastMd),
      reasonEl: node.querySelector('.reasoning .reason-panel'),
      reasonText: live.reasoning || ''
    };
    // 重建后思考面板回到顶部：贴着底部就继续跟最新输出，用户自己往上滚过
    // 就还回原处，别把他拽走。
    var reasonEl = state.liveView.reasonEl;
    if (reasonEl) {
      if (reasonFollow === false) reasonEl.scrollTop = reasonTop || 0;
      else scrollPanelBottom(reasonEl);
    }
    state.liveMdAt = 0;      // 重建后下一帧就渲染一次
  }
  function renderLive() {
    var box = $('messages');
    var hint = box.querySelector('.chat-empty');
    if (hint) hint.remove();
    if (!state.live) {
      if (state.liveNode && state.liveNode.parentNode) state.liveNode.parentNode.removeChild(state.liveNode);
      state.liveNode = null; state.liveView = null; return;
    }
    var live = state.live;
    var sig = liveStructure(live);
    var view = state.liveView;
    var info = lastMdInfo(live);
    var canPatch = view && view.node && view.node.parentNode === box && view.sig === sig &&
      view.mdEl && info.rendered === view.mdRendered;

    if (!canPatch) {
      // 结构变了（新增段落 / 思考开始 / 工具状态变化 / 本轮结束）：整块重建。
      // 重建会换掉思考面板，先记住用户把它放在哪（底部 = 继续跟最新输出，
      // 否则还回原处）。
      var oldPanel = view && view.reasonEl;
      var follow = !oldPanel || panelAtBottom(oldPanel);
      var keepTop = oldPanel ? oldPanel.scrollTop : 0;
      buildLiveNode(live, follow, keepTop);
      scrollMaybe();
      return;
    }

    // 结构没变：只有文字在增长。只碰最后一个段落与思考面板。
    if (info.text && info.text !== view.mdText) {
      var now = Date.now();
      var due = state.ended || !state.liveMdAt || (now - state.liveMdAt) >= MD_RENDER_MS;
      if (view.mdPlain && isPlainText(info.text)) {
        // 纯文本：直接改文本节点（不重跑 markdown、不重建 DOM、不重启光标动画）
        view.mdPlain.data = info.text;
        view.mdText = info.text;
      } else if (due) {
        view.mdEl.innerHTML = renderMarkdown(info.text);
        if (!state.ended && lastBlockIsMd(live)) view.mdEl.appendChild(el('span', 'stream-caret'));
        view.mdText = info.text;
        view.mdPlain = plainTextNode(view.mdEl);
        state.liveMdAt = now;
      }
    }
    // 本轮结束：光标（闪烁的那个小块）该收掉了。快路径不会重建 DOM，所以这里
    // 单独摘掉它。
    if (state.ended && view.mdEl) {
      var caret = view.mdEl.querySelector('.stream-caret');
      if (caret && caret.parentNode) caret.parentNode.removeChild(caret);
    }
    var reasoning = live.reasoning || '';
    if (view.reasonEl && reasoning !== view.reasonText) {
      // 面板开着就贴着最新一行走；用户自己往上滚过想读旧内容，就不动他。
      var wasBottom = panelAtBottom(view.reasonEl);
      view.reasonEl.textContent = reasoning;
      var summary = view.node.querySelector('.reasoning .tool-summary');
      if (summary) summary.textContent = reasoning.length + ' 字';
      view.reasonText = reasoning;
      if (wasBottom) scrollPanelBottom(view.reasonEl);
    }
    scrollMaybe();
  }

  /// 把一帧内的多次 DOM 变更合成一次：SSE 的 delta 经常比刷新率还密，
  /// 逐个渲染不仅慢，还会让浏览器判定页面「拖慢浏览器」。
  /// rAF 并不总是来：页面被遮挡 / 在后台标签页里时浏览器会挂起它（headless 下
  /// 导航回来也可能不再产生帧）。只靠 rAF 的话，事件还在收、state.live 还在长，
  /// 画面却一动不动——所以再挂一个 200ms 的看门狗：帧来了走帧（看门狗被取消），
  /// 帧不来也保证每 200ms 至少画一次。
  function scheduleLiveRender() {
    if (state.liveFrame) return;
    var ran = false;
    var run = function () {
      if (ran) return;
      ran = true;
      state.liveFrame = 0;
      if (state.liveRenderFallback) { clearTimeout(state.liveRenderFallback); state.liveRenderFallback = 0; }
      renderLive();
    };
    var raf = window.requestAnimationFrame || function (fn) { return setTimeout(fn, 16); };
    state.liveFrame = raf(run);
    state.liveRenderFallback = setTimeout(run, 200);
  }
  function cancelLiveRender() {
    if (state.liveRenderFallback) { clearTimeout(state.liveRenderFallback); state.liveRenderFallback = 0; }
    if (!state.liveFrame) return;
    var caf = window.cancelAnimationFrame || clearTimeout;
    caf(state.liveFrame);
    state.liveFrame = 0;
  }
  function nearBottom() { var s = $('chat-scroll'); return s.scrollHeight - s.scrollTop - s.clientHeight < 80; }
  /// 「深度思考」面板自己就是一个可滚动的盒子（max-height 240px，overflow:auto）。
  /// 停在顶部就只看得见最早的那段推理——正在生成的新内容全在框外看不见。
  function panelAtBottom(panel) {
    if (!panel) return true;
    return panel.scrollHeight - panel.scrollTop - panel.clientHeight < 24;
  }
  function scrollPanelBottom(panel) {
    if (!panel) return;
    panel.scrollTop = panel.scrollHeight;
  }
  /// 只在真的偏移时才写 scrollTop：贴底滚动是常态，每帧写一次同样的值同样会
  /// 触发滚动相关的布局工作。
  function scrollMaybe(force) {
    var s = $('chat-scroll');
    if (!force && !state.stickBottom) return;
    var target = s.scrollHeight - s.clientHeight;
    if (target > 0 && Math.abs(s.scrollTop - target) > 1) s.scrollTop = target;
  }

  /* ---------- 5b) 指标栏（输出速度 / 缓存命中率 / 上下文用量） ----------
     数据来源是 SSE 的 `metrics` 块（iteration_end / done 都带），配合 usage 里的
     prompt/completion/cached tokens。provider 没返回 usage 时后端会给出本地估算并
     在 metrics.estimated 里标记，UI 用「≈」和 tooltip 说明，不把估算当事实展示。 */
  var METRICS_KEY = 'tea_agent_ui_metrics_v1';
  function emptyStats() {
    return {
      output: 0, context: 0, max: 0, prompt: 0, cached: 0, total: 0, cachePct: null,
      speed: null, ttft: null, genMs: 0, elapsed: 0, estimated: false, at: 0,
      steps: 0, turns: 0
    };
  }
  function num(v) { return typeof v === 'number' && isFinite(v) ? v : 0; }
  // providers 端点会在 model_info 里给出窗口；metrics 没带 max_context_tokens 时用它兜底。
  function modelMaxContext() {
    if (!state.model) return 0;
    var found = 0;
    state.models.forEach(function (m) {
      if (m.provider === state.model.provider && m.model === state.model.model) found = num(m.max);
    });
    return found;
  }
  // 轮次 = 会话里的用户消息条数（与「模型迭代次数」区分开，后者在 metrics 里）。
  function countUserTurns() {
    var n = 0;
    for (var i = 0; i < state.messages.length; i++) {
      if (state.messages[i] && state.messages[i].role === 'user') n++;
    }
    return n;
  }
  // 与后端 Agent::estimate_tokens 同量级：CJK 约 1 token/字，ASCII 约 4 字符 1 token。
  function estTokens(text) {
    if (!text) return 0;
    var ascii = 0, wide = 0, other = 0;
    for (var i = 0; i < text.length; i++) {
      var c = text.charCodeAt(i);
      if (c < 0x80) { if (c !== 32 && c !== 10 && c !== 9 && c !== 13) ascii++; }
      else if (c >= 0x2e80) wide++;
      else other++;
    }
    return Math.round(ascii / 4) + wide + Math.round(other / 2);
  }
  function fmtTokens(n) {
    n = num(n);
    if (n >= 1000000) return (n / 1000000).toFixed(1) + 'M';
    if (n >= 1000) return (n / 1000).toFixed(n < 10000 ? 1 : 0) + 'k';
    return String(Math.round(n));
  }
  function fmtSec(ms, blank, spaced) {
    if (ms == null) return blank === undefined ? '—' : blank;
    return (num(ms) / 1000).toFixed(num(ms) < 10000 ? 1 : 0) + (spaced ? ' s' : 's');
  }
  function loadStatsMap() {
    try { return JSON.parse(localStorage.getItem(METRICS_KEY) || '{}') || {}; } catch (e) { return {}; }
  }
  function statsFor(sid) {
    var s = emptyStats();
    var saved = sid ? loadStatsMap()[sid] : null;
    if (!saved) return s;
    Object.keys(s).forEach(function (k) { if (k in saved) s[k] = saved[k]; });
    return s;
  }
  function saveStats() {
    var sid = state.session ? state.session.id : null;
    if (!sid) return;
    var map = loadStatsMap();
    map[sid] = state.stats;
    var ids = Object.keys(map);
    if (ids.length > 30) {                 // 只留最近 30 个会话，别把 localStorage 撑爆
      ids.sort(function (a, b) { return num(map[b] && map[b].at) - num(map[a] && map[a].at); });
      ids.slice(30).forEach(function (id) { delete map[id]; });
    }
    try { localStorage.setItem(METRICS_KEY, JSON.stringify(map)); } catch (e) { /* 配额满则忽略 */ }
  }
  /// 指标栏每 500ms 重画一次，但绝大多数时刻文字没有变化。逐项比较后只写真正
  /// 变了的节点：无谓的 textContent/style 写入同样会触发样式与布局重算。
  function setMetric(id, text, title, cls) {
    var v = $(id + '-v');
    if (v && v.textContent !== text) v.textContent = text;
    var bar = $(id + '-bar');
    if (bar && cls && cls.width != null && bar.style.width !== cls.width) bar.style.width = cls.width;
    var box = $(id);
    if (!box) return;
    box.classList.toggle('warn', !!(cls && cls.warn));
    box.classList.toggle('bad', !!(cls && cls.bad));
    box.classList.toggle('est', !!(cls && cls.est));
    if (title && box.title !== title) box.title = title;
  }
  function renderMetrics() {
    var s = state.stats || emptyStats();
    var live = state.streaming && state.liveTokens > 0 && state.liveStartAt > 0;
    var liveSec = live ? Math.max(0.2, (Date.now() - state.liveStartAt) / 1000) : 0;
    var speed = live ? state.liveTokens / liveSec : s.speed;
    var est = !live && s.estimated;
    if (!s.max) s.max = modelMaxContext();       // metrics 没带窗口时用 providers 兜底

    // 耗时：流式期间按本地时钟跳动，结束后用 done 的 elapsed_ms。
    var liveElapsed = state.streaming && state.turnStartAt ? Date.now() - state.turnStartAt : null;
    var elapsed = liveElapsed != null ? liveElapsed : num(s.elapsed);
    setMetric('metric-elapsed', elapsed > 0 ? (liveElapsed != null ? '≈' : '') + fmtSec(elapsed) : '—',
      liveElapsed != null
        ? '本轮已运行 ' + fmtSec(liveElapsed)
        : (s.elapsed > 0 ? '整轮耗时 ' + fmtSec(s.elapsed) +
          (s.output > 0 ? '\n按整轮耗时吞吐 ≈ ' + (s.output / (s.elapsed / 1000)).toFixed(1) + ' t/s' : '')
          : '还没有本轮数据'),
      { est: liveElapsed != null });

    // 轮次：会话内的用户消息数；步数：本轮 tool_start 次数。
    var turns = countUserTurns();
    setMetric('metric-turns', turns > 0 ? String(turns) : '—',
      '会话轮次：该会话里已发送的用户消息数');
    var steps = state.turnSteps > 0 ? state.turnSteps : num(s.steps);
    setMetric('metric-steps', (steps > 0 || state.streaming) ? String(steps) : '—',
      '步数：本轮执行的工具调用次数（tool_start 事件）');

    setMetric('metric-speed',
      speed == null ? (state.streaming ? '生成中…' : '—')
                    : (live || est ? '≈' : '') + speed.toFixed(speed >= 100 ? 0 : 1) + ' t/s',
      live
        ? '正在生成：本轮已输出约 ' + fmtTokens(state.liveTokens) + ' tokens / ' + liveSec.toFixed(1) + 's'
        : (speed == null ? (state.streaming ? '等待第一个增量…' : '还没有生成数据') :
          (est ? '本地估算（provider 未返回 usage）\n' : '') +
          '输出 ' + fmtTokens(s.output) + ' tokens / 生成 ' + fmtSec(s.genMs) + '（不含首字与工具执行）' +
          (s.elapsed > 0 ? '\n整轮吞吐 ≈ ' + (s.output / (s.elapsed / 1000)).toFixed(1) + ' t/s（含 TTFT 与工具执行，' + fmtSec(s.elapsed) + '）' : '') +
          '\n首字延迟 ' + fmtSec(s.ttft)),
      { est: est || live });

    var cachePct = s.cachePct;
    setMetric('metric-cache', cachePct == null ? '—' : cachePct + '%',
      cachePct == null
        ? 'provider 未返回缓存字段（DeepSeek: prompt_cache_hit_tokens；OpenAI: prompt_tokens_details.cached_tokens）\n' +
          '不少 OpenAI 兼容网关只有在请求带 stream_options.include_usage 时才报用量'
        : '前缀缓存命中 ' + fmtTokens(s.cached) + ' / ' + fmtTokens(s.prompt) + ' prompt tokens',
      { width: (cachePct == null ? 0 : Math.min(100, cachePct)) + '%' });

    var ctxPct = s.max > 0 ? Math.round(s.context * 100 / s.max) : null;
    setMetric('metric-context',
      s.context ? (est ? '≈' : '') + fmtTokens(s.context) + (s.max > 0 ? '/' + fmtTokens(s.max) : '') +
        (ctxPct == null ? '' : ' ' + ctxPct + '%') : '—',
      (s.max > 0 ? '上下文窗口 ' + s.context + ' / ' + s.max + ' tokens（' + ctxPct + '%）'
                 : '本次请求 prompt tokens：' + s.context + '（模型未配置 max_context_tokens）') +
        (est ? '\n本地估算：provider 未返回 usage' : ''),
      { width: (ctxPct == null ? 0 : Math.min(100, ctxPct)) + '%', warn: ctxPct != null && ctxPct >= 70, bad: ctxPct != null && ctxPct >= 90 });

    // 单行预算很紧：单位不进正文，tooltip 里已经写清楚是 tokens。
    var parts = [];
    if (s.output) parts.push('输出 ' + fmtTokens(s.output));
    if (s.total) parts.push('合计 ' + fmtTokens(s.total));
    if (s.ttft != null && s.ttft > 0) parts.push('首字 ' + fmtSec(s.ttft));
    setMetric('metric-tokens', parts.length ? parts.join('·') : '—',
      parts.length ? '本轮统计' + (est ? '（本地估算）' : '') + '\n' +
        '输出 ' + s.output + ' tokens，prompt ' + s.prompt + ' tokens，合计 ' + s.total +
        '\n生成窗口 ' + s.genMs + 'ms，整轮 ' + s.elapsed + 'ms' : '还没有本轮数据',
      { est: est });
  }
  function applyMetrics(m, usage) {
    if (!m) return;
    var s = state.stats;
    s.output = num(m.output_tokens);
    s.context = num(m.context_tokens);
    s.max = num(m.max_context_tokens);
    s.ttft = num(m.ttft_ms);
    s.genMs = num(m.generation_ms);
    s.elapsed = num(m.elapsed_ms);
    s.estimated = !!m.estimated;
    s.speed = s.genMs > 0 ? s.output / (s.genMs / 1000) : null;
    if (usage) {
      s.prompt = num(usage.prompt_tokens);
      s.cached = num(usage.cached_tokens);
      s.total = num(usage.total_tokens);
      s.cachePct = s.prompt > 0 ? Math.round(s.cached * 100 / s.prompt) : null;
    }
    s.at = Date.now();
    s.steps = state.turnSteps;
    s.turns = countUserTurns();
    saveStats();
    renderMetrics();
  }
  function startMetricsTicker() {
    if (state.metricsTimer) return;
    state.metricsTimer = setInterval(function () {
      if (!state.streaming) return;
      renderMetrics();
    }, 500);
  }
  function stopMetricsTicker() {
    if (!state.metricsTimer) return;
    clearInterval(state.metricsTimer);
    state.metricsTimer = null;
  }
  // 流式期间按字符估算已输出的 token，配合计时器给出「正在生成」的实时速度。
  function noteLiveTokens(text) {
    if (!text) return;
    if (!state.liveStartAt) state.liveStartAt = Date.now();
    state.liveTokens += estTokens(text);
  }

  /* ---------- 5) 流式对话（fetch + ReadableStream 解析 SSE） ---------- */
  function liveBlockForTool(id) {
    var found = null;
    state.live.blocks.forEach(function (b) { if (b.type === 'tool' && b.tc.id === id) found = b; });
    return found;
  }
  /// 采纳一条排队消息时，把当前 live 气泡定格成一条普通 assistant 消息，后续迭代的
  /// 输出落到新的气泡里。否则整轮（迭代 0 的回答 + 被采纳的 user 消息 + 迭代 1 的回答）
  /// 会挤在同一个 live 气泡里，模型「先回答后收到消息」的时序就看不出来了。
  function freezeLiveBeforeQueued() {
    var live = state.live;
    if (!live) return;
    var hasContent = !!(live.reasoning || live.blocks.length);
    if (!hasContent) return;
    state.messages.push({
      role: 'assistant', content: live.content || '', reasoning: live.reasoning || '',
      blocks: live.blocks.slice()
    });
    // 工具输出在 live 气泡里是旁路的；定格后要变成 tool 消息，renderChat 才能
    // 重新挂回对应的工具行。
    Object.keys(live.outputs || {}).forEach(function (id) {
      var o = live.outputs[id] || {};
      state.messages.push({
        role: 'tool', tool_call_id: id, content: o.output || '',
        ok: o.ok !== false, elapsed_ms: o.elapsed_ms, truncated: !!o.truncated,
        started_at: o.started_at, timeout_ms: o.timeout_ms
      });
    });
    state.live = { role: 'assistant', reasoning: '', blocks: [], outputs: {} };
    state.liveNode = null;
  }

  /* ---------- 等待重试的提示（服务端繁忙） ----------
     服务端忙起来时（HTTP 529）程序会等几分钟再自动重试。这段时间界面不能是
     死的：说清楚在等什么、还要等多久，等完了提示就留在记录里当痕迹。 */
  function retryNoticeText(info) {
    if (!info) return '';
    var left = Math.max(0, Math.ceil((num(info.deadline) - Date.now()) / 1000));
    var head = info.head || '请求失败';
    var round = '第 ' + (num(info.attempt) || 1) + '/' + (num(info.max) || 1) + ' 次';
    if (left > 0) return head + '（' + round + '，还剩 ' + left + ' 秒）';
    return head + '（' + round + '，正在重试…）';
  }
  var retryTicker = 0;
  function startRetryTicker() {
    if (retryTicker) return;
    retryTicker = setInterval(function () {
      var nodes = document.querySelectorAll('.msg-notice[data-retry]');
      if (!nodes.length) { stopRetryTicker(); return; }
      for (var i = 0; i < nodes.length; i++) {
        var info = null;
        try { info = JSON.parse(nodes[i].getAttribute('data-retry') || '{}'); } catch (e) { info = null; }
        if (!info) continue;
        var text = retryNoticeText(info);
        if (nodes[i].textContent !== text) nodes[i].textContent = text;
      }
    }, 1000);
  }
  function stopRetryTicker() {
    if (retryTicker) { clearInterval(retryTicker); retryTicker = 0; }
  }
  function handleEvent(ev) {
    if (ev.type === 'ping') return;                              // 心跳：保持连接存活即可
    // 每一帧都带序号：断线重连时服务端按它回放，客户端靠它知道自己看到了哪里。
    if (typeof ev.seq === 'number') state.turnSeq = ev.seq;
    if (ev.type === 'resync') { resyncFromServer(); return; }
    if (!state.live) return;
    if (ev.type === 'start') {
      if (ev.session_id && (!state.session || state.session.id !== ev.session_id)) {
        state.session = { id: ev.session_id, title: '新会话' };
        saveLS();
        renderCrumbs();
      }
      // 接回一个正在跑的轮次时，落盘消息里已经有这一轮前几次迭代的结果，而回放会把
      // 它们重新画进 live 气泡：先截掉重复的那截。正常发送时两者相等，是空操作。
      if (typeof ev.messages_before === 'number' && state.messages.length > ev.messages_before) {
        state.messages = state.messages.slice(0, ev.messages_before);
      }
      state.stats = emptyStats();                 // 新一轮：指标栏先清空，等 metrics 到达再填
      state.liveTokens = 0; state.liveStartAt = 0;
      state.subagents = [];                        // 子任务是这一轮的：新一轮重新开始
      closeSubagent();
      renderSubagents();
      state.turnSteps = 0; state.turnStartAt = Date.now();
      // 这一轮是从哪条排队消息起来的（交接）？那条已经生效了，排队条上划掉。
      if (ev.queue_id) {
        state.queueDone[ev.queue_id] = true;
        state.queue = state.queue.filter(function (q) { return q.id !== ev.queue_id; });
        renderQueue();
      }
      renderMetrics();
      renderChat();
      return;
    }
    if (ev.type === 'artifacts') {
      // agent 产出了文件：立刻把下载链接补到这一轮的回答下面。
      setArtifacts(ev.items, ev.truncated);
      return;
    }
    if (ev.type === 'subagent') {
      // 子 agent 的过程：拆出来的每个子任务一行，跟着 SSE 走。
      setSubagents(ev);
      return;
    }
    if (ev.type === 'todo') {
      // agent 改动了任务列表：实时更新进度条，不打断正在生成的回答。
      setTodos(ev.items);
      if (ev.resumed) {
        // 这一轮把上一轮留下的步骤接了回来：计划又是活的了。
        setTodoCarry([]);
        return;
      }
      // 回合结束时计划被关掉：把「还剩几个步骤没做完」说出来，别让用户自己发现
      // 一个还开着的列表（下一轮会带着这些步骤继续）。
      if (ev.carried && ev.carried.length) {
        setTodoCarry(ev.carried);
        toast('这一轮结束时还有 ' + todoUnfinished(ev.carried) +
              ' 个步骤没做完，已记下，下一轮继续');
      } else {
        setTodoCarry([]);
      }
      return;
    }
    if (ev.type === 'tool_images') {
      // toolkit_load_image 把图片作为一条 follow-up user 消息附加进会话（wire 协议
      // 只允许 user 消息带图片）。这里同步插进对话，图片走 /raw 显示；本轮结束时
      // 回读会话还会再确认一次。
      if (ev.content) {
        freezeLiveBeforeQueued();
        state.messages.push({
          role: 'user', content: ev.content,
          images: ev.images || [],
          created_at: new Date().toISOString()
        });
        renderChat(); scrollMaybe(true);
      }
      return;
    }
    if (ev.type === 'retry') {
      // 服务端繁忙（HTTP 529）：程序会等几分钟再自动重试。把等待说清楚，并
      // 倒计时——不然界面看起来就像卡死了。
      var overloaded = ev.kind === 'overloaded';
      var status = num(ev.http_status);
      var head = overloaded
        ? ('服务端繁忙（HTTP ' + (status || 529) + '），稍后自动重试')
        : (status > 0
            ? ('请求失败（HTTP ' + status + '），稍后重试')
            : ('服务端没有应答（连接中断或超时），稍后重试'));
      var info = {
        deadline: Date.now() + num(ev.delay_ms),
        head: head,
        attempt: num(ev.attempt) || 1,
        max: num(ev.max_attempts) || 1
      };
      state.live.blocks.push({ type: 'notice', text: retryNoticeText(info), retry: info });
      renderChat(); scrollMaybe(true);
      startRetryTicker();
      return;
    }
    if (ev.type === 'repeat_warning') {
      // 模型连着几次给出同一个调用、同一个结果。它可能是在等一个还没变的东西
      // （构建还在跑），所以内核没有掐断这一轮，只是提醒它把等待变成看得见的
      // 差异。告诉用户一声，免得看着像模型在原地打转。
      state.live.blocks.push({ type: 'notice',
        text: '模型在重复同一个调用（' + (ev.detail || '同一个工具') +
          '）：已提醒它换个做法（若是等待，让结果带上时间或计数），这一轮继续。' });
      renderChat(); scrollMaybe(true);
      return;
    }
    if (ev.type === 'interrupted') {
      // 中断时有些工具调用还没来得及跑：程序给它们补上了「没有执行」的结果，
      // 会话因此还能继续用。这件事要说出来，别让用户以为工具跑过了。
      var n = num(ev.filled_tool_calls);
      if (n > 0) {
        state.live.blocks.push({ type: 'notice',
          text: '已中断：' + n + ' 个工具调用没有执行（已补上结果，会话可以继续）' });
        renderChat(); scrollMaybe(true);
      }
      return;
    }
    if (ev.type === 'compaction') {
      // 上下文压缩：长回合里也会发生（每次迭代发请求前都查压力），所以在对话里
      // 留一行痕迹。轨迹面板里也有同一条（kind=compaction）。
      var covered = num(ev.covered_messages);
      var note = ev.dropped
        ? ('上下文已压缩：没能生成摘要，已丢弃 ' + covered + ' 条旧消息')
        : ('上下文已压缩：' + covered + ' 条旧消息已折叠为摘要');
      state.live.blocks.push({ type: 'notice', text: note });
      renderChat(); scrollMaybe(true);
      return;
    }
    if (ev.type === 'queue_queued') {
      // 另一个窗口（或另一台机器）往这个会话的队列里放了一条消息：排队条上
      // 也要看得见，别让用户以为自己的字丢了。
      if (ev.id && !state.queueDone[ev.id] &&
          !state.queue.some(function (q) { return q.id === ev.id; })) {
        // queueDone 记住这个 id：POST /api/chat/queue 的回答可能比这条事件晚到，
        // 晚到时不能再补一条一样的排队条。
        state.queueDone[ev.id] = true;
        state.queue.push({
          id: ev.id, content: ev.content || '', created_at: ev.created_at || '',
          insert: ev.insert || INSERT_AFTER
        });
        renderQueue();
      }
      return;
    }
    if (ev.type === 'turn_handover') {
      // 这一轮结束了，队列里的下一条消息接手：新一轮已经在服务端跑起来了。
      // 跟上去（finalizeStream 收尾时做）。
      state.handover = { session_id: ev.session_id || '', turn_id: ev.next_turn_id || '' };
      if (ev.queue_id) {
        state.queueDone[ev.queue_id] = true;
        state.queue = state.queue.filter(function (q) { return q.id !== ev.queue_id; });
        renderQueue();
      }
      toast('上一轮结束，排队消息开始新一轮');
      return;
    }
    if (ev.type === 'queue_adopted') {
      // 服务端在两次迭代之间采纳了队首消息：从排队条里移除，并把它作为一条普通
      // 用户消息插进对话（本轮结束后的会话回读会再确认一次）。
      // queueDone 记住已经处理的 id：POST /api/chat/queue 的响应可能比这条 SSE
      // 事件晚到，晚到时不能再补一个永远等不到采纳的排队条。
      if (ev.id) state.queueDone[ev.id] = true;
      state.queue = state.queue.filter(function (q) { return q.id !== ev.id; });
      renderQueue();
      if (ev.content) {
        freezeLiveBeforeQueued();
        state.messages.push({
          role: 'user', content: ev.content,
          created_at: ev.created_at || new Date().toISOString()
        });
        renderChat(); scrollMaybe(true);
        toast('已采纳排队消息，继续生成');
      }
      return;
    }
    if (ev.type === 'queue_unconsumed') {
      // 轮次在采纳之前就结束了（停止 / 报错 / 迭代上限）：先记下来，等流关闭后
      // 统一放回输入框，避免和用户正在敲的内容交错。
      var unconsumed = (ev.items || []);
      var dead = {};
      unconsumed.forEach(function (it) {
        if (!it) return;
        if (it.id) { dead[it.id] = true; state.queueDone[it.id] = true; }
        if (it.content) state.queueRestore.push(it.content);
      });
      state.queue = state.queue.filter(function (q) { return !dead[q.id]; });
      renderQueue();
      return;
    }
    if (ev.type === 'reasoning_delta') {
      state.live.reasoning += ev.text || '';
      noteLiveTokens(ev.text);
      scheduleLiveRender(); return;
    }
    if (ev.type === 'content_delta') {
      var last = state.live.blocks[state.live.blocks.length - 1];
      if (!last || last.type !== 'md') { last = { type: 'md', text: '' }; state.live.blocks.push(last); }
      last.text += ev.text || '';
      noteLiveTokens(ev.text);
      scheduleLiveRender(); return;
    }
    if (ev.type === 'tool_call' || ev.type === 'tool_start') {
      if (ev.type === 'tool_start') { state.turnSteps++; renderMetrics(); }
      var block = liveBlockForTool(ev.id);
      if (!block) {
        block = { type: 'tool', tc: { id: ev.id, name: ev.name, arguments: ev.arguments, status: 'running' } };
        state.live.blocks.push(block);
      } else {
        block.tc.status = 'running';
      }
      // tool_start 带着「什么时候开始」和「上限是多少」：跑着的工具行要
      // 自己显示秒针，还要告诉用户它最多能跑多久。
      if (ev.started_at) block.tc.started_at = ev.started_at;
      if (ev.timeout_ms != null) block.tc.timeout_ms = ev.timeout_ms;
      scheduleLiveRender(); return;
    }
    if (ev.type === 'tool_result') {
      state.live.outputs[ev.id] = { output: ev.output, ok: ev.ok !== false,
                                    cancelled: !!ev.cancelled, elapsed_ms: ev.elapsed_ms,
                                    truncated: !!ev.truncated,
                                    started_at: ev.started_at, timeout_ms: ev.timeout_ms };
      var b2 = liveBlockForTool(ev.id);
      if (b2) {
        b2.tc.status = ev.ok === false ? 'fail' : 'ok';
        if (ev.started_at) b2.tc.started_at = ev.started_at;
        if (ev.timeout_ms != null) b2.tc.timeout_ms = ev.timeout_ms;
      }
      scheduleLiveRender(); return;
    }
    if (ev.type === 'tool_args_delta') { noteLiveTokens(ev.text); return; }   // 工具调用参数也是输出 token
    if (ev.type === 'iteration_end') {
      // 先清掉本轮的实时估算窗口再套用服务端数字：窗口按轮重置，工具执行的时间
      // 不会被算进生成时间，实时值与 done 的口径才一致。
      state.liveTokens = 0; state.liveStartAt = 0;
      applyMetrics(ev.metrics, ev.usage);
      return;
    }
    if (ev.type === 'error') {
      state.ended = true;
      stopRetryTicker();
      state.streamError = '出错了：' + (ev.message || '未知错误') + (ev.detail ? '\n' + ev.detail : '');
      loadWorkspaceTokens();                   // 出错也是这一轮结束：用量可能已经落了轨迹
      scheduleLiveRender(); return;
    }
    if (ev.type === 'done' || ev.type === 'stopped') {
      state.ended = true;
      stopRetryTicker();
      // 这一轮的 AI 最终回答：正常 done 才朗读（被停掉的半截话不读）。
      // live 气泡的正文在 blocks（md 块）里、不在 content 字段，用 assistantText 取。
      state.ttsSayText = ev.type === 'done' ? assistantText(state.live) : '';
      state.liveTokens = 0;                    // 服务端数字到了，丢弃本地估算
      if (ev.trajectory_id) state.lastTrajectoryId = ev.trajectory_id;
      if (ev.type === 'done') applyMetrics(ev.metrics, ev.usage);
      renderMetrics();
      loadWorkspaceTokens();                    // 会话（轮次）结束：刷新当前工作区的累计用量
      notifyFinished();                         // 后台跑完：让标签页闪一下
      // 节流可能把最后一段文字留在「该渲染但还没渲染」的状态：本轮结束，补一次。
      scheduleLiveRender();
    }
  }
  function parseSseChunk(raw) {
    raw.split('\n').forEach(function (line) {
      if (line.charAt(0) === '\r') line = line.slice(1);
      if (line.indexOf('data:') !== 0) return;
      var payload = line.slice(5);
      if (payload.charAt(0) === ' ') payload = payload.slice(1);
      if (!payload || payload === '[DONE]') return;
      var ev = null;
      try { ev = JSON.parse(payload); } catch (e) { return; }
      if (ev && typeof ev === 'object') handleEvent(ev);
    });
  }
  function setStreaming(on) {
    state.streaming = on;
    // 新一轮开始：停掉上一段还在放的朗读。
    if (on) stopTts();
    updatePlaceholder();
    updateComposer();
    renderInsertChip();
    // 「进行中」标记只属于**没在跟随**的会话（见 renderSessions）：跟随状态一变，
    // 侧栏那一行就得重画，否则接上之后标记还挂着。
    renderSessions();
    if (on) {
      startMetricsTicker();
    } else {
      stopMetricsTicker();
      state.liveTokens = 0; state.liveStartAt = 0;
      renderMetrics();
    }
    // The chip stays clickable: the menu is still useful (it shows what exists)
    // and the refusal is explained on selection. The tooltip states the reason
    // up front.
    $('ws-chip').title = '切换工作区，或添加一个新的项目目录（正在进行的轮次会在服务端继续）';
  }
  function updatePlaceholder() {
    // 配置模式：没有模型就发不出消息，直接在输入框里说清楚。
    $('input').placeholder = state.setupMode ? SETUP_PLACEHOLDER
      : (state.streaming ? QUEUE_PLACEHOLDER
        : (state.fork && state.session && state.fork.sid === state.session.id
          ? FORK_PLACEHOLDER : INPUT_PLACEHOLDER));
  }
  function finalizeStream() {
    var sid = state.session ? state.session.id : null;
    // 朗读 AI 的最终回答（朗读开关开着、且 TTS websocket 连得上才做）。
    var sayFinal = state.ttsSayText || '';
    state.ttsSayText = '';
    if (sayFinal && tts.on && ttsAvailable()) speakText(sayFinal);
    // 交接：这一轮结束时，队列里的下一条消息接手了（turn_handover）。收尾之后
    // 跟上去看新一轮。
    var handover = state.handover;
    state.handover = null;
    cancelLiveRender();
    state.live = null; state.liveNode = null; state.liveView = null; state.ended = false;
    if (state.stopTimer) { clearTimeout(state.stopTimer); state.stopTimer = null; }
    state.stopping = false;
    state.abort = null;
    setStreaming(false);
    // 本轮结束时还没被采纳的消息：服务端已经把它们从队列里摘掉，这里放回输入框，
    // 而不是留在看不见的地方。停止/报错时同样成立——用户按了停止，就不该自动
    // 再发一轮，但打过的字必须还给他。
    // 这一轮结束了：子 agent 的浮窗（跑马灯 + 抽屉）跟着收掉。浮窗只说明
    // 「这一轮正在拆给子 agent 干」；轮次完了结论已经在父回答里，浮窗留在
    // 对话上只会挡路。子会话还在会话列表里（「subagent: 标题」），随时能翻。
    // 池子被中断时内核来不及发 done，不清理的话计数会永远停在 0/N 看着像卡住。
    if (state.subagents.length || state.subagentOpen >= 0) {
      state.subagents = [];
      closeSubagent();
      renderSubagents();
    }
    if (state.queueRestore.length) {
      var restoredCount = state.queueRestore.length;
      var restored = state.queueRestore.join('\n\n');
      state.queueRestore = [];
      var ta = $('input');
      ta.value = ta.value.replace(/\s+$/, '');
      ta.value = ta.value ? (ta.value + '\n\n' + restored) : restored;
      autoGrow();
      state.queue = [];
      renderQueue();
      toast('本轮已结束，' + restoredCount + ' 条排队消息已放回输入框');
    }
    // 连接中断或事件丢失时，以服务端队列为准对账一次：已经不在队列里的条目
    // 不能继续挂在输入框上方（多半已经在另一条路径上被采纳或退回了）。
    if (sid && state.queue.length) {
      api('api/chat/queue?session_id=' + encodeURIComponent(sid)).then(function (d) {
        var live = {};
        (d.items || []).forEach(function (it) { if (it && it.id) live[it.id] = true; });
        var next = state.queue.filter(function (q) { return live[q.id]; });
        if (next.length !== state.queue.length) { state.queue = next; renderQueue(); }
      }, function () {});
    }
    var finish = function () { renderChat(); renderMetrics(); scrollMaybe(); };
    if (!sid) { finish(); return; }
    // 结束后重新拉取，保证渲染状态与服务器一致；轨迹是这一轮结束后才落盘的，
    // 所以必须和会话一起重新取回来才能挂到对应的 assistant 消息上。
    api('api/sessions/' + encodeURIComponent(sid)).then(function (d) {
      if (state.session && state.session.id === sid) {
        state.session = d.session || state.session;
        state.messages = d.messages || [];
        state.summaryUpto = num(d.summary_upto);
        state.summaryBytes = num(d.summary_bytes);
        setTodoCarry(d.todo_carry || []);
        renderCrumbs();          // 标题由服务端在第一轮生成，回读后才拿得到
      }
    }, function () { }).then(loadTrajectories).then(function () {
      attachTrajectories();
    }).then(finish, finish).then(function () {
      if (!handover || !sid) return;
      if (handover.session_id && handover.session_id !== sid) return;
      maybeAttach(sid);
    });
    loadSessions();
  }
  /* ---------- 粘贴图片 ---------- */
  // 剪贴板里的图片读成 data URL 暂存在 state.attachments，发送时随消息一起提交；
  // 服务端按内容嗅探真实类型、限制大小，并落到工作区的 artifacts 目录。
  var ATTACH_MAX = 4;
  var ATTACH_MAX_BYTES = 8 * 1024 * 1024;

  function renderAttachments() {
    var strip = $('attach-strip');
    clear(strip);
    if (!state.attachments.length) { strip.classList.add('hidden'); return; }
    strip.classList.remove('hidden');
    state.attachments.forEach(function (a) {
      var item = el('div', 'attach-item');
      var img = document.createElement('img');
      img.src = a.dataUrl;
      img.alt = a.name || '粘贴的图片';
      img.title = (a.name || '图片') + ' · ' + fmtBytes(a.bytes);
      item.appendChild(img);
      var del = el('button', 'attach-del', '×');
      del.type = 'button';
      del.title = '移除这张图片';
      del.onclick = function () {
        state.attachments = state.attachments.filter(function (x) { return x.id !== a.id; });
        renderAttachments();
      };
      item.appendChild(del);
      strip.appendChild(item);
    });
  }

  /* ---------- 语音输入（录音 → 16k 单声道 WAV → 服务端转写 → 填进输入框） ---------- */
  // 三段式：
  //   1) 浏览器录音。MediaRecorder 拿到的是 webm/opus，服务端不认，所以这里
  //      用 Web Audio 解码回 PCM，再重采样成 16 kHz 单声道 —— 正是 SenseVoice
  //      需要的格式，编码在浏览器里做，服务端只收 WAV。
  //   2) POST /api/asr/transcribe，服务端转发给 asr: 段里配的转写服务。
  //   3) 文字填进输入框（不自动发送）：转写可能有错，人看过再发。
  //
  // 前提：浏览器只在**安全上下文**（https 或 localhost）里给麦克风权限。
  // 用 IP 直连设备（http://192.168.x.x）时 navigator.mediaDevices 是 undefined，
  // 所以按钮只在这时可用，并且要说清楚原因，不能给一个点了没反应的死按钮。
  var ASR_SAMPLE_RATE = 16000;
  var ASR_MAX_SECONDS = 120;

  var asr = {
    recording: false,
    recorder: null,
    stream: null,
    chunks: [],
    startedAt: 0,
    timer: null,
    busy: false
  };

  /// 服务端说配了 asr: 段吗？没有就别显示按钮。
  function asrConfigured() {
    return !!(state.providers && state.providers.asr && state.providers.asr.configured);
  }

  /// FunASR 2pass websocket server 现在连得上吗？连得上就走流式实时识别。
  function asrStreaming() {
    return !!(state.providers && state.providers.asr && state.providers.asr.streaming);
  }

  /// 麦克风按钮该不该出现：
  ///  - 配的是 HTTP 转写端点（asr.url）：探活不便宜（真转一次才算数），配了就给；
  ///  - 只配了 FunASR 2pass websocket：探不通（asr.streaming=false）就不给——
  ///    服务不在的时候，那个按钮点了只会报错，是个死按钮。
  function asrMicUsable() {
    var a = state.providers && state.providers.asr;
    if (!a || !a.configured) return false;
    if (a.url) return true;
    return !!a.streaming;
  }

  /// 浏览器在这个页面里能录音吗？麦克风权限只在安全上下文里给。
  function micAllowed() {
    return !!(navigator.mediaDevices && navigator.mediaDevices.getUserMedia &&
              typeof window.MediaRecorder !== 'undefined');
  }

  function renderMic() {
    var b = $('mic');
    if (!b) return;
    var show = asrMicUsable() && micAllowed();
    b.classList.toggle('hidden', !show);
    if (!show) {
      b.classList.remove('rec');
      b.title = '语音输入';
      renderAsrLive();
      return;
    }
    if (asr.recording) {
      var secs = Math.floor((Date.now() - asr.startedAt) / 1000);
      b.classList.add('rec');
      b.title = '正在录音 ' + secs + ' 秒（再点一下结束）';
    } else {
      b.classList.remove('rec');
      b.title = (asr.busy || asrStream.busy) ? '正在识别…'
        : (asrStreaming() ? '语音输入（点一下开始，实时识别；再点一下结束）'
                          : '语音输入（点一下开始录音，再点一下结束）');
    }
    renderAsrLive();
    b.innerHTML = asr.recording
      ? '<svg viewBox="0 0 16 16"><rect x="4.5" y="2.5" width="7" height="11" rx="3.2" fill="currentColor" stroke="none"/></svg>'
      : '<svg viewBox="0 0 16 16"><path d="M8 2.4a1.9 1.9 0 0 1 1.9 1.9v3.9a1.9 1.9 0 0 1-3.8 0V4.3A1.9 1.9 0 0 1 8 2.4z"/><path d="M4.3 7.7a.7.7 0 0 1 1.4 0 2.3 2.3 0 0 0 4.6 0 .7.7 0 0 1 1.4 0 3.7 3.7 0 0 1-3 3.6v1.4h1.2a.7.7 0 0 1 0 1.4H6.1a.7.7 0 0 1 0-1.4h1.2v-1.4a3.7 3.7 0 0 1-3-3.6z"/></svg>';
  }

  /// 把解码后的 PCM 重采样成 16 kHz 单声道。
  /// 浏览器给的采样率多半是 44.1k 或 48k，SenseVoice 只吃 16k，所以这一步
  /// 不能省。线性插值对语音足够（模型自己会做特征提取）。
  function resampleTo16k(buffer) {
    var target = ASR_SAMPLE_RATE;
    var srcRate = buffer.sampleRate;
    var channels = buffer.numberOfChannels;
    var frames = buffer.length;
    if (srcRate === target && channels === 1) return buffer.getChannelData(0);
    var outLen = Math.max(1, Math.round(frames * target / srcRate));
    var out = new Float32Array(outLen);
    var ch0 = buffer.getChannelData(0);
    var ch1 = channels > 1 ? buffer.getChannelData(1) : null;
    var ratio = srcRate / target;
    for (var i = 0; i < outLen; i++) {
      var pos = i * ratio;
      var idx = Math.floor(pos);
      if (idx >= frames - 1) { out[i] = ch0[frames - 1] || 0; continue; }
      var frac = pos - idx;
      var a = ch0[idx] || 0;
      var b = ch0[idx + 1] || 0;
      if (ch1) { a = (a + (ch1[idx] || 0)) / 2; b = (b + (ch1[idx + 1] || 0)) / 2; }
      out[i] = a + (b - a) * frac;
    }
    return out;
  }

  /// 16 kHz 单声道 float32 → WAV 字节（44 字节头 + 16 位 PCM）。
  function encodeWav(samples) {
    var n = samples.length;
    var buf = new ArrayBuffer(44 + n * 2);
    var view = new DataView(buf);
    function str(off, s) { for (var i = 0; i < s.length; i++) view.setUint8(off + i, s.charCodeAt(i)); }
    str(0, 'RIFF');
    view.setUint32(4, 36 + n * 2, true);
    str(8, 'WAVE');
    str(12, 'fmt ');
    view.setUint32(16, 16, true);        // PCM 块长度
    view.setUint16(20, 1, true);         // PCM
    view.setUint16(22, 1, true);         // 单声道
    view.setUint32(24, ASR_SAMPLE_RATE, true);
    view.setUint32(28, ASR_SAMPLE_RATE * 2, true);  // 字节率
    view.setUint16(32, 2, true);         // 块对齐
    view.setUint16(34, 16, true);        // 位深
    str(36, 'data');
    view.setUint32(40, n * 2, true);
    var off = 44;
    for (var i = 0; i < n; i++) {
      var s = Math.max(-1, Math.min(1, samples[i]));
      view.setInt16(off, s < 0 ? s * 0x8000 : s * 0x7fff, true);
      off += 2;
    }
    return new Uint8Array(buf);
  }

  function stopAsrTimer() {
    if (asr.timer) { clearInterval(asr.timer); asr.timer = null; }
  }

  function releaseMic() {
    if (asr.stream) {
      asr.stream.getTracks().forEach(function (t) { try { t.stop(); } catch (e) {} });
      asr.stream = null;
    }
    if (asr.recorder) {
      try { asr.recorder.onstop = null; asr.recorder.ondataavailable = null; } catch (e) {}
      asr.recorder = null;
    }
  }

  function startRecording() {
    if (asr.recording || asr.busy || asrStream.starting || asrStream.busy) return;
    if (!asrConfigured()) { toast('没有配置语音识别服务（provider.yaml 的 asr: 段）'); return; }
    if (!asrMicUsable()) { toast('语音识别服务没连上（FunASR websocket server 没响应）'); return; }
    if (!micAllowed()) { toast('这个页面拿不到麦克风：需要 https 或 localhost'); return; }
    if (asrStreaming()) { startStreamRecording(); return; }
    navigator.mediaDevices.getUserMedia({ audio: true }).then(function (stream) {
      asr.stream = stream;
      asr.chunks = [];
      var rec = new MediaRecorder(stream);
      asr.recorder = rec;
      rec.ondataavailable = function (e) { if (e.data && e.data.size) asr.chunks.push(e.data); };
      rec.onstop = function () { finishRecording(); };
      rec.start();
      asr.recording = true;
      asr.startedAt = Date.now();
      renderMic();
      // 录太久对模型没好处（也没有成本上的理由），到点自己停。
      asr.timer = setInterval(function () {
        if (!asr.recording) { stopAsrTimer(); return; }
        var secs = (Date.now() - asr.startedAt) / 1000;
        if (secs >= ASR_MAX_SECONDS) { stopRecording(); return; }
        renderMic();
      }, 250);
    }, function (err) {
      releaseMic();
      asr.recording = false;
      renderMic();
      var name = err && err.name ? err.name : '';
      if (name === 'NotAllowedError') toast('麦克风权限被拒绝了');
      else if (name === 'NotFoundError') toast('没有找到麦克风');
      else toast('打不开麦克风：' + (err && err.message ? err.message : '未知原因'));
    });
  }

  function stopRecording() {
    if (!asr.recording) return;
    asr.recording = false;
    stopAsrTimer();
    renderMic();
    if (asrStream.session) { stopStreamRecording(); return; }
    if (asr.recorder && asr.recorder.state !== 'inactive') {
      try { asr.recorder.stop(); } catch (e) { releaseMic(); }
    } else {
      releaseMic();
    }
  }

  /// 把转写文字插到输入框光标处。不自动发送：转写可能出错，人看过再按 Enter
  /// 发送（一轮在跑时就是排队或立即插入）。
  function insertInputText(text) {
    // 插在光标处（不是末尾）——用户可能正在句子中间说话。
    var ta = $('input');
    var start = typeof ta.selectionStart === 'number' ? ta.selectionStart : ta.value.length;
    var end = typeof ta.selectionEnd === 'number' ? ta.selectionEnd : start;
    var before = ta.value.slice(0, start);
    var after = ta.value.slice(end);
    // 两个接缝都要看：前后都有字的时候补空格，免得粘成「你好世界」。
    var sepBefore = (before && !/\s$/.test(before)) ? ' ' : '';
    var sepAfter = (after && !/^\s/.test(after)) ? ' ' : '';
    ta.value = before + sepBefore + text + sepAfter + after;
    ta.focus();
    ta.selectionStart = ta.selectionEnd = before.length + sepBefore.length + text.length;
    autoGrow();
  }

  /// 录音结束 → 解码 → 16k WAV → 转发给服务端 → 文字填进输入框。
  function finishRecording() {
    var blob = new Blob(asr.chunks, { type: asr.chunks.length ? asr.chunks[0].type : 'audio/webm' });
    asr.chunks = [];
    releaseMic();
    if (!blob.size) { toast('没有录到声音'); renderMic(); return; }
    asr.busy = true;
    renderMic();
    blob.arrayBuffer().then(function (buf) {
      // 用 Web Audio 解码：MediaRecorder 给的是压缩格式，模型要的是 PCM。
      var Ctx = window.AudioContext || window.webkitAudioContext;
      var ctx = new Ctx();
      return ctx.decodeAudioData(buf).then(function (decoded) {
        if (ctx.close) ctx.close();
        var samples = resampleTo16k(decoded);
        return encodeWav(samples);
      });
    }).then(function (wav) {
      return fetch(apiUrl('api/asr/transcribe'), {
        method: 'POST',
        headers: { 'Content-Type': 'audio/wav' },
        body: wav
      }).then(function (res) {
        return readJson(res, true);
      });
    }).then(function (data) {
      asr.busy = false;
      renderMic();
      var text = (data && data.text) ? String(data.text).trim() : '';
      if (!text) { toast('没有识别出文字'); return; }
      // 填进输入框而不是直接发：转写会出错，人看过再发。
      insertInputText(text);
      toast('已转写：' + text.slice(0, 40) + (text.length > 40 ? '…' : ''));
    }).catch(function (err) {
      asr.busy = false;
      renderMic();
      toast('转写失败：' + (err && err.message ? err.message : '未知原因'));
    });
  }

  function toggleRecording() {
    if (asr.recording) stopRecording();
    else startRecording();
  }

  /* ---------- 流式语音输入（FunASR 2pass websocket server，服务端中转） ---------- */
  // /api/providers 的 asr.streaming 说 funasr-wss-server-2pass 现在连得上时走这条路：
  // Web Audio 把麦克风降采样到 16 kHz 单声道 s16le PCM，每 ~100 ms 一次
  // POST /api/asr/stream/chunk；轮询 /api/asr/stream/events 拿中间结果
  // （2pass-online）和句尾纠正（2pass-offline）。
  // 识别完成后文字**只填进输入框**：用户自己按 Enter 发送（一轮在跑时就是排队
  // 或立即插入，由插话时机按钮 / Alt+Enter 决定）—— 语音输入是草稿，不自动发。
  // 连不上（或没配 funasr_ws:）时退回上面的整段 WAV 路径。
  var asrStream = {
    session: null,
    starting: false,
    ctx: null,
    source: null,
    proc: null,
    sink: null,
    stream: null,
    resamplePos: 0,
    pcmPending: [],
    sendChain: null,
    sendError: '',
    since: 0,
    partial: '',
    finalText: '',
    done: false,
    error: '',
    finished: true,
    busy: false,
    pollTimer: null
  };

  function renderAsrLive() {
    var el = $('asr-live');
    if (!el) return;
    var active = asr.recording || asrStream.busy;
    if (!active) { el.classList.add('hidden'); el.textContent = ''; return; }
    var text = asrStream.finalText || asrStream.partial || '';
    if (!asr.recording) el.textContent = text ? ('正在识别：' + text) : '正在识别…';
    else el.textContent = text ? ('🎙 ' + text) : '🎙 正在听…';
    el.classList.remove('hidden');
  }

  function teardownStreamAudio() {
    if (asrStream.proc) asrStream.proc.onaudioprocess = null;
    try { if (asrStream.source) asrStream.source.disconnect(); } catch (e) {}
    try { if (asrStream.proc) asrStream.proc.disconnect(); } catch (e) {}
    try { if (asrStream.sink) asrStream.sink.disconnect(); } catch (e) {}
    try { if (asrStream.ctx && asrStream.ctx.close) asrStream.ctx.close(); } catch (e) {}
    asrStream.source = null; asrStream.proc = null; asrStream.sink = null; asrStream.ctx = null;
    if (asrStream.stream) {
      asrStream.stream.getTracks().forEach(function (t) { try { t.stop(); } catch (e) {} });
      asrStream.stream = null;
    }
  }

  function cancelStream(session) {
    if (asrStream.pollTimer) { clearTimeout(asrStream.pollTimer); asrStream.pollTimer = null; }
    if (!session) return;
    try {
      fetch(apiUrl('api/asr/stream/cancel?session=' + encodeURIComponent(session)), { method: 'POST' })
        .catch(function () {});
    } catch (e) {}
    if (asrStream.session === session) { asrStream.session = null; asrStream.finished = true; }
  }

  /// 攒下的 Int16 样本发出去：录音中每满 1600 个样本（100 ms）发一块，结束时全发。
  function flushStreamPcm(force) {
    var n = asrStream.pcmPending.length;
    if (!n || (!force && n < 1600)) return;
    var take = force ? n : 1600;
    var samples = asrStream.pcmPending.splice(0, take);
    var bytes = new Uint8Array(samples.length * 2);
    var dv = new DataView(bytes.buffer);
    for (var i = 0; i < samples.length; i++) dv.setInt16(i * 2, samples[i], true);
    var session = asrStream.session;
    if (!session) return;
    asrStream.sendChain = asrStream.sendChain.then(function () {
      if (asrStream.sendError) return null;
      return fetch(apiUrl('api/asr/stream/chunk?session=' + encodeURIComponent(session)), {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: bytes
      }).then(function (res) {
        if (!res.ok) return readJson(res, true);
      }).catch(function (err) {
        asrStream.sendError = (err && err.message) ? err.message : '说话音频发送失败';
      });
    });
    if (asrStream.pcmPending.length >= 1600) flushStreamPcm(false);
  }

  /// Float32 采样块（任意采样率、单声道）→ 线性插值降到 16 kHz → Int16。
  function pushStreamBlock(block, rate) {
    if (!block || !block.length) return;
    var ratio = (rate || ASR_SAMPLE_RATE) / ASR_SAMPLE_RATE;
    var pos = asrStream.resamplePos;
    var pending = asrStream.pcmPending;
    for (;;) {
      var i = Math.floor(pos);
      if (i >= block.length) break;
      var frac = pos - i;
      var a = block[i];
      var b = (i + 1 < block.length) ? block[i + 1] : a;
      var s = a + (b - a) * frac;
      if (s > 1) s = 1; else if (s < -1) s = -1;
      pending.push(s < 0 ? Math.round(s * 0x8000) : Math.round(s * 0x7fff));
      pos += ratio;
    }
    asrStream.resamplePos = pos - block.length;
    flushStreamPcm(false);
  }

  /// 录音中轮询中间结果：只更新实时字幕，不碰输入框。
  function pollStreamEvents() {
    asrStream.pollTimer = null;
    var session = asrStream.session;
    if (!session || asrStream.finished) return;
    fetch(apiUrl('api/asr/stream/events?session=' + encodeURIComponent(session) + '&since=' + asrStream.since))
      .then(function (res) {
        if (res.status === 404) return { done: true, error: '识别会话已失效' };
        return readJson(res, true);
      })
      .then(function (d) {
        if (!d || asrStream.session !== session) return;
        if (typeof d.seq === 'number') asrStream.since = d.seq;
        if (typeof d.partial === 'string') asrStream.partial = d.partial;
        if (typeof d.final === 'string' && d.final) asrStream.finalText = d.final;
        if (typeof d.error === 'string' && d.error) asrStream.error = d.error;
        if (d.done) asrStream.done = true;
        renderAsrLive();
      }, function () {})
      .then(function () {
        if (asr.recording && asrStream.session === session && !asrStream.finished && !asrStream.done) {
          asrStream.pollTimer = setTimeout(pollStreamEvents, 300);
        }
      });
  }

  /// 等句尾结果（2pass-offline 的 is_final）；超时由调用方报告。
  function waitStreamDone(session, timeoutMs) {
    var deadline = Date.now() + timeoutMs;
    function step() {
      return fetch(apiUrl('api/asr/stream/events?session=' + encodeURIComponent(session) + '&since=' + asrStream.since))
        .then(function (res) {
          if (res.status === 404) return { done: true, error: '识别会话已失效' };
          return readJson(res, true);
        })
        .then(function (d) {
          if (typeof d.partial === 'string') asrStream.partial = d.partial;
          if (typeof d.final === 'string' && d.final) asrStream.finalText = d.final;
          if (typeof d.error === 'string' && d.error) asrStream.error = d.error;
          if (d.done) return d;
          if (Date.now() >= deadline) return { done: false, timeout: true };
          return new Promise(function (resolve) { setTimeout(resolve, 200); }).then(step);
        });
    }
    return step();
  }

  function startStreamRecording() {
    asrStream.starting = true;
    asrStream.finished = false;
    asrStream.busy = false;
    asrStream.sendError = '';
    asrStream.partial = '';
    asrStream.finalText = '';
    asrStream.done = false;
    asrStream.error = '';
    asrStream.since = 0;
    asrStream.pcmPending = [];
    asrStream.resamplePos = 0;
    asrStream.sendChain = Promise.resolve();
    var session = null;
    fetch(apiUrl('api/asr/stream/start'), {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ wav_name: 'mic-' + Date.now() })
    }).then(function (res) {
      return readJson(res, true);
    }).then(function (d) {
      if (!d || !d.session) throw new Error('服务端没有给出识别会话');
      session = d.session;
      asrStream.session = session;
      return navigator.mediaDevices.getUserMedia({ audio: true });
    }).then(function (stream) {
      asrStream.stream = stream;
      var Ctx = window.AudioContext || window.webkitAudioContext;
      var ctx;
      try { ctx = new Ctx({ sampleRate: ASR_SAMPLE_RATE }); } catch (e) { ctx = new Ctx(); }
      asrStream.ctx = ctx;
      if (ctx.state === 'suspended' && ctx.resume) { try { ctx.resume(); } catch (e) {} }
      var src = ctx.createMediaStreamSource(stream);
      var proc = ctx.createScriptProcessor(4096, 1, 1);
      var sink = ctx.createGain();
      sink.gain.value = 0;  // 只为了把 ScriptProcessor 接进音频图，别把麦克风放出来
      src.connect(proc);
      proc.connect(sink);
      sink.connect(ctx.destination);
      asrStream.source = src; asrStream.proc = proc; asrStream.sink = sink;
      proc.onaudioprocess = function (ev) {
        if (!asr.recording) return;
        pushStreamBlock(ev.inputBuffer.getChannelData(0), ctx.sampleRate);
      };
      asrStream.starting = false;
      asr.recording = true;
      asr.startedAt = Date.now();
      renderMic();
      renderAsrLive();
      pollStreamEvents();
      asr.timer = setInterval(function () {
        if (!asr.recording) { stopAsrTimer(); return; }
        var secs = (Date.now() - asr.startedAt) / 1000;
        if (secs >= ASR_MAX_SECONDS) { stopRecording(); return; }
        renderMic();
      }, 250);
    }).catch(function (err) {
      asrStream.starting = false;
      asr.recording = false;
      asrStream.busy = false;
      asrStream.finished = true;
      teardownStreamAudio();
      var msg = (err && err.message) ? err.message : '未知原因';
      if (err && err.name === 'NotAllowedError') msg = '麦克风权限被拒绝了';
      else if (err && err.name === 'NotFoundError') msg = '没有找到麦克风';
      if (session) cancelStream(session);
      asrStream.session = null;
      renderMic();
      renderAsrLive();
      loadProviders();  // streaming 可能已经断了：刷新按钮状态
      toast('语音输入失败：' + msg);
    });
  }

  function stopStreamRecording() {
    if (asrStream.pollTimer) { clearTimeout(asrStream.pollTimer); asrStream.pollTimer = null; }
    teardownStreamAudio();
    asrStream.busy = true;
    renderMic();
    renderAsrLive();
    flushStreamPcm(true);
    var session = asrStream.session;
    asrStream.sendChain.then(function () {
      if (asrStream.sendError) throw new Error(asrStream.sendError);
      return fetch(apiUrl('api/asr/stream/finish?session=' + encodeURIComponent(session)), { method: 'POST' })
        .then(function (res) { return readJson(res, true); });
    }).then(function () {
      return waitStreamDone(session, 20000);
    }).then(function (r) {
      asrStream.busy = false;
      var text = (asrStream.finalText || asrStream.partial || '').trim();
      var failure = asrStream.error || (r && r.timeout ? '等待识别结果超时' : '');
      cancelStream(session);
      renderMic();
      renderAsrLive();
      if (!text) {
        toast('没有识别出文字' + (failure ? '（' + failure + '）' : ''));
        return;
      }
      // 填进输入框而不是直接发：用户自己按 Enter 发送或排队（一轮在跑时）。
      insertInputText(text);
      toast('已转写：' + text.slice(0, 40) + (text.length > 40 ? '…' : ''));
    }).catch(function (err) {
      asrStream.busy = false;
      cancelStream(session);
      renderMic();
      renderAsrLive();
      toast('转写失败：' + (err && err.message ? err.message : '未知原因'));
    });
  }

  /* ---------- 朗读回复（TTS websocket server，服务端合成 WAV） ---------- */
  // /api/providers 的 tts.available 说 tts: 段配的 TTS websocket server 现在连得上时，
  // 输入框旁出现「朗读回复」开关（状态记在 localStorage）。开着时，每轮 AI 的最终回答
  // （done 事件时的 live.content）交给服务端 /api/tts/synthesize 合成 WAV 播放；
  // 关掉开关、开始新一轮（setStreaming(true)）或流程结束时停掉上一段。
  var tts = {
    on: (function () { try { return localStorage.getItem('tea_tts_on') === '1'; } catch (e) { return false; } })(),
    audio: null,
    url: '',
    seq: 0
  };

  /* ---------- 语音服务的可用性（麦克风/喇叭按钮跟着服务端走） ---------- */
  // 服务端随时可能停/起：用户关了 FunASR 的 ws server，或者机器睡了一会儿。
  // /api/providers 里的 asr/tts 块带的是**加载那一刻**的探活结果，按钮会留在
  // 旧状态上——用户看到「按钮还在，点了却报错」。所以另外问一次状态接口，
  // 把两个按钮跟着服务端的实际情况改掉。
  function refreshVoiceStatus() {
    if (!state.providers) return;
    var jobs = [];
    if (state.providers.asr) {
      jobs.push(api('api/asr/status').then(function (d) {
        if (!d) return;
        var a = state.providers.asr = state.providers.asr || {};
        a.configured = !!d.configured;
        a.url = d.url || '';
        a.funasr_ws = d.funasr_ws || '';
        a.streaming = !!d.streaming;
        if (d.streaming_error) a.streaming_error = d.streaming_error;
        renderMic();
      }, function () {}));
    }
    if (state.providers.tts) {
      jobs.push(api('api/tts/status').then(function (d) {
        if (!d) return;
        var t = state.providers.tts = state.providers.tts || {};
        t.configured = !!d.configured;
        t.ws = d.ws || '';
        t.available = !!d.available;
        if (d.probe_error) t.probe_error = d.probe_error;
        renderTtsBtn();
      }, function () {}));
    }
    return Promise.all(jobs).catch(function () {});
  }

  function ttsAvailable() {
    return !!(state.providers && state.providers.tts && state.providers.tts.available);
  }

  function renderTtsBtn() {
    var b = $('tts-toggle');
    if (!b) return;
    var show = ttsAvailable();
    b.classList.toggle('hidden', !show);
    b.classList.toggle('on', show && tts.on);
    b.title = !show ? '朗读回复（TTS 服务未连接）'
      : (tts.on ? '朗读回复：已开启（点一下关闭）'
                : '朗读回复：已关闭（点一下开启，之后的 AI 最终回复会自动读出）');
    b.innerHTML = tts.on
      ? '<svg viewBox="0 0 16 16"><path d="M2.5 6.2h2.3L8 3.6v8.8L4.8 9.8H2.5z"/><path d="M10.2 6.1a2.8 2.8 0 0 1 0 3.8"/><path d="M11.9 4.5a5 5 0 0 1 0 7"/></svg>'
      : '<svg viewBox="0 0 16 16"><path d="M2.5 6.2h2.3L8 3.6v8.8L4.8 9.8H2.5z"/><path d="M10.5 6.5l3 3M13.5 6.5l-3 3"/></svg>';
  }

  function stopTts() {
    if (tts.audio) {
      try { tts.audio.pause(); } catch (e) {}
      tts.audio.onended = null; tts.audio.onerror = null;
      tts.audio = null;
    }
    if (tts.url) { try { URL.revokeObjectURL(tts.url); } catch (e) {} tts.url = ''; }
    var b = $('tts-toggle');
    if (b) b.classList.remove('speaking');
  }

  /// 把 Markdown 回答收拾成适合朗读的纯文本：不读代码块，链接读文字。
  function speakableText(md) {
    var s = String(md || '');
    s = s.replace(/```[\s\S]*?```/g, ' ');
    s = s.replace(/`([^`]*)`/g, '$1');
    s = s.replace(/!\[([^\]]*)\]\([^)]*\)/g, ' ');
    s = s.replace(/\[([^\]]*)\]\([^)]*\)/g, '$1');
    s = s.replace(/^\s{0,3}#{1,6}\s+/gm, '');
    s = s.replace(/^\s*[-*+]\s+/gm, '');
    s = s.replace(/^\s*\d+[.、)]\s+/gm, '');
    s = s.replace(/(\*\*|__|~~|\*|_)/g, '');
    s = s.replace(/\|/g, ' ');
    s = s.replace(/\s+/g, ' ').trim();
    if (s.length > 2000) s = s.slice(0, 2000);
    return s;
  }

  /// 合成并播放一段文字（只播放最新一次请求的音频）。
  function speakText(text) {
    var say = speakableText(text);
    if (!say || !ttsAvailable()) return;
    stopTts();
    var seq = ++tts.seq;
    var b = $('tts-toggle');
    if (b) b.classList.add('speaking');
    fetch(apiUrl('api/tts/synthesize'), {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ text: say })
    }).then(function (res) {
      if (!res.ok) return readJson(res, true).then(function () { throw new Error('TTS 失败'); });
      return res.blob();
    }).then(function (blob) {
      if (seq !== tts.seq) return;
      var url = URL.createObjectURL(blob);
      tts.url = url;
      var audio = new Audio(url);
      tts.audio = audio;
      audio.onended = function () { if (tts.audio === audio) stopTts(); };
      audio.onerror = function () { if (tts.audio === audio) stopTts(); };
      return audio.play().catch(function () { if (tts.audio === audio) stopTts(); });
    }).catch(function () {
      if (seq === tts.seq && b) b.classList.remove('speaking');
    });
  }

  function toggleTts() {
    if (!ttsAvailable()) return;
    tts.on = !tts.on;
    try { localStorage.setItem('tea_tts_on', tts.on ? '1' : '0'); } catch (e) {}
    if (!tts.on) { tts.seq++; stopTts(); }
    renderTtsBtn();
    toast(tts.on ? '朗读回复已开启：之后的 AI 最终回复会自动读出' : '朗读回复已关闭');
  }

  /* ---------- 插话时机（会话进行中时，新消息什么时候生效） ---------- */
  // 「等这轮结束」是默认：这条消息排队，这一轮跑完后它开**新一轮**，正在跑的
  // 那一轮一点不受影响。「立即插入」：插到正在跑的这一轮里，下一次模型请求
  // 之前生效——模型决定的下一轮工具调用已经知道它。
  // 快捷键 Alt+Enter = 立即插入（不管 chip 现在是什么）。
  var INSERT_AFTER = 'after', INSERT_NOW = 'now';

  function insertModeLabel(mode) {
    return mode === INSERT_NOW ? '⚡ 立即插入' : '⏳ 等这轮结束';
  }

  function renderInsertChip() {
    var chip = $('insert-chip');
    if (!chip) return;
    var now = state.insertMode === INSERT_NOW;
    chip.textContent = insertModeLabel(state.insertMode);
    chip.classList.toggle('on', now);
    // 没有轮次在跑的时候没有「插话」可言：安静下来，但仍然可以先选好时机。
    chip.classList.toggle('idle', !state.streaming);
    chip.title = now
      ? '这一轮还没停：这条消息会插进正在跑的这一轮，在下一轮工具调用之前生效'
      : '这一轮还没停：这条消息会排队，等这一轮结束后开新一轮（Alt+Enter = 立即插入）';
  }

  /* ---------- 排队消息（会话进行中按 Enter） ---------- */
  // 一轮可能跑很久（长工具、多轮迭代）。这时按 Enter 不再被忽略或直接开第二轮，
  // 而是把消息放进**这个会话**的队列（见上面的「插话时机」：等这轮结束，还是立即插入）。
  // 默认的「等这轮结束」：这一轮跑完后，服务端把队列里最早的一条交给**新一轮**；
  // 用户叫停时还没生效的消息会被服务端退回（queue_unconsumed），这里再放回输入框，
  // 绝不悄悄丢掉用户已经打出来的字。
  var INPUT_PLACEHOLDER = '输入消息，Enter 发送，Shift+Enter 换行（可直接粘贴图片）';
  var SETUP_PLACEHOLDER = '需要 provider.yaml 才能开始对话（终端等其他功能不受影响）';
  var QUEUE_PLACEHOLDER = '会话进行中：Enter 排队（这轮结束后开始），Alt+Enter 立即插入，Shift+Enter 换行';
  var FORK_PLACEHOLDER = '分叉模式：Enter 会新建一个从选中轮次分出的会话，当前会话保持原样';

  function renderQueue() {
    var strip = $('queue-strip');
    clear(strip);
    if (!state.queue.length) { strip.classList.add('hidden'); return; }
    strip.classList.remove('hidden');
    state.queue.forEach(function (q, i) {
      var row = el('div', 'queue-item');
      row.title = q.content || '';
      row.appendChild(el('span', 'q-tag', '排队 ' + (i + 1)));
      // 时机标签：这条消息什么时候生效（⏳ 等这轮结束 / ⚡ 立即插入）。
      var when = el('span', 'q-when' + (q.insert === INSERT_NOW ? ' now' : ''),
                    insertModeLabel(q.insert));
      when.title = q.insert === INSERT_NOW
        ? '插到正在跑的这一轮：下一次工具调用之前生效'
        : '等这一轮跑完，它开新一轮';
      row.appendChild(when);
      row.appendChild(el('span', 'q-text', q.content || ''));
      var del = btn('q-cancel', '×', function () { cancelQueued(q.id); });
      del.title = '取消这条排队消息（采纳前都可以取消）';
      del.setAttribute('aria-label', '取消排队');
      row.appendChild(del);
      strip.appendChild(row);
    });
  }

  function clearQueue() {
    state.queue = [];
    state.queueRestore = [];
    state.queueDone = {};
    renderQueue();
  }

  /// Enter while a turn is running. Returns true when the key press was handled,
  /// so the caller never falls through to starting a second turn.
  /// 排队一条消息。body 给了就排它（选择控件点一下走这条路），输入框里
  /// 已经写了一半的字不动。
  function queueMessage(forceMode, body) {
    var ta = $('input');
    var fromBox = (body == null);
    var text = fromBox ? ta.value.replace(/\s+$/, '') : String(body);
    if (!state.streaming || !text) return false;
    if (fromBox && state.attachments.length) {
      toast('排队消息暂不支持图片：等本轮结束后再发送');
      return true;
    }
    if (!state.session) { toast('请先选择工作区'); return true; }
    // 时机：chip 说了算，Alt+Enter 强制「立即插入」。
    var mode = forceMode || state.insertMode;
    api('api/chat/queue', {
      method: 'POST',
      // The model goes with the message: a queued message waits for a turn of
      // its own, and that turn runs on the model that is selected now.
      body: { session_id: state.session.id, message: text, insert: mode,
              provider: state.model ? state.model.provider : undefined,
              model: state.model ? state.model.model : undefined }
    }).then(function (res) {
      if (fromBox) { ta.value = ''; autoGrow(); clearChoice(); }
      var q = (res && res.queued) || {};
      // 这轮可能在响应回来之前就已经采纳了它（SSE 走另一条连接），别再补一条。
      if (!q.id || !state.queueDone[q.id]) {
        state.queue.push({
          id: q.id || '', content: q.content || text, created_at: q.created_at || '',
          insert: q.insert || mode
        });
      }
      renderQueue();
      toast(mode === INSERT_NOW
        ? '已排队：立即插入（下一轮工具调用之前生效）'
        : '已排队：这一轮结束后开新一轮；采纳前可取消');
    }, function (e) {
      toast('排队失败：' + (e && e.message ? e.message : String(e)));
    });
    return true;
  }

  function cancelQueued(id) {
    if (!id || !state.session) return;
    api('api/chat/queue/cancel', {
      method: 'POST',
      body: { session_id: state.session.id, id: id }
    }).then(function (res) {
      // 记下这个 id：排队事件晚到时别把已经取消的消息又加回来。
      state.queueDone[id] = true;
      state.queue = state.queue.filter(function (q) { return q.id !== id; });
      renderQueue();
      toast(res && res.cancelled ? '已取消排队' : '这条消息已经被采纳，无法取消');
    }, function (e) {
      toast('取消失败：' + (e && e.message ? e.message : String(e)));
    });
  }

  function addAttachment(file) {
    if (!file || !/^image\//.test(file.type || '')) return;
    if (state.attachments.length >= ATTACH_MAX) {
      toast('一条消息最多 ' + ATTACH_MAX + ' 张图片');
      return;
    }
    if (file.size > ATTACH_MAX_BYTES) {
      toast('图片太大（' + fmtBytes(file.size) + '），上限 ' + fmtBytes(ATTACH_MAX_BYTES));
      return;
    }
    var reader = new FileReader();
    reader.onload = function () {
      var url = String(reader.result || '');
      var comma = url.indexOf(',');
      state.attachments.push({
        id: 'a' + Date.now() + '_' + Math.random().toString(36).slice(2, 7),
        dataUrl: url, mime: (url.slice(5, comma) || file.type || '').replace(';base64', ''),
        name: file.name || 'pasted-image', bytes: file.size
      });
      renderAttachments();
    };
    reader.onerror = function () { toast('读取图片失败'); };
    reader.readAsDataURL(file);
  }

  /// Collect images out of a paste/drop event. `items` is preferred because
  /// some platforms put screenshots there with an empty `files` list.
  function filesFromDataTransfer(dt) {
    var out = [];
    if (!dt) return out;
    if (dt.files && dt.files.length) {
      Array.prototype.forEach.call(dt.files, function (f) { out.push(f); });
    } else if (dt.items) {
      Array.prototype.forEach.call(dt.items, function (it) {
        if (it.kind === 'file') { var f = it.getAsFile(); if (f) out.push(f); }
      });
    }
    return out;
  }

  /// Read one SSE response body and feed every frame to handleEvent. Shared by
  /// "send a message" and "re-attach to a turn that is already running".
  function readTurnStream(res) {
    if (!res.ok) return throwError(res, 300);
    if (!res.body) throw new Error('HTTP ' + res.status);
    var reader = res.body.getReader(), dec = new TextDecoder('utf-8'), buf = '';
    var pump = function () {
      return reader.read().then(function (r) {
        if (r.done) { if (buf.indexOf('data:') === 0) parseSseChunk(buf); return; }
        buf += dec.decode(r.value, { stream: true });
        buf = buf.replace(/\r\n/g, '\n');
        var idx;
        while ((idx = buf.indexOf('\n\n')) >= 0) { parseSseChunk(buf.slice(0, idx)); buf = buf.slice(idx + 2); }
        return pump();
      });
    };
    return pump();
  }

  /// 接回一个还在跑的轮次：服务端从 seq 1 开始回放这一轮的全部事件，然后继续直播。
  /// 关掉页面、合上笔记本、换台机器打开，都不该让这一轮看起来"断在半句话"。
  /// 回放是完整的（不是从断点续），所以 live 气泡从零重建，和一直开着页面看到的一样。
  function attachTurn(sid) {
    state.turnSeq = 0;
    state.live = { role: 'assistant', reasoning: '', blocks: [], outputs: {} };
    state.ended = false; state.streamError = null; state.stickBottom = true;
    state.turnStartAt = Date.now();
    renderChat(); scrollMaybe(true); setStreaming(true);
    restoreQueue(sid);
    var ctrl = new AbortController();
    state.abort = ctrl;
    fetch(apiUrl('api/chat/attach'), {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ session_id: sid, since: 0 }),
      signal: ctrl.signal
    }).then(function (res) {
      if (res.ok) state.attachRetries = 0;
      return readTurnStream(res);
    }).then(finalizeStream, function (err) {
      finalizeStream();
      if (err && err.name === 'AbortError') return;
      // 服务在重启：等它回来再接回去（最多等两分钟）
      if (isConnectionError(err)) {
        waitForServer(80, function (back) {
          if (!back) {
            state.streamError = '服务还没有回来。页面会自己再试，你也可以刷新一下。';
            renderChat();
            return;
          }
          loadHealth(true).catch(function () {});    // 状态灯立刻跟上
          if (state.session && state.session.id === sid && !state.streaming) attachTurn(sid);
        });
        return;
      }
      // 连接断了不等于那一轮结束了：过一会儿再问一次服务端，还在跑就再接回去。
      if (state.attachRetries < 3) {
        state.attachRetries++;
        setTimeout(function () {
          if (!state.streaming && state.session && state.session.id === sid) maybeAttach(sid);
        }, 2000);
      }
    });
  }

  /// 服务端上所有还在跑的轮次，最近开始的在前。可能是别的机器、别的标签页发起的。
  function runningTurns() {
    return api('api/chat/turns').then(function (d) {
      var t = (d && d.turns) || [];
      t.sort(function (a, b) {
        return String(b.started_at || '').localeCompare(String(a.started_at || ''));
      });
      return t;
    }, function () { return []; });
  }

  /// 这个会话有没有正在跑的轮次？有就接回去。打开会话、标签页重新可见时都会问一次。
  function maybeAttach(sid) {
    if (!sid || state.streaming) return Promise.resolve();
    return api('api/chat/turn?session_id=' + encodeURIComponent(sid)).then(function (d) {
      var running = !!(d && d.running);
      // 服务端从轨迹与会话记录里恢复出来的状态：上一轮被中断了/失败了。
      // 没有在跑的轮次时才有——正在跑的那一轮不需要提醒。
      var recovered = (d && !running && d.recovered) ? d.recovered : null;
      if (state.session && state.session.id === sid &&
          JSON.stringify(recovered || null) !== JSON.stringify(state.recovered || null)) {
        state.recovered = recovered;
        renderChat();
      }
      if (!running) {
        // 那一轮已经结束：侧栏上的「进行中」标记也该消失了。
        if (state.detached === sid) { state.detached = null; renderSessions(); }
        return;
      }
      if (state.detached === sid) return;      // 你自己离开的：不要又把你拽回去
      if (!state.session || state.session.id !== sid) return;   // 用户已经切走了
      attachTurn(sid);
    }, function () {});
  }

  /// 排队条跟着一起回来：那些消息还挂在服务端的队列里，等这一轮采纳。
  function restoreQueue(sid) {
    return api('api/chat/queue?session_id=' + encodeURIComponent(sid)).then(function (d) {
      if (!state.session || state.session.id !== sid) return;
      state.queue = (d.items || []).filter(function (it) { return it && it.id; })
        .map(function (it) { return { id: it.id, content: it.content || '',
                                      created_at: it.created_at || '',
                                      insert: it.insert || INSERT_AFTER }; });
      renderQueue();
    }, function () {});
  }

  /// 回放窗口溢出（一轮输出超过服务端 8MB 上限）时的兜底：重新拉一次会话，清空 live
  /// 气泡，之后的增量继续往上接。已经生成的那半截看不到了，但落盘的内容一条不少，
  /// 这一轮结束时还会再对账一次。
  function resyncFromServer() {
    var sid = state.session ? state.session.id : null;
    if (!sid) return;
    api('api/sessions/' + encodeURIComponent(sid)).then(function (d) {
      if (!state.session || state.session.id !== sid) return;
      state.messages = d.messages || [];
      state.live = { role: 'assistant', reasoning: '', blocks: [], outputs: {} };
      state.liveNode = null;
      renderChat(); scrollMaybe(true);
      toast('这轮输出太长，已按服务端记录重新同步');
    }, function () {});
  }

  /// 发一条消息。body 给了就发它（选择控件点一下走这条路），这时输入框里
  /// 已经写了一半的字和待发图片都不动——点一个选项不该把用户写的东西吃掉。
  function sendMessage(body) {
    if (state.streaming) return;
    var ta = $('input');
    var fromBox = (body == null);
    var text = fromBox ? ta.value.replace(/\s+$/, '') : String(body);
    var images = fromBox ? state.attachments.slice() : [];
    if (!text && !images.length) return;
    if (state.setupMode) {
      // 服务端会回 409 config_missing，但那样用户只看到一句英文错误。
      // 这里直接说清楚，并且把人带到「设置」——那里就是配 provider.yaml 的地方。
      toast('还没有 provider.yaml：先在「设置」里配置');
      showView('settings');
      return;
    }
    if (!state.workspace) { toast('请先选择工作区'); return; }
    if (fromBox) { ta.value = ''; autoGrow(); clearChoice(); }
    // 子 agent 池属于**上一轮**：新一轮开始就把旧的那一摞收掉（连带它的
    // 抽屉），不然上一轮被打断时留下的「0/4」会一直挂在那儿，看着像卡住。
    if (state.subagents.length || state.subagentOpen >= 0) {
      state.subagents = [];
      closeSubagent();
      renderSubagents();
    }
    // 队列属于上一轮：新一轮开始时不可能还有可被采纳的旧条目。
    state.queue = []; state.queueDone = {}; renderQueue();
    state.recovered = null;                          // 新的一轮开始了，旧的提示条作废
    state.turnSeq = 0; state.attachRetries = 0;
    // 你之前离开过这一轮（它还在服务端跑）：这条消息会排进它的队列（不是顶掉），
    // 之后跟着它一起直播，所以说清楚再发。
    if (state.detached && state.session && state.detached === state.session.id) {
      state.detached = null;
      renderSessions();
      toast('上一轮仍在进行：这条消息会排进它的队列，然后一起看直播');
    }

    // 分叉点只对「当前会话」有效：先把消息要去的会话建出来，再发进去。分叉
    // 失败就什么都不发（输入和图片还回输入框），绝不悄悄发进用户正想离开的会话。
    var fork = state.fork && state.session && state.fork.sid === state.session.id ? state.fork : null;
    var forkFailed = false;
    var ready;
    if (fork) {
      ready = api('api/sessions/' + encodeURIComponent(fork.sid) + '/fork',
        { method: 'POST', body: { message_index: fork.mid } })
        .then(function (d) {
          if (!d || !d.session || !d.session.id) throw new Error('服务端没有返回新会话');
          state.session = d.session;
          setTopicUrl(d.session.id); setTabSession(d.session.id);   // 分叉出来的是新主题
          state.messages = d.messages || [];
          state.live = null; state.liveNode = null; state.liveView = null;
          state.streamError = null; state.ended = false; state.stickBottom = true;
          state.subagents = []; closeSubagent(); renderSubagents();
          clearQueue();
          state.trajectory = []; state.trajFull = {}; state.lastTrajectoryId = null;
          clearForkPoint(true);          // 分叉已经落地：别让它影响再下一条
          saveLS();
          renderCrumbs(); renderSessions(); renderChat(); renderMetrics();
          loadSessions();
          toast('已从第 ' + fork.ord + ' 条分叉：' + (state.session.title || ''));
          return state.session;
        }, function (e) {
          forkFailed = true;
          if (fromBox) {
            ta.value = text; autoGrow();
            state.attachments = images;
            renderAttachments();
          } else if (!ta.value) {
            ta.value = text; autoGrow();   // 选择控件那一句没发出去：放回输入框
          }
          toast('分叉失败：' + e.message);
          throw e;
        });
    } else if (state.session) {
      ready = Promise.resolve(state.session);
    } else {
      ready = api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/sessions',
        { method: 'POST', body: { title: clipChars(text, 24) || '图片' } })
        .then(function (s) {
          state.session = s;
          state.draft = false;                      // 草稿落地成了真正的会话
          setTopicUrl(s.id); setTabSession(s.id);   // 第一条消息落地 = 这个主题有地址了
          saveLS(); loadSessions(); return s;
        });
    }

    if (fromBox) {
      // 缩略图条立刻清空；乐观消息自己带 data URL，回读会话时换成服务端路径。
      state.attachments = [];
      renderAttachments();
    }

    ready.then(function (s) {
      state.messages.push({
        role: 'user', content: text, created_at: new Date().toISOString(),
        images: images.map(function (a) { return { path: '', mime: a.mime, dataUrl: a.dataUrl }; })
      });
      state.live = { role: 'assistant', reasoning: '', blocks: [], outputs: {} };
      state.ended = false; state.streamError = null; state.stickBottom = true;
      state.stats = emptyStats(); state.liveTokens = 0; state.liveStartAt = 0;
      state.turnSteps = 0; state.turnStartAt = Date.now();
      renderMetrics();
      renderChat(); scrollMaybe(true); setStreaming(true);
      var ctrl = new AbortController();
      state.abort = ctrl;
      return fetch(apiUrl('api/chat'), {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          workspace_id: state.workspace.id, session_id: s.id, message: text,
          images: images.length ? images.map(function (a) { return a.dataUrl; }) : undefined,
          provider: state.model ? state.model.provider : undefined,
          model: state.model ? state.model.model : undefined,
          // 这一轮已经在跑（别的窗口）时，这条消息什么时候生效。
          insert: state.insertMode
        }),
        signal: ctrl.signal
      }).then(function (res) {
        // 服务端只有在**新开**一轮时才回 SSE。回 JSON 说明这个会话已经有一轮在跑，
        // 消息被排进了它的队列（两个窗口共用一个主题时的默认行为）。
        var ctype = res.headers.get('Content-Type') || '';
        if (res.ok && ctype.indexOf('text/event-stream') < 0) {
          return res.json().then(function (d) { return { queued: d || {} }; });
        }
        return readTurnStream(res).then(function () { return { queued: null }; });
      });
    }).then(function (r) {
      if (!r || !r.queued) { finalizeStream(); return; }
      var d = r.queued;
      var queuedSid = d.session_id || (state.session ? state.session.id : '');
      var lastMsg = state.messages[state.messages.length - 1];
      if (lastMsg && lastMsg.role === 'user' && lastMsg.content === text) state.messages.pop();
      state.live = null; state.liveNode = null; state.liveView = null;
      state.ended = false;
      setStreaming(false);
      if (d.queued && d.queued.id && !state.queueDone[d.queued.id]) {
        state.queue.push({
          id: d.queued.id, content: d.queued.content || text,
          created_at: d.queued.created_at || '',
          insert: d.queued.insert || state.insertMode
        });
      }
      renderQueue(); renderChat();
      toast((d.queued && d.queued.insert === INSERT_NOW)
        ? '这个会话的一轮还在跑：消息已排队，会立即插进这一轮'
        : '这个会话的一轮还在跑：消息已排队，这一轮结束后开新一轮（两个窗口看同一份输出）');
      // 接上那一轮：这个窗口从"只看历史"变成跟着别人正在跑的直播。
      return maybeAttach(queuedSid);
    }, function (err) {
      if (forkFailed) return;         // 分叉失败时输入已还回，别再报一次流错误
      if (!err || err.name !== 'AbortError') {
        if (isConnectionError(err) && state.session && state.session.id) {
          // 服务重启了：自己接回去，别把半个会话留在屏幕上
          var sid = state.session.id;
          finalizeStream();
          recoverAfterRestart(sid, text);
          return;
        }
        state.streamError = '请求失败：' + (err && err.message ? err.message : String(err));
        loadHealth(true).catch(function () {});   // 请求都发不出去：立刻如实反映
      }
      finalizeStream();                                          // 仍然重拉会话，保持与服务端一致
    });
  }
  /// 停止跟随这一轮，但**不打断**它。任务可能是另一台机器（或另一个标签页）发起的，
  /// 你也可能只是想先去看别的工作区：断开本地这条 SSE 就够了，服务端照跑到底，
  /// 回到这个会话时会重新接上。和「停止」的区别就在这里——停止是取消所有人的这一轮。
  function detachStream() {
    var sid = state.session ? state.session.id : null;
    if (sid) state.detached = sid;
    if (state.stopTimer) { clearTimeout(state.stopTimer); state.stopTimer = null; }
    if (state.abort) state.abort.abort();      // AbortError 不报错，finalizeStream 收尾
    renderSessions();                          // 侧栏标出「还在跑，你已离开」
    toast('已停止跟随；这一轮仍在服务端继续，点会话可再接回');
  }

  /// 点了「停止」：请服务端结束这一轮，并**继续跟着**它，直到真的停下。
  ///
  /// 以前这里 3 秒后就把本地流断掉，然后提示「这一轮仍在服务端继续」——
  /// 用户看到的是「按了停止，它还在跑」。现在服务端会结束正在执行的工具
  /// （命令整组杀掉、MCP 调用直接结束、卡住的模型请求也能被打断），所以
  /// 正常情况下 `stopped` 事件几秒内就到；只有服务端真的失联才走兜底。
  function stopStream() {
    var sid = state.session ? state.session.id : null;
    if (!sid) return;
    state.stopping = true;
    updateComposer();
    toast('正在停止这一轮…');
    api('api/chat/stop', { method: 'POST', body: { session_id: sid } }).catch(function () {
      // 请求都没送到：服务端可能已经重启，断开本地流，让重连/对账接管。
      if (state.streaming && state.abort) state.abort.abort();
    });
    // 兜底：不可中断的外部调用（比如一个不肯死的第三方进程）也可能拖住。
    // 这时不再假装「已经停了」——断开本地流并如实说明，会话本身可以继续用。
    if (state.stopTimer) clearTimeout(state.stopTimer);
    state.stopTimer = setTimeout(function () {
      state.stopTimer = null;
      if (!state.streaming) return;
      toast('服务端还没停下（可能有不可中断的外部调用）；已停止跟随，稍后可重新接回');
      if (state.abort) state.abort.abort();
    }, 20000);
  }
  function updateComposer() {
    var b = $('send');
    b.classList.toggle('stop', state.streaming);
    b.classList.toggle('stopping', state.streaming && state.stopping);
    b.disabled = !!(state.streaming && state.stopping);
    // 「离开」只在跟随一轮时出现：停止跟随但不打断它。
    var d = $('detach');
    if (d) d.classList.toggle('hidden', !state.streaming);
    b.title = state.streaming
      ? (state.stopping ? '正在停止…（正在执行的工具会被结束）'
                        : '停止生成（Enter 排队，采纳前可取消）')
      : '发送';
    b.innerHTML = state.streaming
      ? '<svg viewBox="0 0 16 16"><rect x="4.5" y="4.5" width="7" height="7" rx="1.2" fill="currentColor" stroke="none"/></svg>'
      : '<svg viewBox="0 0 16 16"><path d="M8 12.6V3.6M4.2 7.4L8 3.6l3.8 3.8"/></svg>';
  }
  function autoGrow() {
    var ta = $('input');
    ta.style.height = 'auto';
    ta.style.height = Math.min(ta.scrollHeight, 168) + 'px';
    ta.style.overflowY = ta.scrollHeight > 168 ? 'auto' : 'hidden';
    // 输入框长高会把 composer 的顶边推上去：热区贴在它上方，得跟着挪。
    parallelPlaceSoon();
  }

  /* ---------- 6) 顶栏 / 状态 / 模型与工作区选择 ---------- */
  function setCrumbs(items) {
    var c = $('crumbs');
    clear(c);
    items.forEach(function (it, i) {
      if (i) c.appendChild(el('span', 'sep', '/'));
      var last = i === items.length - 1;
      var node;
      if (last) { node = el('span', 'crumb cur', it.label); }
      else { node = btn('crumb' + (it.path ? ' path' : ''), it.label, it.onClick || null); }
      // 完整内容放在 title 里：显示上省掉的部分（长路径、长会话标题）也能看到全的。
      if (it.title) node.title = it.title;
      c.appendChild(node);
    });
    fitCrumbPath();
  }
  /* 顶栏第一段是**工作区**。以前只写名字（tea_a2），看不出到底是哪个目录——
     同名的项目一多就分不清了。这里显示完整路径；太长时从中间省掉一段（头尾都留：
     头是根目录，尾是项目名），完整路径放在 title 里。 */
  var CRUMB_PATH_MAX = 46;
  var CRUMB_DOTS = '...';                    // 中间的省略号：显示不出来，鼠标悬停看全的
  function shortenPath(p, max) {
    var s = String(p == null ? '' : p);
    max = max || CRUMB_PATH_MAX;
    if (!s || s.length <= max) return s;
    var keep = max - CRUMB_DOTS.length;       // 留给中间的省略号
    var tail = Math.floor(keep / 2);
    var head = keep - tail;
    // 尽量切在 '/' 上：切在目录名中间看着像坏掉了。
    var cut = s.lastIndexOf('/', s.length - tail - 1);
    if (cut > 0 && cut <= head) return s.slice(0, cut) + CRUMB_DOTS + s.slice(s.length - tail);
    return s.slice(0, head) + CRUMB_DOTS + s.slice(s.length - tail);
  }
  function workspaceCrumb() {
    if (!state.workspace) return { label: '无工作区', title: '', path: '' };
    var full = state.workspace.path || state.workspace.name || '';
    return { label: shortenPath(full), title: full, path: full };
  }
  /* 顶栏宽度是量出来的，不是猜的：先按完整路径画，再看放不放得下，放不下才从
     中间省掉一段（头尾都留：头是根目录，尾是项目名）。 */
  function fitCrumbPath() {
    var c = $('crumbs');
    if (!c || !state.workspace) return;
    var crumb = c.querySelector('.crumb.path');
    if (!crumb) return;
    var full = state.workspace.path || state.workspace.name || '';
    if (!full) return;
    // 其它段（会话名）最多占 120px：路径优先，剩下多少给它多少，它自己会省略。
    var others = 0;
    for (var i = 0; i < c.children.length; i++) {
      if (c.children[i] === crumb) continue;
      var w = c.children[i].scrollWidth || c.children[i].getBoundingClientRect().width;
      others += Math.min(w, 120);
    }
    others += 8 * Math.max(0, c.children.length - 1);     // 段之间的间隔
    var avail = c.clientWidth - others - 4;
    crumb.textContent = full;
    if (avail < 80) {
      // 窄得没法显示路径了：只留最后一段（项目名），前面一个省略号。
      var base = full.split('/').filter(function (x) { return x; }).pop() || full;
      crumb.textContent = '.../' + base;
      return;
    }
    if (crumb.scrollWidth <= avail) return;              // 放得下：完整路径
    var lo = 6, hi = full.length, best = 6;
    while (lo <= hi) {
      var mid = (lo + hi) >> 1;
      crumb.textContent = shortenPath(full, mid);
      if (crumb.scrollWidth <= avail) { best = mid; lo = mid + 1; }
      else hi = mid - 1;
    }
    crumb.textContent = shortenPath(full, best);
  }
  /* ---------- 服务状态：只信任「刚刚」的事实 ----------
     以前 /api/health 只在启动时查一次，之后再也不刷新。于是任何一次瞬时失败
     （页面打开时服务还在重启、请求撞在一起、后台标签页被系统挂起）都会把
     「未连接」永久钉在右上角——即使之后每个请求都成功。现在：
       · 连续失败两次才显示未连接，单次抖动不算；
       · 前台每 10s 轮询一次，切回标签页时立刻复核；
       · 任意请求成功即触发复核（服务刚恢复时不用等下一个轮询周期）；
       · 状态本身可点击，点一下马上重查。 */
  var healthTimer = null;
  var healthFailures = 0;
  var healthRecheck = 0;
  var statusShown = '';          // '' | 'ok' | 'setup' | 'down' | 'wait'

  function applyStatus(kind, text) {
    if (statusShown === kind) return;      // 同样的状态不重复写 DOM
    statusShown = kind;
    var dot = $('status-dot');
    dot.className = 'status-dot ' + (kind === 'ok' ? 'ok' : kind === 'wait' ? 'wait' : 'bad');
    $('status-text').textContent = text;
    $('status').title = kind === 'down'
      ? '无法连接到本地服务（点击重新检测）'
      : '服务状态（点击重新检测）';
    var banner = $('banner');
    if (kind === 'setup') {
      $('banner-text').textContent =
        '尚未配置 provider.yaml：对话、文件、记忆、日志暂不可用，终端和设置照常。';
      banner.classList.remove('hidden');
    } else if (kind === 'down') {
      banner.classList.remove('hidden');
    } else if (kind === 'ok') {
      banner.classList.add('hidden');
    }
    renderSetupUi();
  }

  /* ---------- 6.4) 「没有 provider.yaml」时的界面 ---------- */
  // 配置模式不是「整个应用不能用」：终端和设置照常，其余页签只是**要经过
  // 模型**才能用，所以置灰。这样设备不是死的——运维该干的活（进终端看现场、
  // 去设置里把 provider.yaml 配好）一件都不耽误。
  function renderSetupUi() {
    renderNavState();
    updatePlaceholder();
    var send = $('send');
    if (send) {
      // 不禁用它：禁用掉的按钮点了没有任何反馈，用户只会以为页面卡了。
      // 点它 = 想配置模型 → 直接把配置对话框叫出来（和回车走同一条路）。
      send.title = state.setupMode
        ? '还没有 provider.yaml：点这里去「设置」里配置' : '发送';
    }
    var bannerBtn = $('banner-retry');
    if (bannerBtn) {
      bannerBtn.textContent = state.setupMode ? '配置 provider.yaml' : '重试';
    }
  }

  /// 把用不了的页签置灰（没有 provider.yaml 时，对话/文件/记忆/日志都要模型）。
  function renderNavState() {
    Array.prototype.forEach.call(document.querySelectorAll('.nav-row[data-view]'), function (b) {
      var off = state.setupMode && viewNeedsModel(b.dataset.view);
      b.classList.toggle('off', off);
      b.setAttribute('aria-disabled', off ? 'true' : 'false');
      b.title = off ? '还没有 provider.yaml：先在「设置」里配置' : '';
    });
  }

  /// 横幅上的那个按钮：配置模式下是「去设置」，其它时候是「重试」。
  function bannerAction() {
    if (state.setupMode) { showView('settings'); return; }
    recheckNow();
  }

  /// 顶栏的状态灯：配置模式下点它去设置，其它时候是重新检测。
  function statusAction() {
    if (state.setupMode) { showView('settings'); return; }
    recheckNow();
  }
  function markOnline() {
    var needsSetup = state.health && state.health.config_loaded === false;
    state.setupMode = !!needsSetup;
    if (needsSetup) {
      // 没有模型就没有模型可选：把上一个 provider 的模型名留在顶栏上只会
      // 让人以为还能对话。
      state.model = null;
      renderModelChip();
      applyStatus('setup', '未配置');
    } else {
      applyStatus('ok', '已连接' +
        (state.health && state.health.version ? ' v' + state.health.version : ''));
      // 服务端写不进自己的 tea home：工作区索引和全局日志会丢，而且没有别的
      // 提示。与其让人在「为什么重启后工作区没了」里猜，不如在这里说清楚。
      if (state.health && state.health.tea_home_writable === false) {
        $('banner-text').textContent = '服务端写不进它的 tea home（' +
          (state.health.tea_home || '') + '）：' +
          (state.health.tea_home_error || '未知原因') +
          '。工作区索引和全局日志会丢；把 --tea-home 指到可写的目录，或用正常完整性级别启动服务端。';
        $('banner').classList.remove('hidden');
      }
    }
    renderSetupUi();
  }
  function markOffline(err) {
    if (err && err.message) $('banner-text').textContent = '无法连接到本地服务：' + err.message;
    applyStatus('down', '未连接');
  }
  function markChecking() { applyStatus('wait', '连接中…'); }

  /* ---------- 服务重启了，网页自己接回去 ---------- */
  //
  // 连接断了有两种：服务重启了，或者网络抖了一下。两种都不该让人手动刷新页面：
  // 这里等服务回来，重新读一遍会话；那一轮还在跑就接回去接着看，没了就把落盘
  // 的对话摆出来，让人接着问。刚才那条消息如果没送达，放回输入框——不替用户重发。
  var reconnectSid = '';
  var healthWasDown = false;

  function isConnectionError(err) {
    if (!err) return false;
    if (err.name === 'TypeError') return true;           // fetch 连不上
    return /failed to fetch|network|load failed|connection/i.test(String(err.message || err));
  }

  /// 等服务回来：轮询 /api/health，最多 tries 次（每次 1.5 秒）。
  function waitForServer(tries, done) {
    if (tries <= 0) { done(false); return; }
    api('api/health').then(function () { done(true); }, function () {
      setTimeout(function () { waitForServer(tries - 1, done); }, 1500);
    });
  }

  function messageWasSaved(text) {
    var wanted = String(text || '').trim();
    if (!wanted) return true;
    return (state.messages || []).some(function (m) {
      return m && m.role === 'user' && String(m.content || '').trim() === wanted;
    });
  }

  function recoverAfterRestart(sid, pendingText) {
    if (!sid) return;
    if (reconnectSid === sid) return;                     // 已经在接了
    reconnectSid = sid;
    state.streamError = null;
    state.ended = false;
    state.live = { role: 'assistant', reasoning: '',
      blocks: [{ type: 'notice', text: '服务重启了，正在重新连接…' }], outputs: {} };
    state.liveNode = null; state.liveView = null;
    renderChat();
    waitForServer(80, function (back) {
      reconnectSid = '';
      if (!back) {
        state.live = null; state.liveNode = null; state.liveView = null;
        state.streamError = '服务还没有回来。页面会自己再试，你也可以刷新一下。';
        renderChat();
        return;
      }
      // 服务回来了：把这段对话重新读一遍（落盘的消息一条不少）
      loadHealth(true).catch(function () {});        // 状态灯立刻跟上，别等下一个轮询
      openSession(sid).then(function () {
        state.streamError = null;
        renderChat();
        if (pendingText && !messageWasSaved(pendingText)) {
          var ta = $('input');
          ta.value = ta.value ? ta.value + '\n\n' + pendingText : pendingText;
          autoGrow();
          toast('刚才那条消息没有送达，已放回输入框');
        }
        // 那一轮可能还在跑（另一台机器发起的，或队列接着做的）：接回去继续看
        return maybeAttach(sid);
      }).then(function () {
        toast('服务重启了，已重新连接');
      }, function () {
        state.streamError = '服务回来了，但这段对话没读回来。刷新一下就好。';
        renderChat();
      });
    });
  }

  /// A non-health request succeeded. If the pill says "未连接", re-verify now
  /// (debounced) instead of waiting up to a full poll interval.
  function noteRequestOk() {
    if (statusShown !== 'down' || healthRecheck) return;
    healthRecheck = setTimeout(function () {
      healthRecheck = 0;
      if (statusShown === 'down') loadHealth(true).catch(function () {});
    }, 0);
  }

  function startHealthTimer() {
    if (healthTimer) return;
    // Clicking back into the window is as good as switching to the tab: the hint
    // has been seen, so it may stop blinking.
    window.addEventListener('focus', function () { stopTabBlink(); });
    healthTimer = setInterval(function () {
      if (document.hidden) return;              // 后台标签页不需要轮询
      loadHealth(false).catch(function () {});
      refreshVoiceStatus();                     // 语音服务可能刚被停/起
    }, 10000);
    document.addEventListener('visibilitychange', function () {
      if (document.hidden) return;
      stopTabBlink();                           // 回到这个标签页就不闪了
      loadHealth(false).catch(function () {});
      refreshVoiceStatus();                     // 语音服务可能刚被停/起
      // 标签页回来时连接可能已经断了（合盖、断网、被系统挂起）：那一轮如果还在
      // 服务端跑着，就接回去继续直播，而不是让用户以为它停了。
      if (state.session && !state.streaming) maybeAttach(state.session.id);
    });
  }
  function closeDropdowns() {
    $('model-dropdown').classList.add('hidden');
    $('ws-dropdown').classList.add('hidden');
    $('role-dropdown').classList.add('hidden');
    $('model-chip').setAttribute('aria-expanded', 'false');
    $('ws-chip').setAttribute('aria-expanded', 'false');
    $('role-chip').setAttribute('aria-expanded', 'false');
    var dd = $('session-export-menu');
    if (dd) dd.classList.add('hidden');
    var ex = $('session-export');
    if (ex) ex.setAttribute('aria-expanded', 'false');
  }
  function buildModels() {
    state.models = [];
    ((state.providers && state.providers.providers) || []).forEach(function (p) {
      var info = p.model_info || {};
      (p.models || []).forEach(function (m) {
        state.models.push({ provider: p.name, model: m, max: num((info[m] || {}).max_context_tokens) });
      });
    });
    if (!state.model && state.providers && state.providers.active && state.providers.active.provider) {
      state.model = { provider: state.providers.active.provider, model: state.providers.active.model };
    }
    if (!state.model && state.models.length) state.model = state.models[0];
  }
  function renderModelChip() {
    $('model-chip-text').textContent = state.model ? state.model.model : '模型';
    $('model-chip').title = state.model ? (state.model.provider + ' · ' + state.model.model) : '选择模型';
  }

  // ---- 订阅额度 ------------------------------------------------------------
  // provider.yaml 里写了 `supports_usage: true` 的 provider 才有额度接口
  // （MiniMax M Plan：一个 5 小时窗口 + 一个周窗口）。服务端拿着 provider 自己的
  // key 去查，浏览器永远看不到 key。
  var USAGE_REFRESH_MS = 60000;
  function usageProvider() {
    var ps = (state.providers && state.providers.providers) || [];
    var name = state.model && state.model.provider;
    for (var i = 0; i < ps.length; i++) if (ps[i].name === name) return ps[i];
    return null;
  }
  function fmtRemain(ms) {
    if (ms == null || ms < 0) return '';
    var s = Math.floor(ms / 1000);
    var h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60);
    if (h >= 24) return Math.floor(h / 24) + ' 天 ' + (h % 24) + ' 小时';
    if (h > 0) return h + ' 小时 ' + m + ' 分';
    return m + ' 分';
  }
  function fmtClock(ms) {
    if (!ms) return '';
    var d = new Date(ms);
    if (isNaN(d.getTime())) return '';
    return pad2(d.getHours()) + ':' + pad2(d.getMinutes());
  }
  /// 窗口还剩多久：provider 给的是「查询那一刻」的剩余量，这里按时间差扣掉。
  function windowRemain(w) {
    if (!w || !w.remains_ms) return 0;
    var left = w.remains_ms - (Date.now() - (state.usageAt || Date.now()));
    return left > 0 ? left : 0;
  }
  /// 打开提供方的额度控制台（需要人登录），新标签页。
  function openConsole(url) {
    if (!url) return;
    var w = window.open(url, '_blank', 'noopener');
    if (!w) window.location.href = url;   // 弹窗被拦了就直接跳
  }
  function loadUsage() {
    var p = usageProvider();
    var chip = $('usage-chip');
    if (!p || (!p.supports_usage && !p.usage_console_url)) {
      state.usage = null; state.usageError = ''; state.usageAt = 0;
      if (chip) chip.classList.add('hidden');
      renderUsage();
      return Promise.resolve();
    }
    if (!p.supports_usage) {
      // 这个提供方的额度用 key 查不到（要登录控制台）：只给链接，不发请求。
      state.usage = null; state.usageError = ''; state.usageAt = 0;
      renderUsage();
      return Promise.resolve();
    }
    if (chip) { chip.classList.remove('hidden'); chip.classList.add('loading'); }
    return api('api/providers/' + encodeURIComponent(p.name) + '/usage').then(function (d) {
      state.usage = d; state.usageError = ''; state.usageAt = Date.now();
    }, function (e) {
      state.usage = null;
      state.usageError = (e && e.message) || '查询失败';
    }).then(function () {
      if (chip) chip.classList.remove('loading');
      renderUsage();
    });
  }
  function renderUsage() {
    var chip = $('usage-chip'), text = $('usage-chip-text');
    if (!chip || !text) return;
    var p = usageProvider();
    chip.classList.remove('low', 'err');
    chip.classList.toggle('link', !!(p && !p.supports_usage && p.usage_console_url));
    if (!p || (!p.supports_usage && !p.usage_console_url)) {
      chip.classList.add('hidden');
      return;
    }
    if (!p.supports_usage) {
      // 只有控制台链接：徽标变成「去控制台看」，不假装能报数字。
      chip.classList.remove('hidden');
      text.textContent = '额度 ↗';
      chip.title = '这个提供方的额度用 key 查不到（要登录控制台），点开自己看';
      return;
    }
    if (state.usageError) {
      text.textContent = '额度 ?';
      chip.classList.add('err');
      chip.title = '额度查询失败：' + state.usageError;
      return;
    }
    var u = state.usage, w = u && u.window;
    if (!w || !w.present) {
      text.textContent = '额度 —';
      chip.title = '该提供方没有返回额度信息';
      return;
    }
    var pct = (w.remaining_percent == null || w.remaining_percent < 0) ? -1 : Math.round(w.remaining_percent);
    text.textContent = '额度 ' + (pct >= 0 ? pct + '%' : '—');
    if (pct >= 0 && pct <= 20) chip.classList.add('low');
    var lines = ['5 小时窗口剩余 ' + (pct >= 0 ? pct + '%' : '未知')];
    if (w.remains_ms) {
      lines.push('窗口 ' + fmtRemain(windowRemain(w)) + '后重置（' + fmtClock(w.end_ms) + '）');
    }
    if (u.weekly && u.weekly.present && u.weekly.remaining_percent >= 0) {
      lines.push('周窗口剩余 ' + Math.round(u.weekly.remaining_percent) + '%');
    }
    if (state.usageAt) lines.push('查询于 ' + new Date(state.usageAt).toLocaleTimeString());
    chip.title = lines.join('\n');
  }
  /// 设置页里按 provider 单独查一次（不只当前 provider）。
  function queryUsageFor(p, out) {
    out.textContent = '查询中…';
    return api('api/providers/' + encodeURIComponent(p.name) + '/usage').then(function (d) {
      var w = (d && d.window) || {};
      var parts = [];
      if (w.present && w.remaining_percent >= 0) parts.push('5 小时窗口剩余 ' + Math.round(w.remaining_percent) + '%');
      if (d && d.weekly && d.weekly.present && d.weekly.remaining_percent >= 0) {
        parts.push('周窗口剩余 ' + Math.round(d.weekly.remaining_percent) + '%');
      }
      out.textContent = parts.join(' · ') || '该 key 没有订阅额度';
    }, function (e) {
      out.textContent = '查询失败：' + ((e && e.message) || '未知错误');
    });
  }
  function renderModelMenu() {
    var dd = $('model-dropdown');
    clear(dd);
    var ps = (state.providers && state.providers.providers) || [];
    if (!ps.length) { dd.appendChild(el('div', 'dd-group', '无可用模型')); return; }
    ps.forEach(function (p) {
      dd.appendChild(el('div', 'dd-group', p.name + (p.has_key ? '' : ' · 未配置密钥')));
      (p.models || []).forEach(function (m) {
        var active = state.model && state.model.provider === p.name && state.model.model === m;
        var it = btn('dd-item' + (active ? ' active' : ''), m, function () {
          state.model = { provider: p.name, model: m };
          saveLS(); renderModelChip(); renderModelMenu(); closeDropdowns(); toast('已切换模型：' + m);
          loadUsage();
        });
        if (active) it.appendChild(el('span', 'check', '✓'));
        dd.appendChild(it);
      });
    });
  }
  /// 浏览器标签页 / 窗口标题：带上当前工作区，同时在开着的多个页面之间一眼区分。
  /// 工作区名放在最前面，标签页被截断时先保住最能区分的那一段。
  var APP_NAME = 'TEA AGENT';

  /* ---------- 标签页闪烁：后台跑完了要让人知道 ---------- */
  // A turn that finishes while the tab is in the background is invisible: the
  // answer is there, the status pill says nothing, and the user only finds out
  // when they happen to look at the tab again. A blinking title is the oldest
  // trick there is and the only one that needs no notification permission.
  var TAB_BLINK_MS = 1000;
  var tabBlinkTimer = null;
  var tabBlinkMarked = false;
  var tabBaseTitle = APP_NAME;

  function applyTitle() {
    document.title = tabBlinkMarked ? ('\u25cf ' + tabBaseTitle) : tabBaseTitle;
  }
  function startTabBlink() {
    if (tabBlinkTimer) return;
    tabBlinkTimer = setInterval(function () {
      tabBlinkMarked = !tabBlinkMarked;
      applyTitle();
    }, TAB_BLINK_MS);
  }
  function stopTabBlink() {
    if (!tabBlinkTimer) return;
    clearInterval(tabBlinkTimer);
    tabBlinkTimer = null;
    tabBlinkMarked = false;
    applyTitle();
  }
  /// Call it when something finished that the user asked for.
  function notifyFinished() {
    // Only while the page is not in front of the user: a blinking title under
    // the eyes is noise, not a hint.
    if (!document.hidden && document.hasFocus()) return;
    startTabBlink();
  }

  // A task that finished *elsewhere* - the task server picked it up while this
  // tab was in the background - has to reach the tab too, otherwise the work is
  // done and nobody knows.
  //
  // The queue lives in the task server (sched/task_server.py, an optional
  // companion), so the event stream comes from there and not from this server.
  // Without a task server there is nothing to hear: the connection simply
  // fails and the page carries on.
  var taskEventsSource = null;
  function taskServerUrl() {
    var v = (loadLS().task_server || '').trim();
    return v || DEFAULT_TASK_SERVER;
  }
  function subscribeTaskEvents() {
    if (taskEventsSource) return;
    var base = taskServerUrl();
    if (!base) return;
    try {
      taskEventsSource = new EventSource(base.replace(/\/+$/, '') + '/api/events');
    } catch (e) { return; }
    taskEventsSource.onmessage = function (ev) {
      var data = null;
      try { data = JSON.parse(ev.data); } catch (e) { return; }
      if (!data || !data.type) return;
      if (data.type === 'task_done' || data.type === 'task_failed' ||
          data.type === 'task_waiting_confirmation' || data.type === 'task_cancelled') {
        notifyFinished();
      }
    };
    taskEventsSource.onerror = function () {
      // No task server (or it restarted): close, wait, try again - slowly, since
      // the task server is optional and may simply not be running. The page
      // works fine without it; that is the whole point.
      if (taskEventsSource) { taskEventsSource.close(); taskEventsSource = null; }
      setTimeout(subscribeTaskEvents, 30000);
    };
  }

  function updateTitle() {
    var name = state.workspace ? state.workspace.name : '';
    tabBaseTitle = name ? (name + ' \u00b7 ' + APP_NAME) : APP_NAME;
    applyTitle();
  }
  /// 工作区累计量级能到 B（十亿），fmtTokens 只到 M，这里换一档。
  function fmtTokenBig(n) {
    n = num(n);
    if (n >= 1000000000) return (n / 1000000000).toFixed(2) + 'B';
    if (n >= 1000000) return (n / 1000000).toFixed(1) + 'M';
    if (n >= 1000) return (n / 1000).toFixed(1) + 'k';
    return String(Math.round(n));
  }
  /// 当前工作区的累计 token 用量。服务端从轨迹汇总（按文件 mtime+size 缓存），
  /// 所以每个会话（轮次）结束后调一次也只重读刚结束的那个会话文件。
  function loadWorkspaceTokens() {
    var w = state.workspace;
    if (!w) { state.wsTokens = null; renderWorkspaceTokens(); return Promise.resolve(); }
    var id = w.id;
    return api('api/workspaces/' + encodeURIComponent(id) + '/tokens').then(function (d) {
      if (!state.workspace || state.workspace.id !== id) return;   // 已经切走了：旧回答作废
      state.wsTokens = d;
      renderWorkspaceTokens();
    }, function () {});
  }
  function renderWorkspaceTokens() {
    var box = $('ws-tokens-block');
    if (!box) return;
    var d = state.wsTokens;
    var has = !!(d && state.workspace && d.workspace_id === state.workspace.id);
    box.classList.toggle('hidden', !state.workspace);
    var prompt = has ? num(d.prompt_tokens) : 0;
    var cached = has ? num(d.cached_tokens) : 0;
    $('ws-tokens-hit').textContent = has && prompt > 0
      ? (Math.round(cached / prompt * 1000) / 10).toFixed(1) + '%'
      : '—';
    $('ws-tokens-prompt').textContent = has ? fmtTokenBig(d.prompt_tokens) : '—';
    $('ws-tokens-cached').textContent = has ? fmtTokenBig(d.cached_tokens) : '—';
    $('ws-tokens-completion').textContent = has ? fmtTokenBig(d.completion_tokens) : '—';
    $('ws-tokens').title = has
      ? '当前工作区累计 token 用量（由轨迹汇总，每个会话结束后更新）\n' +
        '输入 ' + num(d.prompt_tokens).toLocaleString('en-US') + ' tokens（每次模型请求累加）\n' +
        '  其中命中缓存 ' + num(d.cached_tokens).toLocaleString('en-US') + ' tokens\n' +
        '输出 ' + num(d.completion_tokens).toLocaleString('en-US') + ' tokens\n' +
        '未命中缓存输入 ' + num(d.uncached_tokens).toLocaleString('en-US') + ' tokens\n' +
        '共 ' + num(d.turns) + ' 轮 / ' + num(d.sessions) + ' 个会话'
      : '当前工作区累计 token 用量';
  }
  function renderWorkspaceChip() {
    $('ws-chip-text').textContent = state.workspace ? state.workspace.name : '选择工作区';
    $('ws-chip').title = state.workspace
      ? (state.workspace.path + (state.workspace.writable === false && state.workspace.write_error
          ? '（只读：' + state.workspace.write_error + '）' : ''))
      : '';
    updateTitle();
    // 面包屑曾经只在 showView() 里刷新，于是启动时（工作区/会话还没加载）画出来的
    // 「无工作区 / 新会话」会一直留着。工作区变了就重画，和标签页标题同一个时机。
    renderCrumbs();
  }
  /// 工作区按「最近用过的在前」排。服务端已经这么给了，这里再排一次：这个
  /// 列表也可能刚从别处塞进来（刚添加的工作区、刚跑完的一轮）。
  function workspaceUsedFirst(a, b) {
    var ta = Date.parse((a && a.last_used_at) || '') || 0;
    var tb = Date.parse((b && b.last_used_at) || '') || 0;
    if (ta === tb) return 0;                              // 一样新：保持原来的顺序
    return tb - ta;                                      // 新的在前
  }
  function renderWorkspaceMenu() {
    var dd = $('ws-dropdown');
    clear(dd);
    var list = (state.workspaces || []).slice().sort(workspaceUsedFirst);
    list.forEach(function (w) {
      var active = state.workspace && state.workspace.id === w.id;
      // 「切换」和「删除」是两个并排的按钮：<button> 里再套 <button> 是非法 HTML，
      // 浏览器会把它拆开，点击也就串了（点删除会顺手切工作区）。
      var row = el('div', 'dd-row');
      var it = btn('dd-item' + (active ? ' active' : ''), w.name, function () {
        closeDropdowns();
        // 正在跟随一轮时切工作区：先离开（服务端照跑），别拦着人。
        if (!state.workspace || state.workspace.id !== w.id) selectWorkspace(w.id);
      });
      // 只读的工作区要标出来：路径在、能读，但会话文件写不进去。等到发消息
      // 失败才看到报错，用户只会以为「程序坏了」。
      var sub = w.exists === false ? '路径不存在'
              : (w.writable === false ? '只读' : (w.sessions || 0) + ' 会话');
      it.appendChild(el('span', 'sub', sub));
      // 运行数据不在项目里（在 tea home 里，因为项目写不进去）：说清楚它在哪儿，
      // 不然用户以为会话丢了。
      var tip = (w.writable === false && w.write_error) ? w.write_error : '';
      if (w.run_dir && w.path && w.run_dir.indexOf(w.path) !== 0) {
        tip += (tip ? '；' : '') + '运行数据在 ' + w.run_dir;
      }
      // 什么时候用过：列表按这个排，鼠标停上去也能看见。
      if (w.last_used_at) {
        tip += (tip ? '；' : '') + '上次使用 ' + fmtTime(w.last_used_at);
      }
      if (tip) it.title = tip;
      row.appendChild(it);
      var del = btn('dd-del', '✕', function (e) {
        e.stopPropagation();
        closeDropdowns();
        deleteWorkspaceDialog(w);
      });
      del.title = '删除工作区：' + w.name;
      del.setAttribute('aria-label', '删除工作区 ' + w.name);
      row.appendChild(del);
      dd.appendChild(row);
    });
    dd.appendChild(el('div', 'dd-sep'));
    dd.appendChild(btn('dd-item', '＋ 添加工作区…', function () {
      closeDropdowns();
      openAddWorkspace(false);   // 只是打开一个对话框，不影响正在跑的轮次
    }));
  }
  /* 删除工作区 = 只把它从索引（workspaces.json）里摘掉。项目目录和其中的
     .tea_agent_run（会话、记忆）都不动，之后重新添加同一路径即可继续用。
     真要删文件的是设置页的「销毁」，那是另一件事（连 tea home 一起清掉）。 */
  function deleteWorkspaceDialog(w) {
    var body = el('div');
    body.appendChild(el('div', 'desc', '从工作区列表中删除「' + w.name + '」？'));
    body.appendChild(fieldRow('路径', w.path || ''));
    body.appendChild(el('div', 'desc',
      '只删除登记信息：项目目录和其中的 .tea_agent_run（会话、记忆等）都不会被删除，' +
      '以后重新添加同一个路径就能接着用。'));
    confirmDialog('删除工作区', body, '删除', function () {
      closeDialog();
      removeWorkspace(w);
    });
  }
  function removeWorkspace(w) {
    var wasCurrent = !!(state.workspace && state.workspace.id === w.id);
    return api('api/workspaces/' + encodeURIComponent(w.id), { method: 'DELETE' }).then(function () {
      toast('已删除工作区：' + w.name);
      if (wasCurrent) {
        // 当前工作区没了：先离开正在跟随的轮次（服务端照跑），再把界面清空。
        if (state.streaming) detachStream();
        state.workspace = null; state.sessions = []; state.session = null;
        state.messages = []; state.live = null; state.streamError = null;
        state.draft = false;
        state.trajectory = []; state.lastTrajectoryId = null;
        state.stats = emptyStats(); state.liveTokens = 0; state.liveStartAt = 0;
        state.turnSteps = 0; state.turnStartAt = 0;
        state.wsTokens = null;
        clearQueue(); clearForkPoint(true);
        setTopicUrl(null); setTabSession(null);
        saveLS();
      }
      // 列表以服务端为准（顺序、路径是否存在、会话数都可能变了）。
      return api('api/workspaces').then(function (d) {
        state.workspaces = d.workspaces || [];
        state.indexPath = d.index_path || state.indexPath;
        renderWorkspaceMenu(); renderWorkspaceChip();
        if (!wasCurrent) return;
        renderSessions(); renderChat(); renderCrumbs(); renderWorkspaceTokens();
        var next = state.workspaces[0];
        if (next) return selectWorkspace(next.id, true);   // silent：不刷「已切换」的提示
        // 一个都不剩：回到「还没有工作区」的空态。
        renderSettings(); renderMetrics();
      }, function () {
        // 列表刷新失败：删除本身已经生效了（下拉里那条可能还留着，再点一次会
        // 提示「找不到」，不会误删别的东西）。
      });
    }, function (e) {
      toast('删除失败：' + ((e && e.message) ? e.message : '未知错误'));
    });
  }
  /* 会话索引：标题 + 相对时间 + 消息条数，当前会话高亮，行内改名/删除。
     排序在 loadSessions 里做（最新的在前），这里只负责渲染。 */
  // ---- 历史搜索（对话 + 轨迹）------------------------------------------------
  // 查的是「这个工作区里发生过什么」：会话标题、说过的话、跑过的命令
  // （命令的输出在轨迹里）。跟「文件」页那个搜索是两回事。
  function runSessionSearch() {
    if (!state.workspace) { toast('请先选择工作区'); return Promise.resolve(); }
    var input = $('session-search');
    var q = (input.value || '').trim();
    if (!q) { clearSessionSearch(); return Promise.resolve(); }
    var url = 'api/workspaces/' + encodeURIComponent(state.workspace.id) + '/sessions/search?q=' +
      encodeURIComponent(q);
    return api(url).then(function (d) {
      state.sessionSearch = {
        q: q, results: d.results || [], count: d.count || 0, truncated: !!d.truncated
      };
      renderSessions();
    }, function (e) { toast('搜索失败：' + e.message); });
  }
  function clearSessionSearch() {
    state.sessionSearch = null;
    var input = $('session-search');
    if (input) input.value = '';
    renderSessions();
  }
  function hitKindLabel(snip) {
    var kind = snip && snip.kind;
    if (kind === 'title') return '标题';
    if (kind === 'message') return '对话';
    if (kind === 'summary') return '摘要';
    if (kind === 'tool_call') return '工具调用';
    if (kind === 'trajectory') return '轨迹';
    return '命中';
  }
  // 把命中的词标出来：用 DOM 节点拼，不拼 HTML 字符串（片段是模型写的）。
  function markedSnippet(text, q) {
    var span = el('span');
    text = text == null ? '' : String(text);
    if (!q) { span.textContent = text; return span; }
    var lower = text.toLowerCase();
    var needle = q.toLowerCase();
    var pos = 0;
    while (pos < text.length) {
      var at = lower.indexOf(needle, pos);
      if (at < 0) {
        span.appendChild(document.createTextNode(text.slice(pos)));
        break;
      }
      if (at > pos) span.appendChild(document.createTextNode(text.slice(pos, at)));
      span.appendChild(el('b', null, text.slice(at, at + q.length)));
      pos = at + q.length;
    }
    return span;
  }
  function renderSessionSearchResults(box, s) {
    var head = el('div', 'sess-search-head');
    head.appendChild(el('span', null, '搜索「' + s.q + '」：' + s.count + ' 个会话'));
    head.appendChild(btn('sess-clear', '返回', clearSessionSearch));
    box.appendChild(head);
    if (s.truncated) {
      box.appendChild(el('div', 'sess-snip', '（会话太多，只显示了前面一部分）'));
    }
    if (!s.results.length) {
      box.appendChild(el('div', 'empty-note', '没有匹配的历史'));
      return;
    }
    s.results.forEach(function (hit) {
      var item = el('div', 'sess-item');
      var active = state.session && state.session.id === hit.session_id;
      var row = el('button', 'sess-row' + (active ? ' active' : ''));
      row.type = 'button';
      row.appendChild(el('span', 'sess-title', hit.title || hit.session_id));
      var meta = el('span', 'sess-meta');
      meta.appendChild(el('span', null, fmtRelTime(hit.updated_at || hit.created_at) || '—'));
      meta.appendChild(el('span', null, '·'));
      meta.appendChild(el('span', null, hit.hits + ' 处'));
      row.appendChild(meta);
      row.title = (hit.title || hit.session_id) + '\n' + hit.hits + ' 处命中';
      // 跳过去时落在哪一条：第一个带消息下标的命中。
      var jump = -1;
      (hit.snippets || []).forEach(function (snip) {
        if (jump < 0 && snip.index != null && num(snip.index) >= 0) jump = num(snip.index);
        var line = el('div', 'sess-snip');
        line.appendChild(el('span', null, '[' + hitKindLabel(snip) + '] '));
        line.appendChild(markedSnippet(snip.text || '', s.q));
        item.appendChild(line);
      });
      row.onclick = function () { openSession(hit.session_id, jump); };
      item.insertBefore(row, item.firstChild);
      box.appendChild(item);
    });
  }
  // 跳到会话里的某一条消息：消息本体没有 id（用户消息有 data-mid），
  // 所以落在它之前最近的一条用户消息上——那正是这一轮的开头。
  function scrollToMessage(index) {
    var box = $('messages');
    if (!box) return;
    var nodes = box.querySelectorAll('[data-mid]');
    if (!nodes.length) return;
    var target = null;
    for (var i = 0; i < nodes.length; i++) {
      // dataset.mid 是字符串：num() 只认 number，这里要自己 parseInt。
      var mid = parseInt(nodes[i].dataset.mid, 10);
      if (isNaN(mid)) continue;
      if (mid <= index) target = nodes[i];
    }
    if (!target) target = nodes[0];
    target.scrollIntoView({ block: 'center' });
    target.classList.add('hit');
    setTimeout(function () { target.classList.remove('hit'); }, 1700);
  }

  /// 一条会话行 + 悬浮的改名/删除。`isChild` = 子 agent 会话（挂在主题下，
  /// 标题去掉 "subagent: " 前缀）。返回 .sess-item 节点。
  function sessionItemNode(s, isChild) {
    var active = state.session && state.session.id === s.id;
    var item = el('div', 'sess-item' + (isChild ? ' sess-child' : '') + (active ? ' active' : ''));
    item.dataset.id = s.id;

    // 「进行中」只标在**你没在跟随**的会话上：正跟着的那一轮已经在屏幕上直播了，
    // 再挂一个标记只会让人以为有两处。
    var running = !!state.running[s.id] && !(active && state.streaming);
    var row = el('button', 'sess-row' + (active ? ' active' : ''));
    row.type = 'button';
    // 不再因为"这一页正在生成"就禁用整个列表：多主题并行时你要能随时看别的
    // 主题（服务端那一轮照跑，见 openSession 里的自动离开）。
    var shown = s.title || s.id;
    if (isChild && shown.indexOf('subagent: ') === 0) shown = shown.slice('subagent: '.length);
    row.appendChild(el('span', 'sess-title', shown));
    var meta = el('span', 'sess-meta');
    meta.appendChild(el('span', null, fmtRelTime(s.updated_at || s.created_at) || '—'));
    if (s.message_count != null) {
      meta.appendChild(el('span', null, '·'));
      meta.appendChild(el('span', null, s.message_count + ' 条'));
    }
    // 任务进度：侧栏一眼能看出哪个会话还没做完（3/7），不用点进去。
    if (s.todo_total > 0) {
      meta.appendChild(el('span', null, '·'));
      var chip = el('span', 'sess-todo' + (s.todo_done >= s.todo_total ? ' done' : ''),
        s.todo_done + '/' + s.todo_total);
      chip.title = '任务进度：' + s.todo_done + ' / ' + s.todo_total + ' 完成';
      meta.appendChild(chip);
    }
    // 服务端还在跑的那一轮：任何浏览器发起的都标出来，点一下才接上（不会自动
    // 把你从别的主题里拽走）。离开过的那一轮加一句"你已离开"。
    if (running) {
      meta.appendChild(el('span', 'sess-running',
        state.detached === s.id ? '· 进行中（你已离开）' : '· 进行中'));
    }
    row.appendChild(meta);
    row.title = (s.title || s.id) + '\n' + fmtTime(s.updated_at || s.created_at) +
      ' · ' + (s.message_count || 0) + ' 条消息\n' +
      (running ? '这一轮正在进行，点击接上直播' : '点击切换会话');
    row.onclick = function () {
      // 已经在这个会话上跟随直播：再点一下等于刷新，不打断。
      if (state.streaming && active) return;
      openSession(s.id);
    };
    item.appendChild(row);

    var tools = el('div', 'sess-tools');
    var ren = btn('sess-tool', '改名', function (e) {
      e.stopPropagation();
      if (!running) renameSessionDialog(s);
    });
    // 服务端会拒绝（409 turn_running）：worker 手里那份 Session 会把改名/删除
    // 覆盖掉。这里直接禁用，省掉一次"点了没反应"。
    ren.title = running ? '这一轮还在跑：结束或停止后再改名' : '重命名会话';
    ren.disabled = running;
    var del = btn('sess-tool danger', '删除', function (e) {
      e.stopPropagation();
      if (!running) deleteSessionDialog(s);
    });
    del.title = running ? '这一轮还在跑：结束或停止后再删除' : '删除会话';
    del.disabled = running;
    tools.appendChild(ren);
    tools.appendChild(del);
    item.appendChild(tools);
    return item;
  }

  /// 展开状态：key 见 `p:<父主题id>` / `r:<父主题id>|<run id>`。没记过就用
  /// auto（正在看的那个子会话那条路径默认展开）。
  function sessOpenValue(key, auto) {
    if (Object.prototype.hasOwnProperty.call(state.sessOpen, key)) return !!state.sessOpen[key];
    return !!auto;
  }

  /// 把一个主题的子 agent 会话按「次」分组：一次 toolkit_subagent 调用
  /// （subagent_run）一组，组内按 subagent_index 排。
  function subagentRuns(children) {
    var runs = [], byKey = {};
    children.forEach(function (c) {
      var key = c.subagent_run || '';
      var run = byKey[key];
      if (!run) {
        run = { key: key, items: [], created_at: c.created_at || '' };
        byKey[key] = run; runs.push(run);
      }
      run.items.push(c);
      if (c.created_at && (!run.created_at || c.created_at < run.created_at)) run.created_at = c.created_at;
    });
    runs.forEach(function (run) {
      run.items.sort(function (a, b) {
        var ai = num(a.subagent_index), bi = num(b.subagent_index);
        if (ai !== bi) return ai - bi;
        return String(a.created_at || '').localeCompare(String(b.created_at || ''));
      });
    });
    runs.sort(function (a, b) {
      if ((a.key === '') !== (b.key === '')) return a.key === '' ? 1 : -1;   // 没有 run id 的旧数据排最后
      return String(a.created_at).localeCompare(String(b.created_at));
    });
    return runs;
  }

  /// 会话树：主题 → 第 N 次 subagent → 子任务会话（点开看内容）。
  /// 子 agent 会话（有 subagent_parent）不铺在主题列表里，挂在派它出来的主题下。
  function renderSessions() {
    var box = $('session-list');
    clear(box);
    if (!state.workspace) { box.appendChild(el('div', 'empty-note', '请先选择工作区')); return; }
    // 搜索结果接管这个列表：位置不变，读起来还是「会话列表」。
    if (state.sessionSearch) { renderSessionSearchResults(box, state.sessionSearch); return; }
    if (!state.sessions.length) { box.appendChild(el('div', 'empty-note', '暂无会话，点击上方 ＋ 新建')); return; }
    var byId = {};
    state.sessions.forEach(function (s) { byId[s.id] = s; });
    var kids = {};
    state.sessions.forEach(function (s) {
      var p = s.subagent_parent;
      if (p && p !== s.id && byId[p]) (kids[p] = kids[p] || []).push(s);
    });
    state.sessions.forEach(function (s) {
      var p = s.subagent_parent;
      if (p && p !== s.id && byId[p]) return;      // 子任务：在父主题下面画
      var item = sessionItemNode(s, false);
      if (kids[s.id] && kids[s.id].length) appendSubagentTree(item, s, kids[s.id]);
      box.appendChild(item);
    });
  }

  /// 主题下面的子 agent 树：一级「子 agent N 次」，展开后每次一行，再展开是子任务会话。
  function appendSubagentTree(item, parent, children) {
    var runs = subagentRuns(children);
    var cur = state.session && state.session.subagent_parent === parent.id ? state.session : null;
    var pkey = 'p:' + parent.id;
    var openP = sessOpenValue(pkey, !!cur);
    var toggle = btn('sess-kids-toggle', '', function (e) {
      e.stopPropagation();
      state.sessOpen[pkey] = !openP;
      renderSessions();
    });
    toggle.appendChild(el('span', 'sess-expand-arrow', openP ? '▾' : '▸'));
    toggle.appendChild(el('span', 'sess-kids-text',
      '子 agent ' + runs.length + ' 次 · ' + children.length + ' 个'));
    toggle.title = (openP ? '收起' : '展开') + '这个主题的子 agent：' + runs.length + ' 次调用，' +
      children.length + ' 个子任务';
    item.appendChild(toggle);
    if (!openP) return;
    var wrap = el('div', 'sess-kids');
    runs.forEach(function (run, i) {
      var rkey = 'r:' + parent.id + '|' + run.key;
      var autoR = !!cur && (cur.subagent_run || '') === run.key;
      var openR = sessOpenValue(rkey, autoR);
      var head = btn('sess-run-head', '', function (e) {
        e.stopPropagation();
        state.sessOpen[rkey] = !openR;
        renderSessions();
      });
      head.appendChild(el('span', 'sess-expand-arrow', openR ? '▾' : '▸'));
      head.appendChild(el('span', 'sess-run-label', '第 ' + (i + 1) + ' 次 subagent'));
      head.appendChild(el('span', 'sess-run-count', run.items.length + ' 个子任务' +
        (run.created_at ? ' · ' + fmtRelTime(run.created_at) : '')));
      head.title = (openR ? '收起' : '展开') + '这一次 subagent 的子任务';
      wrap.appendChild(head);
      if (!openR) return;
      var sub = el('div', 'sess-run-list');
      run.items.forEach(function (c) { sub.appendChild(sessionItemNode(c, true)); });
      wrap.appendChild(sub);
    });
    item.appendChild(wrap);
  }
  // 删除/改名后统一走 loadSessions()：它重排列表并保持当前会话高亮。
  function deleteSessionDialog(s) {
    var body = el('div', 'desc', '删除会话「' + (s.title || s.id) + '」及其全部消息？此操作不可撤销。');
    confirmDialog('删除会话', body, '删除', function () {
      closeDialog();
      api('api/sessions/' + encodeURIComponent(s.id), { method: 'DELETE' }).then(function () {
        toast('已删除会话');
        if (state.session && state.session.id === s.id) {
          state.session = null;
          state.messages = [];
          state.live = null;
          state.stats = emptyStats();
          renderChat();
          renderMetrics();
        }
        return loadSessions().then(function () {
          if (!state.session && state.sessions.length) return openSession(state.sessions[0].id);
          renderChat();
        });
      }, function (e) { toast('删除失败：' + e.message); });
    });
  }
  function renameSessionDialog(s) {
    var body = el('div');
    var input = el('input', 'ta');
    input.type = 'text';
    input.value = s.title || '';
    body.appendChild(fieldInput('会话标题', input));
    confirmDialog('重命名会话', body, '保存', function () {
      var t = input.value.trim();
      if (!t) { toast('标题不能为空'); return; }
      closeDialog();
      api('api/sessions/' + encodeURIComponent(s.id), { method: 'PATCH', body: { title: t } })
        .then(function () {
          if (state.session && state.session.id === s.id) {
            state.session.title = t;
            renderCrumbs();
          }
          toast('已重命名');
          return loadSessions();
        },
          function (e) { toast('重命名失败：' + e.message); });
    });
    setTimeout(function () { input.focus(); input.select(); }, 0);
  }

  /* ---------- 6.5) 配置 provider.yaml ---------- */
  // 没有 provider.yaml 时，对话/文件/记忆/日志都用不了，终端和设置照常。
  // 这个对话框是**设置**里的配置入口：上传 provider.yaml，或只填一个 API key
  // 让服务端生成一份。上传成功后刷新页面（配置在服务端已热加载）。
  var setupGate = { open: false, busy: false, reset: false };

  function loadConfigStatus() {
    return api('api/config/status').then(function (st) { return st; }, function () { return null; });
  }

  function openSetupGate(status, opts) {
    // reset 模式：从设置页主动重置 provider。它复用同一个对话框（只填 key 的快捷
    // 通道 + 上传 + 粘贴），但**可以关闭**，而且先把风险摆在前面：现有
    // provider.yaml 会被覆盖，旧配置找不回来。
    var reset = !!(opts && opts.reset);
    setupGate.open = true;
    setupGate.reset = reset;
    var body = el('div', 'setup');
    body.appendChild(el('p', 'setup-lead', reset
      ? '重置 provider：下面这份配置会覆盖当前的 provider.yaml。'
      : '上传后即可开始对话，配置会立即生效（不用重启服务）。'));
    if (reset) {
      var warn = el('div', 'setup-warn');
      warn.appendChild(el('div', 'setup-warn-title', '⚠ 会覆盖现有配置，且无法撤销'));
      warn.appendChild(el('div', 'setup-warn-body',
        '当前 provider.yaml 里的 provider、模型和 API key 都会被替换掉。' +
        '新配置会先校验再落盘（不合法就拒绝写入，不会留下半个文件），' +
        '但一旦覆盖，旧的那份就没了——除非你另有备份。' +
        '想保留多个 provider，请直接编辑那个文件，而不是重置。'));
      body.appendChild(warn);
    }
    var pathRow = el('div', 'setup-path');
    pathRow.appendChild(el('span', 'k', reset ? '覆盖' : '保存到'));
    pathRow.appendChild(el('span', 'mono', (status && status.path) || '~/.tea_agent/provider.yaml'));
    body.appendChild(pathRow);

    // ---- 快捷通道：只填一个 API key ----
    // 完整 provider.yaml 有几行到几十行，在手机或没有编辑器的板子上手敲很痛苦。
    // 这里只问 key：服务端 /api/config/quickstart 生成一份配置（DeepSeek 默认模型
    // deepseek-flash，MiniMax 默认模型 MiniMax-M3.1-Flash，小米 MiMo 默认模型
    // mimo-v2.6-flash）并按上传同样的流程校验、落盘、热加载。
    var QUICK = {
      deepseek: {
        label: 'DeepSeek（deepseek-flash）',
        hint: '选择 DeepSeek，粘贴 key，回车即可。会生成一份只含该 provider 的 provider.yaml' +
              '（默认模型 deepseek-flash），之后随时可以手工修改。',
        placeholder: 'sk-…'
      },
      minimax: {
        label: 'MiniMax（MiniMax-M3.1-Flash）',
        hint: '选择 MiniMax，粘贴 M Plan 的 key（sk-cp-…），回车即可。会生成一份只含该 provider 的' +
              'provider.yaml（默认模型 MiniMax-M3.1-Flash，1M 上下文）。生成的配置**不查额度**：' +
              '批量部署时每台设备都去问额度，账号容易被风控；需要的话在生成的 yaml 里把' +
              'supports_usage 打开。',
        placeholder: 'sk-cp-…'
      },
      mimo: {
        label: '小米 MiMo（mimo-v2.6-flash）',
        hint: '选择小米 MiMo，粘贴 API key，回车即可。会生成一份只含该 provider 的 provider.yaml' +
              '（默认模型 mimo-v2.6-flash，1M 上下文）。key 的开头决定走哪个网关：sk-… 是按量付费' +
              '（api.xiaomimimo.com），tp-…/ttp-… 是 Token Plan 订阅（token-plan-cn.xiaomimimo.com），' +
              '两者不能混用。MiMo 没有能用 key 查的额度接口，生成的配置只给一个控制台链接。',
        placeholder: 'sk-… / tp-…'
      }
    };
    var quick = el('div', 'setup-quick');
    quick.appendChild(el('div', 'setup-quick-title', '快捷开始：只填 API key'));
    var quickHint = el('div', 'setup-quick-hint', QUICK.deepseek.hint);
    quickHint.id = 'setup-quick-hint';
    quick.appendChild(quickHint);
    var quickRow = el('div', 'setup-quick-row');
    var providerSel = document.createElement('select');
    providerSel.className = 'ta setup-provider';
    providerSel.id = 'setup-provider';
    var opt = document.createElement('option');
    opt.value = 'deepseek';
    opt.textContent = QUICK.deepseek.label;
    providerSel.appendChild(opt);
    var optMm = document.createElement('option');
    optMm.value = 'minimax';
    optMm.textContent = QUICK.minimax.label;
    providerSel.appendChild(optMm);
    var optMi = document.createElement('option');
    optMi.value = 'mimo';
    optMi.textContent = QUICK.mimo.label;
    providerSel.appendChild(optMi);
    quickRow.appendChild(providerSel);
    var keyInput = document.createElement('input');
    keyInput.type = 'password';
    keyInput.className = 'ta setup-key';
    keyInput.id = 'setup-key';
    keyInput.placeholder = QUICK.deepseek.placeholder;
    keyInput.autocomplete = 'off';
    keyInput.spellcheck = false;
    quickRow.appendChild(keyInput);
    var quickBtn = btn('btn primary setup-quick-btn', '用 key 创建配置', function () {
      quickApply();
    });
    quickBtn.id = 'setup-quick-apply';
    quickRow.appendChild(quickBtn);
    quick.appendChild(quickRow);
    body.appendChild(quick);
    // 换 provider 时提示文字和 key 的形状一起变：MiniMax 的 M Plan key 是 sk-cp-…，
    // 小米 MiMo 的按量付费 key 是 sk-…、Token Plan key 是 tp-…
    providerSel.onchange = function () {
      var q = QUICK[providerSel.value] || QUICK.deepseek;
      quickHint.textContent = q.hint;
      keyInput.placeholder = q.placeholder;
    };
    body.appendChild(el('div', 'setup-or', '—— 或者上传 / 粘贴完整配置 ——'));

    // 文件选择 + 拖放
    var drop = el('label', 'setup-drop');
    drop.setAttribute('for', 'setup-file');
    drop.appendChild(el('span', 'setup-drop-main', '点击选择或拖入 provider.yaml'));
    drop.appendChild(el('span', 'setup-drop-hint', 'YAML 文件，通常只有几十行'));
    var input = document.createElement('input');
    input.type = 'file'; input.id = 'setup-file';
    input.accept = '.yaml,.yml,text/yaml,text/plain';
    input.className = 'hidden';
    drop.appendChild(input);
    body.appendChild(drop);

    // 也可以直接粘贴
    var ta = document.createElement('textarea');
    ta.className = 'ta mono setup-paste'; ta.id = 'setup-yaml'; ta.rows = 8;
    ta.placeholder = '或者把 provider.yaml 的内容粘贴到这里…';
    body.appendChild(ta);

    var err = el('div', 'setup-error hidden'); err.id = 'setup-error';
    body.appendChild(err);

    function showError(msg) {
      err.textContent = msg; err.classList.remove('hidden');
    }
    function setBusy(b) {
      setupGate.busy = b;
      applyBtn.disabled = b;
      applyBtn.textContent = b ? '正在应用…' : '上传并应用';
      quickBtn.disabled = b;
      keyInput.disabled = b;
      providerSel.disabled = b;
      quickBtn.textContent = b ? '正在应用…' : '用 key 创建配置';
    }
    function apply(text) {
      if (setupGate.busy) return;
      if (!text || !String(text).trim()) { showError('请先选择文件或粘贴配置内容。'); return; }
      setBusy(true); err.classList.add('hidden');
      fetch(apiUrl('api/config'), {
        method: 'POST',
        headers: { 'Content-Type': 'text/yaml' },
        body: String(text)
      }).then(function (r) {
        return readJson(r);
      }).then(function () {
        // 配置已在服务端生效；刷新页面让界面按新配置重建。
        $('setup-ok').classList.remove('hidden');
        setTimeout(function () { location.reload(); }, 400);
      }, function (e) {
        setBusy(false);
        showError('上传失败：' + (e && e.message ? e.message : '未知错误'));
      });
    }

    /// 「重新检测」：让服务端**重新读一遍磁盘上的** provider.yaml。
    /// 设备上没有配置文件时，运维很可能先用终端把文件写好（或者从别处
    /// scp 过来）——这时光刷新网页没用：配置在服务端的内存里，刷新不会重读。
    function recheckConfig() {
      if (setupGate.busy) return;
      setBusy(true);
      api('api/config/reload', { method: 'POST' }).then(function () {
        // 读到了：配置已经在服务端生效，刷新页面让界面按新配置重建。
        $('setup-ok').classList.remove('hidden');
        $('setup-ok').textContent = '配置已生效，正在刷新…';
        setTimeout(function () { location.reload(); }, 400);
      }, function (e) {
        setBusy(false);
        showError('还是没有可用的 provider.yaml：' + (e && e.message ? e.message : '未知错误'));
      });
    }

    /// 只用一个 key 建配置：服务端写 provider.yaml → 热加载 → 这里刷新页面。
    function quickApply() {
      if (setupGate.busy) return;
      var key = String(keyInput.value || '').trim();
      if (!key) {
        showError('请先粘贴 API key（DeepSeek 形如 sk-…，MiniMax M Plan 形如 sk-cp-…，' +
                  '小米 MiMo 形如 sk-… 或 tp-…）');
        keyInput.focus();
        return;
      }
      setBusy(true);
      err.classList.add('hidden');
      api('api/config/quickstart', {
        method: 'POST',
        body: { provider: providerSel.value || 'deepseek', api_key: key }
      }).then(function (d) {
        $('setup-ok').classList.remove('hidden');
        // 用服务端回报的 provider/model，而不是这里写死的名字：换了快捷通道
        // 也不会显示成别的 provider。
        $('setup-ok').textContent = '已用 ' +
          ((d && d.provider) || (providerSel.value || 'deepseek')) + ' 创建配置（' +
          ((d && d.model) || '') + '），正在刷新…';
        setTimeout(function () { location.reload(); }, 400);
      }, function (e) {
        setBusy(false);
        showError('创建配置失败：' + (e && e.message ? e.message : '未知错误'));
      });
    }

    input.onchange = function () {
      var f = input.files && input.files[0];
      if (!f) return;
      var reader = new FileReader();
      reader.onload = function () {
        ta.value = String(reader.result || '');
        drop.classList.add('filled');
        drop.querySelector('.setup-drop-main').textContent = '已选择：' + f.name;
      };
      reader.readAsText(f);
    };
    ['dragenter', 'dragover'].forEach(function (ev) {
      drop.addEventListener(ev, function (e) { e.preventDefault(); drop.classList.add('over'); });
    });
    ['dragleave', 'drop'].forEach(function (ev) {
      drop.addEventListener(ev, function (e) { e.preventDefault(); drop.classList.remove('over'); });
    });
    drop.addEventListener('drop', function (e) {
      var f = e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0];
      if (!f) return;
      var reader = new FileReader();
      reader.onload = function () {
        ta.value = String(reader.result || '');
        drop.classList.add('filled');
        drop.querySelector('.setup-drop-main').textContent = '已选择：' + f.name;
      };
      reader.readAsText(f);
    });

    var applyBtn = btn('btn primary', '上传并应用', function () { apply(ta.value); });
    var ok = el('div', 'setup-ok hidden', '配置已应用，正在刷新…'); ok.id = 'setup-ok';
    body.appendChild(ok);

    var actions = [];
    if (reset) actions.push({ label: '取消', onClick: closeDialog });
    // 「重新检测」：让服务端重新读一遍磁盘上的 provider.yaml —— 设备上的文件
    // 可能是运维手写好或从别处拷过来的，这时候光刷新网页没用（配置在服务端
    // 的内存里）。
    actions.push({ label: '重新检测', onClick: recheckConfig });
    actions.push({ label: '上传并应用', primary: true, onClick: function () { apply(ta.value); } });
    openDialog(reset ? '重置 provider 配置' : '配置 provider.yaml', body, actions);
    // openDialog 会重建按钮，所以把禁用状态挂在真正的那个按钮上。
    var dialog = $('dialog');
    var buttons = dialog.querySelectorAll('.actions .btn');
    if (buttons.length >= 2) {
      applyBtn = buttons[buttons.length - 1];
      applyBtn.onclick = function () { apply(ta.value); };
    }
    keyInput.addEventListener('keydown', function (e) {
      if (e.key === 'Enter' && !e.isComposing) { e.preventDefault(); quickApply(); }
    });
    // 打开就把光标放在最省事的那条路上：粘贴 key、回车。
    setTimeout(function () { keyInput.focus(); }, 0);
  }

  /* ---------- 7) 数据加载 ---------- */
  /// `force` (manual click / recovery check) reports a failure immediately;
  /// the background poll tolerates one, so a single hiccup never turns the pill
  /// red while everything else keeps working.
  function loadHealth(force) {
    return api('api/health').then(function (h) {
      healthFailures = 0;
      state.health = h;
      markOnline();
      // 服务刚回来（刚才还是断的）：那一轮可能还在跑，接回去接着看
      if (healthWasDown) {
        healthWasDown = false;
        if (state.session && !state.streaming) maybeAttach(state.session.id);
      }
      return h;
    }, function (e) {
      healthFailures++;
      healthWasDown = true;
      if (force || healthFailures >= 2) markOffline(e);
      throw e;
    });
  }
  /// Manual re-check (status pill / banner button): show the waiting state, then
  /// report the outcome right away instead of after two poll failures.
  function recheckNow() {
    healthFailures = 0;
    markChecking();
    loadHealth(true).catch(function () {});
  }

  function loadProviders() {
    return api('api/providers').then(function (p) {
      state.providers = p;
      var saved = state.model;
      buildModels();
      if (saved && state.models.some(function (m) { return m.provider === saved.provider && m.model === saved.model; })) state.model = saved;
      renderModelChip(); renderModelMenu(); renderSettings(); renderMetrics();
      renderMic();
      renderTtsBtn();
      loadUsage();
      // Providers carry max_context_tokens, so the metrics strip can resolve the
      // context window here; without this it stays "模型未配置" until a stream or a
      // session switch happens to re-render it.
      // (dsh: metrics are re-rendered whenever the model catalogue changes.)
    }, function () {});
  }
  function loadTools() {
    return api('api/tools').then(function (t) { state.tools = t; renderSettings(); }, function () {});
  }
  // MCP 服务器的状态。单独一个接口：它要握手、要起进程，比普通的 GET 慢，
  // 不该拖慢设置页的其他内容。
  function loadMcp() {
    return api('api/mcp/servers').then(function (m) { state.mcp = m; renderMcp(); }, function () {});
  }
  function loadWorkspaces() {
    return api('api/workspaces').then(function (d) {
      state.workspaces = d.workspaces || [];
      state.indexPath = d.index_path || '';
      renderWorkspaceMenu();
      if (!state.workspaces.length) {
        clearForkPoint(true);
        state.workspace = null; state.sessions = []; state.session = null; state.messages = [];
        state.summaryUpto = 0;
        state.trajectory = []; state.lastTrajectoryId = null;
        state.wsTokens = null;
        clearQueue();
        renderWorkspaceChip(); renderSessions(); renderChat(); renderSettings(); renderWorkspaceTokens();
        // 配置模式下浮层归配置对话框：两个对话框会互相顶掉。工作区以后从
        // 侧栏的工作区菜单里加也一样。
        if (!state.setupMode) openAddWorkspace(true);
        return;
      }
      // 页面落在哪个主题？地址栏的 ?s= 说了算（刷新/收藏/贴给另一个浏览器都靠它），
      // 其次是这个标签页上次看的那个会话（sessionStorage），最后才是上次的工作区。
      //
      // 刻意**不**再"谁在跑就跳到谁"：多主题并行时，另开一个窗口/标签页想看点别的，
      // 一打开就被拽到别人正在跑的那个主题上，正是"多个浏览器本质是一个 session"
      // 的来源。正在跑的会话在侧栏标「进行中」，点一下才接上。
      var wanted = topicFromUrl();
      if (!wanted) wanted = tabSession();
      if (!wanted) wanted = loadLS().session_id || '';   // 旧版本留在 localStorage 里的
      return selectHomeTopic(wanted);
    });
  }

  /// 冷启动落点：先记下"服务器上谁在跑"（侧栏标记用），再按 wanted 找主题。
  /// wanted 失效（会话被删、来自另一台机器）时清掉地址，正常落回默认工作区。
  function selectHomeTopic(wanted) {
    var savedWs = loadLS().workspace_id;
    var home = function () {
      if (state.session && wanted && state.session.id === wanted) return Promise.resolve();
      var w = state.workspaces.filter(function (x) { return x.id === savedWs; })[0] || state.workspaces[0];
      return selectWorkspace(w.id, true);
    };
    var refresh = refreshRunning();
    if (!wanted) return refresh.then(home);
    return refresh.then(function () {
      return api('api/sessions/' + encodeURIComponent(wanted)).then(function (d) {
        var wid = d && d.workspace_id;
        var w = state.workspaces.filter(function (x) { return x.id === wid; })[0];
        if (!w || (d && d.session && d.session.id !== wanted)) {
          // 这个地址在本机打不开（工作区没登记 / 会话已被删）：别留着它，否则每次
          // 刷新都要先白试一次。
          setTopicUrl(null); setTabSession(null);
          return home();
        }
        return selectWorkspace(w.id, true).then(function () {
          if (state.session && state.session.id === wanted) return null;
          return openSession(wanted, { quiet: true });
        });
      }, function () {
        setTopicUrl(null); setTabSession(null);
        return null;
      }).then(home);
    });
  }

  /// 只拉工作区列表，**不动当前落在哪个主题**。
  ///
  /// 打开下拉框时用：别的机器上的轮次可能刚在这个工作区里跑过，排序要跟上。
  /// 不能用 loadWorkspaces()——它会顺手把页面重新落到某个主题上。
  function refreshWorkspaces() {
    return api('api/workspaces').then(function (d) {
      state.workspaces = d.workspaces || [];
      state.indexPath = d.index_path || '';
      renderWorkspaceMenu();
      return state.workspaces;
    }, function () { return state.workspaces; });
  }
  /// 服务端正在跑的轮次 → state.running（按 session id）。侧栏据此标「进行中」，
  /// 会话行的改名/删除也因此禁用：worker 手里那份 Session 会把改动覆盖掉。
  function refreshRunning() {
    return runningTurns().then(function (list) {
      var map = {};
      list.forEach(function (t) { if (t && t.session_id) map[t.session_id] = t; });
      state.running = map;
      renderSessions();
      return list;
    }, function () { return []; });
  }
  function selectWorkspace(id, silent) {
    var w = state.workspaces.filter(function (x) { return x.id === id; })[0];
    if (!w) return Promise.resolve();
    var changed = !state.workspace || state.workspace.id !== w.id;
    // 跟随中的轮次属于别的工作区：先离开（服务端照跑），别再拒绝这一下。
    if (changed && state.streaming) detachStream();
    state.workspace = w;
    if (changed) {
      clearForkPoint(true);
      state.draft = false;
      state.sessionEpoch++;                   // 上一个工作区的 openSession 结果作废
      state.session = null; state.messages = []; state.live = null; state.streamError = null;
      state.summaryUpto = 0;
      clearQueue();
      state.stats = emptyStats(); state.liveTokens = 0; state.liveStartAt = 0;
      state.turnSteps = 0; state.turnStartAt = 0;
      state.trajectory = []; state.lastTrajectoryId = null;
      state.wsTokens = null;
      state.files = { dir: '', entries: [], path: null, content: '', original: '', truncated: false, readOnly: false, preview: false, binary: false, size: 0, search: null };
      // 换工作区 = 换项目：上一个项目的搜索词没有意义，连框一起清掉。
      state.sessionSearch = null;
      var histInput = $('session-search');
      if (histInput) histInput.value = '';
      var searchInput = $('files-search-input');
      if (searchInput) searchInput.value = '';
      $('files-search-clear').classList.add('hidden');
    }
    renderWorkspaceChip(); renderChat(); renderMetrics(); renderWorkspaceTokens(); saveLS();
    loadWorkspaceTokens();
    refreshParallel();
    // 「切过去看」也是用过：列表按最近用过的排，得让服务端知道。
    // 失败了也不打紧——那只是列表的顺序。
    if (changed) {
      api('api/workspaces/' + encodeURIComponent(id) + '/touch', { method: 'POST' })
        .catch(function () {});
    }
    // 角色是工作区的：换工作区就要换角色（顶栏的徽标也跟着换）。
    if (changed) {
      state.roles.list = []; state.roles.current = ''; state.roles.currentExists = false;
      state.roles.selected = ''; state.roles.content = ''; state.roles.original = '';
      state.roles.touched = false;
      renderRoleChip(); renderRoleList(); renderRoleEditor();
      loadRoles();
    }
    return loadSessions().then(function () {
      if (state.view === 'files') loadTree(state.files.dir);
      if (state.view === 'memory') loadMemory();
      if (state.view === 'logs') loadLogs();
      if (state.view === 'settings') { renderSettings(); loadSystemPrompt(); loadAccess(); loadNightly(); loadRoles(); }
      if (!silent) toast('已切换工作区：' + w.name);
    });
  }
  function loadSessions() {
    if (!state.workspace) return Promise.resolve();
    return api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/sessions').then(function (d) {
      state.sessions = (d.sessions || []).slice().sort(function (a, b) {
        return String(b.updated_at || b.created_at || '').localeCompare(String(a.updated_at || a.created_at || ''));
      });
      if (state.session) {
        var still = state.sessions.filter(function (s) { return s.id === state.session.id; })[0];
        if (still) state.session = still;
      }
      renderSessions();
      refreshParallel();
      // 自动打开"最近更新的会话"是便利，但不能覆盖用户明确的草稿。
      if (!state.session && !state.draft && state.sessions.length) return openSession(state.sessions[0].id);
      if (!state.session) renderChat();
      return refreshRunning();       // 侧栏的「进行中」标记跟着列表一起刷新
    }, function () { renderSessions(); });
  }
  function openSession(sid, jumpTo) {
    if (!sid) return Promise.resolve();
    refreshParallel();
    // 正在跟随另一轮：先离开（服务端照跑），而不是拒绝点这一下。多主题并行时
    // "必须先按停止/离开才能看别的会话"是最别扭的地方，这里改成自动离开。
    if (state.streaming && (!state.session || state.session.id !== sid)) detachStream();
    // 主动点开会话 = 想重新跟上它：清掉「已离开」标记，下面的 maybeAttach 才会接回去。
    if (state.detached === sid) state.detached = null;
    clearForkPoint(true);
    var epoch = ++state.sessionEpoch;
    return api('api/sessions/' + encodeURIComponent(sid)).then(function (d) {
      // 更新的 openSession 已经开始：这次的结果已经过期，别去改 state。
      if (epoch !== state.sessionEpoch) return null;
      state.session = d.session || { id: sid };
      state.draft = false;
      state.messages = d.messages || [];
      state.summaryUpto = num(d.summary_upto);
      state.summaryBytes = num(d.summary_bytes);
      setTodoCarry(d.todo_carry || []);
      setTodos(d.todos || []);
      state.artifacts = d.artifacts || [];
      state.live = null; state.streamError = null;
      state.subagents = [];                 // 子 agent 是上一轮的事：换会话就别留着
      closeSubagent();
      renderSubagents();
      state.recovered = null;                       // 下面 maybeAttach 会带来真的那份
      state.stickBottom = true;                     // 打开会话默认落在最新一条
      clearQueue();
      renderCrumbs();
      state.stats = statsFor(sid);                 // 恢复该会话上一轮的指标
      state.turnSteps = num(state.stats.steps);
      state.turnStartAt = 0;
      state.liveTokens = 0; state.liveStartAt = 0;
      state.lastTrajectoryId = null;
      // 这个会话现在就是这个标签页的主题：地址栏与 sessionStorage 一起记住它。
      setTopicUrl(sid);
      setTabSession(sid);
      // 轨迹按需单独取：摘要用于折叠行，展开时再按 turn_id 拉完整记录。
      return loadTrajectories().then(function () {
        if (epoch !== state.sessionEpoch) return null;
        attachTrajectories();
        saveLS(); renderSessions(); renderChat(); renderMetrics(); scrollMaybe(true);
        // 从搜索结果跳进来的：落在命中的那一轮上，别让人自己找。
        if (jumpTo != null && jumpTo >= 0) scrollToMessage(jumpTo);
        // 这一轮可能还在服务端跑着（页面刚重新打开、或从别的标签页切回来）：接回去。
        return maybeAttach(sid);
      });
    }, function (e) { toast('加载会话失败：' + e.message); });
  }
  function newSessionDraft() {
    if (state.streaming) detachStream();      // 新会话不该被"先停止"挡住
    clearForkPoint(true);
    setTopicUrl(null); setTabSession(null);   // 草稿没有主题地址，发出第一条才生成会话
    state.draft = true;
    state.sessionEpoch++;                     // 在途的 openSession 结果作废，别把草稿顶掉

    state.session = null; state.messages = []; state.live = null; state.streamError = null;
    state.summaryUpto = 0;
    setTodos([]);
    state.artifacts = [];
    state.stickBottom = true;
    clearQueue();
    renderCrumbs();
    state.stats = emptyStats(); state.liveTokens = 0; state.liveStartAt = 0;
    state.turnSteps = 0; state.turnStartAt = 0;
    state.trajectory = []; state.lastTrajectoryId = null;
    saveLS(); renderSessions(); renderChat(); renderMetrics(); showView('chat'); $('input').focus();
  }
  /// Register a workspace and, on success, switch to it: adding a project and
  /// then staying on the old one looks like nothing happened.
  ///
  /// The promise says whether it worked (true/false), so the caller can close
  /// its dialog on success and keep it open - with the reason on screen - on
  /// failure. Before, the caller had no way to tell the two apart, and the
  /// add-workspace form simply stayed on the screen after the workspace was
  /// already registered.
  function addWorkspace(path, name, create, onError) {
    return api('api/workspaces', { method: 'POST', body: { path: path, name: name, create: !!create } })
      .then(function (entry) {
        toast('已添加工作区：' + (entry && entry.name ? entry.name : name));
        // 服务端在这里说出两件「以后才会出事」的事：工作区写不进去（沙箱、
        // 只读挂载），或者索引写不进去（重启后这条登记就没了）。别让它淹没
        // 在上面那条一闪而过的提示里。
        if (entry && entry.warning) toast(entry.warning, 9000);
        return loadWorkspaces().then(function () {
          if (entry && entry.id) return selectWorkspace(entry.id);
        }).then(function () { return true; });
      }, function (e) { onError(e); return false; });
  }

  /// "＋ 添加工作区…" opens the form with a directory browser drawn by the
  /// web UI itself. There is no native folder dialog: it would have to be
  /// drawn on the server's desktop (one extra process and one temp script per
  /// click) and is invisible when the UI is opened from another machine.
  function openAddWorkspace(isEmpty) { openAddWorkspaceForm(isEmpty); }

  function deriveWorkspaceName(path) {
    var p = String(path || '').replace(/[\\/]+$/, '');
    // 光是家目录本身（~ / $HOME / ${HOME}）时没有目录名可取：空着让服务端按它
    // 自己那台机器的家目录名来命名（不然工作区就叫「$HOME」了）。
    if (/^~$/.test(p) || /^\$\{HOME\}$/.test(p) || /^\$HOME$/.test(p) ||
        /^%USERPROFILE%$/i.test(p)) return '';
    return p.split(/[\\/]/).pop() || 'workspace';
  }

  /// 完整路径的判定：Windows 盘符（C:\…）、UNC 共享（\\server\…）、以 / 开头的 POSIX
  /// 路径，以及服务端会展开的 ~ / $HOME / ${HOME} / %USERPROFILE% 写法，都算；其余都是
  /// 相对路径，服务端会按自己的 cwd 解析，用户在浏览器里看不到那个
  /// cwd，所以这里先拦下来（服务端 /api/workspaces 也会再校验一次）。
  function looksAbsolutePath(p) {
    if (/^[A-Za-z]:[\\/]/.test(p) || /^\\\\/.test(p) || p.charAt(0) === '/') return true;
    // ~ 和 $HOME 由**服务端**展开成它自己那台机器的用户目录（不是浏览器这台的）。
    return /^~/.test(p) ||
           /^\$\{HOME\}/.test(p) ||
           /^\$HOME([\\/]|$)/.test(p) ||
           /^%USERPROFILE%([\\/]|$)/i.test(p);
  }

  function openAddWorkspaceForm(isEmpty) {
    // 两列：左边是目录浏览器（网页里画的，见 makeDirBrowser），右边是说明、
    // 路径/名称输入框和「取消 / 添加」。以前是单列，在带鱼屏上又高又瘦，
    // 两边空着还得多滚。窄屏退回一列（见 app.css 的 .ws-add 媒体查询）。
    var body = el('div', 'ws-add');
    var left = el('div', 'ws-add-left');
    var right = el('div', 'ws-add-right');
    body.appendChild(left);
    body.appendChild(right);

    right.appendChild(el('div', 'desc', (isEmpty
      ? '输入项目目录的完整路径（绝对路径），例如 C:\\Users\\me\\project 或 /home/me/project。'
      : '输入项目目录的完整路径（绝对路径），例如 C:\\Users\\me\\project 或 /home/me/project；目录不存在时会问你是否创建。')
      + '用 ~ 或 $HOME 开头也行（会展开成服务端那台机器的用户目录）。'
      + '左边的目录浏览器列的是服务端这台机器上的目录 —— 选出来的路径后端一定打得开。'));
    var pathInput = el('input', 'ta'), nameInput = el('input', 'ta');
    pathInput.type = 'text'; pathInput.placeholder = 'C:\\Users\\me\\project';
    pathInput.autocomplete = 'off'; pathInput.spellcheck = false;
    nameInput.type = 'text'; nameInput.placeholder = 'project';

    // 目录浏览器在左边，右边是它挑中的结果：真正登记工作区还要点「添加」——
    // 挑错了还能改。
    left.appendChild(makeDirBrowser(pathInput, function (picked) {
      pathInput.value = picked;
      errorNode.textContent = '';
      if (!nameInput.value.trim()) nameInput.value = deriveWorkspaceName(picked);
      pathInput.focus();
    }));

    right.appendChild(fieldInput('路径', pathInput));
    right.appendChild(fieldInput('名称（可选）', nameInput));

    // 提示写在表单里，不用 toast：toast 会自己消失，用户来不及对照自己敲的路径，
    // 而且对话框要一直开着，改一个字符就能重试。
    var errorNode = el('div', 'form-error');
    right.appendChild(errorNode);
    var showError = function (msg) {
      errorNode.textContent = msg;
      pathInput.focus(); pathInput.select();
    };
    pathInput.addEventListener('input', function () { errorNode.textContent = ''; });

    // openDialog 把「取消 / 添加」按钮条放进这个槽里，而不是对话框底部。
    right.appendChild(el('div', 'ws-add-actions'));

    confirmDialog('添加工作区', body, '添加', function () {
      var p = pathInput.value.trim();
      if (!p) { showError('请输入完整的项目目录路径'); return; }
      if (!looksAbsolutePath(p)) {
        showError('请写完整的目录路径（绝对路径），例如 C:\\Users\\me\\project 或 /home/me/project'
          + '（~ 或 $HOME 开头也可以）');
        return;
      }
      var nm = nameInput.value.trim() || deriveWorkspaceName(p);
      addWorkspace(p, nm, false, function (e) {
        var msg = (e && e.message) ? e.message : '未知错误';
        // 新项目目录是常见情况，不该卡死：问一句是否创建，而不是让用户去终端
        // 手动 mkdir 再回来。
        if (msg.indexOf('does not exist') >= 0) { openCreateWorkspaceDialog(p, nm); return; }
        showError('添加失败：' + msg);
      }).then(function (ok) {
        // 加上了就把对话框关掉。工作区已经建好，框还杵在屏幕上，用户会以为
        // 没生效，又点一次「添加」。
        if (ok) closeDialog();
      });
    });
    setTimeout(function () { pathInput.focus(); }, 0);
  }

  /// The directory browser of the add-workspace dialog, drawn by the web UI.
  ///
  /// It lists the **server's** directories (GET /api/dirs), so every path it
  /// offers is one the agent can open. A path the browser hands back belongs
  /// to the browser's machine - and on WSL2 the two are not even the same
  /// filesystem (the browser says C:\\Users\\me, the backend needs
  /// /mnt/c/Users/me), which is why the list comes from the server and not
  /// from the browser.
  ///
  /// The path field drives it: type a full path and the panel shows that
  /// directory; click a sub-directory to walk into it; "用这个目录" copies the
  /// directory being shown into the path field. Nothing is registered until
  /// the user presses 添加.
  function makeDirBrowser(pathInput, onChoose) {
    var node = el('div', 'ws-browse');
    var cur = { path: '', parent: '' };
    var seq = 0;
    var timer = null;

    var head = el('div', 'ws-browse-head');
    var curLabel = el('span', 'ws-browse-cur mono', '');
    var upBtn = btn('btn', '上一级', function () { load(cur.parent); });
    var homeBtn = btn('btn', '家目录', function () { load(''); });
    head.appendChild(curLabel);
    head.appendChild(upBtn);
    head.appendChild(homeBtn);
    var list = el('div', 'ws-browse-list');
    var useBtn = btn('btn ws-browse-use', '用这个目录', function () {
      // The panel may still be loading: there is nothing to choose yet.
      if (cur.path) onChoose(cur.path);
    });
    node.appendChild(head);
    node.appendChild(list);
    node.appendChild(useBtn);

    function load(p) {
      var mine = ++seq;
      var q = p ? ('?path=' + encodeURIComponent(p)) : '';
      api('api/dirs' + q).then(function (d) {
        if (mine !== seq) return;   // a slower earlier answer must not win
        cur.path = d.path || '';
        cur.parent = d.parent || '';
        curLabel.textContent = cur.path;
        upBtn.disabled = !cur.parent;
        clear(list);
        var dirs = d.dirs || [];
        dirs.forEach(function (e) {
          var row = btn('ws-browse-item', e.name, function () { load(e.path); });
          row.title = e.path;
          list.appendChild(row);
        });
        if (!dirs.length) list.appendChild(el('div', 'ws-browse-empty', '（没有子目录）'));
        if (d.truncated) list.appendChild(el('div', 'ws-browse-empty', '（子目录太多，只列了一部分）'));
      }, function (e) {
        if (mine !== seq) return;
        clear(list);
        list.appendChild(el('div', 'ws-browse-empty', '读不到目录：' + e.message));
      });
    }

    // Typing a path moves the browser there, so the panel and the field
    // never disagree about which directory is on screen.
    pathInput.addEventListener('input', function () {
      if (timer) clearTimeout(timer);
      timer = setTimeout(function () {
        var v = pathInput.value.trim();
        load(looksAbsolutePath(v) ? v : '');
      }, 300);
    });

    load('');
    return node;
  }

  function openCreateWorkspaceDialog(path, name) {
    var body = el('div');
    body.appendChild(el('div', 'desc', '这个目录还不存在，是否创建后作为工作区？'));
    body.appendChild(fieldRow('将创建', path));
    var errorNode = el('div', 'form-error');
    body.appendChild(errorNode);
    confirmDialog('目录不存在', body, '创建并添加', function () {
      // 成功才关对话框：建不出来的时候它留在屏幕上，用户能看见原因再试一次。
      addWorkspace(path, name, true, function (e) {
        errorNode.textContent = '创建失败：' + ((e && e.message) ? e.message : '未知错误');
      }).then(function (ok) { if (ok) closeDialog(); });
    });
  }
  /// A read-only field row: a label and the value in monospace.
  function fieldRow(label, value) {
    var row = el('div', 'field');
    row.appendChild(el('label', null, label));
    row.appendChild(el('span', 'mono', value || ''));
    return row;
  }
  /// A field row that holds an input.
  function fieldInput(label, input) {
    var row = el('div', 'field');
    row.appendChild(el('label', null, label));
    row.appendChild(input);
    return row;
  }
  /// A dialog with a cancel button and one primary action.
  function confirmDialog(title, body, okLabel, onOk) {
    openDialog(title, body, [
      { label: '取消', onClick: closeDialog },
      { label: okLabel, primary: true, onClick: onOk }
    ]);
  }
  function openDialog(title, bodyNode, actions) {
    var d = $('dialog');
    clear(d);
    d.appendChild(el('h3', null, title));
    d.appendChild(bodyNode);
    var bar = el('div', 'actions');
    (actions || []).forEach(function (a) { bar.appendChild(btn('btn' + (a.primary ? ' primary' : ''), a.label, a.onClick)); });
    // 表单可以把按钮条收进自己的栏里（两列的添加工作区表单）；其余对话框放底部。
    var slot = bodyNode && bodyNode.querySelector ? bodyNode.querySelector('.ws-add-actions') : null;
    (slot || d).appendChild(bar);
    $('overlay').classList.remove('hidden');
  }
  function closeDialog() {
    $('overlay').classList.add('hidden');
    clear($('dialog'));
    setupGate.open = false;
  }

  /* ---------- 8) 视图切换 ---------- */
  function showView(name) {
    // 没有 provider.yaml 时，用不了的页签点不动（置灰，见 renderNavState）。
    if (state.setupMode && viewNeedsModel(name)) {
      toast('还没有 provider.yaml：先在「设置」里配置');
      showView('settings');
      return;
    }
    state.view = name;
    hideTurnTip();
    closeImageViewer();
    saveLS();
    VIEWS.forEach(function (v) { $('view-' + v).classList.toggle('hidden', v !== name); });
    Array.prototype.forEach.call(document.querySelectorAll('.nav-row[data-view]'), function (b) { b.classList.toggle('active', b.dataset.view === name); });
    // 收在「更多」里的页签被选中时，给「更多」自己一个 active 标记（组默认不展开）。
    var moreToggle = $('nav-more-toggle');
    if (moreToggle) {
      moreToggle.classList.toggle('active', VIEWS_UNDER_MORE.indexOf(name) >= 0);
    }
    renderCrumbs();
    // 热区只在对话页出现：切走时藏起来（数据留着，回来立刻就有）。
    parallelOnView(name);
    if (name === 'chat') { scrollMaybe(); scheduleTurnSpy(); setTimeout(autoGrow, 0); }
    if (name === 'files') loadTree(state.files.dir);
    if (name === 'shell') {
      shellLoadCapability().then(function () { shellEnsureSession(); });
      setTimeout(shellFocus, 0);
    }
    if (name === 'memory') loadMemory();
    if (name === 'logs') loadLogs();
    if (name === 'settings') { renderSettings(); loadSystemPrompt(); loadAccess(); loadNightly(); loadMcp(); loadRoles(); }
    // 手机上侧栏是抽屉：选完就收起来，别挡住刚打开的那页。
    if (isNarrow() && !state.sidebarHidden) {
      state.sidebarHidden = true;
      applySidebar();
      saveLS();
    }
  }
  /* ---------- 侧边栏收起 / 展开 ---------- */
  // 窄屏的判定：跟 CSS 的 @media (max-width:720px) 保持一致。
  function isNarrow() { return window.innerWidth <= 720; }
  // 窄屏或专心读回答时，左侧 260px 一直是白占的。收起后由顶栏左侧的同一个图标
  // 展开回来（Ctrl/Cmd+B 也可以），状态记在 localStorage 里，下次打开保持原样。
  function applySidebar() {
    var hidden = !!state.sidebarHidden;
    $('app').classList.toggle('side-collapsed', hidden);
    // 窄屏（手机）：侧栏是抽屉。开着的时候多一个 side-open，CSS 把它滑进来；
    // 宽屏上这个类没有任何作用（媒体查询之外不读它）。
    $('app').classList.toggle('side-open', !hidden && isNarrow());
    $('sidebar-show').classList.toggle('hidden', !hidden);
    $('sidebar-hide').setAttribute('aria-expanded', hidden ? 'false' : 'true');
    $('sidebar-show').setAttribute('aria-expanded', hidden ? 'true' : 'false');
    fitCrumbPath();      // 侧栏收起/展开：顶栏的可用宽度变了，路径要重裁
    // 对话列也跟着变宽（780 -> 1040）：热区锚在它的右缘上，要重算。
    parallelPlaceSoon();
  }
  function toggleSidebar(force) {
    state.sidebarHidden = typeof force === 'boolean' ? force : !state.sidebarHidden;
    applySidebar();
    saveLS();
    // 正文栏宽度变了：滚动位置和输入框高度都要按新宽度重算一次。
    scrollMaybe();
    scheduleTurnSpy();
    autoGrow();
  }

  function renderCrumbs() {
    updateExportButton();
    var ws = workspaceCrumb();
    if (state.view === 'chat') {
      var title = state.session ? (state.session.title || state.session.id) : '新会话';
      setCrumbs([ws, { label: title, title: title }]);
    } else {
      setCrumbs([ws, { label: VIEW_LABEL[state.view] || state.view }]);
    }
  }

  /* ---------- 9) 文件视图 ---------- */
  /// 从 Content-Disposition 里取文件名：优先 RFC 5987 的 filename*（UTF-8），
  /// 退回普通的 filename，都没有就用兜底名。
  function dispositionFilename(header, fallback) {
    var m = /filename\*=UTF-8''([^;]+)/i.exec(header || '');
    if (m && m[1]) { try { return decodeURIComponent(m[1]); } catch (e) { /* 用下一个 */ } }
    m = /filename="?([^";]+)"?/i.exec(header || '');
    if (m && m[1]) return m[1];
    return fallback;
  }

  /// 下载**这台设备上、这个工作区**的 `.tea_agent_run`（会话 / 轨迹 / 日志 / 记忆 /
  /// ），服务端打成 zip 传回来。用 fetch + blob 而不是直接跳转：出错时能
  /// 说清原因，而不是让浏览器把一个 JSON 错误体当文件存下来。
  function downloadRunArchive() {
    if (!state.workspace) { toast('请先选择工作区'); return; }
    var b = $('files-download');
    var label = b.textContent;
    var restore = function () { b.disabled = false; b.textContent = label; };
    b.disabled = true; b.textContent = '打包中…';
    fetch(apiUrl('api/workspaces/' + encodeURIComponent(state.workspace.id) +
      '/archive?path=' + encodeURIComponent('.tea_agent_run'))).then(function (r) {
      if (!r.ok) return throwError(r, 200);
      var head = {
        name: dispositionFilename(r.headers.get('Content-Disposition'), 'tea_agent_run.zip'),
        entries: r.headers.get('X-Archive-Entries'),
        skipped: r.headers.get('X-Archive-Skipped')
      };
      return r.blob().then(function (blob) { return { blob: blob, head: head }; });
    }).then(function (d) {
      var objUrl = URL.createObjectURL(d.blob);
      var a = document.createElement('a');
      a.href = objUrl; a.download = d.head.name;
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { URL.revokeObjectURL(objUrl); a.remove(); }, 4000);
      toast('已下载 ' + d.head.name + '（' + fmtBytes(d.blob.size) +
        (d.head.entries ? '，' + d.head.entries + ' 个条目' : '') +
        (d.head.skipped && d.head.skipped !== '0' ? '，跳过 ' + d.head.skipped + ' 个' : '') + '）');
    }, function (e) {
      toast('下载失败：' + (e && e.message ? e.message : String(e)));
    }).then(restore, restore);
  }

  /// 下载这个工作区的「工作区包」：全部主题（会话）+ 每轮的轨迹 + 贴过的图片 +
  /// 记忆，打成一个 zip。拿到另一台设备上导入，那边的会话列表就多出
  /// 这些主题，而且 topic id 不变（主题链接还是原来那个）。
  function downloadWorkspaceBundle() {
    if (!state.workspace) { toast('请先选择工作区'); return; }
    var b = $('bundle-download');
    var label = b.textContent;
    var restore = function () { b.disabled = false; b.textContent = label; };
    b.disabled = true; b.textContent = '打包中…';
    fetch(apiUrl('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/bundle'))
      .then(function (r) { return r.ok ? r : httpError(r); })
      .then(function (r) { return saveBlobResponse(r, 'workspace-bundle.zip'); })
      .then(function (d) {
        toast('已导出 ' + d.head.name + '（' + fmtBytes(d.blob.size) +
          (d.head.sessions ? '，' + d.head.sessions + ' 个主题' : '') + '）');
      }, function (e) {
        toast('导出失败：' + (e && e.message ? e.message : String(e)));
      }).then(restore, restore);
  }

  /// 导入一个工作区包（另一台设备导出的 zip）。
  ///
  /// 服务端的规矩是「本地说了算」：本地已有的主题不会被覆盖，报告里说清搬过来
  /// 几个、留下几个。所以导入同一个包两次，第二次什么也不会变。
  function importWorkspaceBundle(file) {
    if (!file || !state.workspace) return;
    var wsid = state.workspace.id;
    toast('正在导入 ' + file.name + '…');
    var reader = new FileReader();
    reader.onload = function () {
      fetch(apiUrl('api/workspaces/' + encodeURIComponent(wsid) + '/bundle/import'), {
        method: 'POST',
        headers: { 'Content-Type': 'application/zip' },
        body: reader.result
      }).then(function (r) {
        return readJson(r);
      }).then(function (d) {
        var msg = '导入完成：搬过来 ' + (d.sessions || 0) + ' 个主题';
        if (d.trajectories) msg += '、' + d.trajectories + ' 条轨迹';
        if (d.images) msg += '、' + d.images + ' 张图片';
        if (d.notes) msg += '、' + d.notes + ' 条记忆';
        if (d.sessions_conflict || d.notes_conflict) {
          msg += '；保留本地 ' + (d.sessions_conflict || 0) + ' 个主题、' +
            (d.notes_conflict || 0) + ' 条记忆';
        }
        toast(msg, 4000);
        return loadSessions();
      }, function (e) {
        toast('导入失败：' + (e && e.message ? e.message : String(e)));
      });
    };
    reader.readAsArrayBuffer(file);
  }

  /// 把一段 fetch 响应存成文件（导出的 HTML、归档 zip 都走这里）。用 blob 而不是让
  /// 浏览器直接打开 URL：服务端报错时能就地说明原因，而不是存下一个 JSON 错误体。
  function saveBlobResponse(r, fallbackName) {
    var head = {
      name: dispositionFilename(r.headers.get('Content-Disposition'), fallbackName),
      entries: r.headers.get('X-Archive-Entries'),
      skipped: r.headers.get('X-Archive-Skipped'),
      sessions: r.headers.get('X-Bundle-Sessions')
    };
    return r.blob().then(function (blob) {
      var objUrl = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = objUrl; a.download = head.name;
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { URL.revokeObjectURL(objUrl); a.remove(); }, 4000);
      return { blob: blob, head: head };
    });
  }
  function httpError(r) {
    return throwError(r, 200);
  }

  /* ---------- 导出 / 导入会话（单文件 HTML） ---------- */
  // 导出的 HTML 自带 CSS 与图片（data: URL），拷到任何机器上双击即可离线阅读；
  // 同一个文件里还带着这段会话的 JSON，所以可以导入回来（甚至导入到另一个工作区）。
  function updateExportButton() {
    var wrap = $('session-export-wrap');
    var b = $('session-export');
    var has = !!state.session;
    if (wrap) wrap.classList.toggle('hidden', !has);
    if (b) {
      b.classList.toggle('hidden', !has);
      b.disabled = !has || !state.workspace;
      b.title = has
        ? '下载「' + (state.session.title || state.session.id) + '」：当前会话 / 完整会话 / 主题 / 完整主题（HTML）'
        : '下载当前会话';
    }
    // 没有会话的时候菜单里没有东西可下：收起来。
    if (!has) {
      var dd = $('session-export-menu');
      if (dd) dd.classList.add('hidden');
    }
    var link = $('session-link');
    if (link) {
      link.classList.toggle('hidden', !state.session);
      link.disabled = !state.session;
      link.title = state.session
        ? '复制主题链接（?s=…）：「' + (state.session.title || state.session.id) +
          '」可以在另一个浏览器/标签页打开同一个会话'
        : '复制主题链接';
    }
  }

  /// 主题链接：地址栏本来就跟着当前会话走（openSession → setTopicUrl），所以直接
  /// 取 location.href。贴到另一个浏览器打开，落在同一个会话上，两边看同一份输出。
  function copyTopicLink() {
    if (!state.session) { toast('请先打开一个会话'); return; }
    setTopicUrl(state.session.id);
    var url = window.location.href;
    var fallback = function () {
      var ta = document.createElement('textarea');
      ta.value = url;
      ta.style.position = 'fixed';
      ta.style.opacity = '0';
      document.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
      document.body.removeChild(ta);
      if (ok) toast('已复制主题链接：' + url);
      else window.prompt('复制这个主题的链接：', url);
    };
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(url).then(function () {
        toast('已复制主题链接：' + url);
      }, fallback);
    } else {
      fallback();
    }
  }
  /// 右侧索引当前停在第几条（一问一答算一条）。索引只有一轮时会被藏起来，
  /// 这时就是最新的一条 —— 「当前会话」指的就是它。
  function currentTurnOrdinal() {
    var turns = turnList();
    if (!turns.length) return 0;
    var rail = $('turn-index');
    var active = 0;
    if (rail && !rail.classList.contains('hidden')) {
      active = parseInt(rail.getAttribute('data-active') || '0', 10) || 0;
    }
    if (active < 1 || active > turns.length) active = turns.length;
    return active;
  }

  /// 下载菜单的四项。
  ///
  /// 「会话」是一问一答（右侧索引里的那一条），「主题」是整个会话（地址栏 ?s=
  /// 指向的那个）。简版只留用户输入与最终回答；完整版再加上思考过程与工具
  /// 调用（只记参数与成功与否，不带输出 —— 输出动辄几百 KB，导出是用来读的）。
  var EXPORT_ITEMS = [
    { scope: 'turn', detail: 'brief', title: '下载当前会话',
      hint: '用户输入 + 最终回答' },
    { scope: 'turn', detail: 'full', title: '下载当前完整会话',
      hint: '用户输入 + 思考过程 + 工具调用 + 最终回答' },
    { scope: 'topic', detail: 'brief', title: '下载主题',
      hint: '所有会话：用户输入 + 最终回答' },
    { scope: 'topic', detail: 'full', title: '下载完整主题',
      hint: '所有会话：用户输入 + 思考过程 + 工具调用 + 最终回答' }
  ];

  function renderExportMenu() {
    var dd = $('session-export-menu');
    if (!dd) return;
    clear(dd);
    var n = currentTurnOrdinal();
    var total = turnList().length;
    EXPORT_ITEMS.forEach(function (it) {
      var b = btn('dd-item stack', '', function () {
        closeDropdowns();
        downloadExport(it);
      });
      b.appendChild(el('span', 'dd-title', it.title));
      var hint = it.hint;
      if (it.scope === 'turn') {
        hint = n ? ('第 ' + n + ' 条（共 ' + total + ' 条）· ' + hint)
                 : '本主题还没有问答';
        if (!n) b.disabled = true;
      }
      b.appendChild(el('span', 'dd-hint', hint));
      dd.appendChild(b);
    });
  }

  /// 下载一个 HTML 文件。服务端按 scope/detail/turn 渲染：当前会话或整个主题，
  /// 简版（提问 + 最终回答）或完整版（再加思考过程与工具调用）。
  function downloadExport(item) {
    if (!state.session || !state.workspace) { toast('请先打开一个会话'); return; }
    var b = $('session-export');
    if (b) b.disabled = true;
    var q = '?scope=' + item.scope + '&detail=' + item.detail;
    if (item.scope === 'turn') q += '&turn=' + currentTurnOrdinal();
    fetch(apiUrl('api/sessions/' + encodeURIComponent(state.session.id) + '/export' + q))
      .then(function (r) { return r.ok ? r : httpError(r); })
      .then(function (r) { return saveBlobResponse(r, 'tea_agent-session.html'); })
      .then(function (d) {
        toast('已下载 ' + d.head.name + '（' + fmtBytes(d.blob.size) + '）');
      }, function (e) {
        toast('下载失败：' + (e && e.message ? e.message : String(e)));
      }).then(function () { if (b) b.disabled = false; });
  }
  function importSessionFile(file) {
    if (!file || !state.workspace) return;
    var wsid = state.workspace.id;
    toast('正在导入 ' + file.name + '…');
    var reader = new FileReader();
    reader.onload = function () {
      fetch(apiUrl('api/workspaces/' + encodeURIComponent(wsid) + '/sessions/import'), {
        method: 'POST',
        headers: { 'Content-Type': 'text/html; charset=utf-8' },
        body: String(reader.result || '')
      }).then(function (r) {
        return readJson(r);
      }).then(function (d) {
        toast('已导入 ' + (d && d.messages ? d.messages : '') + ' 条消息');
        return loadSessions().then(function () {
          if (d && d.session && d.session.id) return openSession(d.session.id);
        });
      }, function (e) { toast('导入失败：' + (e && e.message ? e.message : String(e))); });
    };
    reader.readAsText(file);
  }

  // ---- 工作区搜索 -----------------------------------------------------------
  // 完全字符串匹配：查询串按原样逐字节比较（服务端不做正则/模糊匹配）。
  // 「完全匹配」勾上以后，路径要整串相等、内容要整行相等。
  function runFileSearch() {
    if (!state.workspace) { toast('请先选择工作区'); return Promise.resolve(); }
    var input = $('files-search-input');
    var q = (input.value || '').trim();
    if (!q) { clearFileSearch(); return Promise.resolve(); }
    var scope = $('files-search-scope').value || 'both';
    var exact = $('files-search-exact').checked ? '1' : '0';
    var url = 'api/workspaces/' + encodeURIComponent(state.workspace.id) + '/search?q=' +
      encodeURIComponent(q) + '&scope=' + encodeURIComponent(scope) + '&exact=' + exact;
    return api(url).then(function (d) {
      state.files.search = {
        q: q, scope: scope, exact: exact,
        results: d.results || [], count: d.count || 0,
        truncated: !!d.truncated, files_skipped: !!d.files_skipped
      };
      renderFiles();
    }, function (e) { toast('搜索失败：' + e.message); });
  }
  function clearFileSearch() {
    state.files.search = null;
    var input = $('files-search-input');
    if (input) input.value = '';
    $('files-search-clear').classList.add('hidden');
    renderFiles();
  }
  function renderSearchResults(list, s) {
    $('files-search-clear').classList.remove('hidden');
    if (!s.results.length) {
      list.appendChild(el('div', 'empty-note', '没有匹配的文件'));
      return;
    }
    s.results.forEach(function (r) {
      var wrap = el('div', 'search-hit');
      var b = el('button', 'file-row' + (state.files.path === r.path ? ' active' : ''));
      b.type = 'button';
      b.innerHTML = '<span class="ico2">' + (r.type === 'dir' ? '▸' : '·') + '</span>' +
        '<span class="nm"></span><span class="sz"></span>';
      b.querySelector('.nm').textContent = r.path;
      b.querySelector('.sz').textContent = r.name_hit ? '文件名' : (r.hits + ' 处');
      b.title = r.path + (r.hits ? '（命中 ' + r.hits + ' 处）' : '');
      b.onclick = function () {
        if (r.type === 'dir') loadTree(r.path);
        else openFile(r.path);
      };
      wrap.appendChild(b);
      var lines = r.lines || [];
      var samples = r.samples || [];
      samples.forEach(function (text, i) {
        wrap.appendChild(el('div', 'snip', (lines[i] || 0) + ': ' + text));
      });
      list.appendChild(wrap);
    });
  }

  function loadTree(dir) {
    if (!state.workspace) return Promise.resolve();
    state.files.dir = dir || '';
    // 换目录 = 离开搜索结果：搜索框和结果一起清掉，列表回到目录视图。
    state.files.search = null;
    var input = $('files-search-input');
    if (input) input.value = '';
    $('files-search-clear').classList.add('hidden');
    return api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/tree?path=' + encodeURIComponent(state.files.dir))
      .then(function (d) { state.files.entries = d.entries || []; renderFiles(); },
        function (e) { toast('读取目录失败：' + e.message); });
  }
  function renderFiles() {
    var f = state.files;
    var c = $('files-crumbs');
    clear(c);
    var parts = f.dir ? f.dir.split('/') : [];
    c.appendChild(btn('crumb', state.workspace ? state.workspace.name : '工作区', function () { loadTree(''); }));
    parts.forEach(function (p, i) {
      c.appendChild(el('span', 'sep', '/'));
      var sub = parts.slice(0, i + 1).join('/');
      if (i === parts.length - 1) c.appendChild(el('span', 'crumb cur', p));
      else c.appendChild(btn('crumb', p, function () { loadTree(sub); }));
    });
    var list = $('files-list');
    clear(list);
    if (f.search) {
      // 搜索结果替换目录列表：位置不变，读起来还是一条路径。
      renderSearchResults(list, f.search);
    } else {
      if (f.dir) {
        var up = el('button', 'file-row');
        up.type = 'button';
        up.innerHTML = '<span class="ico2">↑</span><span class="nm">返回上级</span>';
        up.onclick = function () { loadTree(parts.slice(0, -1).join('/')); };
        list.appendChild(up);
      }
      if (!f.entries.length) list.appendChild(el('div', 'empty-note', '空目录'));
      f.entries.forEach(function (en) {
        var b = el('button', 'file-row' + (f.path === en.path ? ' active' : ''));
        b.type = 'button';
        b.innerHTML = '<span class="ico2">' + (en.type === 'dir' ? '▸' : '·') + '</span><span class="nm"></span>' +
          '<span class="sz">' + (en.type === 'dir' ? '目录' : fmtBytes(en.size)) + '</span>';
        b.querySelector('.nm').textContent = en.name;
        b.onclick = function () { if (en.type === 'dir') loadTree(en.path); else openFile(en.path); };
        list.appendChild(b);
      });
    }
    var dirty = f.content !== f.original;
    var note = '';
    if (f.search) {
      note = '搜索「' + f.search.q + '」：' + f.search.count + ' 个结果';
      if (f.search.truncated) note += '（结果太多，只显示了前面一部分）';
      if (f.search.files_skipped) note += '（部分文件过大或为二进制，未搜内容）';
    } else if (f.path) {
      note = f.truncated ? '内容已截断，只读显示' : (dirty ? '有未保存修改' : '未修改');
    }
    $('files-note').textContent = note;
    $('files-save').disabled = !f.path || f.readOnly || !dirty || isImagePath(f.path);
    $('files-revert').disabled = !f.path || !dirty || isImagePath(f.path);
    // 下载的是服务端那个工作区的 .tea_agent_run：没有工作区就没什么可打包。
    $('files-download').disabled = !state.workspace;
    // 工作区包也一样：它是「这个工作区的全部内容」。
    $('bundle-download').disabled = !state.workspace;
    $('bundle-import').disabled = !state.workspace;
    renderFilePane();
  }
  function fileExt(p) { var m = /\.([A-Za-z0-9]+)\s*$/.exec(String(p || '')); return m ? m[1].toLowerCase() : ''; }
  var IMAGE_EXT = { png: 1, jpg: 1, jpeg: 1, gif: 1, webp: 1, svg: 1, bmp: 1, ico: 1 };
  function isImagePath(p) { return !!IMAGE_EXT[fileExt(p)]; }
  function isMarkdownPath(p) { var e = fileExt(p); return e === 'md' || e === 'markdown'; }
  function fileRawUrl(p) {
    return apiUrl('api/workspaces/' + encodeURIComponent(state.workspace.id) +
      '/raw?path=' + encodeURIComponent(p));
  }
  function fileEntry(p) {
    var found = null;
    state.files.entries.forEach(function (en) { if (en.path === p) found = en; });
    return found;
  }
  // 选中了文件之后右边显示什么：
  //   图片   → 图片本身（点一下看原图）
  //   文本   → 预览（markdown 渲染、代码上色、其余纯文本）
  //   二进制 → 一句人话 + 一个下载入口（显示出来只是一屏乱码）
  // 「预览 / 编辑」按钮在文本文件上一直可用：预览是默认，编辑是另一件事。
  function renderFilePane() {
    var f = state.files;
    var image = !!f.path && isImagePath(f.path);
    var md = !!f.path && isMarkdownPath(f.path);
    var binary = !!f.binary;
    var text = !!f.path && !image && !binary;
    var editable = text && !f.readOnly;          // 截断的文件只能看
    var preview = editable ? !!f.preview : true;
    var showMd = md && preview;
    var showPre = text && preview && !md;
    var showEditor = editable && !preview;
    var showBlank = binary;
    $('files-media').classList.toggle('hidden', !image);
    $('files-md').classList.toggle('hidden', !showMd);
    $('files-pre').classList.toggle('hidden', !showPre);
    $('files-editor').classList.toggle('hidden', !showEditor);
    $('files-blank').classList.toggle('hidden', !showBlank);
    var toggle = $('files-preview-toggle');
    toggle.classList.toggle('hidden', !editable);
    toggle.textContent = preview ? '编辑' : '预览';
    var media = $('files-media');
    if (image) {
      clear(media);
      var img = document.createElement('img');
      img.src = fileRawUrl(f.path);
      img.alt = f.path;
      img.title = '点开看原图';
      img.onclick = function () { openImageViewer(fileRawUrl(f.path), f.path); };
      media.appendChild(img);
      var hint = el('span', 'hint', f.path + ' · ' + fmtBytes(f.size));
      media.appendChild(hint);
      // 图片多大：浏览器知道，服务器不用再读一遍。
      var describe = function () {
        if (!img.naturalWidth) return;
        hint.textContent = f.path + ' · ' + fmtBytes(f.size) + ' · ' +
          img.naturalWidth + ' × ' + img.naturalHeight + ' px · 点图看原图';
      };
      if (img.complete && img.naturalWidth) describe();
      else img.onload = describe;
    } else if (media.firstChild) {
      clear(media);
    }
    if (showBlank) {
      var blank = $('files-blank');
      clear(blank);
      blank.appendChild(el('div', 'empty-note', '这是二进制文件，预览不了'));
      blank.appendChild(el('div', 'hint', f.path + ' · ' + fmtBytes(f.size)));
      var dl = btn('btn', '下载', function () { downloadWorkspaceFile(f.path); });
      blank.appendChild(dl);
    }
    if (showMd) {
      // 预览里的相对图片路径以该文件所在目录为基准。
      state.mdBase = f.path.split('/').slice(0, -1).join('/');
      $('files-md').innerHTML = renderMarkdown($('files-editor').value);
      state.mdBase = '';
    }
    if (showPre) {
      // 预览的是编辑框里的内容：改了还没保存，预览里也看得见。
      var src = $('files-editor').value;
      var html = renderCodePreview(src, f.path);
      if (html == null) {
        $('files-pre').textContent = src;
      } else {
        $('files-pre').innerHTML = html;
      }
    }
  }
  /* ---------- 9b) 文件预览：代码高亮 ---------- */
  //
  // 一个够用的高亮器，不引第三方库（单文件二进制是这套东西的卖点）：按语言
  // 给关键字/类型，其余靠词法规则（注释、字符串、数字）。颜色在 app.css 里。
  var HL_DEFS = (function () {
    function def(line, block, strings, kw, ty) {
      var k = {}, t = {};
      (kw || '').split(' ').forEach(function (w) { if (w) k[w] = 1; });
      (ty || '').split(' ').forEach(function (w) { if (w) t[w] = 1; });
      return { c: line || [], b: block || null, s: strings || ['"', "'"], kw: k, ty: t };
    }
    return {
      cpp: def(['//'], ['/*', '*/'], ['"', "'"],
        'if else for while do switch case break continue return class struct union enum ' +
        'public private protected virtual override final const constexpr static inline ' +
        'explicit template typename using namespace new delete this nullptr true false ' +
        'sizeof typedef operator friend throw try catch noexcept decltype mutable',
        'int char long short float double void bool auto unsigned signed size_t string ' +
        'vector map set unordered_map std wchar_t uint8_t uint32_t int64_t'),
      js: def(['//'], ['/*', '*/'], ['"', "'", '`'],
        'function return const let var if else for while do switch case break continue ' +
        'new class extends super this typeof instanceof in of null undefined true false ' +
        'async await try catch finally throw import export from default yield delete void ' +
        'static get set',
        'string number boolean object array any unknown never'),
      py: def(['#'], null, ['"', "'"],
        'def class return if elif else for while break continue pass import from as with ' +
        'try except finally raise lambda None True False and or not in is global nonlocal ' +
        'yield async await assert del',
        'int str float bool list dict tuple set bytes object self print'),
      sh: def(['#'], null, ['"', "'"],
        'if then else elif fi for while do done case esac function return export local ' +
        'readonly source echo cd exit set unset trap shift',
        ''),
      sql: def(['--'], ['/*', '*/'], ['"', "'"],
        'select from where insert into values update set delete create table drop alter ' +
        'join left right inner outer on group by order having limit offset union all ' +
        'distinct as and or not null primary key foreign references index view begin ' +
        'commit rollback',
        'int varchar text date timestamp boolean count sum avg min max'),
      go: def(['//'], ['/*', '*/'], ['"', '`'],
        'func package import var const type struct interface map chan go defer if else ' +
        'for range switch case default break continue return nil true false',
        'string int int64 float64 bool byte rune error'),
      json: def([], null, ['"'], 'true false null', ''),
      yaml: def(['#'], null, ['"', "'"], 'true false null yes no on off', '')
    };
  })();

  // 扩展名 → 语言。认不出来就退回纯文本（不猜：猜错了比不高亮更难看）。
  var HL_EXT = {
    c: 'cpp', h: 'cpp', cc: 'cpp', cpp: 'cpp', cxx: 'cpp', hpp: 'cpp', hh: 'cpp', hxx: 'cpp',
    js: 'js', mjs: 'js', cjs: 'js', jsx: 'js', ts: 'js', tsx: 'js',
    py: 'py', pyw: 'py', lua: 'py', rb: 'py', php: 'py',
    sh: 'sh', bash: 'sh', zsh: 'sh', fish: 'sh',
    sql: 'sql',
    go: 'go', rs: 'go', java: 'go', kt: 'go', swift: 'go', cs: 'go', scala: 'go',
    json: 'json', jsonc: 'json',
    yaml: 'yaml', yml: 'yaml', toml: 'yaml', ini: 'yaml', cfg: 'yaml', conf: 'yaml'
  };

  function hlLanguage(path) {
    var e = fileExt(path);
    if (HL_EXT[e]) return HL_EXT[e];
    if (e === 'html' || e === 'htm' || e === 'xml' || e === 'svg' || e === 'vue') return 'html';
    if (e === 'css' || e === 'scss' || e === 'less') return 'css';
    if (e === 'md' || e === 'markdown') return 'md';
    return '';
  }

  /// 通用词法着色：注释、字符串、数字、关键字/类型、标点。
  function hlGeneric(src, lang) {
    var d = HL_DEFS[lang];
    if (!d) return null;
    var out = [], i = 0, n = src.length;
    function push(cls, text) {
      out.push(cls ? '<span class="tok-' + cls + '">' + esc(text) + '</span>' : esc(text));
    }
    while (i < n) {
      var c = src.charAt(i), hit = false;
      if (d.c) {                                   // 行注释
        for (var k = 0; k < d.c.length; k++) {
          if (src.substr(i, d.c[k].length) !== d.c[k]) continue;
          var eol = src.indexOf('\n', i);
          if (eol < 0) eol = n;
          push('com', src.slice(i, eol));
          i = eol; hit = true; break;
        }
        if (hit) continue;
      }
      if (d.b && src.substr(i, d.b[0].length) === d.b[0]) {   // 块注释
        var end = src.indexOf(d.b[1], i + d.b[0].length);
        var stop = end < 0 ? n : end + d.b[1].length;
        push('com', src.slice(i, stop));
        i = stop; continue;
      }
      for (var s = 0; s < d.s.length; s++) {        // 字符串
        var q = d.s[s];
        if (c !== q) continue;
        var j = i + 1;
        while (j < n) {
          var ch = src.charAt(j);
          if (ch === '\\') { j += 2; continue; }
          if (ch === q) { j++; break; }
          if (ch === '\n' && q !== '`') break;      // 普通引号不跨行
          j++;
        }
        push('str', src.slice(i, j));
        i = j; hit = true; break;
      }
      if (hit) continue;
      if (/[0-9]/.test(c) && !(i > 0 && /[A-Za-z0-9_]/.test(src.charAt(i - 1)))) {
        var num = /^[0-9][0-9a-fA-FxX._]*/.exec(src.slice(i));
        push('num', num[0]); i += num[0].length; continue;
      }
      if (/[A-Za-z_$]/.test(c)) {
        var w = /^[A-Za-z0-9_$]+/.exec(src.slice(i))[0];
        push(d.kw[w] ? 'kw' : (d.ty[w] ? 'ty' : null), w);
        i += w.length; continue;
      }
      if (/[{}()[\];,.:<>=+\-*\/%!&|^~?]/.test(c)) { push('pun', c); i++; continue; }
      push(null, c); i++;
    }
    return out.join('');
  }

  /// HTML/XML：注释与标签。属性不拆——预览里那点差别不值当。
  function hlHtml(src) {
    return esc(src).replace(/(&lt;!--[\s\S]*?--&gt;)|(&lt;\/?)([a-zA-Z][\w:-]*)/g,
      function (m, com, open, name) {
        if (com) return '<span class="tok-com">' + com + '</span>';
        return open + '<span class="tok-tag">' + name + '</span>';
      });
  }

  /// CSS：注释、字符串、属性名。
  function hlCss(src) {
    return esc(src).replace(/(\/\*[\s\S]*?\*\/)|('[^'\n]*'|"[^"\n]*")|([a-zA-Z-]+)(?=\s*:)/g,
      function (m, com, str, prop) {
        if (com) return '<span class="tok-com">' + com + '</span>';
        if (str) return '<span class="tok-str">' + str + '</span>';
        return '<span class="tok-attr">' + prop + '</span>';
      });
  }

  /// 给一段文本上色。认不出来的语言、太大的文件都退回纯文本（null）。
  function renderCodePreview(text, path) {
    var lang = hlLanguage(path);
    if (!lang || lang === 'md') return null;
    // 太大的文件不高亮：一屏几十万个 span 会把浏览器拖垮。
    if (text.length > 200000) return null;
    if (lang === 'html') return hlHtml(text);
    if (lang === 'css') return hlCss(text);
    return hlGeneric(text, lang);
  }

  function openFile(p) {
    if (!state.workspace) return;
    var f = state.files;
    if (isImagePath(p)) {
      // 图片是二进制，走 raw 路由；`/file` 的 JSON 文本视图对它没有意义。
      f.path = p; f.content = ''; f.original = ''; f.truncated = false; f.readOnly = true;
      f.preview = false; f.binary = false;
      var entry = fileEntry(p);
      f.size = entry ? num(entry.size) : 0;
      $('files-preview-head').textContent = p + (f.size ? '  ·  ' + fmtBytes(f.size) : '');
      $('files-editor').value = '';
      $('files-pre').textContent = '';
      renderFiles();
      return;
    }
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/file?path=' + encodeURIComponent(p)).then(function (d) {
      f.path = d.path || p;
      f.content = d.content == null ? '' : d.content;
      f.original = f.content;
      f.truncated = !!d.truncated;
      f.readOnly = f.truncated;
      // 选中文件先给人看它的内容（预览），要改再按「编辑」——这是文件浏览器
      // 的老规矩：点一下是看，不是改。
      f.preview = true;
      f.binary = !!d.binary;
      f.size = num(d.size);
      $('files-preview-head').textContent = f.path + '  ·  ' + fmtBytes(d.size);
      $('files-editor').value = f.content;
      $('files-pre').textContent = f.content;
      renderFiles();
    }, function (e) { toast('读取文件失败：' + e.message); });
  }
  function saveFile() {
    var f = state.files;
    if (!f.path || !state.workspace) return;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/file',
      { method: 'PUT', body: { path: f.path, content: $('files-editor').value } }).then(function (r) {
        f.content = $('files-editor').value;
        f.original = f.content;
        renderFiles();
        toast('已保存' + (r && r.bytes != null ? ' ' + r.bytes + ' 字节' : ''));
      }, function (e) { toast('保存失败：' + e.message); });
  }

  /* ---------- 10) 记忆视图 ---------- */
  function loadMemory() {
    if (!state.workspace) return Promise.resolve();
    loadKnowledge();                      // 主题页也是记忆的一部分
    return api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/memory').then(function (d) {
      state.memory = d.notes || [];
      state.memoryLimits = d.limits || null;
      state.memoryEvicted = d.evicted || [];
      renderMemory();
    }, function (e) { toast('读取记忆失败：' + e.message); });
  }

  /* ---------- 工作区 system prompt ---------- */
  // 每轮请求都会重新拼 system prompt：这里保存的内容下一次（或本轮下一次
  // 模型请求）就会生效，不需要重启，也不用改会话。
  //
  // 编辑框显示的是 `current`——服务端真正当作人设使用的那段文字：有工作区覆盖
  // 就是覆盖内容，没有就是默认提示词。空编辑框什么也说明不了，所以绝不显示空。
  // 改完保存，"与默认一致"会被服务端归一成「无覆盖（跟随默认）」。
  function applySystemPrompt(d) {
    var sp = state.systemPrompt;
    sp.content = d.content || '';
    sp.current = d.current_prompt != null ? d.current_prompt : (d.content || '');
    sp.custom = !!d.custom;
    sp.path = d.relative_path || d.path || sp.path;
    sp.defaultPrompt = d.default_prompt || sp.defaultPrompt;
    sp.defaultSource = d.default_source || sp.defaultSource;
    sp.maxBytes = num(d.max_bytes);
    sp.effectiveBytes = num(d.effective_bytes);
    sp.estimatedTokens = num(d.estimated_tokens);
    sp.loading = false;
    sp.touched = false;
  }
  function loadSystemPrompt() {
    if (!state.workspace) { renderSystemPrompt(); return Promise.resolve(); }
    var wsid = state.workspace.id;
    state.systemPrompt.loading = true;
    renderSystemPrompt();
    return api('api/workspaces/' + encodeURIComponent(wsid) + '/system-prompt').then(function (d) {
      if (!state.workspace || state.workspace.id !== wsid) return;   // 期间切了工作区
      applySystemPrompt(d);
      renderSystemPrompt();
    }, function (e) {
      state.systemPrompt.loading = false;
      renderSystemPrompt();
      toast('读取 system prompt 失败：' + e.message);
    });
  }
  /// 编辑框里是不是「当前生效的内容」。dirty 用 current 比，不用磁盘上的覆盖：
  /// 没有覆盖时编辑框里是默认提示词，那不算用户改过。
  function systemPromptDirty() {
    return $('system-prompt-editor').value !== state.systemPrompt.current;
  }
  function renderSystemPrompt() {
    var sp = state.systemPrompt;
    var editor = $('system-prompt-editor');
    if (!editor) return;
    // touched 由输入事件置位：用户正在改就不要被服务端内容覆盖。
    if (!sp.touched) editor.value = sp.current;
    $('system-prompt-path').textContent = sp.path;
    $('system-prompt-path').title = sp.path || '';
    var dirty = systemPromptDirty();
    var meta = dirty ? '未保存'
      : (sp.loading ? '读取中…' : (sp.custom ? '自定义 · ' + fmtBytes(sp.content.length) : '默认'));
    $('system-prompt-meta').textContent = meta;
    $('system-prompt-meta').classList.toggle('dirty', dirty);
    $('system-prompt-save').disabled = !dirty;
    $('system-prompt-revert').disabled = !dirty;
    var hint = $('system-prompt-hint');
    clear(hint);
    hint.appendChild(el('span', 's-nm',
      sp.custom ? '当前：工作区自定义，整体替换默认人格' :
        '当前：默认提示词（编辑框里就是它，改完保存即成为本工作区自定义）'));
    if (sp.effectiveBytes) {
      hint.appendChild(el('span', null, '整段提示词 ' + fmtBytes(sp.effectiveBytes) +
        ' · ≈' + fmtTokens(sp.estimatedTokens) + ' tokens（含环境、记忆等，点「预览」）'));
    }
    hint.appendChild(el('span', null, '保存后从下一轮开始生效'));
    if (sp.defaultSource === 'settings.yaml') {
      hint.appendChild(el('span', null, '默认来自 settings.yaml 的 system_prompt'));
    }
  }
  function saveSystemPrompt() {
    if (!state.workspace) return;
    var content = $('system-prompt-editor').value;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/system-prompt',
      { method: 'PUT', body: { content: content } }).then(function (d) {
        applySystemPrompt(d);
        renderSystemPrompt();
        toast(d.custom ? 'system prompt 已保存，下一轮生效'
                       : '已恢复默认提示词，下一轮生效');
      }, function (e) { toast('保存失败：' + e.message); });
  }
  function previewSystemPrompt() {
    if (!state.workspace) { toast('请先选择工作区'); return; }
    var dirty = systemPromptDirty();
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/prompt').then(function (d) {
      var body = el('div');
      if (dirty) {
        body.appendChild(el('div', 'hint',
          '编辑框里有未保存的修改：下面是服务端当前生效的版本，保存后才会换成编辑框里的内容。'));
      }
      body.appendChild(el('div', 'hint', '下一轮实际发送的 system prompt · ' + fmtBytes(d.bytes) +
        ' · ≈' + fmtTokens(d.estimated_tokens) + ' tokens · ' +
        (d.has_system_prompt ? '工作区自定义' : '默认')));
      var pre = el('pre', 'prompt-preview', d.system_prompt || '');
      body.appendChild(pre);
      openDialog('完整 system prompt', body, [{ label: '关闭', primary: true, onClick: closeDialog }]);
    }, function (e) { toast('读取完整提示词失败：' + e.message); });
  }
  /* ---------- 角色（阶段档案） ---------- */
  // 角色是这个工作区的「阶段档案」：人设 + 阶段规矩 + 这一阶段的边界
  // （工具、命令围栏、模型、预算）。文件在 .tea_agent_run/roles/<id>.yaml，
  // 当前角色是指在工作区 settings.yaml 里的一个指针。
  //
  // 只有使用者能切换：网页里的你，或用 API 驱动这台机器的另一个 a2。agent
  // 自己没有这个工具 —— 能自己升格的阶段也能自己松绑。
  //
  // 切换从**下一轮**生效：正在跑的那一轮保持它开始时的角色。
  function findRole(id) {
    if (!id) return null;
    for (var i = 0; i < state.roles.list.length; i++) {
      if (state.roles.list[i].id === id) return state.roles.list[i];
    }
    return null;
  }
  function loadRoles() {
    if (!state.workspace) { renderRoleChip(); renderRoleList(); return Promise.resolve(); }
    var wsid = state.workspace.id;
    state.roles.loading = true;
    return api('api/workspaces/' + encodeURIComponent(wsid) + '/roles').then(function (d) {
      if (!state.workspace || state.workspace.id !== wsid) return;   // 期间切了工作区
      state.roles.list = d.roles || [];
      state.roles.current = d.current_id || '';
      state.roles.currentExists = !!d.current_exists;
      state.roles.errors = d.errors || [];
      state.roles.dir = d.relative_dir || d.dir || '';
      state.roles.files = d.files || [];
      // 选中的角色还在就留着；不在了（被删了）就退回当前角色。
      if (!findRole(state.roles.selected)) {
        state.roles.selected = state.roles.current ||
          (state.roles.list.length ? state.roles.list[0].id : '');
      }
      state.roles.loading = false;
      renderRoleChip();
      renderRoleList();
      return loadRoleContent(state.roles.selected);
    }, function (e) {
      state.roles.loading = false;
      renderRoleChip();
      toast('读取角色失败：' + e.message);
    });
  }
  function loadRoleContent(id) {
    if (!id || !state.workspace) {
      state.roles.content = ''; state.roles.original = '';
      renderRoleEditor();
      return Promise.resolve();
    }
    var wsid = state.workspace.id;
    return api('api/workspaces/' + encodeURIComponent(wsid) + '/roles/' +
      encodeURIComponent(id)).then(function (d) {
      if (!state.workspace || state.workspace.id !== wsid) return;
      state.roles.content = d.content || '';
      state.roles.original = d.content || '';
      state.roles.touched = false;
      renderRoleEditor();
    }, function (e) {
      state.roles.content = ''; state.roles.original = '';
      renderRoleEditor();
      toast('读取角色失败：' + e.message);
    });
  }
  function renderRoleChip() {
    var chip = $('role-chip');
    if (!chip) return;
    var cur = findRole(state.roles.current);
    $('role-chip-text').textContent = cur ? (cur.name || cur.id) : '角色';
    chip.title = cur
      ? ('当前角色：' + (cur.name || cur.id) + '（' + cur.id + '）· 切换后从下一轮生效')
      : '没有角色：直接用默认人设';
  }
  function renderRoleMenu() {
    var dd = $('role-dropdown');
    if (!dd) return;
    clear(dd);
    var none = btn('dd-item' + (state.roles.current ? '' : ' active'), '（无角色）', function () {
      switchRole('');
    });
    if (!state.roles.current) none.appendChild(el('span', 'check', '✓'));
    dd.appendChild(none);
    state.roles.list.forEach(function (r) {
      var active = state.roles.current === r.id;
      var it = btn('dd-item' + (active ? ' active' : ''), r.name || r.id, function () {
        switchRole(r.id);
      });
      if (r.description) it.title = r.description;
      if (active) it.appendChild(el('span', 'check', '✓'));
      dd.appendChild(it);
    });
    if (!state.roles.list.length) {
      dd.appendChild(el('div', 'dd-group', '这个工作区还没有角色（在设置页新建）'));
    }
  }
  function switchRole(id) {
    if (!state.workspace) { toast('请先选择工作区'); return; }
    var wsid = state.workspace.id;
    api('api/workspaces/' + encodeURIComponent(wsid) + '/role',
      { method: 'POST', body: { role: id } }).then(function () {
        closeDropdowns();
        return loadRoles();
      }).then(function () {
        toast(id ? ('已切换角色：' + id + '（下一轮生效）') : '已取消角色（下一轮生效）');
      }, function (e) { toast('切换角色失败：' + e.message); });
  }
  function renderRoleList() {
    var list = $('role-list');
    if (!list) return;
    clear(list);
    state.roles.list.forEach(function (r) {
      var active = state.roles.selected === r.id;
      var it = btn('role-item' + (active ? ' active' : '') +
        (state.roles.current === r.id ? ' current' : ''), r.name || r.id, function () {
          state.roles.selected = r.id;
          state.roles.touched = false;
          renderRoleList();
          loadRoleContent(r.id);
        });
      if (state.roles.current === r.id) it.appendChild(el('span', 'role-cur', '当前'));
      if (r.builtin) it.appendChild(el('span', 'role-bi', '内置'));
      if (r.read_only) it.appendChild(el('span', 'role-ro', '只读'));
      list.appendChild(it);
    });
    if (!state.roles.list.length) {
      list.appendChild(el('span', 'hint', '这个工作区还没有角色。点「新建」写一个。'));
    }
  }
  function roleIsFile(id) {
    if (!id) return false;
    return state.roles.files.indexOf(id) >= 0;
  }
  function renderRoleEditor() {
    var editor = $('role-editor');
    if (!editor) return;
    if (!state.roles.touched) editor.value = state.roles.content;
    // A built-in role is a template in the program: there is no file to
    // save, so the editor is read-only until the role is copied.
    var sel = findRole(state.roles.selected);
    var template = !!(sel && sel.builtin && !roleIsFile(sel.id));
    editor.readOnly = template;
    editor.classList.toggle('readonly', template);
    var dirty = editor.value !== state.roles.original;
    $('role-dir').textContent = state.roles.dir || '';
    $('role-dir').title = state.roles.dir || '';
    var cur = findRole(state.roles.current);
    var meta = dirty ? '未保存'
      : (state.roles.loading ? '读取中…' : (state.roles.current ? ('当前：' + (cur ? (cur.name || cur.id) : state.roles.current)) : '当前：无角色'));
    $('role-meta').textContent = meta;
    $('role-meta').classList.toggle('dirty', dirty);
    $('role-save').disabled = !dirty || template;
    $('role-delete').disabled = !state.roles.selected;
    $('role-use').disabled = !state.roles.selected || state.roles.current === state.roles.selected;
    var hint = $('role-hint');
    clear(hint);
    hint.appendChild(el('span', 's-nm',
      '角色只能收紧：它限制工具、命令、模型和预算，不会放宽工作区的设置。'));
    if (sel && sel.read_only) {
      hint.appendChild(el('span', null, '这个阶段是只读的：文件工具不能写、建、删、移动'));
    }
    if (template) {
      hint.appendChild(el('span', null, '内置角色是模板：点「复制」存一份自己的，改那份'));
    }
    hint.appendChild(el('span', null, '切换角色从下一轮生效，正在跑的这一轮不变'));
    state.roles.errors.forEach(function (e) {
      hint.appendChild(el('span', null, '读不出来的角色文件：' + e));
    });
  }
  function saveRole() {
    if (!state.workspace || !state.roles.selected) return;
    var id = state.roles.selected;
    var content = $('role-editor').value;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/roles/' +
      encodeURIComponent(id), { method: 'PUT', body: { content: content } }).then(function () {
        state.roles.touched = false;
        return loadRoles();
      }).then(function () {
        toast('角色 ' + id + ' 已保存');
      }, function (e) { toast('保存失败：' + e.message); });
  }
  // 一个单行值写成 YAML 标量：能原样写就原样写，有歧义就加双引号。
  // "阶段: 评审" 原样写会被 YAML 读成映射（不是字符串），角色文件就加载不了。
  // 口径与 src/role.cpp 的 yaml_plain_safe 一致，两边写出来的形状一样。
  function roleYamlScalar(value) {
    var s = String(value == null ? '' : value);
    if (!s) return '""';
    var first = s.charAt(0);
    if ('-?:,[]{}#&*!|>\'"%@`.'.indexOf(first) >= 0) return roleYamlQuoted(s);
    if (first >= '0' && first <= '9') return roleYamlQuoted(s);
    if (first === '+') return roleYamlQuoted(s);
    if (s !== s.replace(/^[ \t]+|[ \t]+$/g, '')) return roleYamlQuoted(s);
    if (/[\u0000-\u001f\u007f]/.test(s)) return roleYamlQuoted(s);
    if (s.indexOf(':') >= 0) return roleYamlQuoted(s);
    if (s.indexOf('#') >= 0) return roleYamlQuoted(s);
    if (['true', 'false', 'yes', 'no', 'on', 'off', 'null', 'y', 'n', '~']
        .indexOf(s.toLowerCase()) >= 0) return roleYamlQuoted(s);
    return s;
  }
  function roleYamlQuoted(s) {
    var out = '"';
    for (var i = 0; i < s.length; i++) {
      var code = s.charCodeAt(i);
      var ch = s.charAt(i);
      if (ch === '"') out += '\\"';
      else if (ch === '\\') out += '\\\\';
      else if (code === 10) out += '\\n';
      else if (code === 13) out += '\\r';
      else if (code === 9) out += '\\t';
      else if (code < 0x20 || code === 0x7f) {
        out += '\\u00' + ('0' + code.toString(16)).slice(-2);
      } else out += ch;
    }
    return out + '"';
  }
  // 多行值写成块标量："|2" 把缩进钉死（普通 "|" 按第一行猜缩进，第一行缩得
  // 深一点，后面几行就废了），每行统一加两格 ⇒ 内容里的相对缩进原样保留。
  function roleYamlBlock(key, text) {
    var s = String(text == null ? '' : text).replace(/\r\n/g, '\n').replace(/\r/g, '\n');
    var out = key + ': |2\n';
    var lines = s.split('\n');
    for (var i = 0; i < lines.length; i++) {
      out += (lines[i] === '' ? '' : '  ' + lines[i]) + '\n';
    }
    return out;
  }
  // 新建角色：名字、说明和这一阶段的人设一起填，写出来的就是一份能直接加载
  // 的角色 YAML（.tea_agent_run/roles/<id>.yaml）。
  function newRole() {
    if (!state.workspace) { toast('请先选择工作区'); return; }
    var body = el('div');
    body.appendChild(el('div', 'desc',
      '新角色是这个工作区里的一份 YAML（.tea_agent_run/roles/<id>.yaml）。' +
      'id 是文件名，显示名是列表里看到的名字；system prompt 换掉这一轮的人格。'));
    var idInput = el('input', 'ta');
    idInput.type = 'text'; idInput.id = 'role-new-id';
    idInput.placeholder = 'my-stage'; idInput.autocomplete = 'off'; idInput.spellcheck = false;
    var nameInput = el('input', 'ta');
    nameInput.type = 'text'; nameInput.id = 'role-new-name';
    nameInput.placeholder = '我的阶段';
    var descInput = el('input', 'ta');
    descInput.type = 'text'; descInput.id = 'role-new-desc';
    descInput.placeholder = '一句话说明这个阶段做什么';
    var promptInput = document.createElement('textarea');
    promptInput.className = 'ta'; promptInput.id = 'role-new-prompt'; promptInput.rows = 7;
    promptInput.placeholder = '你是本项目的……先读代码，再改代码。';
    body.appendChild(fieldInput('id（文件名）', idInput));
    body.appendChild(fieldInput('显示名', nameInput));
    body.appendChild(fieldInput('说明（可选）', descInput));
    body.appendChild(fieldInput('system prompt（可选）', promptInput));
    var err = el('div', 'form-error');
    body.appendChild(err);
    var create = function () {
      var id = (idInput.value || '').trim();
      if (!id) { err.textContent = '请写 id（它就是文件名）'; idInput.focus(); return; }
      if (!/^[A-Za-z0-9._-]+$/.test(id) || id === '.' || id === '..' || id.length > 64) {
        err.textContent = 'id 只能用字母、数字、点、下划线和短横线（最长 64 个字符）';
        idInput.focus(); idInput.select();
        return;
      }
      // 已经有的角色不能被悄悄盖掉：同名的文件会被覆盖，同名的内置角色会被顶掉。
      for (var i = 0; i < state.roles.list.length; i++) {
        var r = state.roles.list[i];
        if (r.id !== id) continue;
        err.textContent = r.builtin
          ? ('「' + id + '」是内置角色：想改它先「复制」一份自己的。')
          : ('已经有叫「' + id + '」的角色了：换个 id，或者在列表里选中它改。');
        idInput.focus(); idInput.select();
        return;
      }
      var nm = (nameInput.value || '').trim() || id;
      var desc = (descInput.value || '').trim();
      var prompt = promptInput.value || '';
      var content = 'name: ' + roleYamlScalar(nm) + '\n';
      if (desc) content += 'description: ' + roleYamlScalar(desc) + '\n';
      if (prompt.trim()) content += roleYamlBlock('system_prompt', prompt);
      api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/roles/' +
        encodeURIComponent(id), { method: 'PUT', body: { content: content } }).then(function () {
          closeDialog();
          state.roles.selected = id;
          state.roles.touched = false;
          return loadRoles();
        }).then(function () {
          toast('已新建角色 ' + nm);
        }, function (e) {
          err.textContent = '新建失败：' + e.message;
        });
    };
    openDialog('新建角色', body, [
      { label: '取消', onClick: closeDialog },
      { label: '创建', primary: true, onClick: create }
    ]);
    setTimeout(function () { idInput.focus(); }, 0);
  }
  /// Copy the selected role into a new one: the copy is a normal, writable
  /// role on disk. Copying a built-in takes the pristine template.
  function copyRole() {
    if (!state.workspace || !state.roles.selected) return;
    var src = findRole(state.roles.selected);
    var id = state.roles.selected;
    var suggested = (src && src.builtin && !roleIsFile(id)) ? (id + '-copy') : (id + '-copy');
    var name = (prompt('复制成哪个角色？（新角色的 id，会是 .tea_agent_run/roles/' +
      suggested + '.yaml）', suggested) || '').trim();
    if (!name) return;
    if (!/^[A-Za-z0-9._-]+$/.test(name)) { toast('id 只能用字母、数字、点、下划线和短横线'); return; }
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/roles/' +
      encodeURIComponent(id) + '/copy', { method: 'POST', body: { as: name } }).then(function (d) {
        state.roles.selected = d.role.id;
        state.roles.touched = false;
        return loadRoles();
      }).then(function () {
        toast('已复制成角色 ' + name + '，可以改了');
      }, function (e) { toast('复制失败：' + e.message); });
  }
  function deleteRole() {
    if (!state.workspace || !state.roles.selected) return;
    var id = state.roles.selected;
    if (!confirm('删除角色 ' + id + '？该角色的文件会从工作区里消失。')) return;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/roles/' +
      encodeURIComponent(id), { method: 'DELETE' }).then(function () {
        state.roles.selected = '';
        state.roles.content = ''; state.roles.original = '';
        return loadRoles();
      }).then(function () {
        toast('已删除角色 ' + id);
      }, function (e) { toast('删除失败：' + e.message); });
  }
  function useRole() {
    if (!state.workspace || !state.roles.selected) return;
    switchRole(state.roles.selected);
  }
  /* ---------- 销毁：删除 tea home 与所有工作区的 .tea_agent_run ---------- */
  // 不可逆操作，所以先 GET 列出将删除的路径（用户能看到自己这台机器上究竟是
  // 哪些目录），再在确认框里 POST。删除成功后本地保存的工作区/会话 id 也一并
  // 清掉，随后刷新页面 —— 服务端已经回到「没有 provider.yaml」的首次运行状态。
  function openDestroyDialog() {
    var btn = $('destroy-run');
    btn.disabled = true;
    api('api/destroy').then(function (d) {
      btn.disabled = false;
      state.destroy = d;
      var body = el('div');
      body.appendChild(el('p', 'desc', '是否真的彻底删除痕迹？此操作不可恢复。'));
      var home = el('div', 'destroy-row');
      home.appendChild(el('span', 'k', 'tea home'));
      home.appendChild(el('span', 'mono', d.tea_home || ''));
      body.appendChild(home);
      var targets = (d.targets || []).filter(function (t) { return t.kind === 'workspace'; });
      if (targets.length) {
        body.appendChild(el('div', 'destroy-sub', '以下工作区的 .tea_agent_run（' + targets.length + ' 个）：'));
        targets.forEach(function (t) {
          var row = el('div', 'destroy-row');
          row.appendChild(el('span', 'k', t.workspace || t.workspace_id || ''));
          row.appendChild(el('span', 'mono', t.path));
          if (t.exists === false) row.appendChild(el('span', 'gone', '目录已不存在'));
          body.appendChild(row);
        });
      } else {
        body.appendChild(el('div', 'destroy-sub', '当前没有已索引的工作区。'));
      }
      body.appendChild(el('div', 'desc',
        'provider.yaml、workspaces.json、日志、会话、轨迹、记忆都会被删除；' +
        '项目目录本身不受影响。删除后回到首次运行状态，需要重新上传 provider.yaml。'));
      var err = el('div', 'form-error');
      body.appendChild(err);
      var confirmBtn = null;
      var actions = [
        { label: '取消', onClick: closeDialog },
        {
          label: '彻底删除', primary: true, onClick: function () {
            if (confirmBtn.disabled) return;
            confirmBtn.disabled = true;
            confirmBtn.textContent = '正在删除…';
            api('api/destroy', { method: 'POST', body: { confirm: 'destroy' } }).then(function (r) {
              state.destroy = null;
              // 本地记录的 workspace_id / session_id 指向已经不存在的东西。
              try { localStorage.removeItem(LS_KEY); } catch (e) { /* 忽略 */ }
              var failed = (r && r.failed) || [];
              if (failed.length) {
                err.textContent = '部分路径删除失败：' +
                  failed.map(function (f) { return f.path + '（' + f.error + '）'; }).join('；');
                confirmBtn.disabled = false;
                confirmBtn.textContent = '彻底删除';
                return;
              }
              closeDialog();
              toast('已销毁：删除了 ' + ((r && r.removed) || []).length + ' 个目录');
              setTimeout(function () { location.reload(); }, 600);
            }, function (e) {
              err.textContent = '删除失败：' + (e && e.message ? e.message : '未知错误');
              confirmBtn.disabled = false;
              confirmBtn.textContent = '彻底删除';
            });
          }
        }
      ];
      openDialog('销毁', body, actions);
      var btns = document.querySelectorAll('#dialog .actions .btn');
      confirmBtn = btns[btns.length - 1];
    }, function (e) {
      btn.disabled = false;
      toast('读取待删除路径失败：' + e.message);
    });
  }

  // 档位：手动条目永久、每轮注入；其余按 14 天半衰分强/中/弱。
  var MEMORY_TIER_LABEL = { manual: '手动·永久', strong: '强', medium: '中', weak: '弱' };
  var MEMORY_EVICT_REASON = { manual_cap: '手动超过 20 条', agent_cap: '自动超过 100 条' };
  function memoryWeight(n) {
    return typeof n.weight_effective === 'number' ? n.weight_effective : 0;
  }
  function renderMemory() {
    var box = $('memory-list');
    clear(box);
    var lim = state.memoryLimits;
    var hint = $('memory-hint');
    if (hint) {
      hint.textContent = lim
        ? '手动记忆 ' + lim.manual_used + '/' + lim.manual_cap +
          '（不衰减、每轮注入；超出时挤出最久未确认的一条）· 自动记忆 ' +
          lim.agent_used + '/' + lim.agent_cap +
          '（半衰期 14 天；强记忆每轮注入，中等的按相关注入，弱的每轮抽 2 条）'
        : '';
    }
    renderEvicted();
    if (!state.memory.length) { box.appendChild(el('div', 'empty-note', '还没有记忆条目')); return; }
    // 按注入顺序展示：手动在前，其余按权重从强到弱。
    var rows = state.memory.slice().sort(function (a, b) {
      var am = a.tier === 'manual' ? 1 : 0, bm = b.tier === 'manual' ? 1 : 0;
      if (am !== bm) return bm - am;
      if (memoryWeight(a) !== memoryWeight(b)) return memoryWeight(b) - memoryWeight(a);
      return String(b.last_write || '').localeCompare(String(a.last_write || ''));
    });
    rows.forEach(function (n) {
      var row = el('div', 'note');
      var left = el('div', 'txt');
      var head = el('div', 'note-head');
      head.appendChild(el('span', 'badge tier-' + (n.tier || 'weak'),
                          MEMORY_TIER_LABEL[n.tier] || n.tier || '?'));
      if (n.tier !== 'manual') head.appendChild(el('span', 'note-w', 'w ' + memoryWeight(n).toFixed(2)));
      if (n.merge_count) head.appendChild(el('span', 'note-w', '合并 ' + n.merge_count + ' 次'));
      left.appendChild(head);
      left.appendChild(el('div', 'note-text', n.text));
      var when = fmtTime(n.last_write) || fmtTime(n.created_at);
      left.appendChild(el('div', 'meta', '最近确认 ' + when + ' · ' + n.id));
      row.appendChild(left);
      row.appendChild(btn('del', '删除', function () {
        api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/memory/' + encodeURIComponent(n.id), { method: 'DELETE' })
          .then(function () { loadMemory(); toast('已删除'); }, function (e) { toast('删除失败：' + e.message); });
      }));
      box.appendChild(row);
    });
  }
  function renderEvicted() {
    var wrap = $('memory-evicted-wrap');
    var box = $('memory-evicted');
    if (!wrap || !box) return;
    clear(box);
    var list = state.memoryEvicted || [];
    wrap.hidden = !list.length;
    var summary = $('memory-evicted-summary');
    if (summary) summary.textContent = '已挤出（最近 ' + list.length + ' 条，内容还在 memory/evicted.jsonl）';
    list.slice().reverse().forEach(function (e) {
      var row = el('div', 'note');
      var left = el('div', 'txt');
      left.appendChild(el('div', 'note-text', e.text || ''));
      left.appendChild(el('div', 'meta',
                          (MEMORY_EVICT_REASON[e.reason] || e.reason || '挤出') + ' · ' + fmtTime(e.evicted_at)));
      row.appendChild(left);
      box.appendChild(row);
    });
  }
  /* ---------- 主题页（knowledge/） ---------- */
  // 一页一个主题：agent 对这个工作区里的人和事的当前理解。agent 用文件工具写，
  // 人在这里也能读、改、删。目录块（每会话一次）里只有标题和一句话，正文要按需读。
  function loadKnowledge() {
    if (!state.workspace) { renderKnowledge(); return Promise.resolve(); }
    var wsid = state.workspace.id;
    return api('api/workspaces/' + encodeURIComponent(wsid) + '/knowledge').then(function (d) {
      if (!state.workspace || state.workspace.id !== wsid) return;   // 期间切了工作区
      state.knowledge = d.pages || [];
      renderKnowledge();
    }, function (e) { toast('读取主题页失败：' + e.message); });
  }
  function renderKnowledge() {
    var box = $('knowledge-list');
    if (!box) return;
    clear(box);
    var pages = state.knowledge || [];
    if (!pages.length) {
      box.appendChild(el('div', 'empty-note', '还没有主题页'));
    } else {
      pages.forEach(function (p) {
        var row = el('div', 'note');
        var left = el('div', 'txt');
        var head = el('div', 'note-head');
        var name = el('span', 'note-text', p.title || p.slug);
        name.style.cursor = 'pointer';
        name.addEventListener('click', function () { openKnowledge(p.slug); });
        head.appendChild(name);
        if (p.is_index) head.appendChild(el('span', 'badge', '目录'));
        left.appendChild(head);
        if (p.description) left.appendChild(el('div', 'note-text', p.description));
        var meta = p.slug + ' · ' + fmtTime(p.mtime) + ' · ' + fmtBytes(p.bytes || 0);
        if (p.links && p.links.length) meta += ' · 链接 ' + p.links.length;
        left.appendChild(el('div', 'meta', meta));
        row.appendChild(left);
        box.appendChild(row);
      });
    }
    var editor = $('knowledge-editor');
    var slug = $('knowledge-slug');
    if (slug && state.knowledgeCurrent && document.activeElement !== slug) {
      slug.value = state.knowledgeCurrent;
    }
    var dirty = editor && state.knowledgeOriginal != null &&
                editor.value !== state.knowledgeOriginal;
    var metaBox = $('knowledge-meta');
    if (metaBox) {
      metaBox.textContent = state.knowledgeCurrent
        ? (dirty ? '未保存' : fmtBytes(state.knowledgeOriginal.length))
        : '新的一页';
      metaBox.classList.toggle('dirty', !!dirty);
    }
    var path = $('knowledge-path');
    if (path) {
      path.textContent = state.knowledgeCurrent ? state.knowledgeCurrent + '.md' : '';
      path.title = path.textContent;
    }
  }
  function openKnowledge(slug) {
    if (!state.workspace) return;
    var wsid = state.workspace.id;
    api('api/workspaces/' + encodeURIComponent(wsid) + '/knowledge/' + encodeURIComponent(slug))
      .then(function (d) {
        state.knowledgeCurrent = d.slug;
        state.knowledgeOriginal = d.content || '';
        $('knowledge-editor').value = state.knowledgeOriginal;
        $('knowledge-slug').value = d.slug;
        renderKnowledge();
      }, function (e) { toast('读取失败：' + e.message); });
  }
  function saveKnowledge() {
    if (!state.workspace) return;
    var slug = ($('knowledge-slug').value || '').trim();
    if (!slug) { toast('先填一个文件名（英文/数字/短横线）'); return; }
    var content = $('knowledge-editor').value;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/knowledge/' +
        encodeURIComponent(slug), { method: 'PUT', body: { content: content } })
      .then(function () {
        state.knowledgeCurrent = slug;
        state.knowledgeOriginal = content;
        toast('已保存 ' + slug + '.md');
        loadKnowledge();
      }, function (e) { toast('保存失败：' + e.message); });
  }
  function newKnowledge() {
    state.knowledgeCurrent = '';
    state.knowledgeOriginal = '';
    $('knowledge-editor').value = '';
    $('knowledge-slug').value = '';
    renderKnowledge();
    $('knowledge-slug').focus();
  }
  function deleteKnowledge() {
    if (!state.workspace) return;
    var slug = ($('knowledge-slug').value || '').trim() || state.knowledgeCurrent;
    if (!slug) { toast('没有选中一页'); return; }
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/knowledge/' +
        encodeURIComponent(slug), { method: 'DELETE' })
      .then(function () {
        state.knowledgeCurrent = '';
        state.knowledgeOriginal = '';
        $('knowledge-editor').value = '';
        $('knowledge-slug').value = '';
        toast('已删除 ' + slug + '.md');
        loadKnowledge();
      }, function (e) { toast('删除失败：' + e.message); });
  }
  function addMemory() {
    var ta = $('memory-input');
    var text = ta.value.trim();
    if (!text || !state.workspace) return;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/memory', { method: 'POST', body: { text: text } })
      .then(function (d) {
        ta.value = '';
        loadMemory();
        var msg = d && d.merged_into ? '已合并进已有记忆' : '已添加';
        if (d && d.evicted && d.evicted.length) msg += '，挤出 ' + d.evicted.length + ' 条最久未确认的';
        toast(msg);
      }, function (e) { toast('添加失败：' + e.message); });
  }

  /* ---------- 11) 日志视图 ---------- */
  function loadLogs() {
    if (!state.workspace) return Promise.resolve();
    return api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/logs?tail=300').then(function (d) {
      var pre = $('logs-pre');
      pre.textContent = (d.lines || []).join('\n');
      if (state.logsAutoScroll) pre.scrollTop = pre.scrollHeight;
    }, function (e) { $('logs-pre').textContent = '读取日志失败：' + e.message; });
  }
  function startLogsTimer() {
    setInterval(function () {
      if (state.view === 'logs' && !document.hidden) loadLogs();   // 仅可见时每 3 秒刷新
    }, 3000);
  }

  /* ---------- 12b) 文件访问范围（受限工作区 / 全局） ---------- */
  // `state.access` 是 GET /api/workspaces/{id}/settings 的最后一次结果。控件永远
  // 显示服务端回报的生效值，而不是本地猜测：切换失败时不会留下一个「看起来已经
  // 生效」的界面。
  function loadAccess() {
    if (!state.workspace) { state.access = null; renderAccess(); return Promise.resolve(); }
    return api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/settings')
      .then(function (d) { state.access = d; renderAccess(); },
        function (e) {
          state.access = { error: e.message };
          renderAccess();
        });
  }
  function renderAccess() {
    var a = state.access || {};
    var on = a.allow_outside_workspace === true;
    var fixed = a.fixed_by_cli === true;
    var wsBtn = $('access-workspace'), glBtn = $('access-global');
    if (!wsBtn || !glBtn) return;
    wsBtn.setAttribute('aria-checked', on ? 'false' : 'true');
    glBtn.setAttribute('aria-checked', on ? 'true' : 'false');
    // 命令行给了下限：只能收紧，不能在网页上放开；读不到设置时也不让点，
    // 免得两个状态互相打架。
    wsBtn.disabled = fixed || !!a.error;
    glBtn.disabled = fixed || !!a.error;
    $('access-card').classList.toggle('global', on);

    $('access-path').textContent = a.relative_settings_file || '';
    $('access-path').title = a.settings_file || '';
    $('access-meta').textContent = a.error ? '读取失败' : (fixed ? '命令行固定' : (on ? '全局' : '受限'));

    var hint = $('access-hint');
    hint.classList.toggle('warn', on || fixed);
    if (a.error) {
      hint.textContent = '读取设置失败：' + a.error;
    } else if (fixed) {
      hint.textContent = '本进程以 --allow-outside-workspace 启动，边界已解除且不能在网页上关闭；' +
        '要恢复限制，请去掉该参数后重启。';
    } else if (on) {
      hint.textContent = '⚠ 已取消工作区边界：toolkit_exec / toolkit_file 与「文件」页都能访问整台机器上的任意路径。' +
        '设置已写入上面的 settings.yaml，重启后仍然生效。';
    } else {
      hint.textContent = '工具与「文件」页只能在当前工作区内活动，越出根目录的路径会被拒绝。' +
        '切换后立即对新的请求生效；已经开始的那一轮仍按它开始时的设置执行。';
    }
  }
  function setAccessScope(scope) {
    if (!state.workspace) return;
    var a = state.access || {};
    if (a.error) { toast('设置还没读到，请先点「刷新」'); return; }
    var want = scope === 'global';
    if (want === (a.allow_outside_workspace === true)) return;      // 没有变化
    if (!want) { commitAccess(false); return; }                     // 收紧是安全动作
    // 放宽必须先确认：这一步不可逆地扩大了工具的权限，不该由一次误点完成。
    var body = el('div');
    body.appendChild(el('div', 'desc',
      '「全局」意味着 toolkit_file / toolkit_exec 以及「文件」页可以读写本机任意路径，不再局限于当前工作区。'));
    body.appendChild(fieldRow('写入', a.relative_settings_file || '.tea_agent_run/settings.yaml'));
    body.appendChild(el('div', 'desc', '重启后仍然生效。只在确实需要跨目录工作时打开，用完切回「受限工作区」。'));
    confirmDialog('解除工作区边界？', body, '解除边界', function () {
      closeDialog();
      commitAccess(true);
    });
  }
  function commitAccess(want) {
    if (!state.workspace) return;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/settings',
      { method: 'PUT', body: { allow_outside_workspace: want } }).then(function (d) {
        state.access = d;
        renderAccess();
        toast(want ? '已解除工作区边界（全局）' : '已恢复为受限工作区');
        loadSystemPrompt();          // system prompt 里那行说明也跟着变了
      }, function (e) {
        // 409 fixed_by_cli / 400 settings_error：显示真实原因，界面回到服务端状态
        toast('切换失败：' + e.message);
        loadAccess();
      });
  }

  /* ---------- 12b2) 夜间日记开关（默认关闭） ---------- */
  // `state.nightly` 是 GET /api/workspaces/{id}/journal/nightly 的最后一次结果。
  // 默认关闭；开启后每天到点会给当天用过的工作区发一轮写日记的模型调用。
  function loadNightly() {
    if (!state.workspace) { state.nightly = null; renderNightly(); return Promise.resolve(); }
    return api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/journal/nightly')
      .then(function (d) { state.nightly = d; renderNightly(); },
        function (e) { state.nightly = { error: e.message }; renderNightly(); });
  }
  function renderNightly() {
    var n = state.nightly || {};
    var on = n.enabled === true;
    var offBtn = $('nightly-off'), onBtn = $('nightly-on');
    if (!offBtn || !onBtn) return;
    offBtn.setAttribute('aria-checked', on ? 'false' : 'true');
    onBtn.setAttribute('aria-checked', on ? 'true' : 'false');
    offBtn.disabled = !!n.error;
    onBtn.disabled = !!n.error;
    $('nightly-meta').textContent = n.error ? '读取失败' : (on ? '已开启' : '已关闭');
    var hint = $('nightly-hint');
    if (n.error) {
      hint.textContent = '读取夜间日记设置失败：' + n.error;
    } else if (on) {
      hint.textContent = '已开启：每天到点（journal_nightly_hour，当前 ' +
        (n.hour != null ? n.hour : 23) + '，默认 23）会给当天用过的工作区发一轮写当天日记的模型调用，消耗 token。' +
        '设置写在工作区的 settings.yaml（journal_nightly_enabled: true），重启后仍然生效。';
    } else {
      hint.textContent = '默认关闭：不会自动发写日记的模型轮次，不消耗 token。' +
        '开启后每天到点（journal_nightly_hour，默认 23）发一轮；仍可用 POST /journal/nightly 手动补写某天。' +
        'curl：PUT …/api/workspaces/{id}/journal/nightly {"enabled":true} 开启，{"enabled":false} 关闭，GET 查询。';
    }
  }
  function setNightly(want) {
    if (!state.workspace) return;
    var n = state.nightly || {};
    if (n.error) { toast('设置还没读到，请先点「刷新」'); return; }
    if (want === (n.enabled === true)) return;
    api('api/workspaces/' + encodeURIComponent(state.workspace.id) + '/journal/nightly',
      { method: 'PUT', body: { enabled: want } }).then(function (d) {
        state.nightly = d;
        renderNightly();
        toast(want ? '已开启夜间日记' : '已关闭夜间日记');
      }, function (e) {
        toast('切换失败：' + e.message);
        loadNightly();
      });
  }

  /* ---------- 12) 设置视图（只展示是否已配置密钥，绝不回显任何密钥） ---------- */
  function renderSettings() {
    var home = $('destroy-home');
    if (home && state.health && state.health.tea_home) home.textContent = state.health.tea_home;
    var paths = $('settings-paths');
    clear(paths);
    var row = function (k, v) {
      var d = el('div');
      d.appendChild(el('span', 'k', k));
      d.appendChild(el('span', 'mono', v || '—'));
      paths.appendChild(d);
    };
    var cfg = state.providers || {};
    row('配置文件', cfg.config_path);
    row('工作区索引', state.indexPath);
    if (cfg.active && cfg.active.provider) {
      row('当前模型', cfg.active.provider + ' · ' + cfg.active.model);
    }
    if (cfg.settings) {
      row('工具输出上限', cfg.settings.max_tool_output + ' 字节');
      // The budget of one turn: the ceilings a turn may not cross. A turn
      // that runs out of room ends normally (stop_reason: "budget").
      var budget = cfg.settings.budget || {};
      if (budget.max_iterations) {
        row('一轮的预算', budget.max_iterations + ' 轮模型调用' +
            (budget.max_tool_calls ? ' / ' + budget.max_tool_calls + ' 次工具' : '') +
            (budget.max_wall_ms ? ' / ' + Math.round(budget.max_wall_ms / 1000) + ' 秒' : ''));
      }
    }
    // 没配置时：顶上那张「配置 provider.yaml」的卡是入口，下面那行「重置
    // provider」收起来（没有配置可覆盖）；配好了就反过来。
    var card = $('setup-card');
    if (card) card.classList.toggle('hidden', !state.setupMode);
    var resetRow = $('provider-reset-row');
    if (resetRow) resetRow.classList.toggle('hidden', state.setupMode);
    var pv = $('settings-providers');
    clear(pv);
    var ps = cfg.providers || [];
    if (!ps.length) pv.appendChild(el('div', 'empty-note', '无提供方信息'));
    ps.forEach(function (p) {
      var card = el('div', 'prov');
      var h = el('h4', null, p.name);
      h.appendChild(el('span', 'badge ' + (p.has_key ? 'yes' : 'no'), p.has_key ? '已配置密钥' : '未配置密钥'));
      card.appendChild(h);
      [['API 地址', p.api_url], ['默认模型', p.default_model], ['可用模型', (p.models || []).join(', ')]].forEach(function (pair) {
        var r = el('div', 'row');
        r.appendChild(el('span', 'k', pair[0]));
        r.appendChild(el('span', 'mono', pair[1] || '—'));
        card.appendChild(r);
      });
      // 「模型配置」：改这个 provider 每个模型的上下文长度、输出长度、思考
      // 强度、温度、top_p / top_k……写进 provider.yaml 里它自己的 models 块。
      // 「更新模型」：问这个 provider 现在提供哪些模型，把默认配置列出来，
      // 确认后写进 provider.yaml。查询和写入都在服务端做。
      var mrow = el('div', 'row');
      mrow.appendChild(el('span', 'k', '模型列表'));
      mrow.appendChild(btn('btn', '模型配置', function () { modelConfigDialog(p); }));
      mrow.appendChild(btn('btn', '更新模型', function () { updateModelsDialog(p); }));
      card.appendChild(mrow);
      if (p.supports_usage || p.usage_console_url) {
        var out = el('div', 'usage-result', '');
        var r2 = el('div', 'row');
        r2.appendChild(el('span', 'k', '额度查询'));
        if (p.supports_usage) {
          r2.appendChild(el('span', 'mono', p.usage_type || 'minimax_token_plan'));
          r2.appendChild(btn('btn', '查询', function () { queryUsageFor(p, out); }));
        } else {
          // 查不了的 provider：至少给一个「自己去看」的入口。
          r2.appendChild(el('span', 'mono', '该提供方只能用控制台查看'));
        }
        if (p.usage_console_url) {
          r2.appendChild(btn('btn', '打开控制台', function () { openConsole(p.usage_console_url); }));
        }
        card.appendChild(r2);
        card.appendChild(out);
      }
      pv.appendChild(card);
    });
    var tl = $('settings-tools');
    clear(tl);
    var ts = (state.tools && state.tools.tools) || [];
    if (!ts.length) tl.appendChild(el('div', 'empty-note', '无工具信息'));
    ts.forEach(function (t) {
      var card = el('div', 'tool-card');
      card.appendChild(el('h4', null, t.name));
      card.appendChild(el('div', 'desc', t.description || ''));
      var pre = el('pre');
      try { pre.textContent = JSON.stringify(t.parameters || {}, null, 2); } catch (e) { pre.textContent = String(t.parameters); }
      card.appendChild(pre);
      tl.appendChild(card);
    });
  }

  /* ---------- 12a) MCP 服务器：状态和它提供的工具 ---------- */
  // 每个服务器一张卡：命令、状态、工具清单。连不上的服务器把原因写出来——
  // 「静默地没有工具」会让人以为是模型的问题。
  function renderMcp() {
    var box = $('settings-mcp');
    if (!box) return;
    clear(box);
    var data = state.mcp || {};
    var servers = data.servers || [];
    var meta = $('mcp-meta');
    if (meta) {
      var up = servers.filter(function (s) { return s.connected; }).length;
      meta.textContent = servers.length ? (up + '/' + servers.length + ' 已连接') : '';
    }
    // 配置在哪个文件里：服务器连不上，多半是文件没写或者写错地方了。
    var pathBox = $('mcp-path');
    if (pathBox) {
      pathBox.textContent = data.path || '（未知的路径）';
      pathBox.classList.toggle('missing', data.file_exists === false);
    }
    if (!servers.length) {
      box.appendChild(el('div', 'empty-note',
        data.configured ? '没有配置 MCP 服务器' : '未配置（在这个文件里加 servers:）'));
      return;
    }
    servers.forEach(function (s) {
      var card = el('div', 'tool-card');
      var h = el('h4', null, s.name);
      h.appendChild(el('span', 'badge ' + (s.connected ? 'yes' : 'no'),
        s.connected ? '已连接' : (s.enabled ? '未连接' : '已禁用')));
      card.appendChild(h);
      var cmd = [s.command].concat(s.args || []).join(' ');
      var r = el('div', 'row');
      r.appendChild(el('span', 'k', '命令'));
      r.appendChild(el('span', 'mono', cmd || '—'));
      card.appendChild(r);
      if (s.connected) {
        var r2 = el('div', 'row');
        r2.appendChild(el('span', 'k', '协议'));
        r2.appendChild(el('span', 'mono', (s.protocol_version || '?') +
          (s.server_name ? ' · ' + s.server_name : '')));
        card.appendChild(r2);
      }
      var err = s.error || s.config_error;
      if (err) {
        var e = el('div', 'desc');
        e.textContent = err;
        card.appendChild(e);
      }
      var tools = s.tools || [];
      if (tools.length) {
        var tl = el('div', 'row');
        tl.appendChild(el('span', 'k', '工具'));
        tl.appendChild(el('span', 'mono', tools.length + ' 个：' +
          tools.map(function (t) { return t.name; }).join(', ')));
        card.appendChild(tl);
      }
      box.appendChild(card);
    });
  }

  /* ---------- 12b) 更新模型：问 provider 现在提供哪些模型 ---------- */
  // 「更新模型」= 问这个 provider 现在提供哪些模型，把每个模型的默认配置列出来，
  // 用户确认后写进 provider.yaml。
  //
  // 两件事都在服务端做：查询用 provider 自己的 api_key（浏览器拿不到），写入也
  // 只动这个 provider 的 models: 块——别的 provider、注释和设置块都不变。
  var MODEL_SOURCE = {
    provider: '提供方给的',
    config: '本机配置里的',
    builtin: '内置表',
    guess: '按名字推断',
    default: '未知'
  };

  function modelNumber(v) {
    var n = parseInt(v, 10);
    return isFinite(n) && n > 0 ? n : 0;
  }

  function updateModelsDialog(p) {
    var body = el('div');
    body.appendChild(el('div', 'desc', '正在向 ' + p.name + ' 查询模型列表…'));
    openDialog('更新模型 · ' + p.name, body, [{ label: '关闭', onClick: closeDialog }]);

    api('api/providers/' + encodeURIComponent(p.name) + '/models').then(function (d) {
      var rows = [];
      var current = {};
      (d.current || []).forEach(function (m) { current[m.id] = m; });
      var list = el('div', 'mdl-list');

      function addRow(m, gone) {
        var row = el('div', 'mdl-row');
        var pick = el('input', 'mdl-pick');
        pick.type = 'checkbox';
        // 提供方已经不再提供的模型默认不勾：想留着就自己勾上。
        pick.checked = !gone;
        row.appendChild(pick);

        var name = el('div', 'mdl-name');
        name.appendChild(el('span', 'mono', m.id));
        if (gone) name.appendChild(el('span', 'badge no', '提供方已不再提供'));
        else if (!m.in_config) name.appendChild(el('span', 'badge yes', '新增'));
        row.appendChild(name);

        var nums = el('div', 'mdl-nums');
        var ctx = el('input', 'ta mdl-num');
        ctx.type = 'number'; ctx.min = '0'; ctx.step = '1024';
        ctx.value = m.max_context_tokens || '';
        ctx.placeholder = '上下文';
        var out = el('input', 'ta mdl-num');
        out.type = 'number'; out.min = '0'; out.step = '1024';
        out.value = m.max_output_tokens || '';
        out.placeholder = '输出上限';
        nums.appendChild(ctx);
        nums.appendChild(out);
        row.appendChild(nums);

        var caps = el('div', 'mdl-caps');
        var boxes = {};
        [['tools', '工具'], ['reasoning', '思考'], ['vision', '视觉']].forEach(function (pair) {
          var lab = el('label', 'mdl-cap');
          var box = el('input');
          box.type = 'checkbox';
          box.checked = pair[0] === 'tools' ? !!m.supports_tools
            : pair[0] === 'reasoning' ? !!m.supports_reasoning : !!m.supports_vision;
          lab.appendChild(box);
          lab.appendChild(el('span', null, pair[1]));
          caps.appendChild(lab);
          boxes[pair[0]] = box;
        });
        row.appendChild(caps);
        row.appendChild(el('div', 'mdl-src', MODEL_SOURCE[m.source] || '未知'));
        list.appendChild(row);
        rows.push({ id: m.id, pick: pick, ctx: ctx, out: out, tools: boxes.tools,
                    reasoning: boxes.reasoning, vision: boxes.vision, note: m.note || '' });
      }

      (d.models || []).forEach(function (m) { addRow(m, false); });
      (d.removed || []).forEach(function (id) {
        addRow(current[id] || { id: id, max_context_tokens: 0, max_output_tokens: 0,
                                supports_tools: true, supports_reasoning: false,
                                supports_vision: false, source: 'config' }, true);
      });

      var content = el('div');
      content.appendChild(el('div', 'desc',
        '模型列表来自 ' + (d.url || '模型列表接口') + '。勾掉不要的模型，改好上下文和输出上限，' +
        '确认后写进 provider.yaml（只改这个 provider 的 models 块）。'));
      if (!rows.length) {
        content.appendChild(el('div', 'empty-note', '这个 provider 没有报告任何模型'));
      } else {
        content.appendChild(list);
      }
      var err = el('div', 'form-error');
      content.appendChild(err);

      function submit() {
        var payload = [];
        rows.forEach(function (r) {
          if (!r.pick.checked) return;
          payload.push({
            id: r.id,
            max_context_tokens: modelNumber(r.ctx.value),
            max_output_tokens: modelNumber(r.out.value),
            supports_tools: r.tools.checked,
            supports_reasoning: r.reasoning.checked,
            supports_vision: r.vision.checked,
            note: r.note
          });
        });
        if (!payload.length) { err.textContent = '至少要留一个模型'; return; }
        err.textContent = '';
        api('api/providers/' + encodeURIComponent(p.name) + '/models',
            { method: 'POST', body: { models: payload } })
          .then(function (r) {
            closeDialog();
            toast('已更新 ' + p.name + ' 的模型列表（' + payload.length + ' 个）');
            // 写完 provider.yaml 会重新加载配置，服务器上的当前模型可能变了
            // （比如刚才那个模型被去掉了）：跟着服务器走。
            loadProviders().then(function () {
              var a = r && r.active;
              if (!a || !a.model) return;
              var still = (state.models || []).some(function (m) {
                return m.provider === a.provider && m.model === a.model;
              });
              var cur = state.model;
              var curStill = cur && (state.models || []).some(function (m) {
                return m.provider === cur.provider && m.model === cur.model;
              });
              if (still && !curStill) {
                state.model = { provider: a.provider, model: a.model };
                renderModelChip();
                renderModelMenu();
              }
            });
          }, function (e) { err.textContent = '写入失败：' + e.message; });
      }

      openDialog('更新模型 · ' + p.name, content, [
        { label: '取消', onClick: closeDialog },
        { label: '写入 provider.yaml', primary: true, onClick: submit }
      ]);
    }, function (e) {
      clear(body);
      body.appendChild(el('div', 'desc', '查询失败：' + e.message));
      body.appendChild(el('div', 'form-error',
        '模型列表接口通常是 ' + (p.api_url || '') + ' 下的 /v1/models；' +
        '也可能是这个 provider 根本不提供这个接口。'));
    });
  }

  /* ---------- 12c) 模型配置：改一个 provider 的每个模型 ---------- */
  //
  // 「更新模型」是问 provider 现在提供哪些模型；这一页是**改配置**：上下文
  // 长度、输出长度、思考强度、温度、top_p / top_k……都写进 provider.yaml 里
  // 这个 provider 自己的 models: 块——别的 provider 和注释一个字不动。
  //
  // 样子参考 deepseek harness 的模型配置页：一个 provider 一张卡，每个模型
  // 一行，点开就能改容量、思考档位和采样参数，保存后热加载生效。
  // 思考强度的候选值。服务端也会给一份（/api/providers 的 reasoning_efforts），
  // 那边是唯一的真相；这里的标签只是给人看的。
  var MODEL_EFFORTS = [
    ['auto', '自动（跟随全局设置）'],
    ['none', '关闭思考（none）——多数网关认这个'],
    ['off', '关闭思考（off）——实测 DeepSeek / MiniMax 收到它都 400'],
    ['minimal', '最低'],
    ['low', '低'],
    ['medium', '中'],
    ['high', '高'],
    ['xhigh', '很高'],
    ['ultra', '超高（ultra，DeepSeek 自己的档位）'],
    ['max', '最高']
  ];
  var MODEL_EFFORT_LABELS = {};
  MODEL_EFFORTS.forEach(function (pair) { MODEL_EFFORT_LABELS[pair[0]] = pair[1]; });

  // 容量可以写 128K / 1M：抄来的配置大多这么写。
  function parseTokenCount(v) {
    var s = String(v == null ? '' : v).trim().toLowerCase().replace(/[\s,_]/g, '');
    if (!s) return 0;
    var m = /^(\d*\.?\d+)([km])?$/.exec(s);
    if (!m) return NaN;
    var n = parseFloat(m[1]);
    if (!isFinite(n) || n < 0) return NaN;
    if (m[2] === 'k') n *= 1024;
    else if (m[2] === 'm') n *= 1048576;
    return Math.round(n);
  }

  function fmtTokenCount(n) {
    n = Number(n) || 0;
    if (n <= 0) return '—';
    if (n >= 1048576 && n % 1048576 === 0) return (n / 1048576) + 'M';
    if (n >= 1024 && n % 1024 === 0) return (n / 1024) + 'K';
    return String(n);
  }

  // 一个数字输入框：空 = 不设置（写进 yaml 时就不带这个键）。
  //
  // 容量（上下文/输出长度）是文本框而不是数字框：数字框只收纯数字，写不进
  // 「128K」「1M」这种写法——抄来的配置大多这么写。inputmode 让手机上的
  // 键盘还是数字键盘。
  function mcfgNum(label, value, placeholder, step, min, asText) {
    var wrap = el('label', 'mcfg-field');
    wrap.appendChild(el('span', 'mcfg-lab', label));
    var input = el('input', 'ta mcfg-num');
    if (asText) {
      input.type = 'text';
      input.inputMode = 'numeric';
    } else {
      input.type = 'number';
      input.step = String(step || 1);
      input.min = String(min == null ? 0 : min);
    }
    input.value = (value == null || value === '') ? '' : String(value);
    input.placeholder = placeholder || '';
    wrap.appendChild(input);
    return { wrap: wrap, input: input };
  }

  function modelConfigDialog(p) {
    var all = (state.providers && state.providers.providers) || [];
    var prov = null;
    for (var i = 0; i < all.length; i++) {
      if (all[i].name === p.name) { prov = all[i]; break; }
    }
    if (!prov) { toast('这个提供方的信息不在了，刷新一下页面'); return; }

    var infos = prov.model_info || {};
    var names = (prov.models || []).slice();
    Object.keys(infos).forEach(function (n) {
      if (names.indexOf(n) < 0) names.push(n);
    });

    var body = el('div');
    body.appendChild(el('div', 'desc',
      '这个提供方的每个模型能配什么。改完写进 provider.yaml 里 ' + p.name +
      ' 的 models 块——别的提供方、注释和设置都不动。第一个模型是这个提供方的默认模型。'));

    // 预设：一键把这个提供方所有模型的同一类参数填好。
    var PRESETS = [
      { id: 'think', name: '全力思考', desc: '打开思考能力，思考强度设为「高」', apply: function (m) {
          m.reasoning.checked = true; m.effort.value = 'high'; } },
      // 「关闭思考」= **要求**网关别想，所以强度写 none（实测 DeepSeek 认 none，
      // 认 off 会 400）。而且「思考」那一格必须**勾着**——不勾的话 tea_2 压根不会
      // 把这个字段发出去（模型级的值受 supports_reasoning 闸门约束），网关于是按
      // 自己的默认来，照样思考。原来的写法（取消勾选 + 填 off）两处都落空：
      // 字段没上线，而 off 这个拼法 DeepSeek / MiniMax 都不认。
      // 这个预设只对**认 none 的网关**管用：MiniMax 的 M3.1/M4 强制思考（给 none
      // 也 400），M3 不认这个字段（要 extra_body 的 thinking:disabled）。
      { id: 'nothink', name: '关闭思考', desc: '强度设为 none，要求网关别想（网关不认会报错）', apply: function (m) {
          m.reasoning.checked = true; m.effort.value = 'none'; } },
      { id: 'text', name: '纯文本', desc: '不看图', apply: function (m) {
          m.vision.checked = false; } },
      { id: 'stable', name: '采样：稳定', desc: 'temperature 0.2 / top_p 0.9', apply: function (m) {
          m.temp.input.value = '0.2'; m.topP.input.value = '0.9'; } },
      { id: 'free', name: '采样：发散', desc: 'temperature 1.0 / top_p 0.95', apply: function (m) {
          m.temp.input.value = '1'; m.topP.input.value = '0.95'; } }
    ];
    var presetRow = el('div', 'mcfg-presets');
    presetRow.appendChild(el('span', 'mcfg-lab', '预设'));
    PRESETS.forEach(function (preset) {
      var b = btn('btn', preset.name, function () {
        rows.forEach(function (r) { if (!r.removed) preset.apply(r); });
        rows.forEach(function (r) { r.refresh(); });
        toast('已套用「' + preset.name + '」，保存后生效');
      });
      b.title = preset.desc;
      presetRow.appendChild(b);
    });
    body.appendChild(presetRow);

    var list = el('div', 'mcfg-list');
    var rows = [];

    function makeRow(name, info, isDefault) {
      info = info || {};
      var row = el('div', 'mcfg-row');
      var head = el('div', 'mcfg-head');
      var caret = el('button', 'mcfg-caret', '▸');
      caret.type = 'button';
      caret.title = '展开 / 收起';
      head.appendChild(caret);
      var nm = el('div', 'mcfg-name');
      nm.appendChild(el('span', 'mono', name));
      var defBadge = el('span', 'badge yes', '默认');
      defBadge.classList.add('hidden');
      nm.appendChild(defBadge);
      head.appendChild(nm);
      var sum = el('div', 'mcfg-sum');
      head.appendChild(sum);
      var acts = el('div', 'mcfg-acts');
      var defBtn = btn('btn mcfg-act', '设为默认', function () {
        rows.forEach(function (r) { r.isDefault = (r === entry); });
        rows.forEach(function (r) { r.refresh(); });
      });
      var delBtn = btn('btn mcfg-act', '删除', function () {
        if (!entry.removed) {
          entry.removed = true;
          delBtn.textContent = '撤销';
          delBtn.classList.add('mcfg-danger');
          row.classList.add('mcfg-removed');
          toast('保存后这个模型会从 ' + p.name + ' 里去掉');
        } else {
          entry.removed = false;
          delBtn.textContent = '删除';
          delBtn.classList.remove('mcfg-danger');
          row.classList.remove('mcfg-removed');
        }
      });
      acts.appendChild(defBtn);
      acts.appendChild(delBtn);
      head.appendChild(acts);
      row.appendChild(head);

      var form = el('div', 'mcfg-form');
      var ctx = mcfgNum('上下文长度', info.max_context_tokens || '', '128K / 1048576', 1024, 0, true);
      var out = mcfgNum('输出长度', info.max_output_tokens || '', '8K / 8192', 1024, 0, true);
      form.appendChild(ctx.wrap);
      form.appendChild(out.wrap);

      // 思考强度：下拉里是常见档位，也能自己填一个（网关各有各的叫法）。
      var effortWrap = el('label', 'mcfg-field');
      effortWrap.appendChild(el('span', 'mcfg-lab', '思考强度'));
      var effort = el('input', 'ta mcfg-text');
      effort.type = 'text';
      // `input.list` is a read-only getter: the attribute is the way in.
      effort.setAttribute('list', 'mcfg-effort-list');
      effort.value = info.reasoning_effort || 'auto';
      effort.placeholder = 'auto';
      effortWrap.appendChild(effort);
      var effortHint = el('span', 'mcfg-hint', '');
      effortWrap.appendChild(effortHint);
      form.appendChild(effortWrap);

      var temp = mcfgNum('温度', info.has_temperature ? info.temperature : '', '不设置', 0.05, 0);
      var topP = mcfgNum('top_p', info.has_top_p ? info.top_p : '', '不设置', 0.01, 0);
      var topK = mcfgNum('top_k', info.has_top_k ? info.top_k : '', '不设置', 1, 0);
      form.appendChild(temp.wrap);
      form.appendChild(topP.wrap);
      form.appendChild(topK.wrap);

      var freq = mcfgNum('频率惩罚', info.has_frequency_penalty ? info.frequency_penalty : '', '不设置', 0.1, -2);
      var pres = mcfgNum('存在惩罚', info.has_presence_penalty ? info.presence_penalty : '', '不设置', 0.1, -2);
      var seed = mcfgNum('随机种子', info.has_seed ? info.seed : '', '不设置', 1, 0);
      form.appendChild(freq.wrap);
      form.appendChild(pres.wrap);
      form.appendChild(seed.wrap);

      var noteWrap = el('label', 'mcfg-field mcfg-wide');
      noteWrap.appendChild(el('span', 'mcfg-lab', '备注'));
      var note = el('input', 'ta mcfg-text');
      note.type = 'text';
      note.value = info.note || '';
      note.placeholder = '给自己看的说明';
      noteWrap.appendChild(note);
      form.appendChild(noteWrap);

      var caps = el('div', 'mcfg-field mcfg-wide');
      caps.appendChild(el('span', 'mcfg-lab', '能力'));
      var capRow = el('div', 'mcfg-caps');
      var tools = el('input'), reasoning = el('input'), vision = el('input');
      tools.type = 'checkbox'; reasoning.type = 'checkbox'; vision.type = 'checkbox';
      tools.checked = info.supports_tools !== false;
      reasoning.checked = !!info.supports_reasoning;
      vision.checked = !!info.supports_vision;
      [['tools', '工具调用', tools], ['reasoning', '思考', reasoning], ['vision', '看图', vision]]
        .forEach(function (pair) {
          var lab = el('label', 'mdl-cap');
          lab.appendChild(pair[2]);
          lab.appendChild(el('span', null, pair[1]));
          capRow.appendChild(lab);
        });
      caps.appendChild(capRow);
      form.appendChild(caps);
      row.appendChild(form);

      var entry = {
        name: name, row: row, removed: false, isDefault: !!isDefault,
        ctx: ctx.input, out: out.input, effort: effort, temp: temp.input,
        topP: topP.input, topK: topK.input, freq: freq.input, pres: pres.input,
        seed: seed.input, note: note, tools: tools, reasoning: reasoning, vision: vision
      };

      function refresh() {
        defBadge.classList.toggle('hidden', !entry.isDefault);
        defBtn.classList.toggle('hidden', entry.isDefault);
        var parts = [];
        parts.push('上下文 ' + fmtTokenCount(parseTokenCount(ctx.input.value)));
        parts.push('输出 ' + fmtTokenCount(parseTokenCount(out.input.value)));
        if (effort.value.trim() && effort.value.trim() !== 'auto') {
          parts.push('思考 ' + effort.value.trim());
        }
        if (temp.input.value !== '') parts.push('温度 ' + temp.input.value);
        if (topP.input.value !== '') parts.push('top_p ' + topP.input.value);
        if (topK.input.value !== '') parts.push('top_k ' + topK.input.value);
        sum.textContent = parts.join(' · ');
        // 模型级的 auto 是「跟随全局设置」，不是「一定不发这个字段」——
        // 全局那层设成 high 时，这个模型就会真的把 high 发出去。
        var ev = effort.value.trim();
        if (!reasoning.checked) {
          effortHint.textContent = '没勾「思考」，这个值不会发给 provider';
        } else if (!ev || ev === 'auto') {
          effortHint.textContent = 'auto = 跟随全局设置；全局那层也是 auto 时才不发这个字段';
        } else if (ev === 'none' || ev === 'off') {
          effortHint.textContent = '「不思考」要网关认这个拼法：实测 DeepSeek 认 none'
            + '（写 off 会 400）；MiniMax 的 M3.1/M4 强制思考（给 none 也 400），'
            + 'M3 要 extra_body 的 thinking:disabled';
        } else {
          effortHint.textContent = '';
        }
        effortHint.classList.toggle('warn', !reasoning.checked || ev === 'none' || ev === 'off');
      }
      entry.refresh = refresh;

      caret.onclick = function () {
        row.classList.toggle('mcfg-open');
        caret.textContent = row.classList.contains('mcfg-open') ? '▾' : '▸';
      };
      ['input', 'change'].forEach(function (ev) {
        [ctx.input, out.input, effort, temp.input, topP.input, topK.input,
         freq.input, pres.input, seed.input, reasoning].forEach(function (n) {
          n.addEventListener(ev, refresh);
        });
      });
      refresh();
      return entry;
    }

    names.forEach(function (n, idx) {
      var r = makeRow(n, infos[n], idx === 0);
      rows.push(r);
      list.appendChild(r.row);
    });
    if (!rows.length) {
      list.appendChild(el('div', 'empty-note', '这个提供方还没有模型——在下面加一个'));
    }
    body.appendChild(list);

    // 加一个模型：只要 id，别的先空着。
    var addRow = el('div', 'mcfg-add');
    var addInput = el('input', 'ta mcfg-text');
    addInput.type = 'text';
    addInput.placeholder = '模型 id，例如 deepseek-chat';
    addRow.appendChild(addInput);
    addRow.appendChild(btn('btn', '添加模型', function () {
      var id = addInput.value.trim();
      if (!id) { addInput.focus(); return; }
      for (var i = 0; i < rows.length; i++) {
        if (rows[i].name === id) { toast('这个模型已经在列表里了'); return; }
      }
      var r = makeRow(id, { supports_tools: true }, false);
      rows.push(r);
      list.appendChild(r.row);
      r.row.classList.add('mcfg-open');
      addInput.value = '';
    }));
    body.appendChild(addRow);

    var err = el('div', 'form-error');
    body.appendChild(err);

    function numOrNull(input) {
      var s = String(input.value).trim();
      if (s === '') return null;
      var n = Number(s);
      return isFinite(n) ? n : null;
    }

    function submit() {
      var payload = [];
      rows.forEach(function (r) {
        if (r.removed) { payload.push({ id: r.name, remove: true }); return; }
        var m = {
          id: r.name,
          max_context_tokens: parseTokenCount(r.ctx.value) || 0,
          max_output_tokens: parseTokenCount(r.out.value) || 0,
          reasoning_effort: r.effort.value.trim() || 'auto',
          supports_tools: r.tools.checked,
          supports_reasoning: r.reasoning.checked,
          supports_vision: r.vision.checked,
          temperature: numOrNull(r.temp),
          top_p: numOrNull(r.topP),
          top_k: numOrNull(r.topK),
          frequency_penalty: numOrNull(r.freq),
          presence_penalty: numOrNull(r.pres),
          seed: numOrNull(r.seed),
          note: r.note.value.trim()
        };
        if (r.isDefault) m.default = true;
        payload.push(m);
      });
      var live = rows.filter(function (r) { return !r.removed; });
      if (!live.length) { err.textContent = '至少要留一个模型'; return; }
      // 容量必须能写成数字：128K / 1M 都行，别的写法会被服务端拒绝。
      for (var i = 0; i < live.length; i++) {
        var c = parseTokenCount(live[i].ctx.value);
        var o = parseTokenCount(live[i].out.value);
        if (isNaN(c) || isNaN(o)) {
          err.textContent = '模型 ' + live[i].name +
            ' 的上下文/输出长度看不懂（可以写 128K 或 1048576）';
          return;
        }
      }
      err.textContent = '';
      api('api/providers/' + encodeURIComponent(p.name) + '/models',
          { method: 'PUT', body: { models: payload } })
        .then(function (r) {
          closeDialog();
          toast('已保存 ' + p.name + ' 的模型配置');
          loadProviders().then(function () {
            // 换默认模型以后，服务器上的当前模型可能已经变了：跟着服务器走。
            var a = r && r.active;
            if (!a || !a.model) return;
            var still = (state.models || []).some(function (m) {
              return m.provider === a.provider && m.model === a.model;
            });
            var cur = state.model;
            var curStill = cur && (state.models || []).some(function (m) {
              return m.provider === cur.provider && m.model === cur.model;
            });
            if (still && !curStill) {
              state.model = { provider: a.provider, model: a.model };
              renderModelChip();
              renderModelMenu();
            }
          });
        }, function (e) { err.textContent = '保存失败：' + e.message; });
    }

    openDialog('模型配置 · ' + p.name, body, [
      { label: '取消', onClick: closeDialog },
      { label: '保存到 provider.yaml', primary: true, onClick: submit }
    ]);

    // 思考强度的候选值（datalist）：常见档位 + 自己填。服务端给的那份是
    // 唯一的真相，这里只是给它配上中文标签。
    var efforts = (state.providers && state.providers.reasoning_efforts) ||
      MODEL_EFFORTS.map(function (pair) { return pair[0]; });
    var dl = document.createElement('datalist');
    dl.id = 'mcfg-effort-list';
    efforts.forEach(function (v) {
      var o = document.createElement('option');
      o.value = v;
      o.label = MODEL_EFFORT_LABELS[v] || v;
      dl.appendChild(o);
    });
    body.appendChild(dl);
  }

  /* ---------- 12d) 终端（这台机器上的 shell） ----------
     这不是 agent 的功能，也不经过模型：浏览器直接驱动这台机器上的一个 shell
     （Linux 上是 bash，Windows 上是 PowerShell），它跑在一个真正的终端
     （pty / ConPTY）上。前端这一半是一个小型的 VT100 模拟器：把服务端送来的
     字节按终端的规则画出来，再把键盘变成字节送回去。 */
  /* The VT engine itself lives in web/term.js: the terminal that the tunnel
     carries drives the same one, so the two screens behave identically.
     Loaded before app.js (see index.html). */
  var TeaTerm = window.TeaTerm || {};
  var TermScreen = TeaTerm.TermScreen;
  var termLineHtml = TeaTerm.termLineHtml;
  var termSpan = TeaTerm.termSpan;
  var termColor = TeaTerm.termColor;
  var termDefaultStyle = TeaTerm.termDefaultStyle;
  var termCloneStyle = TeaTerm.termCloneStyle;
  var SHELL_KEYS = TeaTerm.SHELL_KEYS;
  // A function (not a variable): the browser tests read it through
  // window.teaShellKeyBytes, which is assigned further down.
  function shellKeyBytes(e) { return TeaTerm.keyBytes(e); }

  /* ---- 会话：和服务器上的那个 shell 对话 ---- */
  var shell = {
    cap: null,        // GET /api/shell 的结果
    id: '',           // 当前的会话
    cursor: 0,        // 已经读到第几个字节
    term: null,       // 终端模拟器
    ended: false,
    pumping: false,
    size: { cols: 80, rows: 24 },
    decoder: null,
    charW: 8,         // 一个字符有多宽（像素），画光标要用
    lineH: 18         // 一行有多高（像素）
  };
  // The browser tests drive the terminal through these handles: they check the
  // emulator's own state instead of guessing from the pixels.
  try {
    window.teaShell = shell;
    window.teaTermScreen = TermScreen;
    window.teaShellKeyBytes = shellKeyBytes;
    window.teaShellSelText = shellSelectedText;   // 选区里的文字（测试要看）
  } catch (e) { /* ignore */ }

  function shellBytes(b64) {
    var bin = atob(b64 || '');
    var out = new Uint8Array(bin.length);
    for (var i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
    return out;
  }

  // UTF-8 解码：两个块之间可能有半个字符，所以要能续上。
  function shellMakeDecoder() {
    if (typeof TextDecoder !== 'undefined') {
      var td = new TextDecoder('utf-8');
      return function (bytes) { return td.decode(bytes, { stream: true }); };
    }
    var pending = [];
    return function (bytes) {
      var buf = pending.concat(Array.prototype.slice.call(bytes));
      var out = '';
      var i = 0;
      while (i < buf.length) {
        var b = buf[i];
        var need = 0;
        var code = 0;
        if (b < 0x80) { code = b; need = 0; }
        else if ((b & 0xE0) === 0xC0) { code = b & 0x1F; need = 1; }
        else if ((b & 0xF0) === 0xE0) { code = b & 0x0F; need = 2; }
        else if ((b & 0xF8) === 0xF0) { code = b & 0x07; need = 3; }
        else { out += '�'; i++; continue; }
        if (i + need >= buf.length) break;          // 半个字符：等下一块
        var ok = true;
        for (var k = 1; k <= need; k++) {
          var c = buf[i + k];
          if ((c & 0xC0) !== 0x80) { ok = false; break; }
          code = (code << 6) | (c & 0x3F);
        }
        if (!ok) { out += '�'; i++; continue; }
        if (code > 0xFFFF) {
          code -= 0x10000;
          out += String.fromCharCode(0xD800 + (code >> 10), 0xDC00 + (code & 0x3FF));
        } else {
          out += String.fromCharCode(code);
        }
        i += need + 1;
      }
      pending = buf.slice(i);
      return out;
    };
  }

  function shellNote(text, warn) {
    var node = $('shell-note');
    if (!node) return;
    node.textContent = text || '';
    node.classList.toggle('warn', !!warn);
  }

  function shellMeta(text) {
    var node = $('shell-meta');
    if (node) node.textContent = text || '';
  }

  // 画面上显示的是哪一段：回滚缓冲 + 当前屏幕的最后几行（往前翻由 viewOffset 管）
  function shellViewWindow() {
    var t = shell.term;
    if (!t) return { start: 0, end: 0 };
    var total = t.back.length + t.lines.length;
    var end = Math.max(0, total - t.viewOffset);
    var start = Math.max(0, end - t.rows);
    return { start: start, end: end };
  }

  function shellRender() {
    if (!shell.term) return;
    var rows = $('shell-rows');
    if (!rows) return;
    var all = shell.term.back.concat(shell.term.lines);
    var win = shellViewWindow();
    var start = win.start;
    var end = win.end;
    var cols = shell.term.cols;
    var sel = (shell.sel && shell.sel.active) ? shell.sel : null;
    var html = [];
    for (var i = start; i < end; i++) {
      var from = -1, to = -1;
      if (sel) {
        // 选区记的是绝对位置（行号 * 列数 + 列号），这里换算成这一行里的格号
        var rowFrom = (shell.term.dropped + i) * cols;
        var a = Math.max(sel.from, rowFrom) - rowFrom;
        var b = Math.min(sel.to, rowFrom + cols) - rowFrom;
        if (b > a) { from = a; to = b; }
      }
      html.push('<div class="term-row">' + termLineHtml(all[i], from, to) + '</div>');
    }
    rows.innerHTML = html.join('');
    var screen = $('shell-screen');
    if (screen && shell.term.viewOffset === 0) screen.scrollTop = screen.scrollHeight;
    shellCursorUpdate();
  }

  /* ---- 选区：鼠标选文字 ------------------------------------------------
     浏览器自己的选区在这里用不了：画面每次输出都会重建（innerHTML），原生
     选区当场就没了。所以自己实现一套：
       · 选区记「绝对位置」= 行号 * 列数 + 列号；
       · 行号是稳的：内容滚进回滚缓冲时行号不变，只有回滚缓冲满了丢掉最老的
         一行时才有 dropped 补偿，所以新输出不会把选区冲掉；
       · 命中测试用 DOM 量宽度（中文在等宽字体里占两格，按格子数算会偏）；
       · 高亮画在行里的 span 上（跟着文字流走，宽度自然对得上）。 */

  // 选区状态放在 shell 上（不是 DOM 上）：画面重建以后还在。
  // anchor/head 记的是「边界」：第几个字符之前（caret 从 0 到 cols）。
  // 选中的格子是 [from, to) 这一段。
  shell.sel = {
    active: false,        // 有没有选区
    dragging: false,      // 鼠标是不是还按着
    anchor: { id: 0, caret: 0 },
    head: { id: 0, caret: 0 },
    from: 0, to: 0        // 绝对位置（半开区间）
  };

  function shellSelUpdate(anchor, head) {
    var s = shell.sel;
    var cols = shell.term.cols;
    s.anchor = anchor;
    s.head = head;
    var p1 = anchor.id * cols + anchor.caret;
    var p2 = head.id * cols + head.caret;
    s.from = Math.min(p1, p2);
    s.to = Math.max(p1, p2);
    s.active = s.to > s.from;
  }

  // 边界不能超出这一行
  function shellCaret(id, caret) {
    var cols = shell.term.cols;
    if (caret < 0) caret = 0;
    if (caret > cols) caret = cols;
    return { id: id, caret: caret };
  }

  function shellSelClear() {
    var s = shell.sel;
    if (!s) return;
    var had = s.active;
    s.active = false;
    s.dragging = false;
    s.from = 0;
    s.to = 0;
    if (had) shellRender();
  }

  // 选区里的文字。行尾的空格不要（复制命令时那些空格没用）。
  function shellSelectedText() {
    var t = shell.term;
    var s = shell.sel;
    if (!t || !s || !s.active || s.to <= s.from) return '';
    var all = t.back.concat(t.lines);
    var cols = t.cols;
    var out = [];
    var firstId = Math.floor(s.from / cols);
    var lastId = Math.floor((s.to - 1) / cols);
    for (var id = firstId; id <= lastId; id++) {
      var k = id - t.dropped;
      if (k < 0 || k >= all.length) continue;
      var line = all[k] || [];
      var rowFrom = id * cols;
      var a = Math.max(s.from - rowFrom, 0);
      var b = Math.min(s.to - rowFrom, cols);
      var text = '';
      for (var c = a; c < b; c++) {
        var cell = line[c];
        text += (cell && cell.c != null) ? cell.c : ' ';
      }
      out.push(text.replace(/[ \t]+$/, ''));
    }
    return out.join('\n');
  }

  // 指针落在画面上的第几行第几格
  function shellCellAt(clientX, clientY) {
    var rows = $('shell-rows');
    if (!rows || !shell.term) return null;
    var rowEls = rows.children;
    if (!rowEls.length) return null;
    var idx = -1;
    var el = document.elementFromPoint(clientX, clientY);
    while (el && el.parentNode && el.parentNode !== rows) el = el.parentNode;
    if (el && el.parentNode === rows) {
      for (var i = 0; i < rowEls.length; i++) {
        if (rowEls[i] === el) { idx = i; break; }
      }
    }
    if (idx < 0) {
      // 落在行与行的缝里：按行高算
      var rowsRect = rows.getBoundingClientRect();
      var lineH = shell.lineH > 0 ? shell.lineH : 18;
      idx = Math.floor((clientY - rowsRect.top) / lineH);
    }
    if (idx < 0) idx = 0;
    if (idx >= rowEls.length) idx = rowEls.length - 1;
    var cols = shell.term.cols;
    var hit = shellColInRow(rowEls[idx], clientX);
    var col = hit.col;
    if (col > cols) col = cols;
    if (col < 0) col = 0;
    var win = shellViewWindow();
    return { id: shell.term.dropped + win.start + idx, col: col, after: hit.after,
             rowIndex: idx };
  }

  // 一行里指针落在第几个字符（行里一个格子正好一个字符，所以字符下标 = 格号）。
  // 用 DOM 量宽度：中文在等宽字体里占两格，按格子数算会偏。
  // 返回 {col, after}：col 是字符下标，after = 指针在这个字符的右半边。
  function shellColInRow(el, clientX) {
    var text = el.textContent || '';
    if (!text.length) return { col: 0, after: false };
    var parts = [];
    var walker = document.createTreeWalker(el, NodeFilter.SHOW_TEXT, null);
    var node, base = 0;
    while ((node = walker.nextNode())) {
      parts.push({ node: node, base: base, len: node.nodeValue.length });
      base += node.nodeValue.length;
    }
    for (var p = 0; p < parts.length; p++) {
      var it = parts[p];
      var range = document.createRange();
      range.selectNodeContents(it.node);
      var rect = range.getBoundingClientRect();
      if (!rect.width && !rect.height) continue;
      if (clientX < rect.left) return { col: it.base, after: false };
      if (clientX <= rect.right) {
        var lo = 0, hi = it.len;
        while (lo < hi) {
          var mid = (lo + hi + 1) >> 1;
          range.setStart(it.node, 0);
          range.setEnd(it.node, mid);
          var r2 = range.getBoundingClientRect();
          if (r2.right <= clientX) lo = mid; else hi = mid - 1;
        }
        var after = true;
        if (lo < it.len) {
          range.setStart(it.node, lo);
          range.setEnd(it.node, lo + 1);
          var cr = range.getBoundingClientRect();
          after = clientX >= (cr.left + cr.right) / 2;
        }
        return { col: it.base + lo, after: after };
      }
    }
    return { col: text.length, after: true };
  }

  // 单词：字母、数字、下划线、连字符、点（跟浏览器一样，"tea-sel-marker" 算一个词）
  var SHELL_WORD_RE = /[A-Za-z0-9_.\-\u00c0-\uffff]/;

  // 单词的范围（双击选词）
  function shellWordRange(line, col) {
    var len = line.length;
    if (!len) return { from: 0, to: 0 };
    if (col >= len) col = len - 1;
    if (col < 0) col = 0;
    var isWord = function (c) { return !!c && SHELL_WORD_RE.test(c); };
    var head = line[col] ? line[col].c : ' ';
    if (!isWord(head)) return { from: col, to: col + 1 };   // 不是单词就选这一个字符
    var a = col, b = col;
    while (a > 0 && isWord(line[a - 1] ? line[a - 1].c : '')) a--;
    while (b < len - 1 && isWord(line[b + 1] ? line[b + 1].c : '')) b++;
    return { from: a, to: b + 1 };
  }

  // 连点的次数（双击选词、三击选行）。浏览器给的 detail 不可靠，自己数。
  var shellClick = { count: 0, time: 0, id: -1, col: -1 };

  function shellMouseDown(e) {
    if (e.button !== 0 || !shell.term) return;
    e.preventDefault();          // 不要浏览器的原生选区；焦点我们自己给回去
    shellFocus();
    var cell = shellCellAt(e.clientX, e.clientY);
    if (!cell) return;
    var now = Date.now();
    if (shellClick.id === cell.id && shellClick.col === cell.col && now - shellClick.time < 450) {
      shellClick.count++;
    } else {
      shellClick.count = 1;
    }
    shellClick.time = now;
    shellClick.id = cell.id;
    shellClick.col = cell.col;
    var t = shell.term;
    if (shellClick.count >= 3) {
      // 三击：整行
      shellSelUpdate(shellCaret(cell.id, 0), shellCaret(cell.id, t.cols));
    } else if (shellClick.count === 2) {
      // 双击：一个词
      var all = t.back.concat(t.lines);
      var k = cell.id - t.dropped;
      var wr = shellWordRange((k >= 0 && k < all.length) ? all[k] : [], cell.col);
      shellSelUpdate(shellCaret(cell.id, wr.from), shellCaret(cell.id, wr.to));
    } else {
      // 单击：落一个边界（指针在字符的哪半边，边界就在哪边）
      var at = cell.after ? cell.col + 1 : cell.col;
      shellSelUpdate(shellCaret(cell.id, at), shellCaret(cell.id, at));
    }
    shell.sel.dragging = true;
    shellRender();
  }

  function shellMouseMove(e) {
    var s = shell.sel;
    if (!s || !s.dragging) return;
    shellAutoScroll(e.clientY);
    var cell = shellCellAt(e.clientX, e.clientY);
    if (!cell) return;
    var cols = shell.term.cols;
    // 往后拖：指针压着的那个字符要算进来；往前拖：算到那个字符之前。
    var anchorRaw = s.anchor.id * cols + s.anchor.caret;
    var headRaw = cell.id * cols + cell.col;
    var caret = headRaw >= anchorRaw ? cell.col + 1 : cell.col;
    if (s.head.id === cell.id && s.head.caret === caret) return;   // 没动就不重画
    shellSelUpdate(s.anchor, shellCaret(cell.id, caret));
    shellRender();
  }

  function shellMouseUp(e) {
    var s = shell.sel;
    if (!s || !s.dragging) return;
    s.dragging = false;
    var text = shellSelectedText();
    if (text) shellCopy(text);       // 选完就复制（省一次 Ctrl+C）
  }

  // 拖到上下边缘时把画面挪一点（不然看不到的地方选不到）
  function shellAutoScroll(clientY) {
    var screen = $('shell-screen');
    if (!screen) return;
    var rect = screen.getBoundingClientRect();
    var edge = 26;
    if (clientY < rect.top + edge) screen.scrollTop -= 14;
    else if (clientY > rect.bottom - edge) screen.scrollTop += 14;
  }

  // 复制到剪贴板。navigator.clipboard 只在安全上下文（https / localhost）里有，
  // 所以还留一条老路（execCommand）。
  function shellCopy(text) {
    if (!text) { toast('没有选中文字'); return; }
    var finish = function (ok) {
      shellFocus();                 // 复制用的临时文本框会抢焦点，要还回来
      if (ok) toast('已复制 ' + text.length + ' 个字符');
      else toast('复制失败：浏览器不让写剪贴板', 3200);
    };
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () { finish(true); },
        function () { finish(legacyCopy(text)); });
    } else finish(legacyCopy(text));
  }

  // 选整个画面（工具栏的「复制」在没有选区时用它）
  function shellSelectScreen() {
    var t = shell.term;
    if (!t) return '';
    var win = shellViewWindow();
    if (win.end <= win.start) return '';
    var firstId = t.dropped + win.start;
    var lastId = t.dropped + win.end - 1;
    shellSelUpdate(shellCaret(firstId, 0), shellCaret(lastId, t.cols));
    shellRender();
    return shellSelectedText();
  }

  function shellCopyClick() {
    var text = shellSelectedText();
    if (!text) {
      text = shellSelectScreen();
      if (!text) { toast('画面是空的'); return; }
    }
    shellCopy(text);
  }

  // 粘贴（右键菜单用）
  function shellPaste() {
    if (!shell.id || shell.ended) { toast('没有 shell 会话'); return; }
    if (navigator.clipboard && navigator.clipboard.readText) {
      navigator.clipboard.readText().then(function (text) {
        if (!text) return;
        shellSend(text.replace(/\r\n/g, '\r').replace(/\n/g, '\r'));
      }, function () {
        toast('浏览器不让读剪贴板：用 Ctrl+V 粘贴', 3000);
      });
    } else {
      toast('浏览器不让读剪贴板：用 Ctrl+V 粘贴', 3000);
    }
  }

  // ---- 右键菜单 --------------------------------------------------------
  function shellMenuClose() {
    var m = $('shell-menu');
    if (m) m.classList.add('hidden');
  }

  function shellMenuOpen(x, y) {
    var m = $('shell-menu');
    if (!m) return;
    var hasSel = !!shellSelectedText();
    var items = [
      { label: hasSel ? '复制' : '复制整个画面', action: function () {
          var text = shellSelectedText();
          if (!text) text = shellSelectScreen();
          shellCopy(text);
        } },
      { label: '粘贴', action: shellPaste },
      { label: '全选画面', action: function () { shellSelectScreen(); } }
    ];
    m.innerHTML = '';
    items.forEach(function (it) {
      var b = document.createElement('button');
      b.className = 'ctx-item';
      b.type = 'button';
      b.textContent = it.label;
      b.onclick = function (ev) { ev.stopPropagation(); shellMenuClose(); it.action(); };
      m.appendChild(b);
    });
    m.classList.remove('hidden');
    var rect = m.getBoundingClientRect();
    var left = Math.min(x, window.innerWidth - rect.width - 8);
    var top = Math.min(y, window.innerHeight - rect.height - 8);
    m.style.left = Math.max(8, left) + 'px';
    m.style.top = Math.max(8, top) + 'px';
  }

  // ---- 光标 ------------------------------------------------------------
  // 光标是一个会眨的方块，画在屏幕**上面**（不是画在行里：行是每次输出重建
  // 的，动画跟着重建就会一直停在同一相位，看起来不闪）。程序用 CSI ?25l
  // 藏它的时候（比如 PSReadLine 在重画的那一瞬间），这里也跟着藏。
  function shellCursorUpdate() {
    var cursor = $('term-cursor');
    var screen = $('shell-screen');
    var rows = $('shell-rows');
    if (!cursor || !screen || !rows || !shell.term) return;
    if (!shell.term.cursorVisible) {
      cursor.classList.add('hidden');
      return;
    }
    var all = shell.term.back.concat(shell.term.lines);
    var end = Math.max(0, all.length - shell.term.viewOffset);
    var start = Math.max(0, end - shell.term.rows);
    var row = shell.term.back.length + shell.term.cy;
    if (row < start || row >= end) {
      cursor.classList.add('hidden');   // 光标滚出屏幕了
      return;
    }
    var line = all[row];
    var cell = line ? line[shell.term.cx] : null;
    cursor.textContent = (cell && cell.c) ? cell.c : ' ';
    var sRect = screen.getBoundingClientRect();
    var rRect = rows.getBoundingClientRect();
    cursor.style.left = Math.round(rRect.left - sRect.left + shell.term.cx * shell.charW) + 'px';
    cursor.style.top = Math.round(rRect.top - sRect.top + (row - start) * shell.lineH) + 'px';
    cursor.style.width = Math.round(shell.charW) + 'px';
    cursor.style.height = Math.round(shell.lineH) + 'px';
    cursor.classList.remove('hidden');
    // 那个看不见的输入框跟着光标走：输入法的候选词窗口要出现在光标旁边，
    // 不然它老是在屏幕的角落里。
    var input = $('shell-input');
    if (input) {
      input.style.left = cursor.style.left;
      input.style.top = cursor.style.top;
    }
  }

  function shellApplyCapability(cap) {
    shell.cap = cap || null;
    var nav = $('nav-shell');
    var ok = !!(cap && cap.available);
    if (nav) nav.classList.toggle('hidden', !ok);
    if (!ok) {
      if (state.view === 'shell') showView('chat');
      shellNote(cap && cap.reason ? cap.reason : '这台机器上没有可用的终端', true);
    } else if (cap && cap.upload_max_text) {
      // Say the limit where the upload happens, not only in the error after a
      // 100 MB attempt.
      var up = $('shell-upload');
      if (up) up.title = '把本机上的文件传到这个机器上（上限 ' + cap.upload_max_text + '）';
    }
    return ok;
  }

  function shellLoadCapability() {
    return api('api/shell').then(function (cap) {
      shellApplyCapability(cap);
      return cap;
    }, function () {
      shellApplyCapability({ available: false, reason: '服务端没有回答终端的探测请求' });
      return null;
    });
  }

  function shellMeasure() {
    var screen = $('shell-screen');
    var fallback = { cols: 80, rows: 24 };
    if (!screen || !screen.clientWidth) return fallback;
    var probe = document.createElement('span');
    probe.className = 'term-row';
    probe.style.position = 'absolute';
    probe.style.visibility = 'hidden';
    probe.textContent = new Array(81).join('M');
    screen.appendChild(probe);
    var rect = probe.getBoundingClientRect();
    var style = window.getComputedStyle(probe);
    var lineHeight = parseFloat(style.lineHeight);
    if (!lineHeight || isNaN(lineHeight)) lineHeight = parseFloat(style.fontSize) * 1.5;
    screen.removeChild(probe);
    var cw = rect.width / 80;
    if (!cw) return fallback;
    shell.charW = cw;
    shell.lineH = lineHeight;
    var cols = Math.max(20, Math.min(500, Math.floor((screen.clientWidth - 26) / cw)));
    var rows = Math.max(5, Math.min(200, Math.floor((screen.clientHeight - 22) / lineHeight)));
    return { cols: cols, rows: rows };
  }

  function shellEnsureSession() {
    if (shell.id && !shell.ended) {
      shellPump();
      return Promise.resolve(shell.id);
    }
    if (!shell.cap || !shell.cap.available) return Promise.resolve('');
    var size = shellMeasure();
    return api('api/shell/session', {
      method: 'POST',
      body: {
        workspace_id: state.workspace ? state.workspace.id : '',
        cols: size.cols,
        rows: size.rows
      }
    }).then(function (d) {
      shell.id = d.id || '';
      shell.cursor = 0;
      shell.ended = false;
      shell.size = size;
      if (!shell.decoder) shell.decoder = shellMakeDecoder();
      shell.term = new TermScreen(size.cols, size.rows);
      shell.term.reply = function (text) { shellSend(text); };
      var info = d.session || {};
      shellMeta((shell.cap.shell || 'shell') + (info.cwd ? ' · ' + info.cwd : ''));
      shellNote('这是这台机器上的真实 shell：它能碰这台机器上的任何东西，跟 agent 的目录边界无关。' +
                '要同时开几个 console：在里面跑 tmux 或 screen —— 它们的服务器会脱离这个终端，' +
                '关掉会话也还在，下次 tmux attach 就能接回去。');
      shellRender();
      shellPump();
      shellFocus();          // 开完会话就把键盘交回终端
      return shell.id;
    }, function (e) {
      shellNote('开不了 shell：' + (e && e.message ? e.message : e), true);
      return '';
    });
  }

  function shellPump() {
    if (!shell.id || shell.ended || shell.pumping) return;
    if (state.view !== 'shell') return;
    shell.pumping = true;
    var id = shell.id;
    api('api/shell/session/' + encodeURIComponent(id) + '/output?cursor=' + shell.cursor +
        '&wait=20000')
      .then(function (d) {
        shell.pumping = false;
        if (shell.id !== id) return;               // 会话已经换掉了
        shell.cursor = d.cursor || 0;
        if (d.resync && shell.term) shell.term.reset();
        if (d.data_b64 && shell.term && shell.decoder) {
          var text = shell.decoder(shellBytes(d.data_b64));
          if (text) {
            shell.term.feed(text);
            shellRender();
          }
        }
        if (d.ended) {
          shell.ended = true;
          shellMeta('会话已结束' + (d.exit_code != null && d.exit_code >= 0
            ? '（退出码 ' + d.exit_code + '）' : ''));
          shellNote('这个 shell 已经退出了。开一个新会话继续。');
          return;
        }
        shellPump();
      })
      .catch(function () {
        shell.pumping = false;
        setTimeout(shellPump, 1000);
      });
  }

  // The input goes out in order: one request after the other, and whatever
  // piled up in the meantime goes in the next one.
  //
  // It has to be like this.  Every key is its own request, and two requests
  // that are on the wire at the same time can be answered in any order (the
  // browser opens a second connection).  Over a tunnel that is not a corner
  // case but the normal one: the letters of a word came out scrambled
  // ("abcdefghij" arrived as "abcdfeghij").
  var shellPending = '';
  var shellSending = false;

  function shellSend(data) {
    if (!data) return;
    shellPending += data;
    if (shellSending) return;
    shellSending = true;
    shellPumpInput();
  }

  function shellPumpInput() {
    if (!shellPending) { shellSending = false; return; }
    if (!shell.id || shell.ended) { shellPending = ''; shellSending = false; return; }
    var chunk = shellPending;
    shellPending = '';
    api('api/shell/session/' + encodeURIComponent(shell.id) + '/input', {
      method: 'POST',
      body: { data: chunk }
    }).then(shellPumpInput, function () {
      shellNote('输入没有送到 shell。', true);
      shellSending = false;
    });
  }

  // 一段文字送进 shell（中文、粘贴、手机的软键盘都走这里）。
  // 同一个词别送两遍：有些浏览器既发 compositionend 又发 input。
  var shellTextSent = { text: '', at: 0 };
  function shellSendText(text) {
    if (!text) return;
    var now = Date.now();
    if (text === shellTextSent.text && now - shellTextSent.at < 300) return;
    shellTextSent.text = text;
    shellTextSent.at = now;
    shellSend(text.replace(/\r\n/g, '\r').replace(/\n/g, '\r'));
  }

  function shellResize() {
    if (!shell.id || shell.ended) return;
    var size = shellMeasure();
    if (size.cols === shell.size.cols && size.rows === shell.size.rows) return;
    shell.size = size;
    if (shell.term) shell.term.resize(size.cols, size.rows);
    shellSelClear();                 // 列数变了，旧的绝对位置就没意义了
    shellRender();
    api('api/shell/session/' + encodeURIComponent(shell.id) + '/resize', {
      method: 'POST',
      body: { cols: size.cols, rows: size.rows }
    }).catch(function () {});
  }

  function shellStop() {
    if (!shell.id) return;
    var id = shell.id;
    shell.id = '';
    shell.ended = true;
    api('api/shell/session/' + encodeURIComponent(id), { method: 'DELETE' })
      .catch(function () {});
    shellMeta('已结束');
    shellNote('这个 shell 已经结束。开一个新会话继续。');
  }

  function shellNew() {
    shellStop();
    shell.ended = false;
    shell.cursor = 0;
    if (!shell.term) shell.term = new TermScreen(shell.size.cols, shell.size.rows);
    else shell.term.reset();
    shellSelClear();
    shellRender();
    shellEnsureSession();
  }

  function shellClear() {
    if (!shell.term) return;
    shell.term.reset();
    shellSelClear();
    shellRender();
  }

  function shellFocus() {
    var input = $('shell-input');
    if (input && state.view === 'shell') input.focus();
  }

  /// The keyboard belongs to the terminal while its view is open - but the
  /// focus can be taken away (a click on the page, the browser deciding
  /// otherwise). So the keys are read from the document, and only the fields
  /// that really want them (the path box) keep them.
  function isEditableTarget(node) {
    if (!node) return false;
    var tag = (node.tagName || '').toLowerCase();
    return tag === 'input' || tag === 'textarea' || tag === 'select' ||
           node.isContentEditable === true;
  }

  // ---- 文件进出 --------------------------------------------------------
  // 路径框留空时：上传落在会话开始时的目录，下载的相对路径也从那里算。
  function shellPathValue() {
    var node = $('shell-path');
    return node ? node.value.trim() : '';
  }

  // 上传进度条：文件超过 1 MB 才显示。小文件一闪而过，画进度条反而像卡住了。
  function shellProgress(show, ratio) {
    var bar = $('shell-progress');
    var fill = $('shell-progress-fill');
    if (!bar || !fill) return;
    bar.classList.toggle('hidden', !show);
    if (show) {
      var pct = Math.max(0, Math.min(100, Math.round((ratio || 0) * 100)));
      fill.style.width = pct + '%';
      bar.setAttribute('aria-valuenow', String(pct));
    } else {
      fill.style.width = '0%';
      bar.removeAttribute('aria-valuenow');
    }
  }

  function shellUploadId() {
    var s = '';
    var chars = 'abcdefghijklmnopqrstuvwxyz0123456789';
    for (var i = 0; i < 16; i++) s += chars.charAt(Math.floor(Math.random() * chars.length));
    return s;
  }

  // 分块上传：每块是 File.slice() 出来的 Blob，整个文件不进浏览器内存。
  // 进度条只认服务端每块应答里的 bytes（真正落盘的字节数），不认
  // xhr.upload.onprogress——经过隧道时后者数的是写给本地 socket 的字节，
  // 会瞬间到 100%，而远端还在慢慢收。
  function shellUpload(file) {
    if (!file || !shell.id) {
      toast('先开一个 shell 会话');
      return;
    }
    var cap = shell.cap || {};
    var max = cap.upload_max_bytes || 0;
    var maxText = cap.upload_max_text || '100 MB';
    if (max && file.size > max) {
      toast('上传失败：文件超过 ' + maxText + ' 的上限');
      return;
    }
    var chunk = cap.upload_chunk_bytes || 1048576;
    var dir = shellPathValue();
    var total = file.size;
    var offset = 0;
    var uploadId = shellUploadId();
    var base = apiUrl('api/shell/session/' + encodeURIComponent(shell.id) + '/upload/chunk?name=' +
                      encodeURIComponent(file.name) +
                      '&upload_id=' + encodeURIComponent(uploadId) +
                      '&total=' + total +
                      (dir ? '&dir=' + encodeURIComponent(dir) : ''));
    var cancelUrl = apiUrl('api/shell/session/' + encodeURIComponent(shell.id) + '/upload/cancel?name=' +
                           encodeURIComponent(file.name) +
                           '&upload_id=' + encodeURIComponent(uploadId) +
                           (dir ? '&dir=' + encodeURIComponent(dir) : ''));
    var big = total > 1024 * 1024;
    if (big) shellProgress(true, 0);

    function fail(msg) {
      if (big) shellProgress(false, 0);
      toast('上传失败：' + msg);
      shellNote('上传失败：' + msg, true);
      try { fetch(cancelUrl, { method: 'POST', keepalive: true }); } catch (e) { /* ignore */ }
    }

    function sendPiece() {
      var end = Math.min(offset + chunk, total);
      var blob = file.slice(offset, end);
      var retries = 0;

      function attempt() {
        fetch(base + '&offset=' + offset, {
          method: 'POST',
          headers: { 'Content-Type': 'application/octet-stream' },
          body: blob
        }).then(function (r) {
          return r.text().then(function (t) {
            var d = null;
            try { d = t ? JSON.parse(t) : null; } catch (e) { d = null; }
            if (r.status === 409 && d && typeof d.bytes === 'number') {
              // 远端存的比我们以为的少：从它说的位置续传
              offset = d.bytes;
              if (big) shellProgress(true, total ? offset / total : 0);
              sendPiece();
              return;
            }
            if (r.status < 200 || r.status >= 300) {
              var msg = (d && d.error && (d.error.message || d.error.code)) ||
                        ('HTTP ' + r.status);
              fail(msg);
              return;
            }
            var acked = Number(d && d.bytes);
            if (!isFinite(acked) || acked < 0) acked = end;
            offset = acked;
            if (big) shellProgress(true, total ? Math.min(1, offset / total) : 1);
            if (d && d.committed) {
              if (big) shellProgress(false, 0);
              toast('已上传 ' + fmtBytes(d.bytes) + ' → ' + d.path);
              shellNote('已上传：' + d.path + '（' + fmtBytes(d.bytes) + '）');
              return;
            }
            if (offset >= total) {
              fail('服务端没有确认完成');
              return;
            }
            sendPiece();
          });
        }).catch(function () {
          if (retries < 3) {
            retries++;
            setTimeout(attempt, 500 * retries);
            return;
          }
          fail('连接中断');
        });
      }
      attempt();
    }
    sendPiece();
  }

  function shellDownload() {
    if (!shell.id) {
      toast('先开一个 shell 会话');
      return;
    }
    var p = shellPathValue();
    if (!p) {
      toast('先填一个文件路径');
      return;
    }
    var url = apiUrl('api/shell/session/' + encodeURIComponent(shell.id) + '/file?path=' +
                     encodeURIComponent(p));
    fetch(url).then(function (r) {
      if (!r.ok) {
        return r.text().then(function (t) {
          var msg = 'HTTP ' + r.status;
          try {
            var j = JSON.parse(t);
            if (j && j.error) msg = j.error.message || j.error.code;
          } catch (e) { /* keep the status */ }
          throw new Error(msg);
        });
      }
      var name = p.split(/[\\/]/).pop() || 'download';
      var disp = r.headers.get('Content-Disposition') || '';
      var m = /filename\*=UTF-8''([^;]+)/i.exec(disp);
      if (m) {
        try { name = decodeURIComponent(m[1]); } catch (e) { /* keep the guess */ }
      }
      return r.blob().then(function (blob) { return { blob: blob, name: name }; });
    }).then(function (d) {
      var objUrl = URL.createObjectURL(d.blob);
      var a = document.createElement('a');
      a.href = objUrl;
      a.download = d.name;
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { URL.revokeObjectURL(objUrl); a.remove(); }, 4000);
      toast('已下载 ' + d.name + '（' + fmtBytes(d.blob.size) + '）');
    }).catch(function (e) {
      toast('下载失败：' + (e && e.message ? e.message : e));
    });
  }


  /* ---------- 13) 事件绑定与初始化 ---------- */
  function bind() {
    // 子 agent 的实时会话：点「返回主会话」关掉抽屉，
    // 父轮次照跑（它的气泡、滚动位置、输入框都没动）。
    $('subagent-drawer-back').onclick = function () { closeSubagent(); };
    // 跑马灯上的任何一枚都展开那一个子任务。
    // 用**事件委托**：跑马灯的「回卷副本」也是真牌子（点哪一枚都展开那一个），
    // 副本是克隆出来的，onclick 不会跟着克隆走。
    var track = $('subagent-track');
    if (track) {
      track.onclick = function (e) {
        var li = e.target && e.target.closest ? e.target.closest('.subagent-item') : null;
        if (!li || li.dataset.index === undefined) return;
        openSubagent(parseInt(li.dataset.index, 10));
      };
    }
    // 浮窗可以拖着走（按住不是牌子的地方）。
    var saPanel = $('subagent-panel');
    if (saPanel) {
      saPanel.addEventListener('mousedown', subagentDragStart);
      document.addEventListener('mousemove', subagentDragMove);
      document.addEventListener('mouseup', subagentDragEnd);
    }
    // 点浮窗外面就收起它（跟右下角那个并行浮层一个规矩）。
    document.addEventListener('mousedown', function (e) {
      var box = $('subagent-drawer');
      if (!box || box.classList.contains('hidden')) return;
      if (box.contains(e.target)) return;
      if (saPanel && saPanel.contains(e.target)) return;
      closeSubagent();
    });
    // 「展开 / 收起」：正文长的子任务看得全一点。
    var saMore = $('subagent-drawer-more');
    if (saMore) {
      saMore.onclick = function () {
        var box = $('subagent-drawer');
        if (!box) return;
        var big = box.classList.toggle('big');
        saMore.textContent = big ? '收起' : '展开';
        subagentDrawerPlace();
      };
    }
    Array.prototype.forEach.call(document.querySelectorAll('.nav-row[data-view]'), function (b) {
      b.onclick = function () { showView(b.dataset.view); };
    });
    // 「更多」：展开/收起折叠组（默认收起，状态不持久化：刷新后仍然不展开）。
    var moreToggle = $('nav-more-toggle');
    if (moreToggle) {
      moreToggle.onclick = function () {
        var group = $('nav-more-group');
        if (!group) return;
        var open = !group.classList.toggle('hidden');
        moreToggle.setAttribute('aria-expanded', open ? 'true' : 'false');
      };
    }
    // 并行轮次的浮层：打开后不随鼠标离开收起，所以「点别处」得能关掉它。
    document.addEventListener('mousedown', function (e) {
      var pop = $('parallel-pop');
      if (!pop || pop.classList.contains('hidden')) return;
      var hot = $('parallel-hot');
      if (pop.contains(e.target) || (hot && hot.contains(e.target))) return;
      closePop();
    });
    $('chat-scroll').addEventListener('scroll', function () {
      state.stickBottom = nearBottom();
      scheduleTurnSpy();
    });
    // 窗口宽度变化会改变换行，进而改变每条消息的位置：重新算一次当前轮次。
    window.addEventListener('resize', function () {
      hideTurnTip();
      scheduleTurnSpy();
      fitCrumbPath();          // 窗口窄了：路径按新宽度重裁
      parallelPlaceSoon();     // 热区/浮层贴着输入框那一列，窗口变了要跟着挪
      subagentPlaceSoon();     // 跑马灯也贴着那一列的左缘
      subagentFitSoon();       // 窗口宽变了，回卷的份数也要跟着变
      if (state.view === 'shell') shellResize();
    });
    $('input').addEventListener('input', function () {
      autoGrow();
      // 用户把输入框里我们写进去的那段删了：选择作废，对勾去掉。
      var sel = state.choice;
      if (sel && sel.staged) {
        var v = $('input').value;
        if (v.substr(sel.staged.start, sel.staged.text.length) !== sel.staged.text) {
          state.choice = null;
          if (choicePaint) choicePaint();
        }
      }
    });
    // 粘贴图片：只拦下含图片的剪贴板内容，普通文本照常粘贴。
    $('input').addEventListener('paste', function (e) {
      var files = filesFromDataTransfer(e.clipboardData).filter(function (f) {
        return /^image\//.test(f.type || '');
      });
      if (!files.length) return;
      e.preventDefault();
      files.forEach(addAttachment);
    });
    // 拖放图片到输入框，同样是常见操作。
    ['dragenter', 'dragover'].forEach(function (ev) {
      $('input').addEventListener(ev, function (e) { e.preventDefault(); });
    });
    $('input').addEventListener('drop', function (e) {
      var files = filesFromDataTransfer(e.dataTransfer).filter(function (f) {
        return /^image\//.test(f.type || '');
      });
      if (!files.length) return;
      e.preventDefault();
      files.forEach(addAttachment);
    });
    $('input').addEventListener('keydown', function (e) {
      if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) {
        e.preventDefault();
        // 生成中：进入排队；空闲：正常发送。分工明确，不会因为按了 Enter 就
        // 在背后开第二轮把当前这一轮顶掉。
        // Alt+Enter = 立即插入（不管 chip 现在是什么）：这一轮还没停，而你话急。
        if (state.streaming) queueMessage(e.altKey ? INSERT_NOW : null);
        else sendMessage();
      }
    });
    $('send').onclick = function () {
      if (state.streaming) { stopStream(); return; }
      // 配置模式下点发送 = 想聊天 = 缺模型：把人带到「设置」去配
      // （sendMessage 里也有同一道检查，回车走的就是它）。
      if (state.setupMode) { toast('还没有 provider.yaml：先在「设置」里配置'); showView('settings'); return; }
      sendMessage();
    };
    var micBtn = $('mic');
    if (micBtn) micBtn.onclick = function () { toggleRecording(); };
    var ttsBtn = $('tts-toggle');
    if (ttsBtn) ttsBtn.onclick = function () { toggleTts(); };
    // 插话时机：点一下在「等这轮结束」和「立即插入」之间切换。
    var insertChip = $('insert-chip');
    if (insertChip) insertChip.onclick = function () {
      state.insertMode = state.insertMode === INSERT_NOW ? INSERT_AFTER : INSERT_NOW;
      saveLS();
      renderInsertChip();
      toast(state.insertMode === INSERT_NOW
        ? '下一条消息：立即插入（插到正在跑的这一轮，下一轮工具调用之前生效）'
        : '下一条消息：等这轮结束（这一轮跑完后，它开新一轮）');
    };
    var detachBtn = $('detach');
    if (detachBtn) detachBtn.onclick = detachStream;
    $('sidebar-hide').onclick = function () { toggleSidebar(true); };
    $('sidebar-show').onclick = function () { toggleSidebar(false); };
    // 点击背景（不是图片本身）或双击关闭；Esc 在下面的全局键盘处理里。
    $('image-viewer').onclick = function (e) {
      if (e.target === this) closeImageViewer();
    };
    $('image-viewer-img').ondblclick = function (e) {
      e.preventDefault();
      closeImageViewer();
    };
    // 丢掉上一轮留下的步骤：这一轮不想再继续了。
  var todoLeftClear = $('todo-left-clear');
  if (todoLeftClear) {
    todoLeftClear.onclick = function () {
      if (!state.session || !state.workspace) return;
      setTodoCarry([]);
      setTodos([], { keepCollapsed: true });
      api('api/sessions/' + encodeURIComponent(state.session.id) + '/todos',
        { method: 'PUT', body: { items: [] } }).then(function (d) {
          setTodos(d.items || [], { keepCollapsed: true });
          setTodoCarry(d.todo_carry || []);
        }, function (e) {
          toast('丢掉失败：' + e.message);
        });
    };
  }
  $('todo-head').onclick = function () {
      state.todoCollapsed = !state.todoCollapsed;
      renderTodos();
    };
    $('session-export').onclick = function (e) {
      e.stopPropagation();
      var dd = $('session-export-menu');
      var open = dd.classList.contains('hidden');
      closeDropdowns();
      if (open) {
        renderExportMenu();
        dd.classList.remove('hidden');
        $('session-export').setAttribute('aria-expanded', 'true');
      }
    };
    $('session-link').onclick = copyTopicLink;
    $('session-import').onclick = function () {
      if (!state.workspace) { toast('请先选择工作区'); return; }
      var input = document.createElement('input');
      input.type = 'file';
      input.accept = '.html,.htm,.json,text/html,application/json';
      input.onchange = function () {
        var f = input.files && input.files[0];
        if (f) importSessionFile(f);
      };
      input.click();
    };
    $('new-session').onclick = function () {
      newSessionDraft();          // 会先离开正在跟随的轮次（服务端照跑）
    };
    $('banner-retry').onclick = bannerAction;
    $('status').onclick = statusAction;
    $('ws-chip').onclick = function (e) {
      e.stopPropagation();
      var open = $('ws-dropdown').classList.contains('hidden');
      closeDropdowns();
      if (open) {
        renderWorkspaceMenu();
        $('ws-dropdown').classList.remove('hidden');
        $('ws-chip').setAttribute('aria-expanded', 'true');
        // 拉一遍最新的顺序（刚在别处跑过一轮的工作区要往上挪）。
        refreshWorkspaces();
      }
    };
    $('model-chip').onclick = function (e) {
      e.stopPropagation();
      var open = $('model-dropdown').classList.contains('hidden');
      closeDropdowns();
      if (open) { renderModelMenu(); $('model-dropdown').classList.remove('hidden'); $('model-chip').setAttribute('aria-expanded', 'true'); }
    };
    $('role-chip').onclick = function (e) {
      e.stopPropagation();
      var open = $('role-dropdown').classList.contains('hidden');
      closeDropdowns();
      if (open) { renderRoleMenu(); $('role-dropdown').classList.remove('hidden'); $('role-chip').setAttribute('aria-expanded', 'true'); }
    };
    document.addEventListener('click', function (e) {
      if (!e.target.closest || !e.target.closest('.dd-wrap')) closeDropdowns();
      if (!e.target.closest || !e.target.closest('#shell-menu')) shellMenuClose();
    });
    $('messages').addEventListener('click', function (e) {
      var copy = e.target.closest && e.target.closest('.code-copy');
      if (copy) {
        var code = copy.closest('.code-block');
        code = code && code.querySelector('code');
        if (code) copyText(code.textContent, copy);
        return;
      }
      var line = e.target.closest && e.target.closest('.tool-line');
      if (line) {
        var row = line.parentNode;
        state.expanded[row.dataset.key] = row.classList.toggle('open');
        // 轨迹面板内容按需加载：折叠时只有一行摘要，展开才请求完整记录。
        if (row.classList.contains('traj-row') && row.classList.contains('open')) {
          loadTrajectoryPanel(row);
        }
        // 展开「深度思考」时把面板滚到最新一行：面板自己是可滚的盒子，停在
        // 顶部就只看得见最早的那段推理（正在生成的新内容在框外）。
        if (row.classList.contains('open')) {
          var reasonPanel = row.querySelector('.reason-panel');
          if (reasonPanel) scrollPanelBottom(reasonPanel);
        }
      }
    });
    $('overlay').onclick = function (e) {
      if (e.target === $('overlay')) closeDialog();
    };
    $('session-search').addEventListener('keydown', function (e) {
      if (e.key === 'Enter') { e.preventDefault(); runSessionSearch(); }
      else if (e.key === 'Escape') { clearSessionSearch(); }
    });
    // 原生搜索框的 × 按钮：字空了，结果也清掉（否则列表停在旧结果上）。
    $('session-search').addEventListener('search', function () {
      if (!($('session-search').value || '').trim()) clearSessionSearch();
    });
    $('files-search-go').onclick = runFileSearch;
    $('files-search-clear').onclick = clearFileSearch;
    $('files-search-input').addEventListener('keydown', function (e) {
      if (e.key === 'Enter') { e.preventDefault(); runFileSearch(); }
    });
    $('files-save').onclick = saveFile;
    $('files-download').onclick = downloadRunArchive;
    $('bundle-download').onclick = downloadWorkspaceBundle;
    $('bundle-import').onclick = function () {
      if (!state.workspace) { toast('请先选择工作区'); return; }
      var input = document.createElement('input');
      input.type = 'file';
      input.accept = '.zip,application/zip';
      input.onchange = function () {
        var f = input.files && input.files[0];
        if (f) importWorkspaceBundle(f);
      };
      input.click();
    };
    $('files-revert').onclick = function () {
      state.files.content = state.files.original;
      $('files-editor').value = state.files.original;
      renderFiles();
    };
    $('files-editor').addEventListener('input', function () {
      state.files.content = $('files-editor').value;
      renderFiles();
    });
    $('files-preview-toggle').onclick = function () {
      state.files.preview = !state.files.preview;
      renderFiles();
    };
    $('memory-add').onclick = addMemory;
    $('knowledge-save').onclick = saveKnowledge;
    $('knowledge-new').onclick = newKnowledge;
    $('knowledge-delete').onclick = deleteKnowledge;
    $('knowledge-editor').addEventListener('input', function () { renderKnowledge(); });
    $('memory-refresh').onclick = loadMemory;
    $('system-prompt-save').onclick = saveSystemPrompt;
    $('system-prompt-preview').onclick = previewSystemPrompt;
    // 「恢复默认」：把编辑框换回默认提示词（不是清空）。保存时服务端看到内容与
    // 默认一致，就会删掉工作区覆盖，于是后续默认变更仍然能影响到这里。
    $('system-prompt-default').onclick = function () {
      $('system-prompt-editor').value = state.systemPrompt.defaultPrompt;
      state.systemPrompt.touched = true;
      renderSystemPrompt();
    };
    $('system-prompt-revert').onclick = function () {
      state.systemPrompt.touched = false;
      renderSystemPrompt();
    };
    $('system-prompt-editor').addEventListener('input', function () {
      state.systemPrompt.touched = true;
      renderSystemPrompt();
    });
    $('role-save').onclick = saveRole;
    $('role-new').onclick = newRole;
    $('role-delete').onclick = deleteRole;
    $('role-use').onclick = useRole;
    $('role-copy').onclick = copyRole;
    $('role-editor').addEventListener('input', function () {
      state.roles.touched = true;
      renderRoleEditor();
    });
    $('logs-refresh').onclick = loadLogs;
    // ---- 终端 ----
    // preventDefault matters here: without it the browser moves the focus
    // to the body right after the click (the default action of a mousedown),
    // and every key typed afterwards goes nowhere.
    $('shell-screen').addEventListener('mousedown', shellMouseDown);
    $('shell-screen').addEventListener('mousemove', shellMouseMove);
    $('shell-screen').addEventListener('contextmenu', function (e) {
      e.preventDefault();
      shellFocus();                   // 右键也要把键盘留在终端里
      shellMenuOpen(e.clientX, e.clientY);
    });
    document.addEventListener('mouseup', shellMouseUp);
    $('shell-copy').onclick = shellCopyClick;
    // The tab goes away -> the shell goes away with it.  A beacon is the
    // only thing a browser can still send while it closes, and a beacon is
    // always a POST (that is why the server has a POST route for it).
    // Without this, every reload of the page leaves a shell behind, and
    // after eight reloads the terminal is out of sessions.
    window.addEventListener('pagehide', function () {
      if (!shell.id || shell.ended) return;
      var id = shell.id;
      shell.id = '';
      try {
        navigator.sendBeacon(apiUrl('api/shell/session/' + encodeURIComponent(id) + '/close'),
          new Blob(['{}'], { type: 'application/json' }));
      } catch (err) { /* the session is reaped eventually */ }
    });
    $('shell-input').addEventListener('keydown', function (e) {
      if (e.isComposing) return;
      var bytes = shellKeyBytes(e);
      if (bytes === null) return;
      e.preventDefault();
      shellSend(bytes);
    });
    // ---- 中文输入（IME）----
    // 合成中的拼音不发出去（那是还没定下来的东西），等候选词定下来
    // （compositionend）或者输入框收到文字（input）再送进 shell。
    // 光靠 keydown 是收不到中文的：合成的时候 keydown 一律 isComposing，
    // 汉字是在这两个事件里出现的。
    $('shell-input').addEventListener('compositionend', function (e) {
      var text = e.data || $('shell-input').value;
      $('shell-input').value = '';
      shellSendText(text);
    });
    $('shell-input').addEventListener('input', function (e) {
      if (e.isComposing) return;            // 还在合成：等 commit
      var text = $('shell-input').value;
      if (!text) return;
      $('shell-input').value = '';
      shellSendText(text);
    });
    $('shell-input').addEventListener('paste', function (e) {
      e.preventDefault();
      var text = '';
      try { text = (e.clipboardData || window.clipboardData).getData('text') || ''; } catch (err) { text = ''; }
      if (!text) return;
      shellSend(text.replace(/\r\n/g, '\r').replace(/\n/g, '\r'));
    });
    // 焦点不在输入框上时，粘贴也要能进 shell。
    document.addEventListener('paste', function (e) {
      if (state.view !== 'shell' || !shell.id || shell.ended) return;
      if (isEditableTarget(e.target)) return;
      e.preventDefault();
      var text = '';
      try { text = (e.clipboardData || window.clipboardData).getData('text') || ''; } catch (err) { text = ''; }
      if (!text) return;
      shellSend(text.replace(/\r\n/g, '\r').replace(/\n/g, '\r'));
    });
    $('shell-new').onclick = shellNew;
    $('shell-clear').onclick = shellClear;
    $('shell-stop').onclick = shellStop;
    $('shell-upload').onclick = function () { $('shell-file').click(); };
    $('shell-file').onchange = function () {
      var f = $('shell-file').files && $('shell-file').files[0];
      $('shell-file').value = '';        // the same file can be picked again
      if (f) shellUpload(f);
    };
    $('shell-download').onclick = shellDownload;
    $('access-workspace').onclick = function () { setAccessScope('workspace'); };
    $('access-global').onclick = function () { setAccessScope('global'); };
    $('nightly-off').onclick = function () { setNightly(false); };
    $('nightly-on').onclick = function () { setNightly(true); };
    $('logs-autoscroll').onchange = function () {
      state.logsAutoScroll = $('logs-autoscroll').checked;
      saveLS();
      if (state.logsAutoScroll) $('logs-pre').scrollTop = $('logs-pre').scrollHeight;
    };
    // The task server is optional: the address is only used to listen for
    // "a background task finished" - nothing here depends on it.
    taskServerInput = $('task-server');
    if (taskServerInput) {
      taskServerInput.value = loadLS().task_server || DEFAULT_TASK_SERVER;
      $('task-server-save').onclick = function () {
        saveLS();
        if (taskEventsSource) { taskEventsSource.close(); taskEventsSource = null; }
        subscribeTaskEvents();
        toast('已保存任务服务地址');
      };
      taskServerInput.onkeydown = function (e) {
        if (e.key === 'Enter') { e.preventDefault(); $('task-server-save').click(); }
      };
    }
    $('usage-chip').onclick = function () {
      var p = usageProvider();
      if (p && !p.supports_usage && p.usage_console_url) { openConsole(p.usage_console_url); return; }
      loadUsage();
    };
    // 额度会随时间自己恢复，所以徽标上的倒计时要自己走，过期了再重新查一次。
    setInterval(function () {
      var p = usageProvider();
      if (!p || !p.supports_usage) return;
      if (!state.usageAt || Date.now() - state.usageAt > USAGE_REFRESH_MS) loadUsage();
      else renderUsage();
    }, 30000);

    $('destroy-run').onclick = openDestroyDialog;
    $('settings-refresh').onclick = function () {
      loadProviders(); loadTools(); loadSystemPrompt(); loadAccess(); loadNightly(); loadMcp(); loadRoles();
      loadHealth(true).catch(function () {});
    };
    // 「刷新」= 把所有 MCP 服务器停掉再重新启动一遍。改完 provider.yaml 里的
    // mcp: 段之后，先「重新检测配置」，再点这里。
    var mcpRefresh = $('mcp-refresh');
    if (mcpRefresh) {
      mcpRefresh.onclick = function () {
        mcpRefresh.disabled = true;
        api('api/mcp/refresh', { method: 'POST' }).then(function (d) {
          state.mcp = d || {};
          renderMcp();
          loadTools();
          var up = (state.mcp.servers || []).filter(function (s) { return s.connected; }).length;
          toast('MCP 服务器已重连：' + up + ' 个可用');
        }, function (e) {
          toast('MCP 重连失败：' + e.message);
        }).then(function () { mcpRefresh.disabled = false; });
      };
    }
    // 「重置 provider」：打开和首次运行同一个配置界面（快捷 key 通道 + 上传 + 粘贴），
    // 区别是它先摆出覆盖的风险，而且可以取消。真正的覆盖发生在服务端校验通过之后。
    $('provider-reset').onclick = function () {
      loadConfigStatus().then(function (st) { openSetupGate(st || {}, { reset: true }); });
    };
    // 没有 provider.yaml 时，「设置」页顶上那张卡就是配置入口（同一个对话框，
    // 但没有「覆盖现有配置」的风险提示——本来就没有配置可覆盖）。
    $('setup-config').onclick = function () {
      loadConfigStatus().then(function (st) { openSetupGate(st || {}); },
        function () { openSetupGate({}); });
    };
    document.addEventListener('keydown', function (e) {
      // Esc 先把终端里的选区清掉：下面那条「键盘归终端」的分支会把 Esc 送进
      // shell 然后就返回了（后面的 Esc 分支根本走不到）。
      if (e.key === 'Escape' && shell.sel && shell.sel.active) shellSelClear();
      // 终端开着的时候键盘归它——哪怕焦点已经不在它的输入框上（点一下页面
      // 空白处就会把焦点带走）。应用自己的快捷键除外。
      if (state.view === 'shell' && shell.id && !shell.ended && !e.isComposing &&
          !isEditableTarget(e.target) &&
          !((e.ctrlKey || e.metaKey) &&
            /^[kKbB]$/.test(String(e.key || '')))) {
        var bytes = shellKeyBytes(e);
        if (bytes !== null) {
          e.preventDefault();
          shellSend(bytes);
          return;
        }
      }
      if ((e.ctrlKey || e.metaKey) && (e.key === 'k' || e.key === 'K')) {   // Ctrl/Cmd+K 聚焦输入框
        e.preventDefault();
        if (state.view !== 'chat') showView('chat');
        $('input').focus();
      }
      if ((e.ctrlKey || e.metaKey) && (e.key === 'b' || e.key === 'B')) { // Ctrl/Cmd+B 收起侧栏
        e.preventDefault();
        toggleSidebar();
      }
      if (e.key === 'Escape') {                                          // Esc 关闭浮层
        if (state.subagentOpen >= 0) { closeSubagent(); return; }       // 先关子 agent 抽屉
        if (closeImageViewer()) return;                                  // 先关图片查看器
        if (state.fork) clearForkPoint();                                // 先撤掉分叉点
        closeDropdowns();
        closeDialog();
      }
    });
  }

  function init() {
    var ls = loadLS();
    state.view = VIEWS.indexOf(ls.view) >= 0 ? ls.view : 'chat';
    state.model = ls.model || null;
    state.logsAutoScroll = ls.logs_autoscroll !== false;
    $('logs-autoscroll').checked = state.logsAutoScroll;
    // 插话时机是**这个浏览器**的偏好（每个窗口可以不一样）。
    state.insertMode = ls.insert_mode === 'now' ? 'now' : 'after';
    // 手机上侧栏默认是关着的（它是抽屉）；桌面保持用户上次的习惯。
    state.sidebarHidden = ls.sidebar_hidden === true ||
      (ls.sidebar_hidden !== false && window.innerWidth <= 720);
    applySidebar();
    updateTitle();                       // 加载工作区之前也先立住一个确定的标题
    state.stats = emptyStats();
    bind();
    renderInsertChip();
    updateComposer();
    renderMetrics();
    renderWorkspaceChip(); renderModelChip(); renderSessions(); renderChat(); renderWorkspaceTokens();
    showView(state.view);
    shellLoadCapability();      // 这台机器有没有终端，入口靠它决定显不显示
    subscribeTaskEvents();     // 后台跑完的任务也要能闪一下标签页
    var boot = function () { return Promise.all([loadProviders(), loadTools(), loadWorkspaces()]); };
    loadHealth().then(function () {
      // 没有 provider.yaml 时，对话/文件/记忆/日志都不可用（它们都要经过模型），
      // 但**终端**和**设置**照常：终端不经过模型，设置里正好能把它配好。
      // 所以界面照常装配，只是把用不了的那几项置灰。
      return boot();
    }, boot).then(function () {
      // 落在用不了的那一项上（上次停在对话页？）：换到终端去。
      if (state.setupMode && viewNeedsModel(state.view)) showView('shell');
    }).catch(function () {});
    startLogsTimer();
    startHealthTimer();
    autoGrow();
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init);
  else init();
})();
