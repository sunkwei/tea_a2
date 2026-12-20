# 任务协作契约：task server ↔ tea_a2 agent

> 这一页是**字段级的契约**：`sched/task_server.py`（队列）与 `tea_a2`（agent）之间
> 来回传什么、每个字段是什么意思、agent 说什么能力位、队列缺了某项怎么降级。
> 机器可读版是 [task-contract.schema.json](task-contract.schema.json)（JSON Schema），
> `tests/smoke_task_contract.py` 会拿它校验真实报文。
> 队列的策略见 [tasks.md](tasks.md)，agent 接口总览见 [api.md](api.md)。

## 分工与方向

```
队列（策略层）  ── HTTP 调用 ──▶  agent（机制层）
               ◀── 事件流 / 状态查询 ──
```

- **队列**拥有：排队、预算分配（`limits`）、权限（`policy`）、确认/等待交互、重试、检查点、
  任务记录与事件总线。任务记录只存在队列这边。
- **agent** 拥有：一轮的执行（模型调用、工具、围栏、限额）、`toolkit_task` 汇报工具、
  会话与轨迹（trajectory）。**agent 不保存任务记录**，也不主动回调队列。
- 唯一反向信息是队列订阅的事件流（`GET /api/turns/{id}/events`）与状态查询
  （`GET /api/turns/{id}`）——agent 不需要知道队列的地址。

## 能力协商：`GET /api/capabilities`

队列读一次 `features` 并记住（失败不缓存）。agent 说 `false` 或缺省的位，队列**不猜**，
按下面的降级走。新增能力位只加不改：旧队列忽略不认识的键，新队列只在位为 `true` 时才用。

| feature | 含义 | false/缺省时队列怎么做 |
| --- | --- | --- |
| `async_turns` | `POST /api/chat {"async":true}` 返回句柄；`/api/turns/...` 可用 | 退回老路：一条 SSE 撑到底（`chat()`），没有句柄/检查点 |
| `turn_handles` | `GET /api/turns/{id}` / `.../events?since=` / `POST .../stop` | 同上（`async_turns` 为 false 时它也不会被用） |
| `limits` | 一轮可以带预算 `limits`（agent 只能收紧，不能放宽机器上限） | 任务不带 `limits` |
| `policy` | 一轮可以带工具白名单 `policy.tools` | 任务不带工具白名单 |
| `exec_fence` | `policy.exec` 的 `allow`/`deny` 围栏由 agent 的 `toolkit_exec` 强制执行 | **带 `policy.exec` 的任务不跑**：判 `failed`，`stop_reason: "exec_fence_unsupported"`；宁可不动，也不在不带围栏的情况下执行 |
| `idempotency` | `/api/chat` 认 `idempotency_key`（body）与 `Idempotency-Key`（header），同一请求重发返回同一个 turn | `submit` 失败不重试（只发一次） |
| `task_context` | `/api/chat` 接受 `task_id` + `task_context`，写进 system prompt（告诉模型它属于哪个排队任务） | 队列照样发送，旧 agent 忽略未知字段 |
| `task_reports` | `toolkit_task` 的调用参数出现在 `tool_call` 事件里，队列据此更新进度/note/等待确认 | 记一条日志（节流）：进度与提问不会到达 |
| `turn_artifacts` | `artifacts` 事件带 `items[]`（本轮新产出的文件） | 不记录生成物 |
| `turn_checkpoint` | `done` 事件带 `trajectory_id`，句柄状态能回答结果/用量/停止原因 | 检查点里的 `trajectory_id` 留空 |
| `turn_recovery` | `GET /api/recovery` 与磁盘兜底能说清被中断的轮次 | 队列按普通状态处理 |
| `approvals` | agent 能否在动作执行前挂起等人工审批（`policy.approvals` → `approval_required` 帧 → `POST /api/turns/{id}/approvals/{aid}` → 批准后继续原动作）；false 时队列**拒绝**带 `policy.approvals` 的任务（`stop_reason=approvals_unsupported`），不能把闸门静默丢掉 | 不适用 |

队列自己的 `GET /api/health` 带 `agent_features`：它读到的同一份 flags（agent 不可达时为空）。

## 提交一轮：`POST /api/chat`（队列 → agent）

队列提交任务时发 `{"async": true, ...}`，字段如下（`docs/task-contract.schema.json#/$defs/chat_submit`）：

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `workspace_id` | 是 | 任务所属工作区 id |
| `message` | 是 | 这一轮说的话；确认后的回答也是同一会话里的新 `message` |
| `async` | 是 | 恒为 `true`：交出去，拿句柄 |
| `session_id` | 否 | 确认/续问时带上，在同一个会话里接着跑 |
| `task_id` | 否 | 排队任务 id（队列的 `t_…`） |
| `task_context` | 否 | 给模型看的任务上下文（id、标题、要做的事、线程历史） |
| `provider` / `model` | 否 | 这一轮用哪个 provider / 模型；空 = 队列默认 |
| `role` | 否 | 阶段角色名（如只读角色） |
| `tools` | 否 | 允许使用的工具白名单（来自任务 `policy.tools`） |
| `allow_paths` | 否 | 额外允许文件工具触碰的目录 |
| `limits` | 否 | 预算 `{max_iterations, max_wall_ms, max_tool_calls, max_total_tokens}`；agent 只收紧 |
| `policy` | 否 | 目前只有 `{"exec": {"allow": [模式], "deny": [模式]}}`（命令围栏；`deny` 先看，`allow` 非空时清单外都拒，前缀匹配） |
| `idempotency_key` | 否 | 幂等键，格式 `task:<task_id>:<turn_seq>`（同一轮重试同一个键，不同轮不同键）；header 同名 `Idempotency-Key` 也认 |
| 旋钮字段 | 否 | `temperature` / `top_p` / `top_k` / `max_tokens` 等原样透传到模型请求 |

成功回答 `202`（`#/$defs/turn_handle`）：

```json
{"ok": true, "turn_id": "t_…", "session_id": "s_…", "workspace_id": "ws_…",
 "state": "running", "started_at": "…",
 "status_url": "/api/turns/t_…", "events_url": "/api/turns/t_…/events"}
```

- 同一幂等键 + 同一报文重发 → 返回**同一个 turn**；同键不同报文 → `409 idempotency_conflict`。
- 未知 `turn_id` 的状态/事件查询 → `404`（队列据此判任务失败）。

## 跟随：状态、事件、停止

| 调用 | 说明 |
| --- | --- |
| `GET /api/turns/{turn_id}` | 句柄状态（`#/$defs/turn_status`）：`state` ∈ `running` / `done` / `failed` / `stopped` / `budget` / `interrupted`，`running`，`result`（done 的内容），`iterations`，`usage`，`stop_reason`，`trajectory_id`，`error`（failed 时），`elapsed_ms`，`last_seq` / `oldest_seq` |
| `GET /api/turns/{turn_id}/events?since=<seq>` | SSE 帧：先回放 `seq > since` 的旧帧，再接实时帧；每帧带递增 `seq`。断了就带最后的 `seq` 重新订阅 |
| `POST /api/turns/{turn_id}/stop` | 停掉**这一轮**（超时/取消时队列调用它） |

队列怎么用：提交后把 `turn_id` 写进任务记录（检查点），订阅事件；连接断了先查
`GET /api/turns/{id}`，从最后的 `seq` 续订。队列重启后，记录里 `status=running` 且有
`turn_id` 的任务会被**接回**（`--stale-after` 内没有心跳才算别人的）；agent 那边 turn 没了
（404）才判失败。

## 事件契约（队列消费的帧）

每帧是一个 JSON 对象，带 `type` 和 `seq`（老同步流没有 `seq`）；`#/$defs/turn_event` 用
`oneOf` 列出队列认识的种类（其余类型忽略）：

| type | 关键字段 | 队列怎么处理 |
| --- | --- | --- |
| `start` | `session_id`, `workspace_id`, `provider`, `model`, `role`, `messages_before` | 记下 `session_id` |
| `content_delta` | `text` | 拼出最终回答的兜底文本 |
| `tool_call` | `id`, `name`, `arguments`, `index` | `name == "toolkit_task"` 时把 `arguments` 当任务报告解析 |
| `tool_result` | `id`, `name`, `ok`, `cancelled`, `elapsed_ms`, `output`, `truncated` | `ok == false` 时向队列总线桥接 `tool_error` |
| `artifacts` | `items[]`, `iteration`, `turn`, `truncated` | 写入任务 `artifacts`（每项补 `artifact_id`） |
| `budget` | `limit`, `budget`, `budget_used` | 预算到点通知（随后还有 `done`） |
| `done` | `content`, `iterations`, `elapsed_ms`, `usage`, `budget`, `budget_used`, `stop_reason`, `trajectory_id`, `repeated_output` | 判决：`needs_confirmation` → `waiting_confirmation`，否则 `done`；`stop_reason=="budget"` 记 `done` 并注明；`repeated_output` 记 `failed` |
| `error` | `message`, `detail`, `request` | 判 `failed`（`error = message`） |
| `stopped` | — | 判 `cancelled` |

桥接到队列总线的事件名：`turn_done` / `turn_error` / `turn_stopped` / `budget_exhausted` /
`tool_error`（先 agent 视角、后队列判决）。

### `toolkit_task` 参数（`#/$defs/toolkit_task_arguments`）

agent 的 `toolkit_task` 工具把模型的说法写进 `tool_call.arguments`（JSON 字符串或对象）：

```json
{"op": "update", "progress": 40, "note": "halfway there",
 "needs_confirmation": false, "question": ""}
```

| 参数 | 说明 |
| --- | --- |
| `op` | 目前只认 `"update"` |
| `progress` | 0–100 的整数；写入任务 `progress`（终态 done 时为 100） |
| `note` | 一行中间状态；写入任务 `note` 并追加到 `steps[]` |
| `needs_confirmation` | `true` 表示这一轮以「等用户回答」结束：任务转 `waiting_confirmation`，记下 `question` 与 `interaction.interaction_id` |
| `question` | 要用户回答的问题 |

### artifacts 项（`#/$defs/artifact_item`）

```json
{"path": "report.txt", "bytes": 1234, "kind": "file", "tool": "toolkit_file",
 "created_at": "2026-12-16T00:00:00Z", "turn": 2}
```

`path` / `bytes` / `kind` 必有；`tool` / `created_at` / `turn` 可选。队列额外加 `artifact_id`
（按路径算的下载 id）。

## 错误与判决

- agent 的 HTTP 错误体统一 `{"error": {"code": "…", "message": "…"}}`（`#/$defs/error_envelope`）；
  常见状态：`400` 参数错、`404` 未知 turn/工作区、`409` 幂等冲突 / 配置缺失、`429` 订阅过多、`503` 流上限。
- 队列 `_consume` 的判决映射：
  - `done` + `needs_confirmation` → `waiting_confirmation`（等 `POST /api/tasks/{id}/confirm`）；
  - `done`（`stop_reason: "budget"` 也一样，不算失败）→ `done`，`progress` 记 100；
  - `repeated_output` → `failed`（`stop_reason: "repeated_output"`）；
  - `error` → `failed`；`stopped` → `cancelled`；
  - 超 `--chat-timeout`：先 `POST /api/turns/{id}/stop`，任务判 `failed`（`stop_reason: "timeout"`）；
  - `submit` 连不上 / 没有句柄 → `failed`（`submit_failed` / `no_handle`）；
  - 重启接回时 turn 已 404 → `failed`（写明原因）；`--resume-on-restart` 才接着做。

## 检查点

任务记录里的 `checkpoint = {turn_id, session_id, trajectory_id, at}`；`done` 事件带
`trajectory_id` 时补进检查点（对应 `features.turn_checkpoint`）。重启后队列据此接回同一轮。
