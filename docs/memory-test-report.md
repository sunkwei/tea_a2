# 四层记忆 —— 完成度评估与回归报告

日期：2026-11-29　评估人：测试阶段　基线：`f04ccbb`（记忆提交 `b9e606c` 的父提交）vs `792dca3`（HEAD）

方法：把 HEAD 的**同一批测试文件**分别跑在「改动前」和「改动后」两个二进制上对比，
避免把既有红算成回归。改动前的二进制用 `git worktree add /tmp/pre_mem f04ccbb` 单独构建。

---

## 1. 结论速览

| 分期 | 文档声明 | 实际 | 判定 |
| --- | --- | --- | --- |
| P0 四层存储 + 三个工具 + 统一检索 | 已落地 | 落地 | ✅ 通过 |
| P0b 缓存纪律（尾块） | 已落地 | 落地且行为正确 | ✅ 通过（但**改了请求形状**，见 §3） |
| P0c 压缩只留对话 | 已落地 | 落地 | ✅ 通过 |
| P1 L3 主题页 + L4 目录 + UI | 已落地 | 落地 | ✅ 通过 |
| P2 L2 日记层 | 已落地 | **半落地**：存储/检索/UI 有，**目录块的日记日期指针没有** | ⚠️ 见 D1 |
| R1~R4 | 推迟（§8 有待办表） | 确实都没做 | ✅ 文档诚实，无需报缺陷 |

**一句话**：四层记忆的功能本身基本做到了，但**记忆提交把 8 个原本全绿的测试打红了**，
根因是它改了 prompt 的形状而没有同步改那些测试的 mock；另有一条产品缺陷（日记日期指针缺失）。

---

## 2. 各分期的验证依据

### P0 —— 四层一次查完

- `tests/smoke_memory_layers.py`：**30 项全过**（文档 §5 写「23 项」，§9 写「30 项」，同一篇里对不上，见 D5）。
- 覆盖：四层一次查完 / ref 读回原文 / coverage 报读不到的来源 / 零命中给 note / 游标绑定查询 / 目录块排序与省略提示。
- `toolkit_memory_find` / `toolkit_memory_read` / `toolkit_knowledge_open` 三个工具在 `src/tools.cpp` 注册并在
  `--help` 的工具列表里出现（实测输出可见）。

### P0b —— 缓存纪律（尾块）

**这是本次最关键的一项，而且它真的работает。** 直接证据：本次评估对话自己的 prompt 里，
下面这些块全部作为**尾部消息**到达，而不是在系统提示词头部：

- `Workspace experience`（agent.md，截断到 6 KB）
- `Workspace memory`（结论层 notes）
- `Journal`（日记写法规则）
- `Task list`（任务列表）

头部只剩 persona / role / 环境这类稳定内容。

另用 `tests/smoke_memory_tail_block.py`（本次新增，15 项）钉住了三条纪律：

1. 头部不含 agent.md / 目录块；
2. **加一条 note 时头部哈希不变**（这是缓存纪律的实质，文档 §5 的 P0b 验收要求比对请求体前缀哈希，之前没有任何测试做过）；
3. 网关拒绝「历史之后的 system 消息」时自动折回头部重试，回合不丢。

### P0c —— 压缩只留对话

`src/agent.cpp` 的 `compact_history`：`if (m.role == "tool") continue;`（工具输出不进摘要请求），
摘要后附一行用过的工具名。`tests/smoke_compaction_overflow.py` **10/10 过**。
（`agent.md` 把它列在「已知红」里，是**过期的记录**，见 §6。）

### P1 —— 主题页 + 目录 + UI

- `tests/ui_memory_layers.mjs`：**10/10 过**（列出/打开/保存/新建/删除主题页）。
- `tests/smoke_memory_layers.py` 的目录块断言过：相关度优先排序、超预算明写「还有 N 页没列」。

### P2 —— 日记层

- 存储、读、写、检索、API、UI **都有**（`GET/PUT /api/workspaces/{id}/journal/{date}`）。
- 但**目录块里没有日记的日期指针** —— 文档 §2.2/§4.4/§5 都写了要有，代码没有。见 D1。

---

## 3. 回归：记忆提交打红了 8 个测试

这是本次评估最重要的产出。**改动前全绿、改动后变红**的一律是这次引入的回归。

| 测试文件 | 改动前 (f04ccbb) | 改动后 (HEAD) | 失败的断言数 |
| --- | --- | --- | --- |
| smoke_agent_doc.py | **22/22 过** | 18/22 | 4 |
| smoke_system_prompt.py | **32/32 过** | 30/32 | 2 |
| smoke_todo.py | **53/53 过** | 48/53 | 5 |
| smoke_exec_fence.py | **10/10 过** | 3/10 | 7 |
| smoke_image_integrity.py | **19/19 过** | 17/19 | 2 |
| smoke_queue_spec.py | **61/61 过** | 51/61 | 10 |
| smoke_task_turn_handle.py | **24/24 过** | 19/24 | 5 |
| smoke_task_server.py | **126/126 过** | 121/126 | 5 |

### 根因（同一个，测出来很干净）

记忆提交给每个请求**多加了一条尾部 system 消息**。用探针
`scripts/probe_memory_request_shape.py` 对比两个二进制，同一轮对话的请求形状：

```
改动前：2 条消息   [system(头部，含 agent.md), user]
改动后：3 条消息   [system(头部，不含 agent.md), user, system(尾块，含 agent.md)]
```

于是两类 mock 失效：

- **A 类：按位置找用户消息**（`messages[-1]`）。现在最后一条是尾块，mock 把尾块当成了用户的话。
  受影响：`smoke_exec_fence`（mock 于是去跑 `echo hi` 而不是要求的命令，失败详情里能看到 `hi`）、
  `smoke_queue_spec`、`smoke_task_turn_handle`。
- **B 类：按位置找 agent.md**（取**第一条** system 消息）。现在 agent.md 在尾部那条里。
  受影响：`smoke_agent_doc`、`smoke_system_prompt`、`smoke_todo`（它们的 `system_prompt()` 助手只返回首条 system）。
- **C 类：400 重试的顺序变了**。`src/agent.cpp` 里「尾块被拒 → 折回头部重试」（1746 行）现在排在
  「图片被拒 → 丢掉图片重试」（1798 行）**前面**。于是**因图片而起的 400 会先被当成「网关不接受尾块」**，
  多折返一次，而那次折返**仍然带着图片**。可观察后果：带图片的请求从 1 个变成 2 个
  （`smoke_image_integrity` 的「the request carried the picture」期望 1、实得 2）。

**修法**：mock 不要按位置读消息，按 `role` 读 —— 用户消息找 `role=="user"`，
尾块找「最后一条且 role==system」的系统消息。本次新增的 `tests/smoke_memory_tail_block.py`
就是这么写的，可以直接抄。

### 为什么一直没被发现

记忆提交的说明里写「回归：smoke_memory_layers(30) + ui_memory_layers(10) + smoke_memory_weights(45)
+ e2e(158) + smoke_compaction_overflow(10) 全过」—— **它只跑了记忆相关的测试**，
没有跑全量套件，所以这 8 个回归漏网。而 `tests/e2e.ps1` 是 PowerShell，Linux 上跑不了（见 §5）。

### 这次同时补上的护栏

`tests/smoke_memory_tail_block.py`（新增，15 项，全过）钉住请求形状本身。
**区分力已验证**：跑改动前的二进制 → **9 项红**；跑改动后 → 15 项全绿。
连跑 3 次稳定（15/15 × 3）。

---

## 4. 缺陷清单

### D1（产品，中）日记的日期指针没进目录块

- **文档承诺**：§2.2「注入：不注入正文。**目录里给最近 3~7 天的日期指针**」；
  §4.4「目录层（L4）… 每会话一次」；§5 P2 的验收原文「**跨天会话能在目录块里看到昨天的日记指针**」。
- **实际**：尾块里只有一段「今天发生了值得记的事就写进今天的日记」的**写法说明**，
  **没有任何日期指针**。`Workspace::journal_days()` 全仓只有一处调用点：
  `src/server.cpp:6240`（给 API / 网页用），**尾块一次都没调用它**。
- **复现**：
  ```bash
  cd /home/sunkw/work/git/tea_a2
  python3 scripts/repro_memory_journal_pointer.py $(pwd)/build/bin/tea_agent
  ```
  脚本会建一个有昨天和今天两页日记的工作区、跑一轮对话、打印 prompt 里的 Journal 段。
  实测输出：
  ```
  === the journal section of the prompt ===
  Journal (`.tea_agent_run/journal/YYYY-MM-DD.md`, one page per day): when something worth
  remembering happened today - ... write it on today's page. ...
  === does the prompt name the days? ===
    2026-11-28 in prompt: False     <- 昨天，文档要求能看到
    2026-11-29 in prompt: True      <- 今天，命中的是别的内容（不是指针）
  ```
- **影响**：模型不知道有哪些天的日记可查，只能靠 `memory_find` 盲搜；§2.2 说目录块
  「只给日期指针」——现在连指针都没有，L2 在常驻提示里等于完全缺席。
- **建议落点**：`src/agent.cpp::build_tail_block`（在 journal 那段说明前加上
  `workspace.journal_days()` 的日期列表），预算按 §4.4 的思路限量（最近 3~7 天）。
  顺带把「今天」这个日期从别处可能的命中里区分开，指针本身要能一眼看出是日期列表。

### D2（文档，低）`toolkit_history_search` 并没复用同一套扫描器

§3 写「内部复用同一套扫描器」，§5 的 P0 第 3 条写「`toolkit_history_search` 内部改用同一套扫描器」。
实际是两套实现：`search_history` + `history_matches`（`src/workspace.cpp:2103/2185`）
与 `memory_find_layers` + `layer_matches`（`src/workspace.cpp:3252/3439`）。
语义确实没变（§5 的后半句成立），但「同一套扫描器」不成立。改文档措辞即可，代码不必动。

### D3（文档，低）`memory_read` 的 `sourceChanged` 没实现

§3 写「会话被修订后旧 `ref` 报 `sourceChanged`」。全仓搜不到这个字符串（`src/`、`web/`、`tests/` 都没有）。
要么实现，要么从文档里删掉这条承诺。

### D4（文档，低）目录块的「4000 字符」预算没有实现

§4.4 写目录块「≤40 行 / **4000 字符**」。代码（`src/workspace.cpp::knowledge_catalog`）只按**行数**截断，
**没有字符上限**。行数一样、描述长短不同时，实际注入量可以远超 4000 字符
（40 行 × 每行 200 字描述 ≈ 9080 字符）。要么加字符上限，要么把文档里的「4000 字符」删掉。

### D5（文档，低）同一篇里测试项数对不上

§5 的 P0 验收写「`python tests/smoke_memory_layers.py`（**23 项**）」，§9 的回归表写「**30 项**」，
实际跑出来是 30 项。以 30 为准，把 §5 的 23 改掉。

### D6（文档，低）目录块的刷新时机与实现不符

§2.4/§4.4 描述目录块「每会话一次……会话开始 / 压缩后 / 闲置 >24h 再开口时重读；中途改了目录要等下次刷新」。
实际 `build_tail_block` **每轮都重算**目录块（`src/agent.cpp:660`）。当前行为更「新」，不算缺陷，
但文档描述的是另一套语义，会误导后来人 —— 建议按实现改文档，或按文档实现缓存。

---

## 5. 未验证项（如实标注，不算通过）

| 项 | 原因 |
| --- | --- |
| `tests/e2e.ps1`（155 处 `Check`） | 本机**没有 pwsh**（`which pwsh` 无输出），PowerShell 脚本在 Linux 上无法执行。提交说明里「e2e(158) 全过」是**在别的机器上**的结果，本次**未能复验**。 |
| e2e.ps1 第 797 行 `$fork.messages[...-1].role -eq 'assistant'` | 这条**按位置**断言最后一条是 assistant。尾块**不进会话记录**（`build_context` 里尾块只 push 进请求用的 context 向量，不写回 `session.messages`），所以大概率仍成立；但**未实跑验证**，Windows 上跑 e2e 时请优先确认这条。 |
| 真实 provider 上的缓存命中（`cache_read` 不掉到 0） | 需要真实网关的 usage 字段。本机只有 mock，mock 不返回 `cache_read`。**改用请求体前缀哈希验证**（§2 的 P0b 第 2 条已做，即 `smoke_memory_tail_block.py` 的「头部哈希不变」）。 |

---

## 6. 既有红（不是这次引入的，别记到这次账上）

在**改动前**的二进制上同样失败，或属于平台限制：

| 测试 | 原因 |
| --- | --- |
| smoke_port_guard.py | 两个版本都是 5/7，失败的是同两条断言；Linux 上端口守卫是摆设（见 `agent.md`）。 |
| smoke_workspace_writable.py / smoke_workspace_add_warning.py | 需要 `icacls`，**Windows-only**，Linux 上必然失败。 |
| smoke_wechat_bot.py | 本机 Python 3.14 的 `IPv4FirstHandler` 没有 `_check_hostname`。 |
| smoke_queue_policy.py | 两个版本都是 4/9。 |
| smoke_bus.py / smoke_task_queue_perf.py / smoke_bus_router.py | 两个版本都 rc=1。 |
| smoke_bus_pump.py | 两个版本都 **rc=124 永久挂死**（Linux 上的已知问题，见 `agent.md`）。 |

另外：`agent.md` 把 `smoke_compaction_overflow.py` 列为「已知红」，**该记录已过期** ——
现在两个版本都是 **10/10 全过**。

---

## 7. 建议的处置顺序

1. **先修 8 个回归测试的 mock**（改成按 `role` 找消息，别按位置）—— 一次改完，套件立刻恢复绿。
   这不是产品缺陷，是测试对请求形状的假设过期了。
2. **修 D1**（日记日期指针进目录块）—— 这是唯一一条真正没做到的产品验收项，
   且文档在 P2 处明确写了验收原文。
3. **D2~D6 是文档与实现的措辞对不上**，按实际实现改文档即可，不用动代码。
4. **R1（nightly 触发器）** 按文档建议排在最前（一次模型调用，最小），
   落点 `sched/` 加一条默认 schedule，`POST /api/schedules`（`cron` + `prompt` + `workspace_id`），
   agent 侧不用改（写法已经在尾块里了）。

---

## 8. 产出清单

| 文件 | 说明 |
| --- | --- |
| `tests/smoke_memory_tail_block.py` | **新增**，15 项，钉住尾块形状 + 头部哈希稳定 + 折回重试。改动后全绿、改动前 9 项红（区分力已验证），连跑 3 次稳定。 |
| `scripts/probe_memory_request_shape.py` | 探针：打印请求里每条消息的 role 与开头，用来对比改动前后的请求形状（§3 的证据）。 |
| `scripts/repro_memory_journal_pointer.py` | D1 的复现脚本：建带日记的工作区、跑一轮、打印 prompt 的 Journal 段。 |
| 本报告 | `docs/memory-test-report.md`。 |

> 两个脚本放在 `scripts/` 下（不在 `.tea_agent_run/`，那个目录被 `.gitignore` 忽略，脚本会丢）。
> 它们的文件名不匹配 `tests/smoke_*.py` / `tests/ui_*.mjs`，不会被 `scripts/test-all.sh` 自动执行。
