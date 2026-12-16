# 跨设备：让一台 tea_a2 驱动另一台

> 「你能不能去控制另一台设备上的 tea_a2？比如 `http://172.16.1.46:19318`。」
>
> 这一页回答这个问题，并给出做法。

---

## 一句话的答案

**另一台 tea_a2 就是一个普通的 HTTP 端点。** `POST /api/chat` 是它的完整入口（跑它
自己的 agent loop，用它自己的 provider、它自己的工具、它自己的上下文），SSE 把过程
和结果流回来；`GET /api/chat/turn?s=<会话>`、`POST /api/chat/stop`、
`GET /api/status`、`POST /api/exec` 也都是普通路由。

所以驱动它不需要专用工具，也不需要单独的一套协议：**在 `toolkit_exec` 里 curl 一下**就行。
只多两件事要记住：

1. **会话用 `?s=<session_id>` 寻址**（网页主题链接本来就是这么写的，一个地址人和机器都能用）；
2. **跨机请求要带 `X-A2-Chain`**，否则 A↔B 互相驱动会成环（见下面「防环」一节）。

```
   人 ──▶ tea_a2 (A)  ── toolkit_exec + curl ──▶  tea_a2 (B)  ──▶  B 的工具 / B 的机器
             │                                        │
        A 自己的脑子                            B 自己的脑子
      （决定问什么）                        （决定怎么做、用什么上下文）
```

**上一层决定「做什么」，下一层决定「怎么做」。**

> 1.9.2 及以前有一个 `toolkit_peer` 工具和一组 `/api/peer/*` 镜像路由。它们**已经删除**：
> 镜像只是普通路由的令牌版副本，多一套命名空间并没有多出安全，反而让「机器来的请求」
> 和「网页来的请求」分家。现在两条路是同一条，`/api/peer/*` 只回一个 404 指路。

---

## 一、被控端：把端点开到网络上

默认只绑 `127.0.0.1`；要跨机器访问，手动指定对外的地址：

```bash
tea_agent --host 0.0.0.0 --port 19318
```

可选：`--api-token <secret>`（或环境变量 `TEA_AGENT_API_TOKEN`）打开机群通道——
`/api/status` 与 `/api/exec` 会要求 `Authorization: Bearer <token>`；没配时这两条
路由**不存在**（404）。`/api/chat` 始终是开的（网页端要用它），所以：

> ⚠️ **能连到这台机器的人，就能驱动它的 agent**（agent 有 `toolkit_exec`）。
> 真正的边界是网络：受控的 VLAN、或者前面加一层反向代理（nginx + token / mTLS）。
> 和 [README](../README.md) 里「安全须知」是同一件事。

---

## 二、控制端：模型怎么知道对端在哪

没有 `peers:` 配置了（工具没了，配置也就没必要了）。对端的地址**由使用者告诉
模型**——一句话、工作区的 `instructions.md`、或者 `agent.md`，都可以：

> 「另一台 a2 在 `http://172.16.1.46:19318`，你去问它投影仪服务是不是在跑。」

如果这条链路是固定的一台机器，把它写进工作区的 `.tea_agent_run/instructions.md`
（每次对话都会带进系统提示），或者写进 `agent.md`（长期经验）：

```markdown
## 另一台机器
- `lab-pc`：http://172.16.1.31:8383 —— 书房的电脑，能看家里的摄像头。
  它的 `/api/status`、`/api/exec` 要 token（见 ~/.tea_agent/peer-token.env）。
```

系统提示里本来就有这台机器的实例号（`i_...`）和 `$TEA_A2_CHAIN` 的用法，模型不需要
被提醒第二次。

---

## 三、驱动它：四条路由就够

| 路由 | 干什么 |
| --- | --- |
| `POST /api/chat?s=<会话>` | 跑对端自己的 agent loop（SSE 流回来）——**级联真正用的那条** |
| `GET /api/chat/turn?s=<会话>` | 那个会话还有轮次在跑吗（上一轮没接到结果时用它） |
| `POST /api/chat/stop?s=<会话>` | 停掉对端正在跑的一轮 |
| `GET /api/status` / `POST /api/exec` | 快照 / 不经过模型跑一条命令（要 `--api-token`） |

`?s=` 是网页主题链接的短写法；老的 `?session_id=` 长写法仍然认，`POST` 的 body 里
给 `session_id` 也认（body 优先）。

```bash
# 问对端自己的 agent（SSE，边跑边收）
curl -N -X POST "http://172.16.1.46:19318/api/chat?s=s_9f2c1a4b" \
     -H "Content-Type: application/json" \
     -H "X-A2-Chain: $TEA_A2_CHAIN" \
     -d '{"workspace_id":"ws_9f2c","message":"这台机器现在有什么在跑？"}'

# 上一轮被网络掐断了：那个会话后来跑完了吗？
curl -s "http://172.16.1.46:19318/api/chat/turn?s=s_9f2c1a4b"

# 让对端跑一条命令（不经过模型）
curl -s -X POST http://172.16.1.46:19318/api/exec \
     -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
     -d '{"command":"uptime","timeout_ms":5000}'
```

`POST /api/chat` 的回答是一串 SSE 帧：`tool_call` / `tool_result` / `content_delta` /
`done`。**A 的模型看到的不只是 B 的一句话，还有 B 试过什么、哪一步失败了**——这一
点没变，只是现在它读的是普通 SSE，而不是某个工具替你总结好的轨迹。

对端如果正忙，`POST /api/chat` 会回一个带 `queued` 的信封（消息不丢，等那轮结束就跑）；
用同一个会话 `GET /api/chat/turn?s=` 就能拿结果。

### 让 A 驱动 B 做一个命名任务（例如「自检」）

用户一句话往往是「用 `http://host:port` 的工作区 `video_analyse` 给那台设备自检」。
A 按下面的顺序做，整个长任务不占住连接，用户随时可以打断或插话：

```bash
B=http://172.16.1.46:19318
# 1) 查状态：活着吗、有哪些工作区（按 name 找 video_analyse，拿到 workspace_id）、
#    它现在有没有在跑的轮次
curl -s $B/api/health
curl -s $B/api/workspaces
curl -s $B/api/chat/turns

# 2) 转发任务：workspace 直接写工作区名（name / path / id 都认，服务端解析），
#    title 给新会话命名（自检），async:true 立刻返回 202 + 句柄，不持住 SSE
curl -s -X POST $B/api/chat \
  -H "Content-Type: application/json" -H "X-A2-Chain: $TEA_A2_CHAIN" \
  -d '{"workspace":"video_analyse","title":"自检","message":"对该设备进行自检","async":true}'
# {"ok":true,"turn_id":"t_…","session_id":"s_…","workspace_id":"ws_…",
#  "title":"自检","status_url":"/api/turns/t_…","events_url":"/api/turns/t_…/events"}

# 3) 周期检查：每轮短轮询（2–5 秒），直到 state 不是 running
curl -s $B/api/turns/t_…          # state: running / done / failed / stopped / budget, result
# 要从头看过程（回放 + 直播，切短一点，不要一直挂着）
curl -s "$B/api/turns/t_…/events?since=0"

# 4) 打断：精确停这一轮（或 POST /api/chat/stop + {"session_id":"s_…"}）
curl -s -X POST $B/api/turns/t_…/stop

# 5) 插话：用户中途补一句，发到同一个会话；
#    insert=now 由正在跑的那一轮在下一次模型请求前采纳，after（默认）等这轮结束再跑
curl -s -X POST $B/api/chat \
  -H "Content-Type: application/json" -H "X-A2-Chain: $TEA_A2_CHAIN" \
  -d '{"workspace":"video_analyse","session_id":"s_…","message":"顺便检查磁盘","insert":"now"}'
```

几条规矩：

- **长任务一律 `async:true` + 轮询 `/api/turns/<id>`**。不传 `async` 的 `POST /api/chat`
  是一条撑到任务结束的 SSE，拿它跑自检等于把连接和 A 自己的那一轮一起堵住；
- **一轮只等很短**（每次 `sleep 2–5`），这样 A 自己的轮次才能在工具间隙采纳用户发来的
  「停」「顺便……」消息，再转发成 B 的 stop / insert；
- `workspace` 写名字就行（也认路径与 id）；`title` 给新会话命名，之后可以按标题找回；
- **A 自己决定下一步（A 的决策）**：B 的一轮结束（`done` / `failed` / `stopped` / `budget`）不是
  任务自动结束。A 读 `result` 自己判断：自检发现问题、结果不完整、或计划还有下一步，就由 A
  拟下一条指令，带同一个 `session_id` 再 `POST /api/chat`（`async:true`）发回 B，拿到新的
  `turn_id` 继续轮询，直到目标达成；只有「需要用户拍板」（审批/破坏性操作/目标不清）或任务
  完成时才回到用户。不需要用户每一跳都发话。
- 所有请求都带 `X-A2-Chain: $TEA_A2_CHAIN`，防止 A→B→A 成环。

---

## 四、防环：为什么需要一条链

两个 a2 互相驱动时，最坏的情况不是「问错人」，而是**自己驱动自己**：

```
A 的模型 ──curl──▶ A 的 /api/chat ──▶ A 的模型 ──curl──▶ A 的 /api/chat ──▶ …
```

每一跳都占住一条 SSE 连接（本项目的 HTTP 栈是一连接一线程，线程池 32/128），
同时每一跳都在**烧 token**、写日志、写轨迹。实测 128 条这样的连接会让普通 API
全部超时 30 秒以上；而 A→A 这种串行环可以一直跑到预算烧完。

所以每个实例有**身份**，每个请求带**链**：

| 头 | 谁写的 | 内容 |
| --- | --- | --- |
| `X-A2-Instance` | 每个**回答** | 回答者的实例号，如 `i_70e8fa601cdb`（进程启动时生成，重启就换） |
| `X-A2-Chain` | 请求 / 回答 | 这个请求**已经经过**哪些实例，逗号分隔；回答里是「收到的链 + 自己」 |

规矩只有一条：**驱动另一台 a2 时，把 `X-A2-Chain` 带上**（值就是
`$TEA_A2_CHAIN`，`toolkit_exec` 给每条命令都设好了，内容是「收到的链 + 本实例」）。

于是：

- **A→A**：A 的命令带着 `i_A` 去打 A 自己 → A 发现自己已经在链里 → **立刻 409**，
  连模型都不会被叫起来。
- **A→B→A**：A 带着 `i_A` 打 B；B 的命令里是 `i_A,i_B`，再打回 A → A 在链里 →
  **409**。链在请求里跨机器传递，所以不管绕几跳都认得出来。
- 链长度上限 **8**：真实的级联是两三跳，超过这个数说明有一跳忘了带链（链会从那里
  重新开始），同样按环拒绝。

被拒绝时：

```json
{"error":{"code":"loop_detected","http":409,"retryable":false,
          "message":"this request has already been here: 'i_70e8fa601cdb' is in its X-A2-Chain, …",
          "hint":"forget the X-A2-Chain header when starting a new chain, and pass it on when driving another a2 - a loop costs one held connection per hop"}}
```

错误码在 `GET /api/errors` 的错误目录里（`loop_detected`，409）。**开始一条新的链路
（人 → A）时不带这个头**，A 会自己起头。

手工调试时也可以显式指定，模拟一次两跳：

```bash
curl -s -D - -o /dev/null http://172.16.1.31:8383/api/health \
     -H "X-A2-Chain: i_aaaaaaaaaaaa"      # 回答头里会是 i_aaaaaaaaaaaa,i_<B>
```

---

## 五、级联的形状

对端自己也可以驱动对端，于是可以串起来：

```
A ──curl(i_A)──▶ B ──curl(i_A,i_B)──▶ C
```

每台机器只认识使用者告诉它的地址，**没有全局拓扑**——也就没有全局故障点：
C 挂了，B 照常，A 只是拿到 B 的一句「我也没问到 C」。

---

## 六、故障排查

| 现象 | 多半是 |
| --- | --- |
| 连不上 / `Connection refused` | 对端只绑了 `127.0.0.1`，或者端口不对 |
| `401 unauthorized`（`/api/status`、`/api/exec`） | 对端配了 `--api-token`，请求没带或带错 `Authorization: Bearer` |
| `404` 且提到 `/api/peer` | 对端或控制端是旧版本（镜像已删）——换成普通路由 |
| `409 loop_detected` | 请求的 `X-A2-Chain` 里有对端自己的实例号：这是环，不是级联 |
| `400 'session_id' is required` | 忘了 `?s=<会话>`（或 body 里的 `session_id`） |
| 「对端答了，但内容像是上一轮的」 | 那个会话还在跑；用 `?s=` 续，或者 `POST /api/chat/stop` |
| 对端回了 `queued` | 它正忙；消息会等那轮结束再跑，用 `GET /api/chat/turn?s=` 取 |

排查的入口：

```bash
# 控制端：这一轮到底发了哪条命令（命令原文在轨迹里，URL 在日志里）
grep "/api/chat" ~/.tea_agent/logs/tea_agent.log | tail
# 对端：它自己那边发生了什么
tail -f ~/.tea_agent/logs/tea_agent.log
```

---

## 七、和机群的关系

|  | **跨设备（本文）** | **机群** |
| --- | --- | --- |
| 场景 | A 想让 B 干一件事 | 一台服务器管 40 台设备 |
| 配置 | 地址写在提示词 / `instructions.md` / `agent.md` 里 | 台账 `devices.json` + 机群服务 |
| 中间件 | **没有**：A 直接说 HTTP | `sched/fleet_server.py`（台账 / 批量 / 审计） |
| 工具 | `toolkit_exec` + curl | `toolkit_fleet` |
| 适合 | 两台机器、临时搭一条链路 | 批量运维、灰度升级、每日巡检 |

机群那一套见 [fleet.md](fleet.md)。**要管很多台**，用机群；
**只是想让另一台机器上的 agent 干活**，就直接 curl 它。

两者可以叠起来：机群服务自己也是用 `/api/chat` 去问某一台设备自己的 agent
（`fleet.py ask`）。

---

## 八、回归测试

```bash
python3 tests/smoke_peer.py
# 28 项：镜像已删、?s=、链头、A→A / A→B→A 拒绝、exec 的 TEA_A2_CHAIN、两台真 agent 的端到端
```

← 回到 [README](../README.md) · 接口字段见 [api.md](api.md) · 工具见 [tools.md](tools.md) · 机群见 [fleet.md](fleet.md)
