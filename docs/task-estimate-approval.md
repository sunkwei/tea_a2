# 需求说明：「预算」角色 —— 估预算、批预算、再开工

日期：2026-12-06　状态：**待确认**（Q7~Q9 未答复前不进入实现）
作者：需求分析（只出需求说明，不含架构与实现方案）
上一版：2026-12-06 初稿（问的是「要不要加估算/审批/看板」）—— 本版按用户答复重写，范围大幅收窄。

---

## 0. 一句话

在 tea_a2 的**工作区角色**里加一个「预算」角色：**选了这个角色时，队列里的每个任务在开工前先算出它大概要烧多少 tokens（含思考）、跑多久，把这份预算摆给操作者，操作者点「确认」或「否决」，确认了才开工。**

本版相对初稿的三处收窄：
- **不做看板**（用户 Q4）——只在任务卡上列预算，没有汇总页、没有导出、没有每日合计。
- **不做金额**（用户 Q5）——所有模型视作同价，一律用 tokens 说话。
- **不只做通用估算接口**（用户 Q2）——估算与审批**只在「预算」角色下**才发生，其它角色一切照旧。

---

## 1. 已确认的六条决定

| # | 决定 | 出处 |
| --- | --- | --- |
| Q1 | 估算用**本地统计**：按 provider + model 分组，取历史已完成任务的中位数 | 用户答复 |
| Q2 | 建一个**新角色「预算」**；**只有该角色下**才走预算评估；估算完成后等用户「确认」或「否决」 | 用户答复 |
| Q3 | 审批**只有当前用户（本机操作者）**能做；**不考虑微信 / Telegram** | 用户答复 |
| Q4 | **不需要看板**；只需要在「预算」角色下启用，把评估的预算列出来，等用户确认 | 用户答复 |
| Q5 | **假设所有模型等价格** → 只用 tokens 表达预算，不折算金额 | 用户答复 |
| Q6 | 「减少废话」指的是**思考 token 太长** → 重点是**压思考**、并让思考的用量可见 | 用户答复 |

---

## 2. 现状盘点（哪些已有、哪些是真空缺）

### 2.1 已有，直接复用

| 能力 | 位置 | 说明 |
| --- | --- | --- |
| **角色机制** | `src/role.h:31` `struct Role` | 工作区角色：id / 显示名 / 人设 / 规矩 / 工具表 / 命令围栏 / 模型 / **`limits`（预算）** / 只读标志 |
| 角色文件与内置角色 | `src/workspace.cpp:541` `load_roles` | 工作区 `roles/*.yaml` + 程序内置模板（`src/role_builtin.cpp:323`，analysis/design/dev/test/ops）；**同名的工作区文件覆盖内置模板** |
| **角色的 `limits` 会收紧回合预算** | `src/server.cpp:3129` | `budget = role->limits.tightened_by(budget)` —— 角色自带预算这机制**已经能用** |
| 工作区「当前角色」指针 | `src/workspace.cpp:565` / `:589` | 存在 `settings.yaml` 的 `role:`；`set_current_role` 要求角色存在（工作区文件或内置模板都行） |
| **指针每次现读** | `src/server.cpp:2436` `role_for_turn` | 请求指定角色就用指定的，没指定就用工作区当前角色；切换**对下一轮生效** |
| 角色读写接口 | `GET/PUT /api/workspaces/{id}/roles[/{name}]`、`POST .../role` | `roles_info`（`src/server.cpp:2457`）返回 `roles[]` 与 **`current_id`** |
| **队列已经能读写角色** | `sched/a2_ext_py/client.py:440/444` | `roles()` / `put_role()`；队列早就在用这套装「只读」角色（`sched/task_server.py:1738` `_ensure_readonly_role`） |
| 队列能指定角色跑一轮 | `sched/task_server.py:2873` | 提交时 `role=role or None`（今天只给只读任务用） |
| 任务预算与额度闸门 | `sched/task_server.py:553`、`:1597` | `limits` 四项（迭代/工具/墙钟/token）；额度换算成 `max_total_tokens`；请求只能收紧 |
| **每个任务已经记了 usage** | `sched/task_server.py:3032` | `usage`（prompt/completion/cached/total）+ `budget_used` + `stop_reason` + `iterations` |
| 每轮迭代都有用量 | `src/agent.cpp:2045` | `iteration_end` 带 `usage` + `metrics`；`done` 带整轮累计（`src/agent.cpp:2616`） |
| 「等用户回答」的现成机制 | `sched/task_server.py:3156` | `waiting_confirmation` + `interaction{interaction_id, question, created_at, expires_at}` + `--interaction-timeout` + `POST /api/tasks/{id}/confirm` |
| **只有本机操作者能写事件** | `sched/task_server.py:4698` | 带项目钥匙一律 403 —— 审批权限照抄这个先例 |
| 审计日志 | `sched/task_server.py:1104` | `audit(action, task_id, detail, actor)` |
| 队列网页 | `sched/task_ui.html` | 任务卡 + 5 秒轮询 + SSE 刷新；已有「开始 / 取消 / 回答…」按钮（`:418` `act()`） |

### 2.2 真空缺

| 缺口 | 证据 |
| --- | --- |
| **没有任何事前估算** | 全仓库无「估这个任务要多少 token / 多久」的接口；`estimated_tokens` 只用于系统提示词预览（`src/server.cpp:2421,5726`） |
| **没有「预算」角色** | 内置角色只有 analysis/design/dev/test/ops（`src/role_builtin.cpp:323`） |
| **没有任务级的批准闸门** | 队列的 `waiting_confirmation` 是**模型中途反问等人回答**（`needs_confirmation` 来自 `toolkit_task` 上报），不是「开工前要人点头」 |
| **队列网页不显示任何用量** | `grep -c usage sched/task_ui.html` = **0**。数据在记录里，界面一个字没有 |
| **队列不读工作区的当前角色** | `sched/task_server.py` 里没有 `current_id` 的使用；角色只被用在「只读」那一处 |
| **provider 的 usage 不分思考与正文** | `ChatUsage` 只有 prompt/completion/cached/total（`src/llm.h:20`），`to_json()` 也只吐这四个（`src/llm.cpp:725`） |

### 2.3 由此得出的可行性判断

- **闸门放队列侧**（不是 agent 侧）：估算要读**队列自己的**历史任务记录，批准要进**队列自己的**状态机、网页和审计。角色只是「开关」——队列问 agent「这个工作区现在是什么角色」，是「预算」就走评估流程。
- **评估与审批可以完全在 Python 侧完成**，不改 C++（前提是 Q9 选队列侧换算）。
- **角色不用做成 C++ 内置模板**：队列已经会往工作区装角色（只读角色先例），`PUT /api/workspaces/{id}/roles/{name}` 会先解析再落盘。工作区文件与内置模板同名时**工作区的赢**（`src/workspace.cpp:547`），所以队列装一个 `budget.yaml` 就行，UI 里照样能看见、能切。
- **压思考有现成旋钮**：`reasoning_effort`（`src/config.cpp:24`，auto/none/off/minimal/low/medium/high/xhigh/max）能按模型配（provider.yaml）也能按任务配（`model_params`）。**思考 token 是 completion token 的一部分**，所以给这一轮设 `max_total_tokens` 就能给思考封顶。
- **测「思考 token」有个坑**：provider 多数不单独报思考 token，轨迹里只有**字数**（`src/trajectory.cpp:465` `reasoning_chars`）。换算成 token 要用启发式（`src/agent.cpp:302`：ASCII 3 字符/token、中文 1 字/token），**必然是估算**。→ 见 Q9。

---

## 3. 目标

1. 在**「预算」角色**下，任务开工前拿到一份**有出处**的预算估计（tokens / 耗时 / 其中思考占多少）。
2. 这份预算**摆给操作者**，由**本机操作者**点「确认」或「否决」；确认之前**不烧任何 token**。
3. 确认后任务按**被批准的预算**执行：超了就撞预算停下（既有语义），不静默超支。
4. 任务跑完后，实际用量与预算**并排可比**（任务卡上），让下一次估计更准。
5. **思考 token 变短**：预算角色下默认给这一轮压一个思考强度，且思考的用量看得见。

## 4. 非目标（这次明确不做）

- **不做看板 / 汇总 / 导出 / 每日合计**（用户 Q4）。只有任务卡上一行预算。
- **不做金额**（用户 Q5）。所有模型视作同价。
- **不做通用估算接口**（`/api/tasks/estimate` 之类）——评估只发生在「预算」角色下、只对队列任务发生。
- **不做其它角色下的任何预算行为**。切到别的角色 = 一切照旧（零回归）。
- **不改 `waiting_confirmation`**（模型中途反问）——它与本需求并存，各走各的。
- **不自动掐断「思考过多」**：思考由预算上限与思考强度约束，不另设「思考比例」硬阈值。
- **不做跨机器/跨队列的全局用量中心**。
- **不改单次聊天（非队列）的行为**。

---

## 5. 「预算」角色

### 5.1 它是什么

一个**工作区角色**，id `budget`，显示名「预算」。切到它，就是给这个工作区打开「先估后批」的模式。

**硬约束（已核实，实现时别踩）**：
- **角色 id 只能是字母/数字/`-`/`_`/`.`**（`src/role.cpp:95` `valid_role_id`）——**中文不能当 id**。「预算」是**显示名**（YAML 的 `name:` 字段，`src/role.cpp:129`），id 用 `budget`。
- 角色文件放 `<工作区>/.tea_agent_run/roles/budget.yaml`，队列用 `PUT /api/workspaces/{id}/roles/budget` 写（先解析再落盘，写坏了当场 400）。
- 角色自带 `limits` → 会被 agent 用来**收紧**回合预算（`src/server.cpp:3129`）。这是「预算」角色能当**硬天花板**的现成机制。

### 5.2 建议的角色内容（文案属**假设**，可改）

```yaml
name: 预算
description: 先估预算、等批准，再动手的阶段。
system_prompt: |
  你是这个工作区的执行者。任务目标以任务提示为准，不要自行扩大范围。
  控制思考长度：能直接答的不推演，确需推理时简明给结论。
  输出简洁：先给结论，再给要点，不铺陈。
checklist: |
  - 开工前先给出预算（tokens / 耗时 / 思考占比），等批准
  - 思考尽量短，答案不要重复
limits:
  max_total_tokens: 0     # 0 = 不额外设天花板；由「批准」时写入的预算把关
```

> **假设 A1**：`system_prompt` 的这段文案是我的建议，它决定任务在该角色下**怎么想、怎么写**。
> 写成别的（如「该角色下只做只读分析」）是允许的，但请注意它会替换工作区人设。
> **假设 A2**：`limits.max_total_tokens` 默认为 0（不设）。操作者可以直接改这个文件，给这个角色加一道与审批无关的硬天花板。

### 5.3 谁来装、怎么切

- **队列装**：队列启动时、以及后来出现的新工作区，为它装一次 `budget.yaml`（幂等；已有就只校验不覆盖，像 `_ensure_readonly_role` 那样）。
  → 操作者在设置页的角色列表里立刻能看见「预算」并切过去（工作区文件会出现在 `roles[]` 里，`src/server.cpp:2457`）。
- **切换接口已有**：`POST /api/workspaces/{id}/role`（`src/server.cpp:7004`），网页设置页也能切。
- **角色切换对已排队的任务**（见 §7 的 A3）：**评估与审批发生在提交那一刻**（§6 FR-2），提交时角色是「预算」才评估；提交之后即使切走，这一轮**仍按被批准的角色跑**（FR-3 的钉住）。

---

## 6. 用户故事

**US-1（操作者）**：我在设置页把工作区切到「预算」角色，然后提交一个「把这个仓库整理成文档」的任务。队列不直接开跑，而是回我一份预算：「预计 12 分钟、约 80k tokens（其中思考约 30k），依据是本工作区 deepseek 最近 5 个同类任务的中位数」，然后等我点确认。

**US-2（审批人）**：预算摆在我面前，我点「确认」它就开工；我也可以点「否决」，它就不跑。我还能在确认时把预算**调小**（比如只批 20k tokens）——省下来的就是省下来的。

**US-3（盯着看的人）**：任务跑完后，同一张任务卡上写着「实际 74k tokens（思考 26k）· 9 分 12 秒」，旁边就是当初批的预算。我一眼看出这次估得准不准。

**US-4（被思考淹了的人）**：在「预算」角色下，模型默认被压了一个较低的思考强度，思考长度不再离谱；真遇到难题，它的思考量也**有上限**（预算封顶），不会一路烧下去。

---

## 7. 功能需求与验收标准

> 每条写明「输入 → 动作 → 期望结果」，并指明在哪验。
> 队列侧测试用 `tests/smoke_*.py`（真队列 + 假 agent），浏览器侧用 `tests/ui_*.mjs`。
> 新增测试文件：`tests/smoke_task_budget_role.py`、`tests/ui_task_budget_role.mjs`。

### FR-1 「预算」角色就位

- **FR-1.1** 队列为它管理的工作区**装上** `budget` 角色（幂等）。
  - **验收**：`smoke_task_budget_role.py` —— 队列起来后，`GET <agent>/api/workspaces/{id}/roles` 的 `roles[]` 里有一个 `id == "budget"`、显示名为「预算」的角色；再起一个队列，角色**不被覆盖**（操作者改过的文件仍在）。
- **FR-1.2** 角色**能被切过去**，切了之后 agent 认这个角色。
  - **验收**：`smoke_task_budget_role.py` —— `POST <agent>/api/workspaces/{id>/role {"role":"budget"}` 返回 200；随后 `GET .../roles` 的 `current_id == "budget"`。
- **FR-1.3** 角色 id 不合法时**当场报错**，不落盘。
  - **验收**：往队列装一个 id 含中文的角色 → 队列侧记下失败原因，agent 侧 `roles[].errors[]` 里有对应条目，**没有**半截文件。
- **FR-1.4** **角色 id 必须是 `budget`**（显示名才是「预算」）——这是硬约束，实现时用 id 判断「是不是预算角色」，不用显示名。

### FR-2 角色触发评估（提交时）

- **FR-2.1** 提交任务时，队列查该工作区的**当前角色**；是 `budget` 才评估，其它角色**完全不评估、不拦**。
  - **验收**：`smoke_task_budget_role.py` —— 工作区角色为 `analysis` 时提交任务，任务**直接进 `queued`**，agent 侧**没有**收到 `/api/chat`，响应里**没有** `estimate` 字段。
- **FR-2.2** 评估**必须给出出处**：`basis`（一句人话）、`sample_size`（样本数）、`confidence`（`high`/`medium`/`low`）、`method`（`local_median`）。
  - **验收**：`smoke_task_budget_role.py` —— 估算结果里这四个字段齐全；`basis` 为空或 `confidence` 不在枚举内 → 提交返回 400（**不给没有出处的数字**）。
- **FR-2.3** 评估结果**落进任务记录**（不是只回一次）。
  - **验收**：`smoke_task_budget_role.py` —— 提交响应里有 `estimate`；再 `GET /api/tasks/{id}`，任务记录里也有同一份 `estimate`。
- **FR-2.4** 估算**不花 provider 的 token**、不调模型。
  - **验收**：`smoke_task_budget_role.py` —— 用会记录请求次数的 mock provider，评估前后该 mock 的请求数**不变**。
- **FR-2.5** 评估**不创建第二个任务**、不改变队列长度。
  - **验收**：`smoke_task_budget_role.py` —— 评估前后 `GET /api/health` 的 `counts.queued` 不变（任务仍在，只是等着）。
- **FR-2.6** **「等批准」不占执行槽**：待批准的任务不阻塞同工作区的其它任务。
  - **验收**：`smoke_task_budget_role.py` —— 一个任务在待批准状态时，同工作区另一个**非预算角色**提交的任务能正常跑起来（agent 侧收到 `/api/chat`）。

### FR-3 批准 / 否决

- **FR-3.1** 任务提交后进入**待批准**状态（`pending_approval`），**不自动开工**。
  - **验收**：`smoke_task_budget_role.py` —— 提交后任务 `status == "pending_approval"`；`GET /api/health` 的 `counts` 里有 `pending_approval` 键。
- **FR-3.2** 待批准期间 agent **一次都没被叫起来**。
  - **验收**：`smoke_task_budget_role.py` —— 任务停在待批准超过一个调度周期（`--interval`），mock provider 的请求数**仍为 0**。
- **FR-3.3** 两个动作：`POST /api/tasks/{id}/approve`、`POST /api/tasks/{id}/reject`。
  - 确认 → 任务进 `queued`（走原有排队与额度闸门，**不是**直接开跑）。
  - 否决 → 任务**不进队列**，按 Q8 的结论落终态。
  - **验收**：`smoke_task_budget_role.py` —— approve 后 `status == "queued"` 且 `queue_position >= 1`；reject 后任务**不在** `counts.queued` 里。
- **FR-3.4** **只有本机操作者能批**：带项目钥匙的调用 → **403**。
  - **验收**：`smoke_task_budget_role.py` —— 带 `Authorization: Bearer <项目钥匙>` 调 approve/reject → 403，且任务**仍待批准**（没被批掉）。
- **FR-3.5** 确认时可**调小预算**，且**只能调小**（不许超过评估值，也不许超过机器天花板）。
  - **验收**：`smoke_task_budget_role.py` —— 带 `limits: {max_total_tokens: 20000}` 确认 → 任务记录的 `limits.max_total_tokens == 20000`；带一个**大于**评估值的值 → 400，原值不变。
- **FR-3.6** 批准/否决**留痕**：审计日志 `GET /api/audit` 里有该动作、当时的 `estimate`、调整后的 limits、操作者身份。
  - **验收**：`smoke_task_budget_role.py` —— approve 后 `/api/audit` 能查到含 `estimate` 与新 limits 的一条记录。
- **FR-3.7** **幂等**：重复 approve 不报错、不重复入队。
  - **验收**：`smoke_task_budget_role.py` —— 连 approve 两次都 200，且 `counts.queued` 只 +1。
- **FR-3.8** 批准后，这一轮**按被批准的预算上限跑**，超了撞预算停下（既有语义 `stop_reason: "budget"`，任务**不算失败**）。
  - **验收**：`smoke_task_budget_role.py` —— 批 1000 tokens，让 mock 至少写 2000 → 任务 `stop_reason == "budget"` 且 `status == "done"`（不是 failed）。
- **FR-3.9** 批准后这一轮**钉住在「预算」角色**上跑（与被批准的角色一致）。
  - **验收**：`smoke_task_budget_role.py` —— 批准后 agent 收到的 `/api/chat` 请求里 `role == "budget"`。
- **FR-3.10** 事件流发得出：待批准、批准、否决各有事件。
  - **验收**：`smoke_task_budget_role.py` —— 订阅 `GET /api/events` 能收到 `task_pending_approval`、`task_approved`、`task_rejected`。

### FR-4 预算列出来 + 实际用量对照（**不是看板**）

- **FR-4.1** 队列网页的任务卡上列出**预算**：预计 tokens（含思考 tokens）、预计耗时、出处、置信度。
  - **验收**：`ui_task_budget_role.mjs` —— 切到「预算」角色提交一个任务，页面上出现预算数字与「依据…」字样。
- **FR-4.2** 同一张卡上，待批准任务有**「确认」/「否决」两个按钮**；点确认任务转 `queued`，点否决任务消失。
  - **验收**：`ui_task_budget_role.mjs` —— 点「确认」后状态变「排队中」；再测一条点「否决」，任务不再出现在待批准里。
- **FR-4.3** 任务**跑完后**，同一张卡上显示**实际用量**：prompt/completion/cached/total tokens、**思考 tokens**、耗时。
  - **验收**：`ui_task_budget_role.mjs` —— 完成一个 mock 任务后，卡上有实际 tokens 与耗时数字。
- **FR-4.4** 实际用量与预算**并排可比**（不另开汇总页）。
  - **验收**：`ui_task_budget_role.mjs` —— 卡上同时能看到「预算 80k」与「实际 74k」。
- **FR-4.5** **provider 没报 usage** 时，数字带**估算标记**（`≈`），不把估算当事实。
  - **验收**：`ui_task_budget_role.mjs` —— 用不回 usage 的 mock provider，卡上数字带 `≈`。
- **FR-4.6** **没有**任何汇总页 / 导出 / 每日合计入口。
  - **验收**：`ui_task_budget_role.mjs` —— 页面上不存在这样的入口（本条是**防跑偏**的回归项）。

### FR-5 思考 token：可见 + 压住

- **FR-5.1** 预算里**单独列出思考 tokens**（估算值），与正文 tokens 分开。
  - **验收**：`smoke_task_budget_role.py` —— `estimate` 里思考部分与正文部分**分字段**。
- **FR-5.2** 预算角色下，队列给这一轮**带上思考强度**（`model_params.reasoning_effort`，默认 `low`，可配）。
  - **验收**：`smoke_task_budget_role.py` —— agent 收到的 `/api/chat` 请求里 `model_params.reasoning_effort == "low"`；非预算角色提交的任务**不带**这个字段。
- **FR-5.3** 思考**有上限**：批准后的 `max_total_tokens` 同时给思考封了顶（思考计入 completion token）。
  - **验收**：`smoke_task_budget_role.py` —— 批 1000 tokens 且模型输出超量 → `stop_reason == "budget"`。
- **FR-5.4** 任务跑完后，**思考 tokens** 与正文 tokens 分开显示（口径见 Q9）。

### FR-6 回归约束

- **FR-6.1** **非预算角色的一切行为不变**：不评估、不拦、不带额外字段、不改 `reasoning_effort`。
  - **验收**：`smoke_task_budget_role.py` 全部用例 + 既有 `tests/smoke_task_server.py`、`tests/smoke_queue_spec.py`、`tests/smoke_task_budget.py` **保持全绿**。
- **FR-6.2** `waiting_confirmation`（模型中途反问）行为不变。
  - **验收**：既有 `tests/smoke_queue_spec.py` 保持绿。
- **FR-6.3** 额度闸门仍然生效：批准后的任务仍要过额度检查；额度不足时批准了也不开工。
  - **验收**：`smoke_task_budget_role.py` —— 额度不足时 approve 后任务**仍不进 `running`**。
- **FR-6.4** 新状态**只加不改**：`counts()`、`/api/health`、watchdog、router、聊天前端都不受影响。
  - **验收**：`GET /api/health` 的 `counts` 仍是合法 JSON 且**多了** `pending_approval` 键；既有 watchdog / router 用例保持绿。

---

## 8. 非功能需求

| 项 | 要求 |
| --- | --- |
| **不改 C++** | 全部功能在 `sched/`（Python 队列）内实现。`sched/task_ui.html` 由队列**从磁盘读**，改它**不需**重建二进制（与 `web/` 的规则不同） |
| **评估开销** | 单次评估 < 100 ms：纯本地统计，**不发网络请求**（除读一次工作区当前角色） |
| **评估不花钱** | 不调模型、不消耗 provider 额度（FR-2.4） |
| **不占执行槽** | 待批准任务不阻塞同工作区其它任务（FR-2.6） |
| **持久化** | 待批准的任务**重启后仍在等**（记录落盘，`Store._write` 原子写） |
| **权限** | 评估随队列现有鉴权；**批准/否决仅本机操作者**（带项目钥匙 → 403，照抄 `sched/task_server.py:4698` 的先例） |
| **向后兼容** | 不切到「预算」角色的工作区，行为**逐字节不变**（提交响应只多一个可选字段 `estimate`） |
| **可观测** | 评估/批准/否决进事件流与审计；任务卡上可见 |
| **文档** | 接口改动 → `docs/api.md`；新增测试 → `docs/testing.md`；界面改动 → `docs/using.md`；本文件 → `docs/tasks.md` 加指针 |
| **已知红基线** | 不得让既有红项变多：`smoke_bus_*`、`smoke_router.py`、`smoke_queue_policy.py`、`smoke_task_queue_perf.py`、`smoke_wechat_*`、`smoke_port_guard.py` 等（见 `tea_a2_agent.md`） |

---

## 9. 风险

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| **历史样本不足 → 估计偏差大** | 批了一个远超实际（或远低于实际）的预算 | `basis`/`sample_size`/`confidence` 必填（FR-2.2）；低置信度显式标注；冷启动按 Q7 处理 |
| **provider 不报 usage** | 预算与实际全是本地估算 | 数字一律带 `≈`（FR-4.5），沿用 agent 网页既有约定 |
| **思考 token 换算不准** | 「压思考」的效果被高估 | 换算口径写进文档并加测试（见 Q9）；预算角色额外压 `reasoning_effort`（FR-5.2），不只靠估算 |
| **角色人设替换工作区人设** | 任务在该角色下说话风格变了 | 文案属假设 A1，可改；`limits` 与人设是分开的字段，改人设不动预算 |
| **`reasoning_effort` 在某些网关被拒** | 任务起不来 | 该字段是**显式值**（`src/llm.h:113` 注释：即使模型不声明 `supports_reasoning` 也会发）——**可能**被网关 400；配置项可关掉这一项 |
| **新状态漏改一处就出 bug** | `counts()`/watchdog/bot 漏掉 `pending_approval` | FR-6.4 列为回归项；新状态**只加不改** |
| **评估与审批把队列堵死** | 任务都卡在待批准 | 待批准**不占执行槽**（FR-2.6）；Q7 决定冷启动怎么办 |

---

## 10. 待确认项（**答复前不进入实现**）

### Q7 冷启动：没有历史样本时怎么办？

新工作区、或换了模型，`sample_size == 0`，**估不出来**。三种做法：

- **(a) 承认估不出来，照样开工**（只把「无可估」摆出来让人知道）。省事，但省不掉第一次的超支。
- **(b) 估不出来就不许开工**，必须操作者**手工给一个预算**（或先跑一个「建立基线」的小任务）。
- **(c) 估不出来时用角色自带的 `limits.max_total_tokens` 当预算**，拿这个上限去等批准。

**我倾向 (c)**：它让「预算」角色在任何时候都有个可执行的数字（角色 `limits` 本来就是天花板），而「估不准」这件事由 `confidence: low` 说清楚。

### Q8 「否决」之后，任务去哪？

- **(a) 取消**（`cancelled`，写明「预算被否决」）——像操作者按了取消。
- **(b) 失败**（`failed`）——像任务没做成。
- **(c) 退回队列**，操作者改完预算再批准。

**我倾向 (a)**：任务没跑过，不是「没做成」。

### Q9 思考 token 的数据从哪来？

provider 多数**不单独报**思考 token（`ChatUsage` 只有四个数，`src/llm.h:20`），轨迹里只有**字数**（`reasoning_chars`，`src/trajectory.cpp:465`）。两条路：

- **(a) 队列侧换算**：任务完成时队列读一次轨迹（`GET /api/turns/{id}/trajectory`，`trajectory_id` 就是 turn_id，见 `src/server.cpp:1259`），把思考字数按启发式折成 token（ASCII 3 字符/token、中文 1 字/token，与 `src/agent.cpp:302` 同口径），存进任务记录。
  - 优点：**不动 C++**，符合 §8 的约束。
  - 代价：多一次 HTTP 读；换算是**估算**；Python 侧要重写一份启发式（需加测试钉住口径，避免两边漂）。
- **(b) agent 侧透出**：让 agent 在 `done` 事件里多带一个思考 token 数（有 provider 原生字段就用原生的，没有就用本地估算）。
  - 优点：准（有原生字段时）、不用重写启发式。
  - 代价：**要改 C++**（破 §8 的约束）+ 重建二进制 + 发版。

**我倾向 (a)**，除非你更在意准确度。

---

## 11. 假设清单（我替你先定的，改起来都便宜）

| # | 假设 | 依据 / 影响 |
| --- | --- | --- |
| A1 | 「预算」角色的 `system_prompt` 用 §5.2 那段文案 | 它会替换工作区人设 → 影响任务在这个角色下怎么写 |
| A2 | 角色自带 `limits.max_total_tokens` 默认 **0**（不设） | 天花板由「批准」时写入的预算把关 |
| A3 | 评估与审批发生在**提交那一刻**；提交后切走角色，这一轮仍**钉在「预算」角色**跑 | 与 agent「切换对下一轮生效」的既有语义（`src/server.cpp:2436`）对齐；也保证「批的是哪个角色，跑的就是哪个角色」 |
| A4 | 确认后写入任务的 `limits.max_total_tokens` **等于评估值**（不放倍数） | 「批准的是这个数」才有意义；超了就是撞预算（既有语义，不算失败） |
| A5 | 「预算」角色由**队列装到工作区**（不做成 C++ 内置模板） | 队列已有装角色的先例（只读角色）；工作区文件与内置同名时工作区赢（`src/workspace.cpp:547`） |
| A6 | 审批的预算只管 **tokens 与耗时**，不单独设「思考占比上限」 | 思考占比过高时，用 `reasoning_effort` + 总预算治（FR-5.2/5.3） |
| A7 | 估算分组键 = **provider + model**；样本不足时**不跨组混算** | 跨组混算的估计没有意义 |

---

## 12. 建议的实施顺序

1. **「预算」角色 + 评估 + 批准/否决**（FR-1~FR-3）——主线，一次做完。
2. **任务卡列预算 + 实际用量对照**（FR-4）——接线为主。
3. **思考 token 可见 + 压住**（FR-5）——依赖 Q9。

Q7 / Q8 / Q9 答复后即可开工；其中 **Q9 只影响 FR-5**，FR-1~FR-4 可以先做。

---

## 13. 相关文件

| 文件 | 关系 |
| --- | --- |
| `sched/task_server.py` | 主要改动面（角色安装、评估、待批准状态、批准/否决、预算写入） |
| `sched/task_ui.html` | 任务卡列预算 + 确认/否决按钮（磁盘读，改它不需重建二进制） |
| `src/role.h` / `src/role.cpp` / `src/workspace.cpp` | 角色机制（**只读参考，本次不改**） |
| `docs/tasks.md` | 队列策略文档（落地要在这里加一节） |
| `docs/api.md` | 新接口（`/approve`、`/reject`）与新状态要登记 |
| `docs/using.md` | 「预算」角色与界面改动要登记 |
| `docs/pending_task.md` | 既有需求对照表，本需求**不在**其中，属新增 |

← 回到 [README](../README.md) · 队列策略见 [任务队列](tasks.md)
