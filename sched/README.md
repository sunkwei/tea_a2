# sched/ — tea_a2 的 Python 侧

tea_a2 本体是一个 C++ 单二进制（`src/`，Web UI 构建期嵌进去）。`sched/` 是**跑在它旁边的
Python 进程**，专门装那些「不该塞进二进制」的东西：任务队列、聊天前端、机群运维、语音转写。

两边的关系是**单向的**：Python 侧通过 HTTP 调 agent（`http://127.0.0.1:8383`），
agent 完全不知道 Python 侧的存在。所以：

- agent 单独就能跑，一个 Python 进程都没有也不影响任何功能；
- 所有策略（什么时候开工、做完通知谁）都写在 Python 里，不用改 C++；
- 设备上通常没有 pip，所以**随包发布的那些只用标准库**（`tests/smoke_py36.py` 盯着 Python 3.6 兼容）。

> 这一页是这一目录的**索引和说明书**。讲架构和策略的深度文档在仓库的 `docs/`
> （`docs/tasks.md` 队列、`docs/fleet.md` 机群、`docs/api.md` 接口、`docs/tea_a2_manual.md` 命令清单）。

## 谁该看哪一章

| 脚本 | 是什么 | 什么时候需要它 | 章节 |
|---|---|---|---|
| `task_server.py` | 任务队列（HTTP 服务，8283） | 想让活儿排队、等有额度时再做 | [任务队列](#任务队列) |
| `task_order.py` | 任务单文本格式的解析 | 想用文件提交任务 | [任务队列](#任务队列) |
| `task_ui.html` | 队列的网页界面 | 想在浏览器里看队列 | [任务队列](#任务队列) |
| `orch_server.py` | **任务编排服务**（工作组 / 负责人 / 成员；HTTP + 单页 UI，8291） | 想让几个模型分工干一件事，负责人拆解、派活、验收 | [任务编排](#任务编排orch) |
| `watchdog.py` | **任务看门狗**：在 agent 和队列外面盯着卡住的任务、agent 的健康、额度，以及平台上的心跳 | 想知道「是不是卡住了」「它还活着吗」 | [任务看门狗](#任务看门狗watchdog) |
| `bus_server.py` | **消息平台**：发布/订阅（HTTP + SSE），topic 通配符、窗口、retained、幂等键 | 想让 router/watchdog/传播中心基于一个平台跑 | [消息平台](#消息平台bus) |
| `bus_pump.py` | **桥接**：把队列事件（task_created / task_done / task_failed）发布到平台，缺口记账 | 想让外面的人看到活儿在怎么走 | [消息平台](#消息平台bus) |
| `triggers.py` | **触发器入口**：外部事件（webhook / 邮件 / 聊天）的统一入口——去重 + 规则 + 模型判断 | 想让外部系统直接派活儿 | [触发器入口](#触发器入口triggers) |
| `router.py` | **Router**：把分开的工作区会话串成一条线索——记住每一步、收拢旧进展、给每个事件说一句话 | 想让「接着刚才那件事继续」真的接得上 | [Router](#router) |
| `planner.py` | **规划器**：一次模型调用把一个复杂活儿拆成几步（写成 JSON 给人改过再交） | 想让复杂活儿自己拆开做 | [计划](#计划plans) |
| `plans.py` | **计划**：计划的记录与校验（步骤、依赖、不许互相等成环）——队列的一部分 | （一般不用单独跑） | [计划](#计划plans) |
| `cron.py` | **cron 表达式**：五段（分 时 日 月 周）的解析与求值，最小粒度**一分钟** | 想让活儿按时间自己回来 | [定时任务](#定时任务cron) |
| `schedules.py` | **定时任务**：定时任务的记录与校验（表达式、做什么、错过的时间怎么算）——队列的一部分 | （一般不用单独跑） | [定时任务](#定时任务cron) |
| （队列的一个能力） | **任务跑在设备上**：排队时带 `target: fleet`，设备自己的 a2 回答，队列把设备的回答收成结果 | 想让活儿在那批机器上干 | [机群](../docs/fleet.md) |
| `tea_api.py` | 调 agent / 队列的客户端库 | 想写自己的脚本 | [客户端库](#客户端库tea_apy) |
| `channel.py` | 聊天前端的共用半边 | 想加第三种聊天前端 | [聊天前端](#聊天前端) |
| `wechat_bot.py` | 微信端（iLink 协议，扫码登录） | 想用微信排任务 | [聊天前端](#聊天前端) |
| `wechat_pair.py` | 配对页面：浏览器里扫码 → 写凭证 → 起服务（多账号也走这里） | 想让别人扫一次码就接上 | [聊天前端](#聊天前端) |
| `wechat_multi.py` | 一个进程跑多个微信账号（共用一个队列） | 一堆人各自扫一次码 | [聊天前端](#聊天前端) |
| `telegram_bot.py` | Telegram 端（Bot API） | 想用 Telegram 排任务 | [聊天前端](#聊天前端) |
| `fleet.py` | 机群引擎（命令行） | 一台服务器管一批设备 | [机群](#机群) |
| `fleet_server.py` | 机群控制面（HTTP，8290） | 想让 agent/机器人驱动机群 | [机群](#机群) |
| `asr_server.py` | 语音转写侧车（OpenAI 兼容，8284） | 想用麦克风说话 | [语音转写](#语音转写) |
| `mail_watch.py` | 邮件看门狗：收信 → 判读 → 归档/起草 → 只在该我参与时通知 | 想让邮箱自己整理、只在要紧时打扰你 | [邮件看门狗](#邮件看门狗watcher) |
| `pan_sync.py` | 百度网盘同步配置：多台机器共用一份 provider.yaml（加密 + 冲突不覆盖） | 换机器不用重抄配置 | [配置同步](#配置同步百度网盘) |
| `pan_publish.py` | 把发布产物传到百度网盘（4MB 分片 + 回读校验）—— 包不再提交到 git | 发版 | [配置同步](#配置同步百度网盘) |
| `release_deploy.py` | **装新版**：从 GitHub release 下载最新的包，按本机 arch/platform 解出 `tea_a2` 落地 | 换机器、换版本时手跑一次 | [装新版](#装新版release_deploy) |

## 两种角色

**随包发布**（发版时**整个 `sched/` 目录**进 release 的 zip，给终端用户）：目录名跟仓库
里一样，`task_server.py` 就在 `sched/` 下面，旁边的 `task-order.template`、`task_ui.html`
也跟它在一起（脚本是按「自己旁边」找这些文件的）。

**没有打包清单**：以前是一份手写清单，少一个模块就是终端用户那边一次 ImportError
（`0.17.4` 的包就少了 `triggers.py`）。现在整个目录进包，少一个模块这件事不会再发生。

**开发者/自用**（不随包发布，但都在这个仓库里）：
`fleet.py`、`fleet_server.py`、`channel.py`、`telegram_bot.py`、`asr_server.py`、
`mail_watch.py`、`mail-watch.template`、`pan_sync.py`、`pan_publish.py`、`pan-sync.template`。

---

## 任务队列

**agent 是通道，队列在 Python 侧。** 不是所有事都要马上做：「排队」这件事本身也可以排 ——
把活儿写进队列，等供应商还有额度时再让 agent 去做。

```bash
python3 sched/task_server.py                      # 起队列（默认 127.0.0.1:8283）
python3 sched/task_server.py --submit "把 README 的构建例子跑一遍"
```

- 队列只听 HTTP：`/api/tasks`（列表/提交）、`/api/tasks/{id}`（状态）、`/api/events`（事件流）、
  `/api/audit`、`/api/health`、`/api/task-order-template`；另外把 agent 的几个路由
  （`/api/chat`、`/api/chat/stop`、`/api/providers/{n}/usage`、`/api/workspaces`、`/api/projects`）代理过来。
- **额度闸门**：开工前先查 agent 的 `GET /api/providers/{n}/usage`，
  余额不足就等到下一个窗口（`--min-remaining`、`--quota-interval`）。
- **并发**：`--max-concurrent`（0 = 不限）；**僵尸任务**：`--stale-after` 超时自动回收。
- 策略全在 Python：`--provider`（默认 `minimax`）、`--window window|weekly`、`--workspace`。
- 任务单是**纯文本**（`key: value` + 缩进续行 + 列表），**不是 yaml**（标准库没 yaml 解析器，
  而队列要跑在装不了东西的设备上）。模板见 `task-order.template`；写错 key 会带行号报错，
  不会悄悄丢掉一个设置。
- 网页界面：`sched/task_ui.html`（由队列服务托管）。

深层说明：`docs/tasks.md`。

## 任务编排（orch）

**一件事由几个模型分着做，负责人盯着。** 队列是「把活儿排队等额度」，这一层是
「拆开、派活、验收、汇总」——两件事，都只是 agent 的调用方。

```bash
python3 sched/orch_server.py                    # 起服务（默认 127.0.0.1:8291）
```

浏览器打开 http://127.0.0.1:8291 就是全部：一页里建工作组、提交任务、看进度、确认结果。

- **工作组**：一个**负责人** + 若干**成员**，每个角色绑一个 provider/model。
  供应商与模型的清单**实时取自 agent**（`GET /api/providers`，还有
  `GET /api/providers/{n}/models` 现场问供应商），所以 agent 换了模型这里立刻跟着变。
  工作组可以建很多个。
- **项目**：一次任务在某个工作组里的完整生命周期：
  跟负责人多轮对话 → 拿到一份**需求说明书** → **双方确认** → 定 tokens 上限与死线 →
  开工 → 看进度 → **人确认结果**才算完（不满意可以打回重做）。
- **工作区是「先定下来的」**：提交任务时**先选工作区**——复用 agent 那边已有的，
  或者当场新建一个（给个完整路径，目录不存在就建）。这个任务的需求对话与成员
  执行**都落在那个工作区里**，所以在 tea_a2 那边翻得到整个任务的来龙去脉；
  没选就用工作组里写的那个，再没有就按组自建一个。
- **负责人**（一次模型调用一件事）：拆子任务并分派给成员、评结果、
  决定要不要**改单再下发一轮**、最后汇总成一份交付物。
- **跟委托人聊需求的那一段是真的 agent 轮次**（在任务自己的工作区里，跨轮次
  接着同一个会话）：所以这段对话在工作区里就是一个会话，**在 tea_a2 那边看得见**。
  负责人跑在**只读角色**下——能看工作区、不能写。需求对话**不受预算限制**
  （不设轮数/token 封顶；以前按 4 轮封顶会卡死在翻工作区上、说明书永远出不来），
  一轮真没跑成时流水里记一条 `lead_failed`，界面上也提示。
- **成员**：在**真实的 agent 轮次**里干活（有工具、能写文件），所以它受得了
  预算与沙箱的管；只读的子任务跑在**只读角色**下（跟队列共用同一份角色定义），
  「只查不改」是被工具层保证的，不是一句提示词。
- **钱是分开算的**：聊需求花的 token 单独记着，**不算进干活的钱**；
  干活的钱一轮平分给该轮的子任务，一个子任务吃不掉整份预算。
- 记录在 `~/.tea_agent/orch/`（`TEA_ORCH_DATA`）；代码在 `sched/orch/`。

## 消息平台（bus）

**给 router、watchdog 和以后的信息传播中心用的一条传输层。** 队列的事件流是实时广播：没有 id、不能续订、断线就丢，订阅者慢了还会把队列的内存撑大。平台补的是这三样：`since` 续订（补不上就**明说**缺口）、topic 通配符（与 MQTT 同语义）、一条本机 token。

```bash
python3 sched/bus_server.py                    # 平台（默认 127.0.0.1:8299）
python3 sched/bus_pump.py --status             # 桥接看到/漏掉了什么
python3 sched/router.py   --bus http://127.0.0.1:8299   # 说的话也上平台 + 心跳
python3 sched/watchdog.py --bus http://127.0.0.1:8299   # 看心跳、告警三处一致
```

```bash
TOKEN=$(cat ~/.tea_agent/bus/token)
curl -X POST http://127.0.0.1:8299/api/publish \
     -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
     -d '{"topic":"a2/test/hello","payload":{"a":1}}'
curl -N "http://127.0.0.1:8299/api/subscribe?filter=a2/%23&since=0" \
     -H "Authorization: Bearer $TOKEN"
curl http://127.0.0.1:8299/health              # 订阅者、窗口、dropped
```

- **只在内存里**：窗口 1000 条 / 60 分钟、retained 每个 topic 一条、幂等键表都在内存，重启全清（`/health` 写 `persisted:false`）——要回放历史，回队列那边看；
- **补齐与实时分开**：`since` 的回填只受窗口约束；实时流量每个订阅者有上限，慢了丢最旧并记 `dropped`；
- **token 在 `<tea home>/bus/token`（0600）**，只听 `127.0.0.1`；
- **桥接补不了队列断线期间的事件**（队列事件流没有 `since`）：缺口记在 `~/.tea_agent/bus/pump-state.json`，`--status` 能看到；
- 哪些事件会转发是**固定名单**（见 `docs/message-platform.md` §2.5），新增要先登记。

深层说明：`docs/message-platform.md`（需求）、`docs/message-platform-design.md`（设计）。

## 触发器入口（triggers）

**所有外部事件走同一个门。** 一个 webhook、一封邮件、一条聊天消息，本质上是同一件事：
「外面来了个东西，要不要让 agent 去办」。以前每个渠道自己判断一遍，现在只写一次。

```bash
# 外部系统投一条事件
curl -X POST http://127.0.0.1:8283/api/triggers -H 'Content-Type: application/json' \
  -d '{"source": "webhook", "dedup_key": "ci:build:1234", "text": "构建失败了"}'

curl http://127.0.0.1:8283/api/triggers     # 都来了什么、怎么判的
curl http://127.0.0.1:8283/api/threads      # 线索（同一段对话）
```

- **顺序**：去重（同一个 key 是同一件事）→ 规则（`~/.tea_agent/triggers.conf`，先于模型，
  省钱也稳）→ 模型（规则没定音才问一次「要不要做」）。
- **受理才变任务**：模型没答上来时按「受理」处理——宁可多排一个能取消的任务，也不让
  一条真活儿悄悄消失。
- **规则模板**：`sched/triggers.template`（每段一个来源，`ignore` 优先于 `require`）。
- 聊天前端默认**不走**这里（白名单里的人说话通常就是有活儿）；要走就加 `--triggers`。

深层说明：`docs/router-watchdog.md`。

## Router

**把分开的工作区会话串成一条线索。** 每个任务都是自己的 session，谁也不知道谁——
「接着刚才那件事继续」对模型来说就是从零开始。Router 记住每一步，下一个同线索的任务
就被告知之前发生了什么。

```bash
python3 sched/router.py                    # 跟着队列，攒上下文、收拢摘要、说话
python3 sched/router.py --spill-after 2    # 两条就收拢（默认 4）
cat ~/.tea_agent/router/speech.jsonl       # router 都说了什么
```

- **窗口 + 摘要**：最近 8 步直接进下一个任务的 prompt；掉出窗口的旧进展由 router 用模型
  收拢成一句摘要顶掉（prompt 还是那么大，更早的事也还在）。
- **一个声音**：router 把每个事件说成一句话，**递到队列的事件流**里（`speech` 事件）。
  聊天前端加 `--speech` 就只递 router 的话，不再自己翻译原始事件（默认还是老路）。
  router 挂了用户就听不见，所以前端会提醒「router 沉默 N 分钟」。
- **模型能按需读线索**：线索的完整记录写在工作区的
  `.tea_agent_run/threads/<id>.md`，下一个同线索的任务被告知了这个路径——模型用
  `toolkit_file` 就能读更早的事，不用加新工具。
- 常驻用 systemd：`scripts/a2_router.service`（`scripts/install-units.sh` 会一起装）。

深层说明：`docs/router-watchdog.md`。

## 任务看门狗（watchdog）

**在 agent 和队列外面盯着它们。** agent 很会干活，但它不会注意到自己停了：一次卡住的工具
调用、一个跟队列一起死掉的 worker、一个额度用光还在烧钱的 provider——这些都不会自己说话。
得有个外面的人看。

```bash
python3 sched/watchdog.py --tasks http://127.0.0.1:8283 --agent http://127.0.0.1:8383
python3 sched/watchdog.py --stall-after 3 --once      # 3 分钟没动静就算卡住，只跑一遍
python3 sched/watchdog.py --auto --action fail        # 允许它把卡死的任务判死（默认只告警）
python3 sched/watchdog.py --fleet http://127.0.0.1:8290   # 连带看机群设备
```

- **默认只说不动手**：告警走队列的事件流，微信/Telegram 那一端会把它推给对应的人。
  `--auto` 才允许 `fail` / `retry`——误杀一个快要干完的活儿，代价比晚一点发现大得多。
- **「卡住」要两个条件**：记录安静够久（`--stall-after`）**而且**两次巡检之间进度没动。
- **模型版判读**（`--drift`）：问模型「这个 worker 还在推进吗、方向跑偏了吗」（读 agent
  的轨迹 `/api/sessions/{id}/trajectory`）。**只产建议**：写进审计、跑偏了说一声，动作
  仍然由规则决定。
- 审计在 `~/.tea_agent/watchdog/audit.jsonl`（只追加），状态在 `state.json`。
- 常驻用 systemd：`scripts/a2_watchdog.service`（`scripts/install-units.sh` 会一起装）。

队列那边还多了两个口子给人和脚本用：`POST /api/queue/pause` / `resume`（**暂停写在文件里，
服务重启也还是停着的**）、`POST /api/tasks/{id}/fail`（必须带原因）。

深层说明：`docs/router-watchdog.md`。

## 客户端库与扩展层（a2_ext_py/）

写脚本时用的一层薄封装，两个类对应两个服务：

```python
from a2_ext_py import Client, Queue

client = Client("http://127.0.0.1:8383")   # agent：模型调用、provider、额度、工作区
quota = client.usage("minimax")             # 还剩多少
limits = client.limits()                    # 这一轮的预算（机制层的上限）
q = Queue("http://127.0.0.1:8283")          # 队列：任务记录、事件
```

`Client` 对应 C++ 的 `/api/chat`（SSE）、`/api/providers/{n}/usage`、`/api/workspaces`；
`Queue` 对应队列的 `/api/tasks`。注意**任务路由已经搬到 Python 侧**了 —— 想操作任务请用 `Queue`，
不是 `Client`。

（旧名 `tea_api.Tea` / `tea_api.Queue` 还认，但那是过时的写法：客户端以前有三份拷贝，
接口一变要改三处；现在只有一份，在 `a2_ext_py/` 里。）

这一层还有第二件事：**机制层可以长出新的能力**。`a2_ext_py/toolkit/` 是一个 MCP 服务器，
模块（一个 .py 文件）加载之后就是 a2 的工具 —— 不用改 C++、不用交叉编译、不用发版。
模型自己也能写工具（`toolkit_save` / `toolkit_reload`）。详见
[docs/a2_ext_py.md](../docs/a2_ext_py.md)。

## 计划（plans）

一个复杂活儿可以拆成几步：每步一个任务，步骤之间可以互相等，做完合成一份交付物。

```bash
# 1. 规划：一次模型调用出计划（写成 JSON 文件，可以改）
python3 sched/planner.py --goal "把 30 个文件分类并写一份报告" --out /tmp/plan.json
$EDITOR /tmp/plan.json

# 2. 交进队列：父任务 + 每步一个子任务
python3 sched/planner.py --submit /tmp/plan.json

# 3. 看它走到哪儿了
curl http://127.0.0.1:8283/api/plans
curl http://127.0.0.1:8283/api/plans/<plan_id>
```

计划是**建议**，不是命令：模型拆的步不一定对，所以中间留了人（改完再交）。详见
[docs/tasks.md](../docs/tasks.md) 与 [docs/router-watchdog.md](../docs/router-watchdog.md)。

## 定时任务（cron）

活儿不总是「现在」做的。定时任务给它一个 **cron 表达式**，到点了它就变成一条新任务，
排队，等额度——和手排的任务走同一条路。

```bash
# 加上一个（不用起服务也能加）
python3 sched/task_server.py --schedule "*/5 * * * *" "看一眼日志，写一句总结"
python3 sched/task_server.py --list-schedules

# 或者走 HTTP
curl -X POST http://127.0.0.1:8283/api/schedules -H 'Content-Type: application/json' \
     -d '{"cron": "30 9 * * 1-5", "prompt": "工作日早上整理收件箱"}'
```

表达式是标准的五段（**本机时间**）：`分 时 日 月 周`。最小粒度**一分钟**
（`* * * * *` = 每分钟）；`*/5 * * * *` 每五分钟，`@daily` 每天零点。

- 队列每一轮看一眼这些定时任务：表达式点到的那一分钟到了，就排一条新任务。
- 上一次没做完，下一次**不排**（`overlap: true` 可以改）；错过的分钟**合成一次**，
  不会因为队列停了半天就涌出一堆任务。
- 写错的表达式当场被挡下（400），带去哪儿、什么时候、下一次什么时候，都在
  `GET /api/schedules` 里。
- **聊天里也能交**：`/cron <表达式> <活儿>`、`/crons`、`/cronpause <id>`、
  `/cronresume <id>`、`/crondel <id>`（微信和 Telegram 都行）。
- **谁交的，结果推给谁**：定时任务跑在谁的工作区，就推给那个账号——推的时候按
  「工作区属于谁」判定，**不认配方里手写的 id**（手写的可能打错，那样结果就没了）。
  聊天里交的时候，通道会把自己的账号 id 写进配方的 `meta`，那是给人看的记录。

## 聊天前端

`channel.py` 是**所有聊天前端都要做的同一半**（同一套命令、同一个固定工作区、同一个收件箱、
同一套通知）；传输层是子类，只实现 `send_text` / `send_file`。

给微信发一句话 = 排一个任务；`/help` 有全部命令。

```bash
python3 sched/wechat_bot.py --login     # 扫码登录（一次就行）
python3 sched/wechat_bot.py             # 跑起来（没凭证就自己出个码等着）
python3 sched/wechat_pair.py            # 配对页面：http://127.0.0.1:8391/（扫码→起服务）
python3 sched/wechat_multi.py           # 一个进程跑 ~/.tea_agent/wechat/ 里的每个账号
python3 sched/wechat_multi.py --login alice   # 登录一个账号（打印二维码链接，手机扫）
python3 sched/telegram_bot.py --token 123456:ABC --print-chat-id
python3 sched/telegram_bot.py --token 123456:ABC --allow-chat 12345
```

多账号：每个账号一个目录（`~/.tea_agent/wechat/<名字>/`：凭证、游标、context_token）、
一个工作区、一个来源名（`wechat:<名字>`），但**共用同一个队列**（一份额度、一份排期）。

- **微信**走 iLink 协议（base `https://ilinkai.weixin.qq.com`）。每条回复必须带 `context_token`
  （errcode -14 = 会话过期，要重扫）；媒体走 iLink 自己的加解密（AES-128-ECB，key = md5(token)）。
- **Telegram** 走 Bot API，token 从 `TEA_TELEGRAM_TOKEN` 或 `--token` 来。
- 两边都有白名单：`--allow-path`（允许 agent 碰的路径）、`--allow-chat`（Telegram 的 chat id）、
  `--allow-any-chat`（别用）。
- **任务做完时发的是「最后的完整答案」**（任务记录里的 `result`，也就是模型那一轮的
  最终回复），不是进度汇报的话。模型在排队任务里是被要求汇报进度的（那条汇报写在
  记录的 `note` 里），早先通知发的是 `note`、答案只给前 300 字——现在只发完整答案，
  没有答案才退回那句进度备注。
- **长答案分段发**（Telegram 每段 3800 字、微信 1800 字），不截断：完整答案要完整到。
- 状态目录：`~/.tea_agent/wechat`、`~/.tea_agent/telegram`；各自的工作区在
  `~/.tea_agent/*-workspace`。

## 机群

一台学校服务器、40 台设备，每台跑一个 a2。`fleet.py` 是**确定性的那半**（走设备的
`/api/exec`，不经过模型：40 台重启服务 = 40 个 HTTP 请求，不烧 token）；`fleet_server.py`
是它的 HTTP 控制面。

```bash
python3 sched/fleet.py devices                         # 台账
python3 sched/fleet.py collect                         # 问每台设备「你怎么样」
python3 sched/fleet.py report                          # 今天的汇总
python3 sched/fleet.py exec --command "systemctl restart nginx" --group lab
python3 sched/fleet.py upgrade --package nginx --group lab
python3 sched/fleet.py ask "磁盘还剩多少"               # 让每台设备自己的 agent 回答
python3 sched/fleet_server.py                          # 控制面（默认 127.0.0.1:8290）
python3 sched/fleet_server.py --collect-once           # 只跑一次采集
```

- 台账在 `~/.tea_agent/fleet/devices.json`（`TEA_FLEET_HOME` 可改），**只有这一份**。
- 两个不同的密钥：调用方要带 `token`（`~/.tea_agent/fleet/token`），服务给设备看的是
  `device-token`（`device-token` 文件）。
- 选设备的办法：`--group` / `--device` / `--label key=value`，都能重复。
- 批量要稳：`--verify`（改完必须成功的命令）、`--rollback`（怎么回滚）、`--batch-size`（一批几台）。
- 三种驱动方式，模型 involvement 递增：本模块（确定性）→ fleet server（HTTP）→
  设备自己的 agent（`fleet.py ask`）。

深层说明：`docs/fleet.md`。

## 语音转写

`asr_server.py` 是个侧车：跑 SenseVoiceSmall（int8 ONNX，~240MB），
对外是 OpenAI 兼容的 `POST /v1/audio/transcriptions`。**模型不进 C++ 二进制** ——
onnxruntime 会把「单文件 3.8MB」这个卖点破掉。

```bash
python3 sched/asr_server.py --download        # 一次性：拉模型到 ~/.tea_agent/asr
python3 sched/asr_server.py                   # 起服务（127.0.0.1:8284）
```

- agent 侧在 `provider.yaml` 顶层配 `asr:` 段（url/token/模型），agent 只负责转发录音；
  分工和机群一样：重的东西放在重的东西该在的地方。
- **只有「整段识别」一种形态**：sherpa-onnx 的 `OnlineRecognizer` 没有 `from_sense_voice`，
  所以模型级流式不存在（协议还是一次性的，想流式得分块累加重解码）。
- 实测 int8 比实时快 30 倍（10s 音频 → 0.325s），等待时间约等于说话时间。

## 邮件看门狗（watcher）

`mail_watch.py` 是**第三个方向**的对接：不是 agent 去调别人、也不是别人来调它，而是
**别人那边发生了事**（新邮件）自己走进来。它守着收件箱，一封信一次 `/api/llm/chat`：

```bash
python3 sched/mail_watch.py init              # 写配置模板到 ~/.tea_agent/mail/config
python3 sched/mail_watch.py check             # 配置 / IMAP / agent 是否都通
python3 sched/mail_watch.py peek --limit 3    # 只看判读，不动邮箱（调提示词用）
python3 sched/mail_watch.py run --once --dry-run
python3 sched/mail_watch.py run               # 常驻（默认 5 分钟一轮）
python3 sched/mail_watch.py status            # 处理到哪儿了
```

- **不需要我参与的**：贴 `tea/done` 并移出收件箱（Gmail 是去掉 `\Inbox`，不删除），我这边一声不响；
- **需要我参与的**：贴 `tea/needs-me`、留在收件箱、草稿写进 Gmail 草稿箱（**不发**），
  才发一条 Telegram / webhook；
- **要实际干活的**（判定里有 `follow_up`）：再排一个任务给队列，agent 做完通知我。

判不准（模型不回 JSON）一律当成「需要我」：多打扰一次比漏一封信便宜。每一次动作都记在
`~/.tea_agent/mail/digest/YYYY-MM-DD.md`。配置、Gmail 应用专用密码、systemd 单元、
以及**怎么把同一套循环套到日历/RSS/Slack/工单**上，见
[与其他应用对接](../docs/integrations.md)；测试是 `tests/smoke_mail_watch.py`。

## 配置同步（百度网盘）

`pan_sync.py` 让**多台机器共用一份配置**：provider.yaml、tea_agent.yaml、mcp.yaml
这些「跟谁说话、怎么干活」的文件，打包、加密，传到百度网盘的一个固定目录；另一台机器
再拉下来。**同步的是配置，不是历史、也不是清单** —— 会话记录、记忆、日志一律不同步；
`workspaces.json`（工作区清单，里面是本机绝对路径）也不同步。

```bash
python3 sched/pan_sync.py auth                # 授权一次（给个网址 + 用户码）
python3 sched/pan_sync.py check               # 配置 / 令牌 / 网盘通不通
python3 sched/pan_sync.py status              # 本地和远端各是什么，有没有冲突
python3 sched/pan_sync.py push                # 把本地配置推上去
python3 sched/pan_sync.py pull                # 把远端配置拉下来
python3 sched/pan_sync.py sync                # 先拉后推（日常用这个）
python3 sched/pan_sync.py watch --interval 300
```

- **推上去之前先加密**：provider.yaml 里有 API key。口令用 PBKDF2 派生密钥，整包加密 +
  HMAC 校验（encrypt-then-MAC）；没口令不推。
- **两边都改了就停手**：远端比上次同步新、本地也改了 —— 谁覆盖谁都是猜，脚本不动任何
  一边，把两边说清楚，让人来定（`--force` 才覆盖）。同步工具最忌讳默默覆盖。
- **写之前先备份**：旧版本存进 `~/.tea_agent/pan-sync/backup/<时间戳>/`。
- **删除不传播**：本地删了文件，远端的包里就没有它了；但拉取不会删掉别的机器上那份。
- **只同步「配置」，不碰「清单」**：`workspaces.json` 是每台机器自己的（里面是本机的绝对
  路径和会话计数），**不在默认名单里**；拉取时也只写名单里的文件，远端包里名单外的会被跳过。

配置在 `~/.tea_agent/pan-sync/config`（模板 `sched/pan-sync.template`），令牌在
`token.json`（0600），状态在 `state.json`。细节（百度网盘接口、加密做法、配额、坑）
见 [百度网盘同步配置](../docs/pan-sync.md)；测试是 `tests/smoke_pan_sync.py`。

**发布产物也走这里**（2026-10-30 起包不再提交到 git）：

```bash
python3 sched/pan_publish.py release/tea_a2-0.18.5.zip     # → /tea_a2/releases/0.18.5/
```

按 4MB 一片上传（分片数 = ceil(大小/4MB)，最后一片是余数，小文件走单片），传完**回读校验**
sha256，远端留一份 `release-manifest.json`。`--keep 5` 让网盘上只留最新的 5 个发布包
（按版本号排），`--list` 看现在有哪些版本。发版流程见
[构建与跨平台编译](../docs/build.md#发版包传到百度网盘不进-git)。

## 个人工具（搬走了）

两个自用的知识提炼工具（B 站观看历史 → 字幕 → 周报；知乎抓取/阅读/发回答）**已经搬到
另一个仓库**：`~/work/git/a2_demo/bilibili/`、`~/work/git/a2_demo/zhihu/`，
两边共用的登录入口和 LLM 那一层在 `~/work/git/a2_demo/shared/`。

它们本来就不是 tea_a2 产品的一部分，只是恰好住在 `sched/` 这一侧；现在各自是独立应用，
有自己的 README 和测试。provider 配置仍然共用 `~/.tea_agent/provider.yaml`
（第一个 provider 就是默认）。

---

## 装新版（release_deploy）

从 GitHub 的 release 下载最新的包，按**本机**的 arch/platform 解出 `tea_a2` 和
`tea_a2` 落地。设备上不用装 pip，也不用有 git。

```bash
python sched/release_deploy.py --dry-run     # 先看会做什么
python sched/release_deploy.py               # 装到 ~/bin
python sched/release_deploy.py --dest /opt/tea_a2
python sched/release_deploy.py --version 1.10.6
```

几个要点：

- **平台**：包里只有 `linux_x86_64/`、`linux_aarch64/`、`win_x86_64/` 三个目录，
  各自放 `tea_a2`（还有 `a2_broker`，设备侧用不到，不落地）。
  本机认不出来就**报错停下**，不会挑个错的架构装上去。
- **校验**：包里带 `SHA256SUMS.txt`，下载后按它核对 sha256，对不上就不装。
- **换掉运行中的文件**：运行中的镜像不能直接覆盖（Windows 尤其），
  所以先给旧文件改名成 `<名字>.prev-<stamp>` 再把新的放到位——正在跑的实例
  会自己发现「二进制变了」然后换班。同一台机器上最多留一份 `.prev-*`。
- **名字**：包里发的是 `tea_a2`，而仓库的 systemd 单元跑的是 `%h/bin/a2`；
  `--agent-name a2` 可以把装出来的名字改成单元要的那个。
- `tea_a2` 已含隧道侧载，随二进制一起更新；不再有独立的侧载可执行文件。

---

## 共享约定

### 端口

| 端口 | 谁 | 环境变量 |
|---|---|---|
| 8383 | tea_a2 agent（默认） | `--port` |
| 8283 | 任务队列 | `TEA_TASK_PORT` |
| 8284 | 语音转写侧车 | `TEA_ASR_PORT` |
| 8290 | 机群控制面 | `TEA_FLEET_PORT` |
| 8291 | 任务编排服务 | `TEA_ORCH_PORT` |

> systemd 单元里 agent 用的是 **8383**（`scripts/a2.service`），队列/机器人用 `--agent` 指过去。

### 状态目录

都在 `~/.tea_agent/` 下：`mail/`（邮件看门狗：配置+书签+digest）、
`asr/`（模型）、`fleet/`（台账+密钥）、
`wechat/`、`telegram/`（各端状态）、`*-workspace/`（各端的固定工作区）、`provider.yaml`（LLM 配置）。

### 环境变量

agent / 队列：`TEA_AGENT_URL`、`TEA_AGENT_WORKSPACE`、`TEA_TASK_URL`、`TEA_TASK_PORT`、
`TEA_TASK_PROVIDER`、`TEA_TASK_WORKSPACE`、`TEA_TASK_WORKSPACE_NAME`、`TEA_TASK_DATA`；
机群：`TEA_FLEET_HOME`、`TEA_FLEET_HOST`、`TEA_FLEET_PORT`、`TEA_FLEET_DEVICE_PORT`、
`TEA_FLEET_TIMEOUT`、`TEA_FLEET_CONCURRENCY`、`TEA_FLEET_TOKEN`；
语音：`TEA_ASR_HOST`、`TEA_ASR_PORT`、`TEA_ASR_MODEL_DIR`；
聊天端：`TEA_TELEGRAM_TOKEN`、`TEA_TELEGRAM_API`、`TEA_WECHAT_CDN`；
邮件看门狗：`TEA_MAIL_HOME`（状态目录）、`TEA_MAIL_CONFIG`（配置文件）。

### 几条硬规矩

- **只用标准库**（随包发布的部分）：设备上装不了 pip。Python 3.6 也要能跑
  （`http.server.ThreadingHTTPServer`、`subprocess.run(capture_output=…)` 这些 3.7+ 的东西不能用）。
- **不碰 agent 的内部**：Python 侧只通过 HTTP API 说话；C++ 侧不需要知道队列/机群/语音的存在。
- **密钥不写进代码**：provider.yaml 里的 key、放行白名单（`--allow-chat`）、机群的两个 token
  都从环境变量或独立文件读。
- **日志**：写 `~/.tea_agent/logs/`，systemd 单元已配好 `ExecStartPre` 建目录。
  队列的日志（`a2_task.log`）**按天轮转**：一天一个文件（`a2_task.log.2026-11-19` 那样），
  默认只留 5 天（`--log-rotate-days`，今天算一天），旧的天数自动删掉；轮转用
  「复制 + 清空」，文件的名字和 inode 都不变，写日志的进程不用重启。
  重复的轮询行（"nothing queued"、"quota … going to work"、
  "the last run is still going - skipped"）**最多每 `--log-throttle` 秒
  （默认 300）写一行**，不再每 2 秒刷一行（一天 4 万多行 → 288 行）。

### systemd 单元

`scripts/` 下现成的有：`a2.service`、`a2_task.service`、`a2_wechat.service`、
`a2_telegram.service`、`a2_fleet.service`、`a2_fleet_collect.service` + `.timer`（每天采集）。
邮件看门狗也能这么起，单元片段见 `docs/integrations.md`。
安装见 `scripts/install-units.sh`。

### 打包

发版时**整个 `sched/` 目录**（还有整个 `scripts/`）复制进 release 的 zip，目录名跟仓库
里一样（`sched/task_server.py`、`sched/task-order.template`……）。没有清单了——以前那份
手写清单少一个模块就是终端用户那边一次 ImportError；打包脚本打完包会自己再查一遍，
仓库里有的文件包里必须都有（详见 `tea_a2_agent.md` 的发版流程）。
