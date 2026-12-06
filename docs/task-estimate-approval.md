# 需求说明：任务评估、批准后启动、用量看板

日期：2026-12-06　状态：**待确认**（Q1~Q6 未答复前不进入实现）
作者：需求分析（只出需求说明，不含架构与实现方案）

---

## 0. 一句话

给任务队列补三件事：**开工前先估（耗时与 tokens）、估完等人批准再开工、随时能看到 tokens 花了多少**；
顺带解决「模型陷入大段思考、废话多」——但这最后一项目前**只要求可见**，不要求自动掐断。

---

## 1. 现状盘点（先说清楚什么已经有了）

这一节是为了避免重复造轮子。以下每条都已在代码里核实过。

### 1.1 已有（可直接复用，不必重做）

| 能力 | 位置 | 说明 |
| --- | --- | --- |
| 任务预算（4 条天花板） | `sched/task_server.py:553` `LIMIT_KEYS` | `max_iterations` / `max_wall_ms` / `max_tool_calls` / `max_total_tokens`，由 agent 强制执行 |
| 撞预算的记录 | `sched/task_server.py:3031` | `budget_used` + `stop_reason: "budget"` 写进任务记录，**撞预算不算失败** |
| 额度换算成 token 预算 | `sched/task_server.py:1615-1621` | `--quota-tokens` + `--quota-share` 把「还剩多少额度」换算成这一轮 `max_total_tokens` |
| **每个任务已经记了 usage** | `sched/task_server.py:3032` | `usage`（`prompt_tokens`/`completion_tokens`/`total_tokens`/`cached_tokens`）+ `iterations` + `stop_reason`，任务结束时写盘 |
| usage 已经在接口里 | `GET /api/tasks/{id}`、`GET /v1/agent-tasks/{id}/result` | 任务记录原样返回，`usage` 就在里面 |
| agent 每轮迭代都报 usage | `src/agent.cpp:2045-2051` | `iteration_end` 事件带 `usage` + `metrics`（`context_tokens`/`output_tokens`/`ttft_ms`/`estimated`） |
| 思考/正文的字数 | `src/trajectory.cpp:465-466` | 每步记 `reasoning_chars` / `content_chars`；agent 网页已显示「推理 N 字 · 正文 M 字」 |
| 思考强度旋钮 | `src/config.cpp:24-27` | `reasoning_effort`：auto/none/off/minimal/low/medium/high/xhigh/max |
| 队列已经能按任务设思考强度 | `sched/task_server.py:457,523` | `model_params.reasoning_effort`，**队列网页表单已有这个下拉框**（`sched/task_ui.html:190`） |
| 打转闸 | `src/agent.cpp:2448` | `repeated_output`：同样的调用连着来就停 |
| 立刻开跑（跳过排队） | `POST /api/tasks/{id}/start` | 已经能做「现在就做」 |
| 队列网页已有 | `sched/task_ui.html` | 任务卡含预算、状态、`stop_reason=budget`、排队/开始/结束时间、结果、生成物、中间状态；5 秒轮询 + SSE 刷新 |

### 1.2 真空缺（本次要做的）

| 缺口 | 证据 |
| --- | --- |
| **没有任何事前估算** | 全仓库无「估这个任务要多少 token / 多久」的接口；`estimated_tokens` 只用于系统提示词预览（`src/server.cpp:2421,5726`） |
| **没有任务级审批闸门** | `tea_a2_agent.md`「审批闸门不在本仓库」——那说的是外层框架的**工具级**审批。队列里 `waiting_confirmation` 是**模型中途反问等人回答**（`sched/task_server.py:3156`），不是「开工前要人点头」 |
| **队列网页不显示用量** | `grep -c usage sched/task_ui.html` = **0**。数据在记录里，界面上一个字没有 |
| **健康指标没有 token 口径** | `sched/task_server.py:5248-5260` 的 `metrics` 只有队列长度、等待时长、失败率，没有 token |
| **运行中的任务看不到已用量** | 队列的 `_on_event`（`sched/task_server.py:2970-3053`）**没有 `iteration_end` 分支**；事件其实已经流到队列了（`_follow_turn` 拿的是完整事件流），只是没人接 |
| **没有金额口径** | `provider.yaml` 里没有单价字段（`price`/`cost`/`per_1k` 全部搜不到），所以「花了多少钱」目前算不出来 |

### 1.3 由此得出的可行性判断

- **能低成本拿到的**：usage 数据**已经在采集、已经在接口里**，只是没摆到界面上 → 看板（功能 C）是「接线」不是「造数据」。
- **运行中实时用量**：队列订阅的事件流里**已经有** `iteration_end`，补一个分支即可，不需要动 C++。
- **估算（功能 A）**：历史任务记录里有 `provider`/`model`/`usage`/`iterations`/`started_at`/`finished_at`，做**统计式估算**的数据底子是齐的；但「用不用模型来估」是个业务决定（Q1），两种成本差别很大。
- **审批闸门（功能 B）**：是**新状态机**，要动 `Engine.round()`、`counts()`、审计、网页、bot 展示——本轮里最重的一块。

---

## 2. 目标

1. 人在批准一个任务前，能看到**这个任务大概要烧多少 tokens、跑多久**，以及**这个估计有多可信**。
2. 任务可以**先评估、再批准、再开工**；批准与驳回都留痕。
3. 任何时候都能**看到 tokens 花了多少**：单个任务、运行中的任务、以及一段时间的合计。
4. 「模型陷入大段思考」这件事**变成看得见的**（思考 vs 正文的用量占比），而不是靠人猜。

## 3. 非目标（这次明确不做）

- **不做**金额/账单核算。provider 无单价字段，做了就是编数字。要做需先定价格表来源（Q5）。
- **不做**自动掐断「思考过多」。本次只要求**可见**；自动干预属于另一件事，会误伤正当的复杂推理。
- **不做**改动 C++ agent 的推理/思考逻辑。本次全部改动应在 `sched/`（Python 队列）内完成。
- **不做**预测「这个任务值不值得做」这类价值判断。
- **不做**给单次聊天（非队列）加评估流程。本次只管队列任务。
- **不做**跨队列/跨机的全局用量中心。
- **不做**重写 `waiting_confirmation`（模型反问）机制——它与本次的审批闸门是两件事，并存。

---

## 4. 用户故事

**US-1（排队的人）**：我提交一个「把这个仓库整理成文档」的任务后，页面上直接告诉我「预计 12 分钟、约 80k tokens，估算依据是本项目最近 5 个同类任务的中位数」，这样我决定是现在就排队、还是改成小任务。

**US-2（审批人）**：作为审批人，我希望**贵的任务**先给我看一眼再开工；不贵的任务直接跑，不耽误事。我能看到批准前的估计值，批准时可以**下调预算**（比如我批 20k tokens 而不是估计的 80k），并且批准/驳回都留下记录。

**US-3（盯着队列的人）**：我想随时打开队列页就看到：今天一共烧了多少 tokens、当前在跑的任务已经烧了多少、哪个任务快撞预算了。不用去翻日志。

**US-4（被废话淹了的人）**：我想看到「这一轮里模型思考了 8000 字、正文只有 300 字」，这样我才能判断是不是该把这个模型的 `reasoning_effort` 调低一档。

**US-5（事后复盘的人）**：任务跑完后，我想要一张能导出的表：这个任务烧了多少 tokens、跑了多久、用了几个模型调用、撞没撞预算。

---

## 5. 功能需求与验收标准

> 每条都写明「输入 → 动作 → 期望结果」，并指明在哪验。队列侧测试用 `tests/smoke_*.py`（起真队列 + 假 agent），
> 浏览器侧用 `tests/ui_*.mjs`。新增测试文件：`tests/smoke_task_estimate.py`、`tests/smoke_task_approval.py`、`tests/ui_task_usage.mjs`。

### FR-1 事前估算（估耗时 + 估 tokens）

- **FR-1.1** 提供估算入口，**不创建任务**：`POST /api/tasks/estimate`。
  - 输入：`{prompt, workspace_id?, provider?, model?, model_params?, limits?}`（与 `POST /api/tasks` 同名字段）。
  - 输出：`{estimated_tokens: {prompt, total}, estimated_duration_s, method, confidence, basis, sample_size}`。
  - **验收**：新用例 `tests/smoke_task_estimate.py` —— 调用后 `GET /api/tasks` 任务数**不变**（估算不建任务），响应里六个字段齐全且 `sample_size ≥ 1`。
- **FR-1.2** 估算结果**必须带依据**：`basis` 用一句人话说明怎么来的（例如「本项目 deepseek 最近 5 个已完成任务的中位数」），`confidence` ∈ {`high`,`medium`,`low`}，`method` 说明是哪一类方法（见 Q1）。
  - **验收**：`basis` 为空字符串或 `confidence` 不在枚举内 → 估算接口返回 400（**不许给一个没有出处的数字**）。
- **FR-1.3** `POST /api/tasks` 的响应**必须带 `estimate` 字段**（内容同 FR-1.1）。
  - **验收**：`smoke_task_estimate.py` —— 提交任务，响应含 `estimate`；再 `GET /api/tasks/{id}`，任务记录里也存了 `estimate`（**存下来，不只返回一次**）。
- **FR-1.4** 估算**不得触发额度闸门、不得启动任务、不得改变队列长度**。
  - **验收**：`smoke_task_estimate.py` —— 调用前后 `GET /api/health` 的 `counts.queued` 与 `metrics.queue_length` 不变。
- **FR-1.5** **样本不足时必须说破**：历史样本数不足时，返回 `confidence: "low"` 且 `basis` 里写明「样本不足（n/最低门槛）」，**不得**返回看似精确的数字。
  - **验收**：`smoke_task_estimate.py` —— 在一个全新工作区里估算，断言 `confidence == "low"` 且 `basis` 含「样本不足」。
- **FR-1.6** 估算**不花 provider 的 token**（这是「省 token」功能自相矛盾的风险点）。
  - **验收**：`smoke_task_estimate.py` —— 用一个会记录请求次数的 mock provider，断言估算前后该 mock 的请求数**不变**。
  - ⚠️ 若 Q1 选「用模型预估」，本条由用户明确豁免，且必须在 `basis` 里写明「此估计由一次模型调用产生」。

### FR-2 批准后启动

- **FR-2.1** 新增任务状态 `pending_approval`（待批准），与现有 `queued`/`running`/`waiting_confirmation`/`done`/`failed`/`cancelled` 并列（`sched/task_server.py:136-142`）。
  - **验收**：`tests/smoke_task_approval.py` —— 提交带 `require_approval: true` 的任务，断言 `status == "pending_approval"` 且 `GET /api/health` 的 `counts` 里出现 `pending_approval` 键。
- **FR-2.2** 处于 `pending_approval` 的任务**不被调度器取走**。
  - **验收**：`smoke_task_approval.py` —— 任务处于 `pending_approval` 超过一个调度周期（`--interval`）后仍是 `pending_approval`，agent 侧**没有**收到 `/api/chat` 请求。
- **FR-2.3** 批准与驳回：`POST /api/tasks/{id}/approve`、`POST /api/tasks/{id}/reject`。
  - 批准 → 任务进入 `queued`（走原有排队与额度闸门，**不是**直接开跑）。
  - 驳回 → 任务进入 `cancelled`，`error` 写明驳回原因。
  - **验收**：`smoke_task_approval.py` —— approve 后断言 `status == "queued"` 且 `queue_position ≥ 1`；reject 后断言 `status == "cancelled"`。
- **FR-2.4** 批准时**可下调预算**：`POST /api/tasks/{id}/approve` 的 body 可带 `limits`，覆盖任务原预算（**只允许收紧，不允许放宽**——沿用「请求只能收紧」既有规则）。
  - **验收**：`smoke_task_approval.py` —— 带 `limits: {max_total_tokens: 20000}` 批准，断言任务记录的 `limits.max_total_tokens == 20000`；带一个**大于**原值的 `max_total_tokens` → 400，且原值不被改大。
- **FR-2.5** 批准/驳回**必须留痕**：写进审计日志 `GET /api/audit`，含 task_id、动作、**当时的 estimate**、批准人身份、调整后的 limits。
  - **验收**：`smoke_task_approval.py` —— approve 后 `GET /api/audit` 能查到一条含 estimate 与新 limits 的记录。
- **FR-2.6** 审批是**幂等**的：重复 approve 已批准的任务不报错也不重复入队。
  - **验收**：`smoke_task_approval.py` —— 连续 approve 两次，两次都 200，且 `counts.queued` 只 +1。
- **FR-2.7** 批准前的任务在队列网页上**可见且可批准**（有一个批准/驳回按钮）。
  - **验收**：`tests/ui_task_usage.mjs` —— 浏览器里提交一个 `require_approval` 任务，页面上出现该任务与批准按钮，点击后状态变 `queued`。

### FR-3 用量看板（随时看表）

- **FR-3.1** 队列网页的**每个任务卡**显示：该任务已用 `prompt / completion / cached / total` tokens、耗时、迭代轮数；并标出**是否撞预算**及撞的是哪条。
  - **验收**：`tests/ui_task_usage.mjs` —— 完成一个任务后，任务卡上出现 total tokens 数字与耗时；撞预算的任务显示「预算到点：max_total_tokens」。
- **FR-3.2** **运行中**的任务显示**到目前为止**的累计用量（不是 0，也不是结束后才有）。
  - **验收**：`tests/ui_task_usage.mjs` —— 任务 running 期间，页面上的 tokens 数字 ≥ 0 且**在增长**（至少两次采样不同）。
  - 实现前提：队列补 `iteration_end` 分支（事件已在流里，见 §1.3）。
- **FR-3.3** 队列网页顶部加**合计**：今日累计 tokens、当前运行中的任务数、平均每任务耗时。
  - **验收**：`tests/ui_task_usage.mjs` —— 页面上能看到「今日 tokens」这一项，且完成一个任务后该数字**增加**。
- **FR-3.4** `GET /api/health` 的 `metrics` 增加 token 口径：今日 tokens 合计、平均每任务 tokens、平均每任务耗时（耗时的平均值已有，保留）。
  - **验收**：`smoke_task_approval.py`（或新用例）—— 完成一个 mock 任务后，`GET /api/health` 的 `metrics` 含新增的 token 键且数值 > 0。
- **FR-3.5** provider **没有回 usage** 时，界面上的数字要**标明是估算**（用 `≈` 前缀或类似标记），不把估算当事实。
  - **验收**：`tests/ui_task_usage.mjs` —— 用一个不回 usage 的 mock provider，页面上 token 数字带估算标记。
- **FR-3.6** 看板数据可**导出**（机器可读）。
  - **验收**：`smoke_task_approval.py` —— 导出结果能被解析，且行数与任务数对得上。
- **FR-3.7** 聚合维度按 Q4 定（候选：按天 / 按 provider / 按模型 / 按项目）。无论选哪个，**必须至少有一个按时间的维度**（否则「今天烧了多少」无法回答）。
  - **验收**：导出结果里含选定维度的分组列。

### FR-4 减少废话：大段思考可见

- **FR-4.1** 任务卡显示**思考 vs 正文的用量占比**（思考字数 / 正文字数，或 reasoning token / completion token —— 取 Q6 定下的口径）。
  - **验收**：`tests/ui_task_usage.mjs` —— 任务卡上出现「思考 N / 正文 M」这类对照。
- **FR-4.2** 队列侧支持**给所有任务设默认思考强度**（今天只能逐任务设 `model_params.reasoning_effort`）。
  - **验收**：`smoke_task_approval.py` —— 配置默认值后提交一个未显式指定 `reasoning_effort` 的任务，断言 agent 收到的请求带上了该默认值。
- **FR-4.3** 队列网页的模型参数表单**保持**现有 `reasoning_effort` 下拉（已存在，本次不得回退）。

### FR-5 与既有机制的关系（防回归）

- **FR-5.1** `waiting_confirmation`（模型反问）等既有机制**行为不变**。
  - **验收**：既有 `tests/smoke_queue_spec.py`、`tests/smoke_task_server.py` 保持全绿。
- **FR-5.2** 额度闸门仍然生效：批准后的任务仍要过额度检查。
  - **验收**：`smoke_task_approval.py` —— 额度不足时批准了也不会开工。
- **FR-5.3** 新增状态**不破坏** `counts()`、`/api/health`、watchdog、router 与 bot 的展示。
  - **验收**：既有 watchdog / router / bot 相关用例保持绿；`GET /api/health` 的 `counts` 仍是合法的 JSON 对象。

---

## 6. 非功能需求

| 项 | 要求 |
| --- | --- |
| **不改 C++** | 全部功能在 `sched/`（Python 队列）内实现；`src/` 与 `web/` **一行不改**。注意：`sched/task_ui.html` 是队列**从磁盘读**的，改它不需要重建二进制（与 `web/` 的规则不同） |
| **估算开销** | 单次估算 < 100 ms（本地统计，不发网络请求） |
| **不额外花钱** | 估算本身不消耗 provider 额度（FR-1.6） |
| **数据留存** | 估算值随任务记录存盘，遵守现有 `--retention-days` 清理策略 |
| **权限** | 估算沿用队列现有鉴权（项目钥匙只看得见自己项目）；**批准动作**的权限见 Q3 |
| **向后兼容** | 不传 `require_approval` 的任务行为**完全不变**（不进 `pending_approval`）；`POST /api/tasks` 只多一个响应字段 |
| **可观测** | 估算/批准/驳回都进事件流与审计 |
| **文档** | 按仓库约定：接口改动 → `docs/api.md`；新增测试 → `docs/testing.md`；界面改动 → `docs/using.md`；本文件 → `docs/tasks.md` 加指针 |
| **已知红基线** | 不得让既有红项变多：`smoke_bus_*`、`smoke_router.py`、`smoke_queue_policy.py`、`smoke_task_queue_perf.py`、`smoke_wechat_*`（基线见 `tea_a2_agent.md`） |

---

## 7. 风险

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| **估计不准，人被误导** | 批准了一个远超实际的任务，或低估了 | `basis`/`confidence`/`sample_size` 必填（FR-1.2）；低置信度显式标注（FR-1.5） |
| **批准闸门把队列堵死** | 任务都卡在 `pending_approval`，无人批准 | 见 Q2 的触发条件设计；加 `--approval-timeout` |
| **历史数据里混着不同 provider/model 的任务** | 估算偏差大 | 统计必须**按 provider+model 分组**，跨组不得混算 |
| **`iteration_end` 事件量大** | 队列写盘变频繁 | 只在 `running` 期间累计，不逐帧落盘（累积值随任务心跳写，或结束时一次落盘） |
| **provider 不回 usage** | 看板数字全是估算 | `≈` 标记（FR-3.5），与 agent 网页现有约定一致 |
| **新状态漏改一处就出 bug** | `counts()`/watchdog/bot 漏掉 `pending_approval` | §7 FR-5.3 列为回归项；新状态**只加不改**，既有分支不受影响 |
| **网页改动漏重构建** | UI 测试全红 | 本次改的是 `sched/task_ui.html`（磁盘读，**无需**重建）；若误改 `web/` 则必须重建二进制 |

---

## 8. 待确认项（**答复前不进入实现**）

> 这些是业务决定，不该由我替用户拿主意。Q1/Q2/Q3 影响架构，Q4~Q6 影响口径。

### Q1 估算方法怎么来？（影响最大）

- **A. 本地统计**（推荐）：按 `provider + model` 分组，用历史已完成任务的 tokens 与耗时中位数/分位数外推。**不花钱、毫秒级**，但冷启动没样本。
- **B. 模型预估**：调 `POST /api/llm/chat` 让模型估。**要花 token**（与本需求目标相悖）、慢、还不准。
- **C. 混合**：先本地统计，样本不足时才问模型；或样本不足时**直接说「估不出来」**。

**附带要定**：冷启动（无历史）时怎么办 —— 返回低置信度区间？返回「估不出来」？还是先跑一次小任务建立基线？

### Q2 谁需要批准？批准粒度？

- **逐个批准**（每个 `require_approval` 任务都要人点头）？
- 还是**按阈值触发**（例如「估计 tokens > 50k 或预计 > 10 分钟」才要批准，其余直接跑）？
- 还是**只对某类任务**（如 `mode: "rw"` 会写文件的）要求批准？
- **超时怎么办**：等太久没人批准 —— 自动放行，还是自动驳回？（需配套 `--approval-timeout`）

### Q3 谁能批准？通过什么通道？

- 只有**本机操作者**（无钥匙的调用者，网页即它）？
- 还是**项目钥匙持有者**也能批自己项目的任务？
- 通道：**队列网页**就够，还是**微信 / Telegram** 也要能批（那两个 bot 现在只能提交与查询）？

### Q4 看板长什么样？

- 位置：嵌在现有队列页顶部 + 任务卡，还是**独立一页**？
- 聚合维度：**按天 / 按 provider / 按模型 / 按项目**，选哪些？（至少要有一个按时间的）
- 导出格式：CSV / JSON / 都要？
- 保留多久：跟随 `--retention-days`，还是用量另有一份长期台账？

### Q5 要不要金额？

provider.yaml **没有单价字段**，所以「花了多少钱」目前**算不出来**。
- 只要 tokens（推荐，不扩配置面）？
- 还是要金额 —— 若要，单价从哪来（provider.yaml 加 `price` 段？外部价格表？硬编码？）

### Q6 「减少废话」到底指哪个？

- **思考 token 太多**（模型在大段 `reasoning_content` 里绕圈）？
- **最终回答太长**（正文啰嗦）？
- 还是**两者都要**？
- 口径用**字数**（trajectory 已有 `reasoning_chars`/`content_chars`）还是 **token**（provider 的 usage 不区分 reasoning 与正文，只有 `completion_tokens` 合计 —— 用 token 口径需要本地估算）？

---

## 9. 建议的实施顺序（待 Q1~Q3 答复后细化）

1. **FR-3 用量看板**（不依赖任何待确认项，纯接线：数据已在记录里）
2. **FR-4 思考可见** + 队列默认思考强度（Q6 只影响口径展示）
3. **FR-1 事前估算**（依赖 Q1、Q4）
4. **FR-2 批准闸门**（依赖 Q2、Q3；工作量最大）

---

## 10. 相关文件

| 文件 | 关系 |
| --- | --- |
| `sched/task_server.py` | 主要改动面（估算、审批状态、usage 累计、指标） |
| `sched/task_ui.html` | 看板与批准按钮（磁盘读，改它不需重建二进制） |
| `docs/tasks.md` | 队列的策略文档（本需求的落地要在这里加一节） |
| `docs/api.md` | 新接口（`/api/tasks/estimate`、`/approve`、`/reject`）要登记 |
| `docs/using.md` | 界面改动要登记 |
| `docs/pending_task.md` | 既有需求对照表，本需求**不在**其中，属新增 |
| `tea_a2_agent.md` | 「审批闸门不在本仓库」——指的是**工具级**审批，与本需求的**任务级**审批闸门不是一回事 |

← 回到 [README](../README.md) · 队列策略见 [任务队列](tasks.md)
