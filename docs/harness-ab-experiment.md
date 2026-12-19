# tea_a2 Harness 对照实验（模拟 Anthropic《Unhobbling agent harnesses》）

> 状态：**需求说明（analysis 阶段产出）**，不是实现方案。
> 来源：雷峰网 2026-12-17《刚刚，Anthropic 整活 Harness，发现删掉 80% 提示词后，Agent 却越来越聪明》
> + 原文 <https://claude.dev/blog/unhobbling-agent-harnesses/>。
> 目的：回答「这篇文章讲的那套 harness 改造，**在我们自己的 tea_a2 上能不能做成可测的实验**」。
> 本文所有结论分两类：**【事实】**＝工作区里能查到的（带出处）；**【推断】**＝我的判断，标了依据。
> 任何「要不要做 / 做哪几个 / 用哪个数据集」的决定都留给用户，见文末「待确认项」。

---

## 0. 结论速览（TL;DR）

| 问题 | 结论 |
| --- | --- |
| 能不能复现文章里的**多 Agent 共享 SQL 协作协议**？ | **能，但只能缩小规模**：tea_a2 的子 agent 池有 `ro`（只读）子任务、无 `toolkit_exec`，因此**只读子 agent 写不了 SQL**。要么让所有子 agent 都拿到 exec（要改代码），要么把协作协议落在**文件系统**（每个 agent 一个 markdown/json 状态文件），后者不改内核就能做。 |
| 能不能复现文章里的**成本 / 准确率对照实验**（+23% / +89% / +55% / +11%）？ | **能，而且这是最值得做的部分**。tea_a2 已经有现成的 A/B 底座：`bench/sweb.py` 能对同一批 SWE-bench-Live/Windows 实例跑 rollout→eval→report，每轮带 `usage`（prompt/completion tokens）与 `resolved` 判定。改变量只需改 **prompt / 角色 / 工具白名单 / 单轮 limits / reasoning_effort**，**全部可以通过已有 API 做到，不需要改 C++ 内核**。 |
| 能不能复现**「预算倒计时可见 → 改变停止策略」**（41% vs 100%）？ | **不能，直接做不了**。【事实】tea_a2 把预算（iterations/wall_ms/tool_calls/total_tokens）当作**硬上限**执行，**不把剩余额度告诉模型**：`src/agent_prompt.cpp` 的系统提示里没有任何剩余 token/时间字段；`src/agent_turn_loop.cpp` 只在**用完之后**才给一句「这一轮用完了 token 预算」。【事实】系统提示甚至明说「The wall clock is intentionally not injected here」。→ 这是**唯一必须改内核**的实验，见依赖 D1。 |
| 能不能复现**「80% 提示词删掉不掉点」**？ | **能**，而且是本机上最容易做的：改的是 harness 侧配置（`system_prompt.md` / 角色 checklist / bench 的 `PROMPT` 常量），不是模型。 |
| 量级能到文章那么大吗（1000 agent / 30 小时）？ | **不能**。【事实】`src/config.h`：`subagent_pool_size` 默认 4、`subagent_max_tasks` 6、`subagent_task_max_iterations` 60；子 agent 深度受限（`subagent_depth>0` 不能再开子 agent，见 `src/agent.h`）。本机 8 核 16GB、provider 额度有限。→ 只能做**小规模同构复现**（结论方向性成立与否），不能做**同量级复刻**。 |
| 结论能直接套到我们的模型上吗？ | **不能**。文章所有数字来自 Claude Opus 5.5 / Fable 5.x；本机 provider 是 MiniMax-M3.1-Flash / DeepSeek 等（`provider.example.yaml`）。→ 实验只能回答「**在我们的模型上这个方向是否同向**」，不能引用文章的 23%/89% 当我们的预期值。 |

---

## 1. 文章讲了什么（要复现的对象）

Anthropic 把 harness 的结构化「补丁」重新归类为 **8 类反模式**，每类都在一个 toy support-desk 基准上做过对照（成本 = 单工单成本；准确率 = 求解率）：

| # | 反模式 | 文章给的量化结论 | 对应的**正向**主张 |
| --- | --- | --- | --- |
| P1 | 验证仪式（verification ritual）：「改完再查一遍」 | 单工单 **+23%** 成本，准确率无改善 | 只在**交付边界**核对结果，失败再返工 |
| P2 | 冗余复核：每次工具调用都过 reviewer | **+89%** 成本，准确率无改善 | evaluator 从「每个构建阶段」移到「最终产物一次」 |
| P3 | 推理脚手架（think out loud / 专用 think 工具） | 会让请求被拒 | 用模型内建 thinking |
| P4 | 固定流程指导（写死步骤、角色、规则） | Claude Code 删掉 **>80%** 系统提示词，代码评测**无可测损失** | 给目标+验收标准，不规定步骤 |
| P5 | 窄工具（预设专用接口） | FLT 实验里通用 git + SQL 反而更快 | 给通用工具，让模型自己设计用法 |
| P6 | 失准的子 agent（强制按组织架构派活） | 强制交给 specialist **+55%** 成本 | 告诉模型「何时值得派活」，不强制 |
| P7 | 预算太小 / 资源信号被藏 | 6000 token 班次：最后 5 张工单只完成 **41%**；40000 token：**100%** | 把真实 token/时间上限**摆给模型看** |
| P8 | 强调词 booster（IMPORTANT/MUST/CRITICAL） | 「每张工单格外小心」**+11%** 成本 | 用 **effort 参数**调节投入，不用提示词喊话 |

另一个核心实验（**费马大定理形式化证明**）：
- 早期：Prove2Me 平台**预先规定**团队怎么组织 → 早期几次尝试 agents 跟丢项目。
- 后期：**只给通用工具**（git + SQL），Lead Agent **自己建表**（announce / assign / notes / subtasks / landed），
  1000 agent × 30 小时，DB 写入 36,612 次 / 读取 311,734 次（其中 notes 写 20,625 / 读 177,177），
  **输出 token 降到约 1/3**，且用掉了前一次证明的一部分成果、跑得更快。

文章给的整体判断：**工程师保留「权限、安全、数据一致性、结果验收」，模型承担更多实际决策**。

---

## 2. 目标

- **G1**：在本工作区产出一套**可重复、可判定**的 harness 对照实验装置，用来判定「文章提出的 8 类反模式在 tea_a2 + 我们的模型上是否同样成立」。
- **G2**：每个实验都必须能回答「**这个 harness 结构改动，对 (成本, 准确率) 的影响是多少**」，而不是「感觉更好」。
- **G3**：装置本身可被后续会话复用（一次配置、多组对照、出可读报告）。

**非目标（这次明确不做）**：
- 不追求复刻 Claude 的**绝对数值**（不同模型、不同基准）。
- 不做 1000-agent / 30 小时量级的压测。
- 不做 Anthropic 的 `prompt-audit` / `harness-audit` 两个命令的**等价实现**（本版只做「人工按清单审 + 逐条实验」；自动审计工具另立需求）。
- 不改 **C++ 内核**（除依赖 D1 明确列出的那一处「预算可见性」改造，且它需要单独立项/排期）。
- 不做产品 UI 改动、不做部署方案。

---

## 3. 现有能力盘点（差距矩阵）

### 3.1 可直接复用的底座

| 需要的实验构件 | 现状 | 出处 |
| --- | --- | --- |
| 任务集 + 可判定结果 | SWE-bench-Live/Windows，66 实例，`resolved`（FAIL_TO_PASS / PASS_TO_PASS 判定），gold 对照跑法 | `bench/README.md`、`bench/REPORT.md`、`bench/sweb.py`（`prepare/rollout/eval/report`） |
| 单实例成本度量 | 每轮 `usage`（prompt/completion/total/cached），轨迹逐步 tokens，`GET /api/workspaces/{id}/tokens` 汇总 | `src/trajectory.cpp`（`usage_object`）、`docs/api.md:37` |
| 换人设 / 换规则 | 工作区 `system_prompt.md`（每次调用重读，UI 改完下一轮生效）、`POST /api/chat` 的 `system_prompt` 覆盖、角色 `system_prompt` / `checklist` | `src/agent_prompt.cpp`（人设优先级 1→5）、`docs/api.md:56,75,1456` |
| 换工具（窄 vs 通用） | 每轮 `tools` 白名单（清单外的工具**不执行**）、`policy.exec` 围栏 | `docs/api.md:137-145,783-790`、`src/server_routes_chat.cpp` |
| effort 参数 | 每轮旋钮 `reasoning_effort`（auto/none/off/minimal/low/medium/high/xhigh/ultra/max，**模型级优先**）、角色级 `reasoning_effort` | `docs/api.md:1536-1570`、`src/agent_turn_loop.cpp:407-409` |
| 单轮预算 | `limits`：`max_iterations` / `max_wall_ms` / `max_tool_calls` / `max_total_tokens`（**请求只能收紧机器上限**） | `docs/api.md:745-790`、`src/server_internal.h:815-836` |
| 模型自选是否派活 | `toolkit_subagent`：模型自己决定拆不拆；`ro` 子任务并行、`rw` 独占；子 agent 不能再开子 agent | `src/subagent.cpp`（头部注释与 `read_only_tools()`）、`src/config.h:263-267` |
| 固定派活（对照组） | `toolkit_plan`（MCP 扩展）：规划模型切分，最多 4 子任务，ro 并行 rw 独占 | `docs/multi_agent.md`、本机已部署（`~/.tea_agent/ext/`） |
| 协作共享状态 | 现状共享的是**文件/记忆/计划目录**（`~/.tea_agent/plans/`、工作区记忆、agent.md），**不是 SQL** | `docs/multi_agent.md`、`docs/memory-design.md` |

### 3.2 差距与依赖

| ID | 差距 | 影响 | 性质 |
| --- | --- | --- | --- |
| **D1** | **预算不可见**：模型看不到剩余 token / 剩余时间 | 阻塞 P7（41% vs 100% 这类实验）。内核改造点：`src/agent_prompt.cpp` 的尾部块按轮追加「剩余 token / 剩余 wall time」；`src/agent_turn_internal.h` 已有 `budget` / `budget_deadline_ms`，`src/agent_turn_loop.cpp` 已在算 `left_ms` | **需要改内核**（本阶段只写需求，不实现） |
| **D2** | **只读子 agent 无 exec**（`read_only_tools()` 里没有 `toolkit_exec`） | 阻塞「所有 agent 都能读写共享 SQL」的 FLT 原型 | 需内核改造，**或**把协作协议降级到文件系统 |
| **D3** | **没有「成本」只有「token」** | 文章的成本是美元；我们只有 token 与 provider 额度 | 口径待用户定（见 Q4） |
| **D4** | **没有 `prompt-audit` / `harness-audit` 自动化** | 8 类反模式的排查要人工 | 本版接受人工审 |
| **D5** | **规模上限**（池 4 / 最多 6 任务 / 深度受限） | 与 1000-agent 不可比 | 接受，只做小规模同构 |
| **D6** | **模型不同**（文章 = Claude Opus 5.5 / Fable 5.x） | 绝对数值不可迁移 | 接受，结论表述为「方向是否同向」 |
| **D7** | **基准不同**（文章 = toy support-desk；我们 = SWE-bench-Live/Windows） | 工单粒度与真实客服工单不同 | 接受；若要严格对齐需另建 toy 基准（成本高，见 Q3） |

---

## 4. 范围：这次要做的实验矩阵

每一项都是**同一批实例、同一模型、只改一个 harness 变量**的对照。

| Exp | 对应反模式 | A 组（对照） | B 组（实验） | 改哪里（不改内核） | 依赖 |
| --- | --- | --- | --- | --- | --- |
| **E1** | P1 验证仪式 | 无复查指令 | 系统提示加「每次改动后重新查询一次依赖状态再作答」 | `system_prompt.md` / bench `PROMPT` | — |
| **E2** | P2 冗余复核 | 只在最终产物做一次验收 | 每 N 次工具调用插一次「独立复核」（用 `toolkit_plan` 起只读复核子任务） | MCP 扩展 + bench 编排 | — |
| **E3** | P4 固定流程 / 提示词瘦身 | 现行完整提示词 | 精简提示词：只留目标 + 验收标准 + 边界（删流程规定） | `system_prompt.md` | — |
| **E4** | P5 窄 vs 通用工具 | 工具白名单收窄到少数几个 | 给通用工具集（exec/file/workspace_search 全开） | 每轮 `tools` | — |
| **E5** | P6 派活方式 | 强制派活（`toolkit_plan` 规划模型切分） | 模型自选（`toolkit_subagent`，只在模型自己判断需要时用） | 每轮 `tools` 白名单二选一 | — |
| **E6** | P7 预算大小与可见性 | 紧预算 `max_total_tokens=6000` **且不可见** | ① 同样 6000 但**可见**（需 D1）② 宽松 40000 | `limits` | **D1** 阻塞① |
| **E7** | P8 booster vs effort | 提示词里写 IMPORTANT/MUST/CRITICAL | 同等强调强度改为 `reasoning_effort=high` | 提示词 + 每轮旋钮 | — |
| **E8** | FLT 协议原型 | 固定派活 + 文件共享笔记 | Lead Agent **自己定义**共享状态协议（announce/assign/notes/subtasks/landed 五类记录）并让其他 agent 按协议读写 | 文件系统版（不依赖 D2） | — |

**实验装置（装置本身是需求，不是实现细节）**：
- 输入：实例白名单（从 66 个里挑）、模型、每组的 harness 配置。
- 每组跑完产出**一行汇总**：`instance_id / group / resolved / prompt_tokens / completion_tokens / total_tokens / tool_calls / iterations / elapsed_ms / stop_reason`。
- 报告：每组给「解决数 / 66（或子集）、单实例平均 completion token、中位 token、墙钟」，并给出 A vs B 的差值与方向。

---

## 5. 用户故事

- **US-1（实验者）**：我想在**同一批实例**上跑 A/B 两组，只改 harness 的一个变量，然后看到「成本 ↑/↓ 多少、准确率 ↑/↓ 多少」。
  *验收见 AC-1、AC-2。*
- **US-2（实验者）**：我想**只改提示词/角色/工具/预算**就能开一组新实验，**不用改 C++、不用重编**。
  *验收见 AC-3。*
- **US-3（实验者）**：我想知道**预算可见性**这件事我们到底缺不缺、缺在哪一行代码，好决定要不要立项。
  *验收见 AC-4（只出结论与改动点清单，不在本轮实现）。*
- **US-4（实验者）**：我想要一份能贴进报告的**对照表**（每组一列，含成本与准确率），而不是一堆散落的 JSON。
  *验收见 AC-5。*
- **US-5（决策者）**：我想知道这套实验能**支撑什么结论、不能支撑什么结论**（避免把 Claude 的数字当成我们的预期）。
  *验收见 AC-6。*

---

## 6. 验收标准（可测）

**AC-1 一次对照实验能跑通并给出数字**
- 输入：`bench/sweb.py` 已 `prepare` 完成的 ≥3 个实例（子集规模见 Q2）、A 组配置、B 组配置。
- 动作：分别执行两组 `rollout` + `eval`（`python bench/sweb.py run --jobs N <instance...>`，A 组与 B 组使用各自独立的 prompt/配置）。
- 期望结果：每组每个实例产出 `report.json`（含 `resolved`）与 `trajectory.json`（含 `usage`）；`python bench/sweb.py report` 打印出 `resolved x / N`；汇总行里能同时读到 `completion_tokens` 与 `resolved` 两个数。

**AC-2 对照表可复算**
- 输入：AC-1 产出的两组汇总。
- 动作：按实例逐行对齐 A/B，计算 Δ。
- 期望结果：每个实例一行 `[instance, A_tokens, B_tokens, Δtokens, A_resolved, B_resolved]`，且总表能算出两组的平均/中位 completion token 与解决数差。**任何一行缺 `resolved` 或 `usage` 即判不通过**（不允许用 0 掩盖缺失）。

**AC-3 变量隔离（只改一个变量）**
- 输入：两组的配置差异清单。
- 动作：逐组比对 `GET /api/workspaces/{id}/prompt` 的 `system_prompt` 字段、每轮请求的 `tools` / `limits` / 旋钮。
- 期望结果：**除目标变量外，其余配置逐字相同**；差异清单由配置脚本自动产出（人肉比对她不作为验收依据）。

**AC-4 预算可见性缺口的定位结论**
- 输入：`src/agent_prompt.cpp` / `src/agent_turn_loop.cpp` / `src/agent_turn_internal.h`。
- 动作：核对「剩余 token / 剩余时间」是否出现在任何发给模型的文本里。
- 期望结果：给出一句明确结论（当前：**不出现**）+ 若要实现需改的**文件:行清单** + 对 prompt 缓存的影响判断（尾部块每轮变动 → 只废缓存尾巴，见 `docs/api.md:56` 与本机缓存实测：轮内后续请求缓存命中 ~99%，尾部块变更是主要损耗源）。
  *注：本轮**不实现**，只交结论。*

**AC-5 报告可读**
- 输入：AC-2 的表。
- 动作：`python bench/sweb.py report`（或等价报告脚本）。
- 期望结果：终端打印每组一行汇总：实例数、解决数、平均/中位 completion token、平均墙钟；并显式标注「基线数据集 = SWE-bench-Live/Windows，模型 = <模型名>」。

**AC-6 结论口径**
- 输入：AC-5 的表。
- 动作：写结论段。
- 期望结果：结论只表述为「在 <模型> 上，<变量> 的改动使 completion token <±x%>、解决数 <±y>，方向与/与文章 <一致/不一致/样本不足以判断>」，**不出现**「我们复现了 23% 的成本上升」这类跨模型断言。

**AC-7（若 D1 获批）预算可见性实验**
- 输入：`limits.max_total_tokens=6000` 的两轮（A：不可见；B：可见剩余额度）。
- 动作：跑同一批实例。
- 期望结果：两轮的 `usage.completion_tokens` 与「最后若干实例是否完成」可对比；报告给出**收尾行为**差异（是否更早进入交接/收尾）。
  *本条在 D1 未立项前标记为「阻塞」。*

---

## 7. 非功能需求

- **可重复**：同组重跑时，`resolved` 判定必须用同一份判定逻辑（官方 exact 规则，另存 repaired 口径对照，见 `bench/rejudge.py`）；模型输出本身**不保证**逐字可重复（温度 > 0），所以每组要**重复多次**取中位数（重复次数见 Q2）。
- **成本可控**：单次全量 66 实例 × 多组 × 重复，可能撞 provider 额度与墙钟。→ 必须支持**实例子集**与**分组并发上限**（`--jobs`，本机建议 ≤4 并行、每轮 wall ≤45min，沿用 `bench/sweb.py` 默认值）。
- **不污染仓库**：所有实验产物落在 `.tea_agent_run/bench/`（已 gitignore）；`bench/` 目录里只允许新增**实验配置/汇总脚本**，不改 `sweb.py` 的既有行为（避免影响别人的基线）。
- **可审计**：每次实验留「配置快照 + 请求体摘要 + 代码版本（git commit）」，否则结论不可追溯。
- **安全**：bench home 已剥掉 web 搜索工具（`supports_search`/`supports_fetch`），**保持**；实验组之间不得互相看到对方的 workspace。

---

## 8. 风险

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| **数据集的测试名损坏**（`bench/REPORT.md`：FAIL_TO_PASS/PASS_TO_PASS 名字乱码/截断，官方 exact 规则下 gold 只解出 0/6） | `resolved` 指标不可信 → 整个实验白跑 | **先跑 gold 对照**（`python bench/sweb.py eval --gold <instance>`），只在 gold 能判出真值的实例上做 A/B；用 `bench/rejudge.py` 的 repaired 口径作第二判据 |
| **基线本身偏弱**（agent 修好了但引入回归，official 口径 resolved=0） | A/B 两组都在 0 上 → 无信号 | 先确认子集上「gold=1 且 agent 基线能到 ≥1」的实例占比；占比过低则实验改为「成本/过程指标」导向（token、工具调用数），并如实写明「无准确率信号」 |
| **模型不同**（MiniMax/DeepSeek vs Claude） | 方向可能相反 | 结论只写方向性；必要时增加「同一模型不同配置」的纯对照，不跨模型比较绝对值 |
| **provider 额度 / 429** | 实验中断 | 每组独立记录失败率；用 `--jobs` 控制并发；保留可续跑（`sweb.py run` 已支持「有 patch 就复用」） |
| **变量没隔离干净**（改了 prompt 又顺手改了预算） | 结论无效 | AC-3 的配置 diff 必须自动产出并贴进报告 |
| **D1 迟迟不立项** | E6 的一半、P7 整条被阻塞 | 先跑不依赖 D1 的 E1/E3/E4/E7；D1 单独立项 |
| **实验做成「一次性脚本」** | 后续无法复用 | 配置与汇总落成 `bench/` 下的**受版本控制**文件（产物仍进 `.tea_agent_run/`） |

---

## 9. 待确认项（**需要用户拍板，勿自行决定**）

| Q | 问题 | 为什么必须问 | 我的建议（仅供参考） |
| --- | --- | --- | --- |
| **Q1** | 要**做哪几个实验**？全 8 个（E1–E8）成本高；先做 3 个最能说明问题的？ | 决定 provider 消耗与排期 | 先 **E3（提示词瘦身）+ E7（booster vs effort）+ E1（验证仪式）**：三者改动最小、信号最直接，且都不需要改内核 |
| **Q2** | 实例子集规模、**每组重复次数**、并发上限？ | 直接决定实验时长与额度消耗 | 子集 8–12 个（gold 可判定的）、每组重复 3 次、`--jobs 4` |
| **Q3** | 用现成 SWE-bench-Live/Windows，还是另建 **toy support-desk 基准**以对齐文章口径？ | 后者更贴文章，但工作量大得多 | 先用现成的；除非「绝对对齐口径」是硬要求 |
| **Q4** | 「成本」口径用 **token** 还是折算成钱？按哪个价目表？ | 报告要能读出「成本」 | 先用 **completion token**（provider 价目表会变，token 更稳），必要时再折算 |
| **Q5** | **D1（预算可见性）要不要立项**？要不要在本轮就改内核？ | 阻塞 E6/P7；也涉及改 `agent_prompt.cpp` | 先只交结论与改动点清单（AC-4），改动等排期 |
| **Q6** | **D2**（只读子 agent 无 exec）是接受降级（E8 用文件系统协议），还是也要立项？ | 决定 E8 是「同构复现」还是「近似复现」 | 先用文件系统版本，明确标注为近似 |
| **Q7** | 产物放哪：新建 `bench/experiments/` 子目录，还是另起 `experiments/`？ | 影响与别人并行改 `bench/` 的冲突面 | 新建 `bench/experiments/`，与 `bench/sweb.py` 解耦 |
| **Q8** | 报告落哪：`docs/`（进版本库）还是只放 `.tea_agent_run/`？ | 决定是否提交 | 报告（md/表）进 `docs/`，中间 JSON 留 `.tea_agent_run/` |

---

## 10. 落地顺序（若 Q1–Q8 得到答复）

1. 先跑 **gold 对照**，筛出「判定可信」的实例子集（否则后面全白跑）——这是**第一道门**。
2. 建实验配置机制（配置 = prompt 文件 + 每轮请求参数 JSON），产出**自动 diff**（AC-3）。
3. 跑第一批对照（按 Q1 定的 3 个），出表（AC-1/AC-2/AC-5）。
4. 出「预算可见性」定位结论（AC-4），决定 D1 是否立项。
5. 写结论段（AC-6），明确「能支撑什么 / 不能支撑什么」。

---

## 11. 出处索引

- 文章：雷峰网 2026-12-17 <https://www.leiphone.com/category/ai/hQNzaxaePg1yrYaL.html>
- 原文：<https://claude.dev/blog/unhobbling-agent-harnesses/>
- 工作区：`docs/multi_agent.md`（多 agent 并发）、`docs/api.md`（`/api/chat` 参数、`limits`、旋钮、token 统计）、`docs/memory-design.md`（共享状态）、`bench/README.md` + `bench/REPORT.md`（评测底座与已知缺陷）、`src/agent_prompt.cpp`（人设/环境/预算提示）、`src/agent_turn_loop.cpp`（预算执行与硬停）、`src/subagent.cpp`（子 agent 池与只读工具集）、`src/config.h:263-267`（池规模）、`src/server_internal.h:815-836`（limits 解析）、`src/trajectory.cpp`（usage 统计）、`docs/task-contract.md`（队列↔agent 契约）。
