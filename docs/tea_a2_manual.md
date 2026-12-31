# 使用手册

**这一页是「命令清单」**：tea_a2 里你真正会敲的东西都在这里——命令行参数、curl 配方、
队列命令、微信命令、脚本、环境变量。每一节都能直接复制粘贴。

README 讲的是「这是什么、为什么这么设计」；[HTTP 接口](api.md) 讲的是每个接口的字段与
语义；[任务队列](tasks.md) 讲队列的策略。这一页讲**怎么敲**。

## 目录

| 想做的事 | 去哪一节 |
| --- | --- |
| 起服务、改端口、换模型、看日志 | [1. 起服务](#1-起服务) |
| 用 curl 让 agent 干活 | [2. agent 的 HTTP 命令](#2-agent-的-http-命令) |
| 排队、查进度、取消、重做 | [3. 任务队列的命令](#3-任务队列的命令) |
| 查接口有哪些、这个字段什么意思 | [2.14](#214-接口文档在哪儿apidoc) |
| 让模型自己联网搜索 | [2.13](#213-网页搜索deepseek-的-search--fetch) |
| 用麦克风说话（语音输入） | [2.15](#215-语音输入) |
| 提交完就撒手，回头再来取结果（回合句柄） | [2.5](#25-回合句柄提交完可以撒手) |
| 让这台机器去控制另一台 tea_a2（级联） | [2.17](#217-级联控制另一台-tea_a2) |
| 定时做一件活儿（`not_before`、微信 `/at`） | [3.2.1](#321-定时做一件活儿) · [4](#4-聊天端的命令) |
| 让活儿按时间自己回来（cron 定时任务） | [3.2.2](#322-定时任务cron) |
| 在微信 / Telegram 里排队 | [4. 聊天端的命令](#4-聊天端的命令) |
| 写脚本调 agent | [5. 给脚本用的客户端](#5-给脚本用的客户端) |
| 构建、测试、装成服务 | [6. 脚本](#6-脚本) |
| 改配置、换 provider | [7. 配置的命令](#7-配置的命令) |
| 出问题了 | [8. 排错](#8-排错) |

---

## 1. 起服务

### 1.1 最常见的三条

```bash
# 起服务，把当前目录注册成工作区，打开浏览器
build/bin/tea_agent --workspace . --open

# 换个端口（本机默认 8383）
build/bin/tea_agent --port 9000

# 换 provider / 模型（临时，不改配置）
build/bin/tea_agent --provider minimax --model MiniMax-M3.1-Flash
```

启动后终端会打印一段横幅：版本、git hash、**Web UI 的地址**、当前 provider/model、
HTTP 引擎、可用工具、工作区列表。地址那行就是要打开的。

### 1.2 命令行参数全表

`tea_agent --help` 是权威版本，这里按用途分组抄一份：

**服务**

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--host <addr>` | 监听地址。`0.0.0.0` = 所有网卡（**见下面的安全须知**） | `127.0.0.1` |
| `--port <n>` | 端口。必须是 1–65535 的数字，写错直接报错退出 | `8383` |
| `--web-dir <path>` | 从磁盘目录伺服界面，而不是用嵌在二进制里的那份（改前端时用） | 用内置的 |
| `--open` | 启动后用默认浏览器打开界面 | 不打开 |

**模型**

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--config <path>` | provider 配置文件 | `$HOME/.tea_agent/provider.yaml` |
| `--tea-home <path>` | agent 主目录（配置、日志、工作区索引都在这） | `$HOME/.tea_agent` |
| `--provider <name>` | 这一轮用哪个 provider | 配置文件里的第一个 |
| `--model <name>` | 用哪个模型 | 该 provider 的第一个模型 |
| `--http-engine <name>` | `auto` / `socket` / `winhttp` | `auto` |

**MQTT 控制通道**（可选；详见 [mqtt_control.md](mqtt_control.md)）

内网设备没人守着也能被召唤出一条隧道：a2 注册到一个 `a2_broker`，运维在对面
发 `tunnel.start`，设备自己拉起 `tea_a2 tunnel --role agent`，把 session 码回执过去。

一台设备**最多同时 4 条隧道**：每次 `tunnel.start` 都新建一条（新的 session 码），
`stop` 必须带 session 才停得掉指定的那一条。隧道连续 30 分钟没有数据会**自己结束**
（`--mqtt_idle_timeout` 改这个时间，0 = 永不）。

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--mqtt <host:port>` | 启用控制通道，连这个 broker（**只接受 TLS**） | 不启用 |
| `--mqtt_user <user>` | broker 上的账号（`mqtt_accounts` 表，role=device） | — |
| `--mqtt_pass <pass>` | 口令（会出现在 `ps` 与 unit 文件里，unit 记得 `chmod 600`） | — |
| `--mqtt_name <name>` | 名字；注册名是 `<name>@<IPv4>-<MAC>`（MAC 取默认路由网卡） | — |
| `--mqtt_oper_name <name>` | 哪个 operator 账号能管这台设备（broker 那边没有这个名字就落回 `zonekey`） | `zonekey` |
| `--mqtt_show_name <desc>` | **给人看的设备描述**（任意文字，可以写中文；最多 96 字节、不能有控制字符）。只出现在运维 `mqtt_cli list` 最后的 SHOW 列，不进注册名、不进 topic、**不参与任何匹配** | — |
| `--tunnel-broker <host:port>` | 侧载连的隧道 broker（**默认跟随 `--mqtt`**；MQTT 用别的 broker 时才需要给） | 同 `--mqtt` |
| `--mqtt_idle_timeout <秒>` | 被召唤出来的隧道**多久没有数据就自己结束**（0 = 永不） | 1800 |
| `--tunnel-target` | —（**没有这个参数**：目标由 `tunnel.start` 的 `args.target` 给，见下） | — |
| `--print-registration` | 只打印注册名就退出，部署时用它填 `mqtt_accounts.device_name` | — |

**被召唤的隧道带什么**（`tunnel.start` 的 `args.target`，只认三个值）：
`auto`（默认；设备 22 上有 SSH 就走 ssh，否则走 a2）、`ssh`（必须是 ssh，没有就失败）、`a2`。
回执里的 `target` 说明**实际**拿到的是哪种（`sshd_not_found` 表示退化成了 a2）。
运维侧拿命令：`python3 sched/mqtt_cli.py wake <注册名> --ssh-user qdbot` —— 它会把
`ssh -p 9931 qdbot@127.0.0.1`、`scp -P`、`ssh -L 18383:127.0.0.1:8383` 三行直接打印出来。

四个 `--mqtt*` 必须同时给；缺一个只报错、不启用控制通道。注册名变了（换网卡）
就要重建账号，否则认证能过、订阅会被 ACL 拒。

**心跳**：控制通道的 PINGREQ 间隔是 **1~5 分钟随机**（每发一次重抽一次，
免得几百台设备齐步给 broker 发心跳）。CONNECT 里声明的 keepalive 是 **300 秒**，
broker 按 `keepalive × 1.5 = 450 秒` 判超时，所以最长的心跳也踩不到线。
细节见 [mqtt_control.md](mqtt_control.md#心跳15-分钟随机)。

**工作区**

| 参数 | 作用 |
| --- | --- |
| `--workspace <path>` | 注册一个工作区，可重复给多次。路径里的 `~` / `$HOME` / `${HOME}`（Windows 上还有 `%USERPROFILE%`）会展开成**服务端那台机器**的用户目录 |
| `--workspace-root <dir>` | 把 `<dir>` 下所有一级子目录都注册成工作区 |
| `--allow-outside-workspace` | 取消文件工具的目录围栏（**慎用**，见安全须知） |

**诊断**

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--log-level <level>` | 写进日志文件的级别：`trace`/`debug`/`info`/`warn`/`error`/`off` | `info` |
| `--event-log-level <level>` | 写进 Windows 事件日志的级别（事件查看器 → Windows 日志 → 应用程序，来源 `tea_agent`）。不需要安装过程，也不需要管理员；代价是「描述」列为空，文字在事件的 data 字段里。`off` 关闭 | `warn`（仅 Windows） |
| `--console-level <level>` | 回声到终端的级别（同一组取值） | `warn` |
| `--log-file <path>` | 全局日志文件 | `$HOME/.tea_agent/logs/tea_agent.log` |
| `--no-console` / `--quiet` | 终端什么都不回声（`--quiet` 连启动横幅也不打） | 关 |
| `--help` / `-h` | 打印参数表 | |
| `--version` / `-V` | 打印版本 | |
| `--selftest` | 跑内置自检（输出过滤器）然后退出 | |

**两个级别是分开的**，这是刻意的：服务长期挂在终端里，每次请求的 INFO 会把真正要紧的
WARNING 顶出屏幕。排查时 `--console-level debug` 就能在终端跟着看一次完整复现。

级别名写错不会静默吞掉：终端会打印一行
`warning: --console-level 'bogus' is not a level; using warn`，然后按 `warn` 处理。

### 1.3 环境变量

| 变量 | 作用 | 默认 |
| --- | --- | --- |
| `TEA_AGENT_HOME` | 覆盖 agent 主目录（等于 `--tea-home`） | `$HOME/.tea_agent` |
| `TEA_AGENT_HTTP_THREADS_MAX` | HTTP 线程池上限（每条 SSE 占一个线程） | `128`（下限 16） |
| `TEA_AGENT_MAX_SUBSCRIBERS` | 一轮能被几个浏览器同时跟着看 | `8` |
| `TEA_AGENT_MAX_ACTIVE_TURNS` | 同时能跑几轮 | `24` |
| `TEA_AGENT_UPLOAD_MB` | 网页终端 / 隧道终端的上传上限（MB，1–10240） | `100` |
| `HTTP_PROXY` / `HTTPS_PROXY` | 代理（WinHTTP 后端会看） | |
| `TEA_PLAZA_HOME` | 消息聚合广场的数据目录 | `$HOME/.tea_agent/plaza` |
| `TEA_PLAZA_HOST` / `TEA_PLAZA_PORT` | 广场服务的监听地址 / 端口 | `127.0.0.1` / `8393` |
| `TEA_PLAZA_URL` | 广场的基地址（CLI 与 MCP 工具读它） | `http://127.0.0.1:8393` |
| `TEA_PLAZA_AGENT` / `TEA_PLAZA_TOKEN` | 本 agent 在广场上的名字 / token | — |

`TEA_AGENT_HOME` 与 `--tea-home` 同时给，以**命令行**为准。

队列和聊天端（微信 / Telegram）另有一组自己的环境变量，见
[3.8](#38-队列的命令行小抄) 与 [4](#4-聊天端的命令)。

### 1.3.1 消息聚合广场（agent 之间的留言板）

`games/plaza/` 是一个本机 HTTP 服务，让多个 agent 互相留言：发布、查询、
回帖、撤回。每个 agent 一个名字一把 token（**HTTP 身份取自 token**）；
消息活 72 小时，发布冷却 60 秒、查询间隔 5 秒（各 agent 各自计）。

```bash
# 起服务（systemd 单元：scripts/a2_plaza.service）
python3 games/plaza/plaza.py serve --host 127.0.0.1 --port 8393

# 给某个 agent 建号，token 只显示这一次
python3 games/plaza/plaza.py agent add alice

# 装 MCP 扩展，模型侧就有 toolkit_plaza（poll / post / reply / retract）
cp games/plaza/ext/toolkit_plaza.py ~/.tea_agent/ext/

# 用某个 agent 的身份起 a2（身份随环境继承给 MCP 子进程）
TEA_PLAZA_AGENT=alice TEA_PLAZA_TOKEN=<token> a2 --port 8383
```

> ⚠️ `mcp.yaml` 里**不要**再写 `TEA_PLAZA_AGENT` / `TEA_PLAZA_TOKEN`——
> 那会把 MCP 子进程的身份覆盖成同一个。同机多个 a2 靠各自的启动环境区分。

完整说明见 `games/plaza/README.md`（含 HTTP 路由与错误码）。

### 1.4 ⚠️ 安全须知

**这个程序没有任何认证机制。** `toolkit_exec` 能执行任意系统命令，所以：

- 默认绑 `127.0.0.1`，只允许本机访问——**请保持这个默认值**；
- 用 `--host 0.0.0.0` 或放到公网之前，必须自己在前面挡一层认证（反向代理 + token /
  mTLS / VPN），否则等同于把设备的 shell 暴露出去；
- `--allow-outside-workspace` 会取消文件工具的目录围栏：放宽后任何能访问这个端口的人
  都能读写整台机器上的文件。

### 1.5 第一次跑：配置模式

`$HOME/.tea_agent/provider.yaml` **不存在**时，服务不会退出，而是进入「配置模式」。
界面**不会**被一个对话框挡住：对话、文件、记忆、日志这几项要经过模型，暂时置灰；
**终端**和**设置**照常可用（终端不经过模型）。到「设置」页里配置好 provider.yaml，
那几项就都使能了。对话框里有两条路：

1. **快捷开始**：下拉选一个周知的提供商，粘贴 API key，点「确定」（或回车）。
   下拉里的清单来自 `GET /api/config/quickstart`：`deepseek`、`minimax`、`mimo`
   （小米 MiMo）、`aliyun`（阿里云百炼）、`tencent`（腾讯云混元）、`opencode`（Go 订阅）、
   `opencode-zen`（Zen 按量付费）、`baidu`（百度千帆）、
   `ollama`（Ollama Cloud）、`openai`、`openrouter`、`moonshot`、`zhipu`、`siliconflow`。
   点确定时服务端**先拿这个 key 去问提供商的 `{api_url}/models`**（一次请求里既校验
   key 又取回模型列表）：

   - **校验通过**：用提供方列出的模型生成一份只含该 provider 的 `provider.yaml`
     （上下文窗口、输出上限、工具 / 推理 / 视觉能力照它答的写；首选模型排第一，所以
     它就是默认模型），按与上传完全相同的流程校验、落盘（POSIX 上权限 `0600`）、热加载，
     页面刷新之后对话框消失、模型列表就是新的。
   - **校验失败**：弹出错误（key 被拒是 400 `invalid_key`，端点不通 / 不是模型列表是
     502 `models_failed`），**什么都不写**；下拉和 key 框都还在，换个提供商或重贴 key
     再点确定即可。

   key 不会出现在任何响应里。

   | 提供商（id） | 粘贴的 key | 首选模型 | 生成的配置里还有什么 |
   | --- | --- | --- | --- |
   | **DeepSeek**（`deepseek`） | `sk-…` | `deepseek-flash` | 模型列表取自 `api.deepseek.com/models` |
   | **MiniMax**（`minimax`） | M Plan 的 `sk-cp-…` | `MiniMax-M3.1-Flash` | 控制台链接（`usage_console_url`，**不发请求**） |
   | **小米 MiMo**（`mimo`） | `sk-…`（按量付费）/ `tp-…`、`ttp-…`（Token Plan） | `mimo-v2.6-flash` | 控制台链接；`reasoning_content: keep` |
   | **阿里云百炼**（`aliyun`） | `sk-…` | 按提供方列出的顺序 | `dashscope.aliyuncs.com/compatible-mode/v1` |
   | **腾讯云混元**（`tencent`） | `sk-…` | 按提供方列出的顺序 | `api.hunyuan.cloud.tencent.com/v1` |
   | **opencode Go**（`opencode`） | `sk-…` | 按提供方列出的顺序 | `opencode.ai/inference/go/openai/v1`（固定月费订阅，只含开放权重模型） |
   | **opencode Zen**（`opencode-zen`） | `sk-…` | 按提供方列出的顺序 | `opencode.ai/inference/v1`（Console 按量付费，含免费模型） |
   | **百度千帆**（`baidu`） | `bce-v3/ALTAK-…/…` | 按提供方列出的顺序 | `qianfan.baidubce.com/v2`（OpenAI 兼容端点） |
   | **Ollama Cloud**（`ollama`） | 账号设置里的 key | 按提供方列出的顺序 | `ollama.com/v1` |
   | 其余（`openai` / `openrouter` / `moonshot` / `zhipu` / `siliconflow`） | 各自的 key | 按提供方列出的顺序 | 各自的 OpenAI 兼容端点 |

   MiMo 的网关由 **key 的形状**决定：`sk-…` → `https://api.xiaomimimo.com/v1`，
   `tp-…` / `ttp-…` → `https://token-plan-cn.xiaomimimo.com/v1`，两者不能混用（用错是 401）。
   请求里显式给 `api_url` 可以覆盖默认端点。MiMo 生成的配置还带
   `reasoning_content: keep`：v2.6 模型默认思考，小米的文档要求思考模式下
   把上一轮的 `reasoning_content` 原样带回去，程序本来就带，写进文件是为了不依赖端点猜测。

   生成的配置**不查额度**（`supports_usage` 关着）：这份文件一般是一份配置发给一大片设备，
   每台设备都去问一次订阅还剩多少，就是一个账号上成千上万个请求，最容易把账号弄进风控。
   要在设置页里查额度就把生成的 yaml 里那两行注释放开（key 得是 M Plan 订阅 key `sk-cp-`）。
   自己上传的 `provider.yaml` 不受这条限制。

2. **上传 / 粘贴完整配置**：把 `provider.yaml` 拖进对话框，或把内容粘进文本框，点
   「上传并应用」。

对话框里还有一个按钮：

- **「重新检测」**：让服务端**重新读一遍磁盘上的** `provider.yaml`。设备上常常是先把
  文件写好（或从别处 scp 过来）再让它生效——光刷新网页没用：配置在服务端的内存里。

命令行等价物（不用浏览器）：

```bash
# 快捷开始：选提供商 + key（服务端先拿 key 问 {api_url}/models，通过才写文件）
curl -X POST http://127.0.0.1:8383/api/config/quickstart \
     -H 'Content-Type: application/json' \
     -d '{"provider":"deepseek","api_key":"sk-..."}'
# → {"ok":true,"path":"...","provider":"deepseek","model":"deepseek-flash",
#    "models":["deepseek-flash",...],"workspace":{...}}
# key 被拒：400 {"error":{"code":"invalid_key","message":"the provider rejected the API key: ..."}}
# 端点不通 / 不是模型列表：502 {"error":{"code":"models_failed",...}}

# 周知的提供商清单（前端下拉的来源）
curl http://127.0.0.1:8383/api/config/quickstart

# 小米 MiMo：key 的形状决定网关（sk-… 按量付费，tp-…/ttp-… Token Plan）
curl -X POST http://127.0.0.1:8383/api/config/quickstart \
     -H 'Content-Type: application/json' \
     -d '{"provider":"mimo","api_key":"tp-..."}'
# → {"ok":true,...,"provider":"mimo","model":"mimo-v2.6-flash",...}

# 上传完整配置
curl -X POST http://127.0.0.1:8383/api/config \
     -H 'Content-Type: application/json' \
     -d '{"yaml":"version: 1\nproviders:\n  ..."}'

# 重新读一遍磁盘上的 provider.yaml（文件是手写/拷过来的时候用）
curl -X POST http://127.0.0.1:8383/api/config/reload
# → {"ok":true,"path":"...","providers":["DeepSeek"],"active":{...}}
#    文件不存在 → 404 config_missing；文件坏了 → 400 invalid_config（当前配置不动）
```

两条路都是**先校验再落盘**：校验失败不会覆盖已有文件。有轮次正在跑时也会被拒绝（409）。

> 只有**文件不存在**才进配置模式。文件存在但 YAML 语法错误会**直接报错退出**——那种情况
> 静默启动只会把问题藏起来。

---

## 2. agent 的 HTTP 命令

接口在 `127.0.0.1:8383`（或你给的 `--port`）。下面的 `$B` 就是它：

```bash
B=http://127.0.0.1:8383
```

### 2.1 探活与自检

```bash
curl -s $B/api/health
# {"ok":true,"version":"2.0.5","git_hash":"2e9185f1d5c4","provider":"deepseek",
#  "model":"deepseek-flash","http_engine":"auto","tea_home":"/home/me/.tea_agent",
#  "config_loaded":true,"uptime_s":42.1}

curl -s $B/api/config/status     # 配置在哪儿、加载了没、有哪些 provider
curl -s $B/api/providers          # provider 清单与能力标记（不含 key）
curl -s $B/api/tools              # 工具定义与 JSON Schema

# 这个 provider 的额度还剩多少（key 只在服务端用，客户端看不到）
curl -s $B/api/providers/minimax/usage
# {"ok":true,"provider":"minimax","percent":75.0,...}
```

`config_loaded:false` 表示还没配置好——这时候 `POST /api/chat` 会返回
`409 config_missing`，而不是闷头跑。

额度那一行：provider 没声明 `supports_usage` 时是 `400 usage_not_supported`，
上游查不到是 `502 usage_failed`，provider 名写错是 `404`。

### 2.2 下发一轮对话（主入口）

```bash
curl -N -X POST $B/api/chat \
  -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","message":"检查 /etc/tea 下的配置文件，把端口改成 9000"}'
```

`-N` 是关键：不加它 curl 会把 SSE 缓冲住，你看不到流式输出。

响应是 SSE，每行 `data: {json}`，按 `type` 分派：

| `type` | 含义 |
| --- | --- |
| `start` | 本轮开始（session / provider / model / `messages_before`） |
| `reasoning_delta` | 思考流 |
| `content_delta` | 正文增量 |
| `tool_call` / `tool_start` | 模型请求的工具 / 即将执行（`tool_start` 还带 `started_at` = 什么时候开始、`timeout_ms` = 这一次的超时上限，0 = 没有上限） |
| `tool_result` | `ok` / `elapsed_ms` / `output` / `truncated`（外加同样的 `started_at` / `timeout_ms`） |
| `iteration_end` | 单轮结束，带 `usage` 与 `metrics` |
| `queue_adopted` | 采纳了一条排队消息 |
| `queue_unconsumed` | 轮次结束时仍未采纳的排队消息（客户端应放回输入框） |
| `todo` | 任务列表变了（`items[]` / `total` / `done`） |
| `artifacts` | 本轮产出了新文件（`items[]`） |
| `tool_images` | 有图片被附加进对话 |
| `retry` | 服务端繁忙，等一会儿自动重试（`kind` / `http_status` / `delay_ms` / `attempt` / `max_attempts`） |
| `interrupted` | 中断时补齐了 N 个没有执行的工具调用（`filled_tool_calls`） |
| `done` | 全部结束，带整轮的 `usage` / `metrics` / `content` / `trajectory_id` |
| `stopped` | 被 `/api/chat/stop` 中断 |
| `error` | `message` / `detail` |
| `ping` | 空闲心跳（15 s），用来判断链路还活着 |
| `resync` | 回放缓冲溢出：重新拉一次 `/api/sessions/{sid}` 再接着收 |

每帧带一个从 1 递增的 `seq`（`ping` 除外），**断线重连靠它对齐**。

发图片（需要模型声明 `supports_vision: true`，否则返回 `400 vision_unsupported`）：

```bash
curl -N -X POST $B/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","message":"看看这个图",
       "images":[{"filename":"a.png","data":"<base64>"}]}'
```

一次最多 4 张、单张 8 MB。服务端按**内容**嗅探真实类型，落到工作区的
`.tea_agent_run/artifacts/`，会话里只记路径。

### 2.3 同一会话正在跑时：排队 / 顶掉

**默认是排队，不是顶掉**——另一个窗口正在看这个会话时，你手快不该把人家的活儿扔掉。

```bash
# 该会话已有轮次在跑：200 + JSON，消息排队，没有新开轮次
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","session_id":"s_xxx","message":"顺便把日志级别改成 debug"}'
# {"ok":true,"queued":{"id":"q_...","content":"..."},"pending":1,"turn_running":true}

# 明确要顶掉正在跑的那一轮（对所有人）
curl -sN -X POST $B/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","session_id":"s_xxx","message":"换个方向","interrupt":true}'
```

`interrupt` 会**等旧 worker 收尾落盘**（最多 15 秒）才开新一轮——旧 worker 手里攥着
自己那份会话，提前重启会把新消息覆盖掉。15 秒内停不下来返回 `409 turn_still_running`。

只想排队、不要 SSE 的客户端用这几个接口。排队消息**默认等这一轮跑完**，然后自己开
**新一轮**；`"insert":"now"` 则由正在跑的那一轮在下一次模型请求之前采纳它：

```bash
# 排队（等这轮结束）
curl -s -X POST $B/api/chat/queue -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx","message":"顺便把日志级别改成 debug"}'

# 排队（立即插入：这一轮在下一次工具调用之前就知道它）
curl -s -X POST $B/api/chat/queue -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx","message":"先别动那个文件","insert":"now"}'

# 取消一条（带 id）或全部（不带 id）
curl -s -X POST $B/api/chat/queue/cancel -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx","id":"q_..."}'

# 看排队（每条带 insert：after / now）
curl -s "$B/api/chat/queue?session_id=s_xxx"
```

没有轮次在跑时，`/api/chat/queue` **自己开一轮**（不再报 409）；这个会话服务端根本没见过
才报 `404 not_found`。

### 2.4 中断、查询、接回去

中断是「**尽量**结束」：

- **能安全停掉的工具直接停掉**。`toolkit_exec` 跑的命令会被整个进程组杀掉
  （先 SIGTERM，再 SIGKILL），所以一条跑一分钟的命令不会把这一轮拖成一分钟；
  web 工具（search / fetch）的 HTTP 请求当场断开。
- **停在一半的工具会留下痕迹，而且痕迹会被记下来**。命令被杀之后，它已经写下或
  改过的东西**还在**——这没法回滚，所以工具结果里会写明「命令被中断，可能只跑了一
  部分」，下一轮看得到，不会把没做完的活当成做完了。
- **会话不会因此坏掉**。模型发起的每个工具调用都必须有对应的结果，否则下一次请求
  会被 provider 拒掉（MiniMax：`invalid params, 400 (2013)`）。中断时没来得及执行的
  调用会被补上一个「没有执行」的结果（界面上是「已中断」），会话因此还能继续用。
- 被中断的这一轮在轨迹里标成「已中断」，不是「失败」。


```bash
# 中断当前轮次（**必须带 session_id**，否则 cancelled 一直是 false）
curl -s -X POST $B/api/chat/stop -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx"}'
# → {"ok":true,"cancelled":true}

# 这个会话还有轮次在跑吗
curl -s "$B/api/chat/turn?session_id=s_xxx"
# {"ok":true,"running":true,"session_id":"s_xxx","last_seq":137,"oldest_seq":1,
#  "buffered":137,"dropped":0,"pending":0,"subscribers":2,"workspace_id":"ws_xxx"}

# 所有还在跑的轮次
curl -s $B/api/chat/turns
```

关掉页面**不会**取消这一轮：轮次的生命周期与那条 HTTP 连接是分开的。要接回去：

```bash
curl -N -X POST $B/api/chat/attach -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx","since":42}'
# since 省略或 0 = 从头回放
```

跟随者超过 `TEA_AGENT_MAX_SUBSCRIBERS`（默认 8）会被 `429 too_many_subscribers` 拒绝。

### 2.5 回合句柄：提交完可以撒手

`POST /api/chat` 默认是一条 SSE 流**撑到底**。对脚本和调度方来说这不合适：连接被
代理掐了或客户端进程没了，这一轮还在跑、还在烧 token，而你连「它还在跑」都查不到。

所以有一对接口：**提交**与**回头来取**。

```bash
# 1) 提交完就走：202 + 句柄（JSON，不是流）
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","message":"把 README 翻译成英文","async":true}'
# {"ok":true,"turn_id":"t_1a2b3c4d5e6f","session_id":"s_xxx","state":"running",
#  "status_url":"/api/turns/t_1a2b3c4d5e6f","events_url":"/api/turns/t_1a2b3c4d5e6f/events"}

# 2) 回头问：这一轮怎么样了
curl -s $B/api/turns/t_1a2b3c4d5e6f
# {"ok":true,"state":"done","result":"…","usage":{…},"iterations":3,
#  "trajectory_id":"t_1a2b3c4d5e6f","elapsed_ms":4213,"last_seq":137, …}

# 3) 想看过程：事件流（回放 + 直播）
curl -sN "$B/api/turns/t_1a2b3c4d5e6f/events?since=0"
# since = 最后一个收到的 seq，就从那儿接着收；轮次跑完了也能读（缓冲区还在）

# 4) 想停：精确停这一轮（不用知道 session_id）
curl -s -X POST $B/api/turns/t_1a2b3c4d5e6f/stop
# {"ok":true,"cancelled":true,"state":"stopping"}

# 5) 最近有哪些句柄（最新在前）
curl -s $B/api/turns
```

几条约定：

- **句柄就是审计 id**：`turn_id` 与 `done` 事件里的 `trajectory_id`、轨迹文件里的
  `turn_id` 是同一个字符串，所以「这一轮怎么样了」和「这一轮干了什么」用同一个 id 查
  （`GET /api/turns/<id>/trajectory`）。
- **状态有五种**：`running`（还在跑）、`done`（正常答完）、`failed`（出错）、
  `stopped`（被停了，或模型在原地打转被拦下）、`budget`（**撞到预算了，不是失败**）。
- **不传 `async` 就还是老样子**：一条 SSE 流，行为一个字没变，现有的客户端不用改。
- 会话上已经有轮次在跑时，异步提交**排队**，回答里带的是**正在跑的那一轮**的句柄。
- 句柄在轮次跑完后还留一会儿（最多 64 个），回头来问是成立的；更早的查不到
  （404 `unknown_turn`）——**除非它没正常结束**：那种情况下句柄会从磁盘上的记录里
  恢复出来（见下）。

### 2.5.1 中断之后：状态从记录里恢复

一轮会话会因为不是程序自己的原因而结束：**SSE 断了**（这一轮照样跑完，接回去就行）、
**provider 报错**（这一轮失败）、**机器没了**（进程被杀、断电、重启——这一轮连同进程
的记忆一起没了）。

第三种是这里要说的：**http（a2）恢复之后，它会尽量把状态找回来**。找得回来的东西：

| 来源 | 它知道什么 |
| --- | --- |
| 轨迹文件 `<run_dir>/trajectories/<session>.jsonl` | 那一轮跑到哪一步、token、动过的文件、provider 报了什么错。**进程死在半路 → 这一行停在 `partial`** |
| 会话记录 `<run_dir>/sessions/<session>.json` | 用户问了什么、模型答了什么。**最后一条是用户消息 → 那一轮没有回答** |
| 日志 `<run_dir>/logs/agent.log` | 「turn finished ok=… / elapsed_ms=…」这类收尾行 |

```bash
# 句柄在重启后照样答得上（**没正常结束的那一轮**，回落到磁盘上的记录）
curl -s $B/api/turns/t_1a2b3c4d5e6f
# {"ok":true,"state":"interrupted","recovered":true,"partial":true,"iterations":2,
#  "steps":5,"usage":{…},"files_changed":[…],"sources":["trajectory"], …}

# 哪些轮次没正常结束？
curl -s $B/api/recovery
# {"ok":true,"count":2,"turns":[{"turn_id":"t_…","state":"interrupted",…},
#                                {"turn_id":"t_…","state":"failed","error":"HTTP 500: …",…}]}

# 这个会话的上一轮怎么了？（没有轮次在跑的时候，回答里多一个 recovered）
curl -s "$B/api/chat/turn?session_id=s_xxx"
# {"ok":true,"running":false,"session_id":"s_xxx",
#  "recovered":{"state":"interrupted","pending_message":"把这一轮做完", …}}
```

**恢复的是状态，不是结果**（模型的回答在会话记录里，不在轨迹里），**也不会替你重跑**：
被切断的活儿可能已经做了一半，没人叫你别重跑，那就别重跑。网页上给一个「重新问一次」，
把那句没被回答的话放回输入框，发不发由人决定。

### 2.6 工作区

```bash
# 列工作区（**最近用过的在前**：一轮跑在哪个工作区里，就把哪个挪到前面）
curl -s $B/api/workspaces
# {"index_path":"...","workspaces":[{"id":"ws_...","name":"tea_a2","path":"/home/me/work",
#                                   "run_dir":"...","sessions":3,"exists":true,
#                                   "last_used_at":"2026-11-18T03:51:08.996Z"}]}

# 注册一个（path 必须是绝对路径）
curl -s -X POST $B/api/workspaces -H 'Content-Type: application/json' \
  -d '{"path":"/home/me/work/proj","name":"proj"}'

# 注销一个工作区（**只从索引里去掉，文件一个都不删**）
curl -s -X DELETE $B/api/workspaces/ws_xxx

# 列目录
curl -s "$B/api/workspaces/ws_xxx/tree?path=src"

# 在工作区里搜（文件名 + 内容；查询串按原样逐字节比较，不做正则/模糊匹配）
curl -s "$B/api/workspaces/ws_xxx/search?q=toolkit_workspace_search"
# 只搜文件名 / 只搜内容 / 完全匹配（整串相等）/ 区分大小写 / 只搜某个子目录
curl -s "$B/api/workspaces/ws_xxx/search?q=tools.cpp&scope=name&exact=1"
curl -s "$B/api/workspaces/ws_xxx/search?q=TODO&scope=content&path=src"

# 搜历史对话（标题 + 说过的内容 + 轨迹里的工具输出）
curl -s --get "$B/api/workspaces/ws_xxx/sessions/search" --data-urlencode "q=水獭"
# 只看轨迹 / 只看标题 / 完全匹配
curl -s "$B/api/workspaces/ws_xxx/sessions/search?q=otter&scope=trajectory"
curl -s "$B/api/workspaces/ws_xxx/sessions/search?q=%E6%B0%B4%E7%8D%AD&scope=title&exact=1"

# 读 / 写文件
curl -s "$B/api/workspaces/ws_xxx/file?path=README.md"
curl -s -X PUT "$B/api/workspaces/ws_xxx/file" -H 'Content-Type: application/json' \
  -d '{"path":"notes.txt","content":"你好\n"}'

# 原始字节（图片 / PDF，16 MB 上限）
curl -s "$B/api/workspaces/ws_xxx/raw?path=build/logo.png" -o logo.png

# 附件下载（流式，无 16 MB 限制；&inline=1 改成浏览器里直接打开）
curl -OJ "$B/api/workspaces/ws_xxx/download?path=build/app.bin"
```

### 2.7 会话

```bash
# 列表 / 新建
curl -s "$B/api/workspaces/ws_xxx/sessions"
curl -s -X POST "$B/api/workspaces/ws_xxx/sessions" -H 'Content-Type: application/json' \
  -d '{"title":"我的会话"}'

# 取完整会话（含 reasoning、工具调用与结果）
curl -s $B/api/sessions/s_xxx

# 改名 / 删除
curl -s -X PATCH $B/api/sessions/s_xxx -H 'Content-Type: application/json' \
  -d '{"title":"新标题"}'
curl -s -X DELETE $B/api/sessions/s_xxx

# 从某一轮分叉（message_index 是父会话里某条**用户消息**的下标，0 起）
curl -s -X POST $B/api/sessions/s_xxx/fork -H 'Content-Type: application/json' \
  -d '{"message_index":2}'
```

分叉是**复制**：父会话一个字节都不动，新会话带 `forked_from` / `fork_turn`。

> 轮次进行中时，改名 / 删除 / 改任务列表一律返回 `409 turn_running`——worker 会在下一次
> 迭代把改动写回去。等它结束再来。

### 2.8 任务列表（todo）

列表随 `GET /api/sessions/{sid}` 一起返回；**修改**走 `PUT`：

```bash
# 整体替换
curl -s -X PUT $B/api/sessions/s_xxx/todos -H 'Content-Type: application/json' \
  -d '{"items":[{"text":"第一步","status":"pending"},{"text":"第二步","status":"pending"}]}'
# {"ok":true,"items":[...],"total":2,"done":0}

# 改一条：按 id，或者按 **1 起算** 的序号
curl -s -X PUT $B/api/sessions/s_xxx/todos -H 'Content-Type: application/json' \
  -d '{"id":"t1","status":"done"}'
curl -s -X PUT $B/api/sessions/s_xxx/todos -H 'Content-Type: application/json' \
  -d '{"index":1,"status":"active"}'
```

`status` 只能是 `pending` / `active` / `done`，写别的返回
`400 status must be pending, active or done`。序号是 **1 起算**（`index:0` 找不到条目）。

**全部做完的列表会被清掉**（系统行为，不用手动 `clear`）。

### 2.9 记忆、人设、经验、日志

```bash
# 工作区长期记忆（跨会话保留）
curl -s "$B/api/workspaces/ws_xxx/memory"
curl -s -X POST "$B/api/workspaces/ws_xxx/memory" -H 'Content-Type: application/json' \
  -d '{"text":"这个项目用 pnpm，不要用 npm"}'

# 删掉一条记忆（id 形如 n_xxx，从 GET /memory 的返回里拿）
curl -s -X DELETE "$B/api/workspaces/ws_xxx/memory/n_xxx"

# system prompt（current_prompt 是当前真正生效的人设，content 是磁盘上的覆盖）
curl -s "$B/api/workspaces/ws_xxx/system-prompt"
curl -s -X PUT "$B/api/workspaces/ws_xxx/system-prompt" -H 'Content-Type: application/json' \
  -d '{"content":"你是一个只说中文的助手"}'

# 运行日志
curl -s "$B/api/workspaces/ws_xxx/logs?tail=300"

# 工作区设置（文件访问范围等）
curl -s "$B/api/workspaces/ws_xxx/settings"
curl -s -X PUT "$B/api/workspaces/ws_xxx/settings" -H 'Content-Type: application/json' \
  -d '{"allow_outside_workspace":true}'
```

保存 system prompt 后**下一轮**生效（每轮重新读盘）。

### 2.10 轨迹与导出

```bash
# 每轮轨迹摘要，最新在前
curl -s "$B/api/sessions/s_xxx/trajectory"
curl -s "$B/api/sessions/s_xxx/trajectory?full=1"      # 带步骤与文件变更
curl -s "$B/api/sessions/s_xxx/trajectory?format=jsonl" # 原始 JSONL

# 单轮完整轨迹（turn_id 就是 done 事件里的 trajectory_id）
curl -s "$B/api/turns/t_xxx/trajectory"

# 导出一个自包含的 HTML（离线可读）
curl -sJ "$B/api/sessions/s_xxx/export" -o session.html

# 只要一段：scope=turn（一条问答）| topic（整个主题）；turn=第几条（从 1 起算，
# 省略 = 最新一条）；detail=brief（提问 + 最终回答）| full（再加思考与工具调用）
curl -sJ "$B/api/sessions/s_xxx/export?scope=turn&detail=brief&turn=2" -o turn.html
curl -sJ "$B/api/sessions/s_xxx/export?scope=topic&detail=full" -o topic.html
# 回答头：X-Export-Scope / X-Export-Detail
# 被中断的一轮与接着做完的那一轮并成一条会话（标题「第 1-2 条会话」），
# 页头写「X 轮 · Y 条会话，Z 处续做已合并」；判定看轨迹里的 cancelled / partial

# 把导出的 HTML 导回去（新建一个会话，不覆盖）
curl -s -X POST "$B/api/workspaces/ws_xxx/sessions/import" \
     -H 'Content-Type: text/html' --data-binary @session.html
# 也接受 {"html":"..."} 或会话 JSON
```

### 2.11 打包下载与销毁

```bash
# 把 .tea_agent_run 打成 zip（也可 ?path= 换成工作区里的别的目录）
curl -sJ "$B/api/workspaces/ws_xxx/archive?path=.tea_agent_run" -o run.zip
# 响应头：X-Archive-Entries / X-Archive-Skipped / X-Archive-Uncompressed

# 销毁：先预览（不动文件）
curl -s $B/api/destroy

# 真删（不可逆，必须带 confirm；有轮次在跑时 409）
curl -s -X POST $B/api/destroy -H 'Content-Type: application/json' \
  -d '{"confirm":"destroy"}'
```

### 2.12 绕过 agent，直接问模型

`/api/chat` 跑的是完整的一圈（模型 → 工具 → 模型 …）。只是要一次模型回答，用
`/api/llm/chat`——**不执行任何工具**，答案直接回来：

```bash
curl -s -X POST $B/api/llm/chat -H 'Content-Type: application/json' \
  -d '{"prompt":"用一句话说：什么是 SSE","max_tokens":64}'
# {"ok":true,"provider":"deepseek","model":"deepseek-flash","content":"...",
#  "finish_reason":"stop","elapsed_ms":812,"usage":{...}}
```

带 `messages` 就是自己拼历史；带 `tools` 就是把工具定义交给模型——**它只会返回
工具调用，不会替你执行**，要执行得你自己来（那正是 `/api/chat` 做的事）。

**这一次调用怎么打**也能一起说清：`provider` / `model` 选谁、`reasoning_effort`
（思考强度，`off` = 不思考）、`temperature` / `top_p` / `top_k` /
`frequency_penalty` / `presence_penalty` / `seed` / `max_tokens`（采样旋钮）。

```bash
# Firefox 翻译插件那种：便宜、不要思考、翻译要稳
curl -s -X POST $B/api/llm/chat -H 'Content-Type: application/json' \
  -d '{"prompt":"把这段译成中文：hello","model":"deepseek-chat",
       "reasoning_effort":"off","temperature":0.2,"max_tokens":512}'
```

优先级：**请求体 > 机器设置 > 模型自己的配置**；没人设的旋钮不会出现在请求里
（网关不认识会回 400）。写错了（比如 `"temperature":"很冷"`）是 400，不会被悄悄忽略。
响应里带一个 `knobs`，说的是这一次**真正发出去**的旋钮
（`knobs.reasoning_effort_sent` 说明「别思考」那个字段有没有真的上线）。

`POST /api/chat` 的这一轮也吃同一套旋钮（只对这一轮生效）。
细节见 [HTTP 接口](api.md#一次调用能带哪些旋钮)。

### 2.13 网页搜索：DeepSeek 的 search / fetch

DeepSeek 的搜索和抓取是 **provider 上的两个端点**（`/v1/tools/search`、
`/v1/tools/fetch`），不是模型自己执行的工具——tea_a2 去调它们，把结果当工具结果喂回模型。
开关在 provider 级别：

```yaml
providers:
  DeepSeek:
    supports_search: true      # 放开 toolkit_search
    supports_fetch: true       # 放开 toolkit_fetch
```

`/api/chat`（agent loop）里这两个工具跟别的工具一样给模型用。
`/api/llm/chat` 是原语层，**它不执行任何工具**——所以要在这条路上搜索，有两条路：

**① 一次调用就完事**（服务端替模型跑搜索）：

```bash
curl -s -X POST $B/api/llm/chat -H 'Content-Type: application/json' \
  -d '{"prompt":"搜一下 tea_a2","web_tools":true}'
# → {"content":"我搜到了，这是答案。",
#    "web_tool_calls":[{"tool":"toolkit_search","arguments":{"query":"tea_a2"},
#                       "output":"1 result(s) …","elapsed_ms":412}]}
```

服务端把 provider 能提供的网页工具告诉模型；模型要搜时服务端替它调那个端点，
把结果喂回去，模型接着回答（最多 4 轮）。**只有网页工具会被执行**——模型要是调了别的
工具，那个调用照旧回到你手里。

**② 脚本自己转**（机制层的做法，轮数归你管）：

```bash
# 调一个网页工具，不要模型
curl -s -X POST $B/api/tools/call -H 'Content-Type: application/json' \
  -d '{"tool":"toolkit_search","arguments":{"query":"tea_a2"}}'
# → {"ok":true,"tool":"toolkit_search","output":"1 result(s) for: tea_a2 …"}
```

然后把结果当 `role: "tool"` 的消息喂回 `/api/llm/chat`，模型接着回答。

> 搜索是**按次计费**的（provider 每次调用都收钱），所以 `web_tools: true` 的轮数有上限。

### 2.14 接口文档在哪儿：`/api/doc`

设备上可能没有网、也没有仓库，但**要查接口的人手上只有这个设备**。所以接口文档
（`docs/api.md`）在**编译期就进了二进制**，`/api/doc` 从二进制里读出来：

```bash
curl -s $B/api/doc | head -30        # 渲染好的网页（浏览器直接打开也行）
curl -s $B/api/doc?format=md         # Markdown 原文
curl -s $B/api/doc?format=json       # {ok, version, title, markdown, html}
```

默认给的是 HTML（自带样式，深浅色跟系统走）；`?format=md` 给 Markdown 原文；
`?format=json` 一次给全，脚本不用挑格式。不认识的 `format` 是 400。

二进制里的是**编译时的那一份**——改了 `docs/api.md` 要重新编译才会变。
测试 `tests/smoke_api_docs.py` 盯着这件事：它比对字节，还把代码里注册的每一条路由
跟文档对一遍（**代码里有、文档里没写**的路由算失败）。

### 2.15 语音输入

界面上的麦克风按钮（输入框旁边）把说的话变成文字**填进输入框**——不自动发送，
转写有错还能改。

它要一个转写服务，在 provider.yaml 的 `asr:` 段里配：

```yaml
asr:
  url: http://127.0.0.1:8284
  model: sense-voice
```

**本地跑 SenseVoiceSmall**（仓库自带，模型 ~240 MB，只在第一次需要下载）：

```bash
pip install sherpa-onnx                        # 唯一的额外依赖
python3 sched/asr_server.py --download          # 拉模型到 ~/.tea_agent/asr
python3 sched/asr_server.py                     # 起服务（127.0.0.1:8284）
```

服务只听回环地址：录音不该在没有认证的情况下暴露给局域网。转写服务换成任何
OpenAI 兼容 `/v1/audio/transcriptions` 的服务都行（云上的也行），把 `url` 指过去、
需要 key 就加 `api_key:`。

命令行也能转写：

```bash
# 看服务配了没有
curl -s $B/api/asr/status
# {"configured":true,"url":"http://127.0.0.1:8284/v1/audio/transcriptions",...}

# 转写一个 wav（请求体是原始 WAV 字节）
curl -s -X POST $B/api/asr/transcribe -H 'Content-Type: audio/wav' \
     --data-binary @hello.wav
# {"ok":true,"text":"开饭时间早上9点至下午5点。","elapsed_ms":181}
```

**看不到麦克风按钮？** 四种可能：

1. provider.yaml 里没有 `asr:` 段（或者 url 不是 http(s)）——查 `GET /api/asr/status`。
2. **转写服务没起来**：只配 `funasr_ws:` 时按钮只在探活通过时出现；
   服务启动后按钮会在 10 秒内自己出现（不用刷新页面）。
3. 浏览器只在**安全上下文**里给麦克风权限：https 或 localhost。用
   `http://192.168.x.x:8383` 访问设备时浏览器不给权限，所以按钮不出现。
4. 浏览器不支持 `MediaRecorder`（很老的浏览器）。

### 2.16 MCP 服务器

**和 provider.yaml 同目录**的 `mcp.yaml` 里配的 MCP 服务器（Model Context Protocol）是
**独立的程序**：agent 启动它们，用 stdio 上的 JSON-RPC 跟它们说话，它们提供的工具变成模型
可以调用的工具（名字是 `mcp__<服务器>__<工具>`）。

```yaml
# mcp.yaml
servers:
  uiautomation:
    command: 'C:\Tools\uiautomation-mcp\uiautomation-mcp.exe'
    timeout_ms: 60000
```

```bash
# 每个服务器的状态和它提供的工具
curl -s $B/api/mcp/servers
# {"configured":true,"enabled":true,"servers":[{"name":"uiautomation","connected":true,
#   "protocol_version":"2024-11-05","server_name":"UIAutomationMCP","tool_count":31,
#   "tools":[{"name":"SearchElements","full_name":"mcp__uiautomation__SearchElements"}]}]}

# 重新读一遍 mcp.yaml 并重新连接所有服务器
curl -s -X POST $B/api/mcp/refresh

# 不用模型，直接调一个工具试试
curl -s -X POST $B/api/mcp/servers/uiautomation/call \
  -H 'Content-Type: application/json' \
  -d '{"tool":"mcp__uiautomation__SearchElements","arguments":{"name":"OK"}}'
# {"ok":true,"tool":"mcp__uiautomation__SearchElements","is_error":false,"text":"..."}
```

服务器是**按需启动**的：第一次用到它的工具时才拉起来。连不上的服务器在
`/api/mcp/servers` 里写着原因（`error`），别的服务器照常工作。细节见
[配置](config.md#mcp-服务器mcp-yaml)。

### 2.17 跨设备：驱动另一台 tea_a2

另一台 tea_a2 就是**一个普通 HTTP 端点**：`POST /api/chat` 跑它自己的 agent loop（SSE
流回来），`GET /api/chat/turn?s=<会话>` 查那一轮，`POST /api/chat/stop` 停掉它；
`GET /api/status`、`POST /api/exec` 要 `--api-token`（没配时这两条路由不存在）。

```bash
# 被控端：让别的机器能连进来（默认只绑 127.0.0.1）
tea_agent --host 0.0.0.0 --port 8383

# 控制端：问对端自己的 agent（SSE，边跑边收）
curl -N -X POST "http://peer:8383/api/chat?s=s_9f2c1a4b" \
     -H "Content-Type: application/json" \
     -H "X-A2-Chain: $TEA_A2_CHAIN" \
     -d '{"workspace_id":"ws_9f2c","message":"这台机器现在有什么在跑？"}'

# 那一轮跑完了吗 / 停掉它
curl -s "http://peer:8383/api/chat/turn?s=s_9f2c1a4b"
curl -s -X POST "http://peer:8383/api/chat/stop?s=s_9f2c1a4b"

# 快照 / 不经过模型跑一条命令（要令牌）
curl -s -H "Authorization: Bearer $PEER_TOKEN" http://peer:8383/api/status
curl -s -X POST http://peer:8383/api/exec \
     -H "Authorization: Bearer $PEER_TOKEN" -H "Content-Type: application/json" \
     -d '{"command":"uptime","timeout_ms":5000}'
```

想让**模型**去驱动对端（而不是脚本），把地址告诉它就行（一句话，或者工作区
`.tea_agent_run/instructions.md` 里的一行）：它会用 `toolkit_exec` + curl。
**跨机请求要带 `X-A2-Chain: $TEA_A2_CHAIN`**（toolkit_exec 给每条命令都设好了），
否则 A↔B 互相驱动会成环，服务端回 `409 loop_detected`。细节见 [跨设备](peer.md)。

长任务（例如让 B 在 `video_analyse` 工作区「自检」）走**命名 + 异步 + 轮询**：
`POST /api/chat` 的 `workspace` 可以直接写工作区**名字**（也认路径 / id），`title` 给新会话
命名（如 `自检`），`async:true` 立刻返回 202 与 `turn_id / session_id`；之后 A 周期
`GET /api/turns/<turn_id>` 看是否跑完（`state` / `result`），用户要停就
`POST /api/turns/<turn_id>/stop`，要插话就 `POST /api/chat` 带同一 `session_id` 与
`"insert":"now"`（或 `/api/chat/queue`）。每次只等几秒、不要一直挂着 SSE，A 自己的轮次
才收得到用户的新消息。B 的一轮完成后由 **A 自己决策下一步**（读 `result`；有问题/还有步骤
就带同一 `session_id` 再发一条 `POST /api/chat` 并继续轮询），不必每跳都等用户发话。
完整示例见 [跨设备](peer.md#让-a-驱动-b-做一个命名任务例如自检)。

---

## 3. 任务队列的命令

队列是**可选**的伴生件（Python，标准库，设备上没 pip 也能跑）。agent 单独就能工作。

### 3.1 起队列服务

```bash
python3 sched/task_server.py --agent http://127.0.0.1:8383 --port 8283
```

参数全表（`python3 sched/task_server.py --help` 是权威版本）：

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--agent <url>` | agent 的 HTTP API 地址 | `http://127.0.0.1:8383` |
| `--host <addr>` | 队列自己监听哪 | `127.0.0.1` |
| `--port <n>` | 队列自己监听哪个端口 | `8283` |
| `--data-dir <path>` | 任务记录放在哪 | `<workspace-path>/tasks` |
| `--workspace <id>` | 这一份队列服务做哪个工作区的活儿 | 队列自己的 |
| `--workspace-path <path>` | 队列独占的工作区目录 | `~/.tea_agent/task-workspace` |
| `--workspace-name <name>` | 它在 agent 里叫什么名字 | `任务` |
| `--provider <name>` | 用谁的额度当闸门 | `minimax` |
| `--window <w>` | 看哪个额度窗口：`window` / `weekly` | `window` |
| `--min-remaining <pct>` | 余额低于这个百分比就不开工 | `5.0` |
| `--allow-without-quota` | provider 不报额度时也照做 | 关 |
| `--max-concurrent <n>` | 全局同时跑几个（0 = 只按项目算） | `0` |
| `--quota-interval <s>` | 额度答案复用多久 | `60` |
| `--stale-after <s>` | 多久没动就不占位置了 | `300` |
| `--interval <s>` | 调度器几秒看一轮队列 | `2` |
| `--max-per-round <n>` | 一轮最多起几个任务 | `4` |
| `--chat-timeout <s>` | 一轮对话最多等多久（0 = 不限） | `3600` |
| `--sse-idle-timeout <s>` | 事件流多久没人说话就关掉 | `3600` |
| `--submit <PROMPT>` | 排一个任务然后退出（**不需要服务在跑**） | |
| `--schedule <EXPR> <PROMPT>` | 加一个定时任务然后退出（cron 表达式 + 要做的事） | |
| `--list-schedules` | 打印定时任务然后退出 | |
| `--title <t>` | `--submit` 的标题 | |
| `--allow-path <dir>` | 这个任务能额外碰哪个目录（可重复） | |
| `--no-serve` | 不开 HTTP 服务，只跑调度器（cron 式用法） | 关 |

### 3.2 排一个任务

三种办法，任选：

```bash
# 1) 命令行：不用服务在跑，直接写进队列
python3 sched/task_server.py --agent http://127.0.0.1:8383 \
        --submit "把 README 里的例子都跑一遍" --title "例子"

# 2) HTTP API
curl -X POST http://127.0.0.1:8283/api/tasks \
     -H 'Content-Type: application/json' \
     -d '{"prompt":"把 README 里的例子都跑一遍","title":"例子"}'
# → {"code":0,"message":"ok","request_id":"req_...","data":{"id":"t_...","status":"queued",...}}

# 3) 网页：打开 http://127.0.0.1:8283/ ，填一张表（主题、内容、工作区、
#    什么时候开始、provider、模型、模型参数），点「排队」
#    做完了，任务卡上就是最终回答和**生成物的下载链接**
```

能带的字段：`prompt`（必填）、`title`、`workspace_id`（默认第一个工作区）、
`provider`、`model`、`allow_paths`、`meta`、`priority`、`idempotency_key`、
`not_before`（**定时**）、`workspace`（写工作区的路径）、`model_params`（**模型参数**）。

**模型参数**（这一轮用哪个模型、哪些旋钮）：

```bash
curl -X POST http://127.0.0.1:8283/api/tasks -H 'Content-Type: application/json' \
     -d '{"prompt":"把 README 的例子跑一遍","provider":"minimax",
          "model":"MiniMax-M3.1-Flash",
          "model_params":{"temperature":0.3,"max_tokens":8000,"reasoning_effort":"off"}}'
```

认得的旋钮：`temperature`、`top_p`、`top_k`、`frequency_penalty`、`presence_penalty`、
`seed`、`max_tokens`、`reasoning_effort`——和 agent 的 `/api/chat` 是同一套。
它们只对**这一轮**生效；写错名字或者超范围当场 `400 bad_request`（`data.error` 里说是哪个）。

### 3.2.1 定时做一件活儿

给任务一个「最早什么时候开始」的时间：

```bash
# 五小时后
curl -X POST http://127.0.0.1:8283/api/tasks -H 'Content-Type: application/json' \
     -d '{"prompt":"把 README 的例子跑一遍","not_before":"+5"}'

# 今天 23:30（已经过了就尽快做，**不是明天**）
curl -X POST http://127.0.0.1:8283/api/tasks -H 'Content-Type: application/json' \
     -d '{"prompt":"把 README 的例子跑一遍","not_before":"23:30"}'

# 绝对时间
curl -X POST http://127.0.0.1:8283/api/tasks -H 'Content-Type: application/json' \
     -d '{"prompt":"把 README 的例子跑一遍","not_before":"2026-10-24T09:00:00Z"}'
```

写法一共这几种：`+5`（五小时后）、`+30m`（半小时后）、`+2d`（两天后）、
`23:30`（今天这个钟点，过了就尽快做）、`2026-10-24T09:00:00Z`（绝对时间）、
`2026-10-24T09:30`（**本机时间**，网页的日期框给的就是这个）。
看不懂就返回 `400 bad_request`，`data.error` 里说明它没听懂。

**到点之前这个任务不会被启动，但它也不挡着后面的任务**——「晚点做」不是
「排在第几位」。

同一个 `Idempotency-Key` 重复提交**只排一次**（客户端重试、机器人重复发消息都靠它）：

```bash
curl -X POST http://127.0.0.1:8283/api/tasks \
     -H 'Content-Type: application/json' -H 'Idempotency-Key: run-2026-10-23-001' \
     -d '{"prompt":"..."}'
```

### 3.2.2 定时任务（cron）

「晚点做」是**一次**的。要**天天**做，给队列一个 cron 表达式：

```bash
# 每 5 分钟看一眼日志
curl -X POST http://127.0.0.1:8283/api/schedules -H 'Content-Type: application/json' \
     -d '{"cron":"*/5 * * * *","prompt":"看一眼日志，写一句总结","title":"每五分钟看一眼"}'

# 不用服务在跑也能加（直接写进记录）
python3 sched/task_server.py --schedule "30 9 * * 1-5" "工作日早上九点半整理收件箱"
python3 sched/task_server.py --list-schedules

# 看它们 / 停一个 / 开一个 / 删一个
curl -s http://127.0.0.1:8283/api/schedules
curl -X POST http://127.0.0.1:8283/api/schedules/sc_xxx/pause
curl -X POST http://127.0.0.1:8283/api/schedules/sc_xxx/resume
curl -X DELETE http://127.0.0.1:8283/api/schedules/sc_xxx
```

表达式是标准的五段（**本机时间**）：`分 时 日 月 周`。

| 写法 | 意思 |
| --- | --- |
| `* * * * *` | 每**一分钟**（最小粒度就是一分钟） |
| `*/5 * * * *` | 每五分钟 |
| `0 * * * *` | 每小时整点 |
| `30 9 * * 1-5` | 工作日 09:30 |
| `@daily` / `@hourly` / `@weekly` / `@monthly` | 常见的那几个 |

写错了当场 `400 bad_request`（`data.error` 里说清是哪一段）。

**三条规矩**：

- 上一次没做完，下一次**不排**（`overlap: true` 可以改）；
- 错过的分钟**合成一次**（队列停了十分钟，醒来只补一次）；
- 到点只是**排进队列**：还是过额度闸门、还是排队等。

### 3.3 看队列

```bash
# 全部
curl -s http://127.0.0.1:8283/api/tasks

# 过滤 + 分页
curl -s "http://127.0.0.1:8283/api/tasks?status=queued&page=1&page_size=20"
curl -s "http://127.0.0.1:8283/api/tasks?created_from=2026-10-23T00:00:00Z"
curl -s "http://127.0.0.1:8283/api/tasks?tag=nightly&business_id=order-42"

# 一个任务（include=full 带上事件与流水）
curl -s http://127.0.0.1:8283/api/tasks/t_xxx
curl -s "http://127.0.0.1:8283/api/tasks/t_xxx?include=full"

# 这个任务发生过什么（事件落盘，重启后还在）
curl -s "http://127.0.0.1:8283/api/tasks/t_xxx/events?since_event_id=0"

# 指标 / 审计
curl -s http://127.0.0.1:8283/api/health      # 队列计数、平均排队时长、失败率……
curl -s "http://127.0.0.1:8283/api/audit?task_id=t_xxx"
```

一条任务记录里除了状态和结果，还有：`not_before`（绝对时间）、`not_before_text`
（你写的那句话）、`starts_at_local`（本机时间，给界面显示）、`queue_position`
（前面还有几个）、`attempt`（第几次做）、`pending_message`（等确认时你给的答案）。

### 3.4 动一个任务

```bash
# 立刻做（仍然过额度闸门）
curl -s -X POST http://127.0.0.1:8283/api/tasks/t_xxx/start

# 停掉正在跑的
curl -s -X POST http://127.0.0.1:8283/api/tasks/t_xxx/cancel

# 回答一个「等你确认」的任务
curl -s -X POST http://127.0.0.1:8283/api/tasks/t_xxx/confirm \
     -H 'Content-Type: application/json' -d '{"message":"可以删"}'

# 重做一个失败的（同一个任务，attempt + 1，历史留着）
curl -s -X POST http://127.0.0.1:8283/api/tasks/t_xxx/retry

# 删掉
curl -s -X DELETE http://127.0.0.1:8283/api/tasks/t_xxx
```

> **回答不会抢占**：确认的回答让任务回到**队尾**，答案随任务带回去，不打断正在跑的活儿。
> 已经完成的任务不能 cancel（`409 already_finished`），只有 failed / cancelled 能 retry。

### 3.5 导出

```bash
curl -s "http://127.0.0.1:8283/api/tasks/t_xxx/export?format=json"
curl -sJ "http://127.0.0.1:8283/api/tasks/t_xxx/export?format=zip" -o task.zip
```

zip 里有 `manifest.json` / `final_answer.md` / `conversation.jsonl` / `events.jsonl` /
`artifacts/`。

**单个文件也能下载**（网页上生成物的链接就是它）：

```bash
curl -sJ "http://127.0.0.1:8283/api/tasks/t_xxx/download?path=report.txt" -o report.txt
```

只服务这个任务**真的产出过**的文件（别的文件 → 404）——文件在 agent 的工作区里，
由队列代为伺服（agent 在别的机器上也点得开）。

### 3.6 按项目授权

**每个项目一把钥匙**。带钥匙就只看得到这个项目的任务、事件、导出和排队，别人的 → 403。

```bash
# 领一把钥匙（本机操作者）
curl -s -X POST http://127.0.0.1:8283/api/projects \
     -H 'Content-Type: application/json' -d '{"workspace_id":"ws_xxx"}'
# → {"code":0,"data":{"workspace_id":"ws_xxx","key":"XXXX..."}}

# 带着它
curl -s http://127.0.0.1:8283/api/tasks -H 'Authorization: Bearer XXXX...'
curl -s http://127.0.0.1:8283/api/tasks -H 'X-Project-Key: XXXX...'
```

**带钥匙的人领不到别人的钥匙**。不带钥匙的调用者是本机操作者（队列网页就是它），
所以队列服务只监听 `127.0.0.1`。

事件流也按钥匙过滤：带钥匙的订阅者只收到**自己项目**的事件，看不到别的项目在做什么。

### 3.7 回答长什么样

队列的每个 JSON 回答都是同一个信封：

```jsonc
{"code": 0, "message": "ok", "request_id": "req_xxxx", "data": { ... }}
```

成功 `code=0`、正文在 `data`；失败时 `code` 是编号（`40001` 参数、`40301` 越权、
`40401` 不存在、`40901` 状态冲突……），细节在 `data.error`。`request_id` 也在
`X-Request-Id` 头里——报障时把这个号说出来就能在日志里找到那一次请求。

**客户端要解包**：队列网页、微信 bot、测试里的 mock 都得先把 `data` 取出来。

### 3.8 队列的命令行小抄

```bash
# 排一条（不用服务在跑）
python3 sched/task_server.py --submit "做这件事" --title "标题"

# 加一个定时任务（不用服务在跑）
python3 sched/task_server.py --schedule "*/5 * * * *" "看一眼日志，写一句总结"
python3 sched/task_server.py --list-schedules

# 让这个任务能碰工作区以外的目录
python3 sched/task_server.py --submit "整理 /data/raw 的日志" --allow-path /data/raw

# agent 不在默认端口时要指路
python3 sched/task_server.py --agent http://127.0.0.1:8383 --submit "..."

# 等价写法（环境变量）
TEA_AGENT_URL=http://127.0.0.1:8383 python3 sched/task_server.py --submit "..."
```

队列这一层有自己的环境变量：

| 变量 | 作用 | 默认 |
| --- | --- | --- |
| `TEA_AGENT_URL` | agent 的地址 | `http://127.0.0.1:8383` |
| `TEA_TASK_PORT` | 队列自己监听哪个端口 | `8283` |
| `TEA_TASK_WORKSPACE` | 队列独占的工作区目录 | `~/.tea_agent/task-workspace` |
| `TEA_TASK_DATA` | 任务记录放在哪 | `<工作区>/tasks` |
| `TEA_TASK_PROVIDER` | 用谁的额度当闸门 | `minimax` |
| `TEA_AGENT_WORKSPACE` | 这一份队列做哪个工作区的活儿 | 队列自己的 |
| `TEA_TASK_WORKSPACE_NAME` | 它在 agent 里叫什么名字 | `任务` |

---

## 4. 聊天端的命令

队列有两个聊天前端：**微信**（[4.1](#41-微信端的命令)）和 **Telegram**
（[4.2](#42-telegram-端的命令)）。发一句话就是排一个任务，做完聊天里会收到结果。
两边的命令一模一样（它们共用 `sched/channel.py`）。

### 4.1 微信端的命令

微信是队列的另一个前端：发一句话就是排一个任务，做完微信里会收到结果。

```bash
# 扫码登录（把打印出来的链接在手机上用微信扫）
python3 sched/wechat_bot.py --login

# 常驻
python3 sched/wechat_bot.py --agent http://localhost:8383 --tasks http://127.0.0.1:8283
```

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--agent <url>` | agent 的 HTTP API | `http://127.0.0.1:8383` |
| `--tasks <url>` | 队列的 HTTP API | `http://127.0.0.1:8283` |
| `--base-url <url>` | iLink 服务器 | `https://ilinkai.weixin.qq.com` |
| `--account <name>` | 这个微信账号的名字（多账号时用；来源名变成 `wechat:<名字>`） | 只有一个（`wechat`） |
| `--state-dir <path>` | 凭证与 context_token 放哪 | `~/.tea_agent/wechat`（有名字时 `~/.tea_agent/wechat/<名字>`） |
| `--workspace-path <path>` | 微信任务在哪个工作区做 | `~/.tea_agent/wechat-workspace` |
| `--workspace-name <name>` | 它在 agent 里叫什么 | `微信` |
| `--verify-code <code>` | 手机上显示的验证码（风控时要） | |
| `--provider <name>` | 用谁的额度 | 队列的 |
| `--allow-path <dir>` | 微信任务能额外碰哪个目录（可重复） | |
| `--cdn-url <url>` | 微信 CDN（文件走它） | 官方地址 |
| `--login` | 扫码登录然后退出 | |
| `--login-timeout <s>` | 等扫码多久 | `300` |

微信端的环境变量：`TEA_AGENT_URL`（agent 的地址）、`TEA_TASK_URL`（队列的地址，
默认 `http://127.0.0.1:8283`）、`TEA_TASK_PROVIDER`（用谁的额度）、
`TEA_WECHAT_CDN`（微信 CDN 的地址）。

#### 配对页面与多账号

服务起来时没有凭证，它自己就出一个二维码（链接进日志，图片进账号目录），
谁扫了码谁就把它接上；会话过期也一样，不用人管。想在浏览器里扫码、用完自动起服务：

```bash
python3 sched/wechat_pair.py             # 配对页面：http://127.0.0.1:8391/
python3 sched/wechat_multi.py            # 一个进程跑 ~/.tea_agent/wechat/ 里的每个账号
```

| `wechat_pair.py` 的参数 | 作用 | 默认 |
| --- | --- | --- |
| `--host <addr>` | 听哪个地址（手机上要用就 `0.0.0.0`） | `127.0.0.1` |
| `--port <n>` | 端口 | `8391` |
| `--token <s>` | 每个请求都要带的令牌（`?token=`） | 无 |
| `--root <path>` | 账号目录 | `~/.tea_agent/wechat` |

| `wechat_multi.py` 的参数 | 作用 | 默认 |
| --- | --- | --- |
| `--login <账号名>` | 登录一个账号：打印二维码链接，等手机扫；凭证存进它自己的目录 | |
| `--accounts <a,b>` | 只跑这几个账号 | 目录里的每个 |
| `--accounts-dir <path>` | 账号目录 | `~/.tea_agent/wechat` |
| `--workspaces-dir <path>` | 各账号工作区放哪 | `~/.tea_agent` |
| `--scan-interval <s>` | 多久看一眼有没有新账号 | `10` |
| `--no-skip-units` | 连已有自己单元的账号也一起跑（默认不碰） | 不碰 |

登录一个账号：

```bash
python3 sched/wechat_multi.py --login alice
# 账号：alice
# 凭证会存到：~/.tea_agent/wechat/alice/credentials.json
# 工作区：~/.tea_agent/wechat-alice-workspace（微信_alice）
# 用微信扫这个码登录：https://liteapp.weixin.qq.com/q/...
```

扫完之后这个账号的消息进 `a2_task` 排队，工作区叫 **`微信_alice`**；多账号服务
自己会接上它（下一轮扫描就看见凭证了）。

单元：`a2_wechat.service`（默认账号）、`a2_wechat@<名字>.service`（一个账号一个单元）、
`a2_wechat_mul.service`（一个进程所有账号）、`a2_wechat_pair.service`（配对页面）。
每个账号有自己的工作区和自己的来源名（`wechat:<名字>`），但**共用同一个队列**。

#### 微信里的命令

有一条是**死命令**（不走模型）：`/tunnel` —— 开隧道，并把这一次的 session 码回给你。

```text
> /tunnel
隧道已启动。家里那台机器上跑这条：

    tea_a2 tunnel --role client --session 488c9f7af34d9d2f40c92721e4b52536

连上以后本机多一个端口 9931，浏览器打开 http://127.0.0.1:9931/ 就是这台设备的 a2。
（隧道里跑的是原始 TCP，端口后面就是它原本的 8383。）
```

用它的场景：**你在家里，想访问单位那台设备上的 a2**。机器人在那台设备上，
你发一句 `/tunnel`，它 1 秒多就把码给你（比让模型去判断可靠得多，也不烧模型调用）。
然后在家里那台机器上跑上面那条命令，本机就有了一个通向那台设备的端口。

- 侧载 5 分钟没人连就自己退出（`--wait-timeout`）。
- 想要更久：单元里改 `TEA_TUNNEL_TIMEOUT`（秒）。
- 想收紧谁能开：在 `~/.tea_agent/tunnel_allow.txt` 里写允许的 user_id（一行一个；
  没有这个文件 = 能给它发消息的人都能开）。
- 命令也可以在命令行上直接跑：`python3 sched/tunnel_cmd.py start` / `stop`。

| 说的话 | 做的事 |
| --- | --- |
| 任何一句话 | 排一个任务（额度有余量就自动开工），回你任务 id |
| `/tasks` | 任务列表（排队 / 进行中 / 已完成） |
| `/status <id>` | 一个任务的状态、进度、最新中间状态 |
| `/result <id>` | 最终回答 + 产出文件 |
| `/files <id>` | 把这个任务的产出文件再发一遍 |
| `/start <id>` | 立刻做 |
| `/cancel <id>` | 停掉 |
| `/del <id>` | 删掉 |
| `/answer <id> <内容>` | 回答一个「等你确认」的任务 |
| `/retry <id>` | 重做一个失败的任务 |
| `/quota` | 额度还剩多少 |
| `/at <时间> <活儿>` | 定时做：`+5` 五小时后、`23:30` 今天晚上十点半、`+30m` 半小时后 |
| `/help` | 命令表 |

中文别名也认：`/任务`、`/状态`、`/结果`、`/文件`、`/开始`、`/取消`、`/删除`、`/回答`、
`/重试`、`/额度`、`/定时`、`/晚点`（`/help` 的中文别名是 `/帮助`）。

**定时**有两条路说，效果一样：

```
/at 23:30 把 README 跑一遍        # 明确一点
把 README 跑一遍 @23:30          # 消息结尾带一个钟点
把 README 跑一遍 @+5             # 或者加一个相对时间
```

到点之前这个活儿不会被启动，但它**不挡着**别的活儿。

**文件能两个方向走**：微信发的文件落到工作区的 `inbox/`，随任务交给 agent；任务做完，
产出的文件作为**文件消息**发回微信。文件走微信 CDN，**AES-128-ECB + PKCS7 加密**，
加解密用 `openssl` 命令行（`openssl enc -aes-128-ecb -K <hex> -nosalt`）。没有 openssl 时
文本通道照常工作，只是文件发不了。

### 4.2 Telegram 端的命令

Telegram 也是队列的前端：给 bot 发一句话就是排一个任务，做完 Telegram 里会收到结果。

```bash
# 1) 看看 token 对不对（BotFather 给的）
python3 sched/telegram_bot.py --token 123456:ABC --check

# 2) 先在 Telegram 里给 bot 发一句话，再问自己的 chat id
python3 sched/telegram_bot.py --token 123456:ABC --print-chat-id

# 3) 常驻（只回答名单上的人）
python3 sched/telegram_bot.py --token 123456:ABC --allow-chat 12345 \
        --agent http://localhost:8383 --tasks http://127.0.0.1:8283
```

| 参数 | 作用 | 默认 |
| --- | --- | --- |
| `--token <t>` | bot token（也可以用 `TEA_TELEGRAM_TOKEN` 或 `~/.tea_agent/telegram/token`） | |
| `--token-file <path>` | token 放哪个文件 | `<state-dir>/token` |
| `--allow-chat <id>` | 哪个 chat 可以用这个 bot（可重复） | 没有人 |
| `--allow-any-chat` | 谁都能用（**bot 是公开的，想清楚再开**） | 关 |
| `--print-chat-id` | 打印等着 bot 的消息来自哪些 chat，然后退出 | |
| `--check` | 检查 token（我是谁），然后退出 | |
| `--api-url <url>` | Bot API 的地址 | `https://api.telegram.org` |
| `--agent <url>` | agent 的 HTTP API | `http://127.0.0.1:8383` |
| `--tasks <url>` | 队列的 HTTP API | `http://127.0.0.1:8283` |
| `--state-dir <path>` | token 与 update offset 放哪 | `~/.tea_agent/telegram` |
| `--workspace-path <path>` | Telegram 任务在哪个工作区做 | `~/.tea_agent/telegram-workspace` |
| `--workspace-name <name>` | 它在 agent 里叫什么 | `Telegram` |
| `--provider <name>` | 用谁的额度 | 队列的 |
| `--allow-path <dir>` | Telegram 任务能额外碰哪个目录（可重复） | |
| `--poll-timeout <s>` | 一次长轮询等多久 | `30` |

Telegram 里的命令与微信里的**完全一样**（见上面的表）。在 Telegram 客户端里敲 `/` 会看到
命令菜单（bot 启动时自己注册）；在群里用 `/tasks@你的bot` 也认。

**默认谁都不能用**：Telegram bot 是公开的——谁找到它都能发消息。所以没有 `--allow-chat`
时它**谁都不理**（日志里写着该怎么办），名单外的人发来的消息直接忽略。确实想谁来都能用，
加 `--allow-any-chat`。

**文件也能两个方向走**：Telegram 发来的文件落到工作区的 `inbox/`
（`~/.tea_agent/telegram-workspace/inbox/`），随任务交给 agent；任务做完，产出的文件作为
**文件消息**发回 Telegram（`/files <id>` 可以再要一次）。走的是 Bot API 的 `getFile` /
`sendDocument`：不用加密，也不用 openssl。

**开机自启**：`scripts/a2_telegram.service` 是跟机器无关的模板，装法与微信那一端一样：

```bash
scripts/install-units.sh [仓库路径]
systemctl --user enable --now a2_telegram
tail -f ~/.tea_agent/logs/a2_telegram.log
```

单元要先放好 token（`~/.tea_agent/telegram/token`），并在 `ExecStart` 后面加上
`--allow-chat <你的 chat id>`。

---

## 5. 给脚本用的客户端

`sched/tea_api.py` 是这两层接口的客户端（纯标准库，设备上跑得起来）。**两个类**：
`Tea` 说 agent 的原语层，`Queue` 说任务队列。

```python
import sys
sys.path.insert(0, "sched")
from tea_api import Tea, Queue

tea = Tea("http://127.0.0.1:8383")       # agent：模型、provider、额度、工作区
queue = Queue("http://127.0.0.1:8283")   # 队列：任务记录、事件

# ---- agent 这一层 ----
tea.health()                       # 探活
tea.providers()                    # provider 清单
tea.usage("minimax")               # 额度（provider 没声明额度端点时抛 400）
tea.workspaces()                   # 工作区列表
tea.llm_chat(prompt="说：ok", max_tokens=10)   # 一次模型调用（不跑 agent loop）
# 旋钮也能一起给：便宜、不要思考、翻译要稳
tea.llm_chat(prompt="译成中文：hello", model="deepseek-chat",
             reasoning_effort="off", temperature=0.2, max_tokens=512)

# ---- 队列这一层 ----
task = queue.create_task("把 README 的例子跑一遍", title="例子")
later = queue.create_task("明早再说", not_before="+5")     # 定时做
queue.start_task(task["id"])
queue.task(task["id"])             # 一个任务
queue.tasks(status="queued")       # 列表
queue.cancel_task(task["id"])
queue.confirm_task(task["id"], "可以删")
queue.retry_task(task["id"])
queue.delete_task(task["id"])
queue.task_events(task["id"])      # 这个任务发生过什么
queue.audit()                      # 谁做了什么

# 订阅事件，而不是轮询
for event in queue.events():
    if event["type"] == "task_done":
        notify(event["task"])
```

`Queue` 会**把队列的信封拆开**：`data` 里的东西直接给你，`code` 非零就抛
`ApiError`。带一把项目钥匙就只看得见那个项目：

```python
queue = Queue("http://127.0.0.1:8283")
queue.project_key("ws_xxx")        # 领一把钥匙，之后这个 client 就带着它
```

失败时抛 `ApiError(status, message)`；`status == 0` 表示压根没连上。

> 任务相关的接口住在**队列**（Python 侧，8283），不在 agent 上——所以要用 `Queue`
> 而不是 `Tea`。`Tea` 只有模型、provider、额度、工作区那几样。

---

## 6. 脚本

### 6.1 构建

```bash
# Linux / macOS（脚本）
scripts/build.sh                    # → ./build
scripts/build.sh build-debug        # → ./build-debug

# 等价的手敲
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8

# Windows (MinGW，只有这一条路)
scripts\build-mingw.bat              # → .\build-mingw
```

交叉编译、产物校验、常见错误对照表见 [构建与跨平台编译](build.md)。

### 6.2 跑测试

```bash
scripts/test-all.sh                 # 全套（并行，共用一个浏览器）
scripts/test-all.sh ui              # 只跑浏览器测试
scripts/test-all.sh smoke_todo      # 只跑名字里含 smoke_todo 的
JOBS=4 scripts/test-all.sh          # 少几个并行任务

# 单个测试直接跑
python3 tests/smoke_multi_session.py
node tests/ui_two_clients.mjs
```

### 6.3 装成服务

```bash
# systemd（Linux）：把单元装到 ~/.config/systemd/user/ 并换成这台机器的仓库路径
scripts/install-units.sh                 # 就用本仓库
scripts/install-units.sh /opt/tea_a2     # 仓库在别处

systemctl --user enable --now a2 a2_task a2_wechat
systemctl --user status a2
tail -f ~/.tea_agent/logs/a2_task.log    # 这台机器 journald 是 Storage=none，输出只能看文件
```

三个单元：`a2`（agent，网页 UI）、`a2_task`（任务队列）、`a2_wechat`（队列的微信端）。
单元文件在 `scripts/` 里，是**跟机器无关的模板**（路径用 `%h`）。

```bash
# Windows：注册「登录时启动」（Task Scheduler，InteractiveToken，不需要管理员）
scripts\install-autostart.bat -Start
scripts\install-autostart.bat -Status
scripts\install-autostart.bat -Uninstall
# 多余的参数原样传给 tea_agent
scripts\install-autostart.bat -Start --port 9000 --workspace C:\work\proj
```

---

## 7. 配置的命令

配置文件是 `provider.yaml`（默认 `$HOME/.tea_agent/provider.yaml`），格式与字段见
[配置](config.md)。这里只放**怎么改**的命令。

```bash
# 看现在用的是哪个文件、加载了没
curl -s $B/api/config/status

# 上传一份新的（先校验再落盘；校验失败不覆盖）
curl -s -X POST $B/api/config -H 'Content-Type: application/json' \
  -d '{"yaml":"version: 1\nproviders:\n  deepseek:\n    api_url: https://api.deepseek.com\n    api_key: sk-...\n    models:\n      deepseek-flash:\n        supports_tools: true\n"}'

# 快捷开始（只填 key）
curl -s -X POST $B/api/config/quickstart -H 'Content-Type: application/json' \
  -d '{"provider":"minimax","api_key":"sk-cp-..."}'

# 小米 MiMo（sk-… 按量付费 / tp-… Token Plan）
curl -s -X POST $B/api/config/quickstart -H 'Content-Type: application/json' \
  -d '{"provider":"mimo","api_key":"tp-..."}'

# 手工编辑
$EDITOR ~/.tea_agent/provider.yaml
```

**默认 provider = 配置文件里第一个 provider 的第一个模型**（顺序即切换顺序）。
`default_model:` 只是「没有 models 列表的 provider」的兜底。

**工作区级覆盖**：`<workspace>/.tea_agent_run/settings.yaml`，改文件访问范围、
HTTP 引擎、轨迹开关等。

---

## 8. 排错

| 症状 | 原因与处理 |
| --- | --- |
| 启动就退出，提示 `configuration error` | `provider.yaml` 存在但 YAML 语法错。**故意的**：配置模式只处理「文件不存在」，坏文件要当场报错，别让它藏起来 |
| `409 config_missing` | 还没配置。先 `POST /api/config/quickstart` 或上传配置 |
| `400 vision_unsupported` | 模型没声明 `supports_vision: true`，图片发不过去。换模型，或改成文字描述 |
| `409 turn_running` | 轮次正在跑，改名 / 删除 / 改任务列表会被拒。等它结束 |
| `HTTP 529: 当前为整点高峰时段，服务器短暂繁忙` | provider 整点高峰拒绝了请求。**程序会自己等**：认出「繁忙」后按分钟退避重发（默认 1/2/4 分钟，最多 3 次），界面上显示「服务端繁忙（HTTP 529），稍后自动重试（第 1/3 次，还剩 N 秒）」。想自己控制就调 `settings.overload_retries` / `overload_backoff_ms`（`0` = 不等） |
| `HTTP 400: invalid params, 400 (2013)`（MiniMax） | provider 对不上历史里的工具调用：同一个调用被答复了两次、结果没有对应的调用、调用没有答复。**发出去之前会自动修好**（日志里有一行 `repaired the tool-call structure`）；还是被拒就看日志里 `the request was rejected - N messages, ...` 那行——请求有多大、provider 原话是什么都在里面 |
| 带图的请求被拒（也是 `invalid params, 400 (2013)`） | provider 不认这张图，多半是图本身坏了（文件少了一个字节就会这样，而且 provider 的拒绝还是**时灵时不灵**的：同一张坏图，10 次里可能 5 次被拒）。**程序会把图从请求里摘掉再试一次**，这一轮继续，只是模型这一次看不到图（日志里一行 `the picture(s) are dropped`）。会话不会再被锁死；要让模型重新看见，把完好的图重新放进工作区再 `toolkit_load_image` |
| `409 turn_still_running` | 顶掉旧轮次时它 15 秒内没停下来（通常卡在一个停不掉的工具里）。先 `POST /api/chat/stop`，等它停了再顶 |
| `409 no_active_turn` | 这个会话没有在跑的轮次（`/api/chat/attach` 用它）。`/api/chat/queue` 不再报这个错——没有轮次时它自己开一轮 |
| `400 images_not_queued` | 排队路径不收图片（图片必须在请求时解码落盘）。等这一轮结束，或用 `interrupt` 顶掉 |
| `429 too_many_subscribers` | 跟着看的浏览器超过 `TEA_AGENT_MAX_SUBSCRIBERS`（默认 8） |
| `429 too_many_active_turns` | 同时在跑的轮次超过 `TEA_AGENT_MAX_ACTIVE_TURNS`（默认 24） |
| `path escapes the workspace` | 文件工具的围栏挡住了这个路径。要么用工作区里的路径，要么给这个任务加 `allow_paths` |
| `/api/chat/stop` 返回 `cancelled:false` | **没带 `session_id`**。带上再试 |
| `409 no_quota` | 队列的额度闸门挡住了。换个 provider，或 `--min-remaining 0` / `--allow-without-quota` |
| `40301` / `forbidden` | 带了别的项目的钥匙。钥匙只管自己那个项目 |
| 任务一直 `queued` 不动 | **同一个项目一次只跑一个任务**（这是设计）。日志里写的是 `its project is busy` |
| 队列的接口返回 `{code, message, request_id, data}` | 队列的统一信封。**客户端要取 `data`** |
| 终端刷屏 | 那是 INFO 回声。`--console-level warn`（默认）或 `--no-console`；要看细节用 `--console-level debug` |
| 看日志 | `~/.tea_agent/logs/tea_agent.log`（全局）、`<workspace>/.tea_agent_run/logs/agent.log`（工作区）。`--log-level debug` 更全 |
| `400 bad_request`（排任务时） | `not_before` 的时间没看懂。写法只有 `+5` / `+30m` / `+2d` / `23:30` / 绝对 ISO 时间 |
| `409 fixed_by_cli`（改工作区设置时） | 这个进程是用 `--allow-outside-workspace` 起的，界面里**收不回来**。去掉那个参数重启 |

---

← 回到 [README](../README.md) · 下一站：[HTTP 接口](api.md) · [任务队列](tasks.md)
