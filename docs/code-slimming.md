# 需求说明：C++ 代码精简（第二轮）

日期：2026-12-13　状态：**已确认（N1~N9、N11 已答复）**；N10 未答复，按其默认 (a) 执行；**C1、C3 第一步已落地**（见 §11）
作者：需求分析（只出需求说明，不含架构与实现方案；实现由实现阶段按 §10 的清单逐项推进）
基线：`main` @ `e8c9e52`

---

## 0. 一句话

接着 2026-12-12 那四刀（`workspace.cpp` / `server.cpp` / `agent.cpp` / `tools.cpp` 各自拆成模块）**继续精简 `src/` 的 C++**：
本轮做三处最痛的——`Agent::run_turn`（1470 行）、七个巨型 `install_*_routes`（1044/1036/700/529/516/450/351）、
路由里复制十几遍的样板（全仓 472 组 6 行重复窗口）。**零语义改动**：行为、对外接口、JSON 字段、CLI 参数、
错误文案一律不变；每项单独提交、验完即推。

---

## 1. 已定的事实（有出处，不是我的主张）

### 1.1 上一轮已经立下的规矩（来自 4 个 refactor 提交的提交信息，可 `git log` 复核）

| # | 规矩 | 出处 |
| --- | --- | --- |
| R1 | 拆文件时**定义集合必须完全相同**：无丢失、无新增 | `777a192`、`dec0b52`、`a396475` |
| R2 | **类与公开 API 一字不改**，只切 `.cpp`；内部共享的东西进 `*_internal.h` 并标 `inline` | `777a192`、`84b334e` |
| R3 | **注册顺序/描述/JSON schema 逐字比对一致**（注册顺序就是 API 返回工具的顺序） | `a396475` |
| R4 | 验证口径：两个 CMake 工程都编译通过 + e2e + 相关 smoke 全过；**改动前就红的用例单独点名** | 4 个提交都是这个口径 |
| R5 | 一次提交一件事；提交信息写「为什么拆、怎么保证安全、验了什么」 | 4 个提交 |

### 1.2 当前体量实测（2026-12-13，`e8c9e52`，命令见附录 A）

- `src/*.cpp` + `src/*.h` 合计 **59,161 行**。
- 单文件 ≥1000 行 **16 个**（其中 ≥1500 行 **7 个**）：
  `server_internal.h` 2624、`workspace_memory.cpp` 2403、`tunnel_sidecar.cpp` 2100、`agent_turn.cpp` 1765、
  `server.cpp` 1707、`html_export.cpp` 1692、`tunnel_broker.cpp` 1661、`config.cpp` 1299、`mcp.cpp` 1265、
  `tunnel_desktop_linux.cpp` 1174、`platform_fs.cpp` 1147、`util.cpp` 1065、`main.cpp` 1060、
  `server_routes_config.cpp` 1052、`server_routes_chat.cpp` 1043、`llm.cpp` 1018。
- 顶层定义 **1,156 个**：其中 **≥150 行 47 个**，**≥300 行 17 个**。
- 最长的若干函数（行数；口径见附录 A.2，`run_turn` 的跨度含它内部的 lambda 与 case 块，
  **不代表它自己的有效代码有 1470 行**）：

| 行数 | 位置 | 函数 | 本轮 |
| --- | --- | --- | --- |
| 1470 | `agent_turn.cpp:294` | `Agent::run_turn` | C1 |
| 1446 | `tunnel_sidecar.cpp:655` | `main` | 隧道，不拆（N5） |
| 1044 | `server_routes_config.cpp:8` | `install_config_routes` | C2 |
| 1036 | `server_routes_chat.cpp:7` | `install_chat_routes` | C2 |
| 700 | `server_routes_session.cpp:7` | `install_session_routes` | C2 |
| 556 | `main.cpp:380` | `tea_agent_main` | 后续（C9） |
| 529 | `server_routes_workspace.cpp:7` | `install_workspace_routes` | C2 |
| 516 | `server_routes_memory.cpp:8` | `install_memory_routes` | C2 |
| 450 | `server_routes_meta.cpp:8` | `install_meta_routes` | C2 |
| 429 | `subagent.cpp:336` | `tool_subagent` | 后续 |
| 378 | `tunnel_broker.cpp:1284` | `main` | 隧道，不拆（N5） |
| 355 | `tunnel_term.cpp:148` | `TerminalService::Impl::install_routes` | 隧道，不拆（N5） |
| 351 | `server_routes_shell.cpp:7` | `install_shell_routes` | C2 |
| 339 | `config.cpp:538` | `AppConfig::load` | 后续（C5） |
| 305 | `server.cpp:575` | `launch_turn` | 后续 |
| 303 | `tunnel_broker.cpp:978` | `run_account_command` | 隧道，不拆（N5） |
| 302 | `workspace_bundle.cpp:542` | `import_workspace_bundle` | 后续 |
| 287 | `http_winhttp.cpp:61` | `http_perform_winhttp` | Windows 专属，不动 |

- **四个路由文件现在是「一个文件 = 一次函数调用都不剩的单一函数」**：`server_routes_config.cpp` 1052 行 / 1 个顶层定义，
  `server_routes_chat.cpp` 1043 / 1，`server_routes_session.cpp` 708 / 1。上一轮切开了文件，但**函数本身没切**。
- 重复：**472 组**重复的 6 行窗口（去空白后合计 ≥120 字符），折算**约 3,228 行**是多余副本。
  其中**局限在 7 个路由文件内部**的有 **111 组 / 906 行**；**任一副本落在路由文件**的有 **162 组 / 1,236 行**。
  最极端的一处：`server_routes_memory.cpp` 里同一段 6 行样板出现在 **11 个**位置。

### 1.3 与「精简」有关的既有约束（别踩）

- `400` 的处置**顺序**是有意义的（`stream_options` → 上下文溢出 → 图片被拒 → 尾块被拒，见 `agent.md`），
  任何重排都会被 mock 测试抓住——`run_turn` 一动就撞这条。
- `web/` 嵌在构建期（改了必须重建二进制）；本轮不碰 `web/`、`sched/`、`tests/` 的语义。
- 上一轮实测：拆文件**不降总行数**（`workspace.cpp` 4866 → 四个文件合计 4875 行）。行数要降只能靠去重/删码。

---

## 2. 目标（可测）

### 2.1 已确认的决定（N1~N9、N11，2026-12-13 用户答复）

| # | 问题 | 答复 | 含义 |
| --- | --- | --- | --- |
| N1 | 优先维度 | **三条都做** | 拆超长函数/文件（结构）+ 去重 + 删死代码；顺序按 §5 |
| N2 | 量化目标 | **采纳 M1~M4** | 见 §2.2 的全程目标 |
| N3 | 新增文件 | **允许** | 可新增 `.cpp` 与 `*_internal.h`，`CMakeLists.txt` 补行 |
| N4 | 等价标准 | **零语义** | 只搬代码、只抽 helper、只删重复副本；不改内部实现逻辑 |
| N5 | 隧道 | **不拆** | `tunnel_*` 全部移出本轮 |
| N6 | 验证口径 | **本机口径** | 两个 CMake 工程构建 + smoke 全绿 + 定义集合不变 + 行为对比；e2e 不进验收 |
| N7 | 提交/推送 | **一项一推** | 一个提交只做一项，验完即 push（push 前 `git fetch` + `git rebase origin/main`） |
| N8 | 文档同步 | **顺带改** | 每项提交里把指向被改/改名文件的旧路径引用一起改掉 |
| N9 | 收工线 | **到 C3** | 本轮 = C1 + C2 + C3（最痛的三处），C4 以后留后续 |
| N11 | 删死代码 | **本轮不做（b）** | C7 整体留后续轮次；将来要做时先出候选清单、逐条列名字给用户确认，再动手删 |

### 2.2 全程目标（M1~M4，已采纳；**本轮达不到，见 2.3**）

| # | 维度 | 基线 | 目标 | 度量口径 |
| --- | --- | --- | --- | --- |
| M1 | 单函数体量 | ≥300 行 17 个；最大 1470 | ≥300 行 ≤4 个；`run_turn` ≤400 | 附录 A.2 |
| M2 | 单文件体量 | ≥1500 行 7 个；≥1000 行 16 个 | 无 ≥1500 行；≥1000 行 ≤9 | 附录 A.1 |
| M3 | 重复样板 | 冗余 ≈3,228 行 | ≤1,200 行 | 附录 A.3 |
| M4 | 总行数 | 59,161 | ≤54,400（-8%） | 附录 A.1 |

### 2.3 本轮（C1~C3）能结算的部分与差距（**N10 待确认**）

「N2 采纳 M1~M4」与「N9 只到 C3」这两条**在数字上互不相容**，先把账算清（都是实测口径）：

| 指标 | 全程目标 | 本轮最多能到 | 差在哪 |
| --- | --- | --- | --- |
| ≥300 行函数 | ≤4 | **17 → 9** | 17 个里：8 个在 C1/C2 范围内（`run_turn` + 七个 `install_*`）；4 个是隧道（N5 不拆）；5 个属 C5/C9 等后续（`tea_agent_main`、`tool_subagent`、`AppConfig::load`、`launch_turn`、`import_workspace_bundle`） |
| ≥1500 行文件 | 0 个 | **7 → 6** | 7 个里只有 `agent_turn.cpp`（1765）在范围内，且**必须连文件一起切**才降（只切函数，文件仍是 1765 行）；`server_internal.h` 2624 属 C8，`workspace_memory.cpp` 2403 / `server.cpp` 1707 / `html_export.cpp` 1692 属后续，两个隧道文件按 N5 不动 |
| 重复冗余 | ≤1,200 行 | **3,228 → 约 2,300** | C3 只覆盖路由样板：局限在 7 个路由文件内部的 906 行；剩下的 1,992 行里，多数在 `tools_search.cpp`(62 组)、`workspace_bundle.cpp`(56)、`tunnel_term.cpp`(43) 等后续项 |
| 总行数 | ≤54,400 | **约 58,300** | 零语义下唯一的减法是去重，上限约 1,236 行；M4 的 -4,761 行要靠删死代码（C7）与后续各项 |

> 结论：M1~M4 作为**全程目标**保留没问题，但**本轮不能拿它当验收**（A6 会永远红）。N10 请二选一：
> **(a)** 本轮按上表的中间指标验收（建议：≥300 行函数 ≤9、无新增 ≥1500 行文件、重复 ≤2,300 行、总行数 ≤58,300）；
> **(b)** 把 N9 的收工线往后挪（至少到 C8/C7），让 M1~M4 在本轮内可能达成。
> 未答复前本文件按 (a) 的中间指标执行，且 A6 只对中间指标生效。

---

## 3. 范围（按 N9 = 到 C3 收窄后）

### 3.1 本轮做（只有这三项 + 顺带的文档路径）

| 项 | 内容 | 允许新增文件（N3） |
| --- | --- | --- |
| **C1** | `Agent::run_turn` 1470 行按「一轮的阶段」切子函数；**并把 `agent_turn.cpp`（1765 行）切到 ≤1500 行**（否则 M2 动不了） | 可以 |
| **C3** | 路由样板去重：把重复块抽成 helper（`*_internal.h` 里标 `inline`），重复块换成一次调用 | 只在 `server_internal.h` 内部整理或新增内部头 |
| **C2** | 七个 `install_*_routes` 在同一文件内按 URL 前缀/资源切子函数；注册顺序与 handler 内容不变 | 默认不新增（要新增须先说明理由） |

顺序：**C1 → C3 → C2**（C3 先把样板收掉，C2 切的时候直接调 helper，避免切完再拆一遍）。
每项一个提交、验完即推（N7）；提交里顺带改 `docs/`、`tea_a2_agent.md` 中指向被改文件的旧路径（N8）。

### 3.2 本轮不做

- **不改任何对外契约**：HTTP 路径/方法/状态码、JSON 字段名与结构、SSE 事件名、工具名与 schema、
  CLI 参数、配置文件键名、错误码与错误文案、日志格式。
- **不改行为**（N4 零语义）：不加功能、不做性能优化、不改并发模型、不换依赖。
- **不拆隧道**（N5）：`tunnel_sidecar.cpp`、`tunnel_broker.cpp`、`tunnel_term.cpp`、`tunnel_video.cpp`、
  `tunnel_desktop_*` 全部不动，包括其中的 `main` 与 `install_routes`。
- **不做** C4（隧道）、C5（config）、C6（html_export）、C7（死代码）、C8（`server_internal.h` 拆分）、C9（`main.cpp`/`mcp`/`platform_fs`/`util`）——按 N9 留后续轮次（C7 另按 N11=(b)：本轮不做）。
- 不碰 `web/`、`sched/`、`tests/`；不拆 Windows 专属代码（`http_winhttp.cpp` 等）。
- 不升版本号、不发版。

---

## 4. 用户故事

- **US1（维护者，改一个工具的参数）**：我希望一个工具的参数解析、schema、实现待在一起，改参数不用跨三个文件。
- **US2（维护者，查一个 bug）**：我希望栈里那个函数名能指出「是哪一步」，而不是永远停在 `run_turn`
  或 `install_config_routes` 上。
- **US3（维护者，改一处文案）**：我希望同一句错误文案、同一段「取工作区或 404」只写一遍，
  改一处不会漏掉另外十处。
- **US4（审查者，看一个 refactor 提交）**：我希望提交说明直接告诉我「定义集合没变、哪几个用例验过」，
  不用重读上千行 diff 才敢合并。
- **US5（用户，使用 agent）**：我只要求**功能一点不变**——同样的请求得到同样的响应。

---

## 5. 候选清单（本轮三项已定，其余留后续）

| # | 对象 | 现状证据 | 做法 | 本条怎么验收 | 本轮 |
| --- | --- | --- | --- | --- | --- |
| C1 | `Agent::run_turn`（1470 行）+ `agent_turn.cpp`（1765 行） | 全仓最长；一轮的准备、provider 调用、工具循环、收尾、错误处置全在一个函数 | 按「一轮的阶段」切子函数，**阶段顺序与 400 处置顺序不动**；文件同时切到 ≤1500 行 | A3 + `smoke_compaction_overflow`、`smoke_effort_chain`、`smoke_agent_doc`；C1 专项：同一请求改动前后 SSE 事件序列逐条相同（A5） | ✅ |
| C3 | 路由样板重复（7 个路由文件内 111 组 / 906 行） | 附录 A.3；`server_routes_memory.cpp` 同一 6 行块 ×11 | 抽 helper：取工作区或 404、取 JSON body 或 400、分页参数解析… | A3 + A5（4xx 用例的 `error` 文案逐字相同，`smoke_error_catalog` 兜底） | ✅ |
| C2 | 七个 `install_*_routes`（1044/1036/700/529/516/450/351） | 一个文件只有一个顶层函数 | 同一文件内按 URL 前缀/资源切子函数，注册顺序与 handler 内容不变 | A3 + 每个路由 `curl` 对比改动前后 `status` + JSON 键集合 + 关键字段值；`smoke_api_docs`、`smoke_error_catalog`、`smoke_bind_urls` | ✅ |
| C4 | 隧道两个 `main`、`peer_loop`、`run_account_command` 等 | 独立 CMake 工程 | — | — | ❌ N5 |
| C5 | `AppConfig::load` 339 + `config.cpp` 1299 | 一个函数读完所有配置段 | 按配置段切子函数 | `smoke_config_quickstart`；`GET /api/config` 脱敏后逐字一致 | ❌ 后续 |
| C6 | `html_export.cpp` 1692 / `export_conversation_html` 234 | 模板拼接与转义混在一起 | 分段 + 抽 helper，输出字节不变 | `smoke_export_html`、`smoke_export_merge`；导出文件 `sha256` 相同 | ❌ 后续 |
| C7 | 死代码 | 尚无清单（`grep TODO/FIXME` 0 条） | 用 `-Wunused-*` 与引用计数找候选，**逐个列名字**再删 | N11=(b)：本轮不做，留后续轮次；将来开工前先出候选清单逐条确认 | ❌ 后续 |
| C8 | `server_internal.h` 2624 行 | 一个内部头装 8 个路由模块共享的一切 | 按域拆成几个内部头，或收紧到「谁用谁声明」 | 编译零错误 + A3 | ❌ 后续 |
| C9 | `main.cpp`/`tea_agent_main`、`mcp.cpp`、`platform_fs.cpp`、`util.cpp` | 次一级体量 | 只做函数内拆分 | `--help` 逐字不变 + smoke 全量 | ❌ 后续 |

---

## 6. 验收标准（每条写清输入、动作、期望）

> 通用前置：`git log` 里能找到本项的提交；提交信息含本项编号与验证结果；工作区无其他会话的改动混入。

**A1 构建（主工程）**
输入：改动后的工作树。动作：`cmake --build build -j8`。
期望：退出码 0；错误 0；**新增 warning 0**（与改动前同一命令的 warning 集合比较）。

**A2 构建（隧道工程）**
输入：同上。动作：`cmake --build build/tunnel -j8`。
期望：退出码 0，错误 0（本轮不碰隧道源码，这条只是防止改动意外波及；隧道相关 smoke 不在本轮验收内）。

**A3 定义集合不变（每个提交必做）**
输入：改动前 `HEAD` 与改动后工作树各构建一次。
动作：按附录 A.4 导出改动后的符号集合，与**开工前已录好的基线** `.tea_agent_run/baseline/defs-<rev>.txt`
（2026-12-13 录制，主工程 5,420 个定义；隧道工程另有一份 12,001 个，N5 不涉及）`diff`。
期望：**两份完全相同**。若为去重/抽 helper 新增了 `inline` 函数，新增项必须逐个列出并说明「只被本项替换点调用」；
不允许出现「消失但没解释」的符号。

**A4 回归不新增失败（本机口径，N6）**
输入：改动后的 `build/bin/tea_agent`。动作：`setsid .tea_agent_run/scripts/run_suite.sh smoke`（必须后台，见 `agent.md`）。
期望：与**开工前录好的基线**相比**新增失败 0**。
`tests/e2e.ps1` **不在验收内**（本机没有 `pwsh`；N6 已确认），但提交信息里要写明「e2e 未跑」。

基线（2026-12-13 录制，`.tea_agent_run/baseline/suite-baseline/results.tsv`）：130 个 smoke **123 过 / 5 红 / 2 跳过**。
下面 5 条是「改动前就红」，任何一项提交都不得再新增红（这 5 条本身也别顺手修——那不属于本轮）：

| 用例 | 失败点 | 原因（日志所见；未深究的已标注） |
| --- | --- | --- |
| `smoke_bus.py` | `the ids start again at 1 after a restart` | 测试期望「重启后 id 接着涨」，实现是重新从 1 开始；未深究 |
| `smoke_error_catalog.py` | 28/30：`the catalog has no entry the code cannot send`、`the catalog lists every pair` | catalog 与代码实际能发的 code 对不上；未深究 |
| `smoke_task_queue_perf.py` | `sched/task_server.py:1818 AttributeError: 'Namespace' object has no attribute 'log_throttle'` | 测试用简化 args 构造 Engine，缺 `log_throttle`（`agent.md` 里有同源的历史结论） |
| `smoke_queue_policy.py` | 4/9：队列没把 agent 事件桥到 bus 上（取到 `[]`） | 本机 bus 环境问题；未深究 |
| `smoke_wechat_bot.py` | `sched/wechat_bot.py:277 AttributeError: 'IPv4FirstHandler' object has no attribute '_check_hostname'` | Python 3.14 的 urllib HTTPS handler 签名变化 |

跳过 2 条（rc=77）：`smoke_appstub_version.py`、`smoke_reload_on_rebuild.py`。

**A5 行为一致（C1/C2/C3 各录一次）**
输入：`tests/fixtures/` 里现成的 workspace + 一串固定请求。
动作：改动前二进制录一遍响应，改动后同一串请求再录一遍。
期望：HTTP `status`、JSON **键集合与值**、SSE **事件序列（type + 顺序）**逐条相同；
天然不同的字段（时间戳、随机 id、耗时）不比较，且在验证记录里写出字段名。

**A6 量化指标达标（本轮按 §2.3 的中间指标）**
输入：改动后的 `src/`。动作：附录 A.1/A.2/A.3 的测量。
期望：本轮结算值达标（N10 未答复前用建议值：≥300 行函数 ≤9、无新增 ≥1500 行文件、重复 ≤2,300 行、总行数 ≤58,300）；
每项提交里报「本项把哪个数从多少改到多少」，不要求三项合计一次达标。

**A7 提交纪律（一项一推，N7）**
输入：一个改动。动作：`git show --stat`、`git log origin/main..main`。
期望：一个提交只做一项（C1 / C3 / C2 各一个）；`git add` 只点名本项文件；
提交信息含「为什么 + 怎么保证等价 + 验了什么 + 本项指标变化」；验完即 push，push 前 `git fetch` + `git rebase origin/main`。

**A8 对外契约不变（抽样）**
输入：改动后的二进制。动作：`GET /api/tools`、`GET /api/config`（脱敏）、`tea_agent --help`。
期望：三处输出与改动前**逐字相同**（工具顺序尤其不能变，见 R3）。

**A9 文档路径同步（N8：顺带改）**
输入：每项提交涉及的文件清单。动作：`grep -rn "src/[a-z_]*\.\(cpp\|h\)" docs/ tea_a2_agent.md`。
期望：指向被删/改名文件的引用在本项提交里已改成新路径；新文件在相应清单里出现；不留「下次一起改」。

---

## 7. 非功能需求

- **可读性优先于行数**：拆出来的函数名字要能说清「干什么」；不允许为了一两行服务的包装函数。
- **不引入新依赖、不改编译选项**；主工程全量构建时间增幅 ≤10%，`build/bin/tea_agent` 体积增幅 ≤2%。
- 新增代码的软约束：**单文件 ≤1200 行、单函数 ≤300 行**（存量按 §2.3 的中间指标逐步收）。
- `*_internal.h` 只放「确实被两个以上模块用到」的东西，且标 `inline`（沿用 R2）。
- 改动必须能在本机（Linux）完整验证；Windows 专属代码不拆。

---

## 8. 风险

| # | 风险 | 影响 | 缓解 |
| --- | --- | --- | --- |
| K1 | `run_turn` 的 400 处置顺序/状态机被无意重排 | 重试、压缩、图片拒绝等路径行为变化，mock 测试红 | 只做「整块搬进子函数」，不调顺序；A5 的 SSE 序列对比 |
| K2 | 去重时把「看着一样、其实不同」的样板合并（错误码/文案/边界差一点） | 4xx 语义变化，用户可见 | 合并前逐块 diff；`smoke_error_catalog` + A5 |
| K3 | 本机不跑 e2e（N6） | 覆盖率下降，只剩 smoke + 行为对比 | A5 的行为对比必须做，且覆盖面写进提交信息 |
| K4 | 上一轮已知红的 e2e 用例（`tea_a2_agent.md` 目录完整性，`tests/e2e.ps1:856`）被当成新问题 | 误报、返工 | 本轮不跑 e2e，提交信息固定写「e2e 未跑（N6）」 |
| K5 | 拆分把「文件内私有」的函数搬进共享头，破坏封装 | 后续改动面变大 | 只在同一模块内共享；跨模块共享要单列理由 |
| K6 | 行数指标驱动出「为减行数而压行」的代码 | 可读性下降 | M3/M4 只作结果指标；评审以「函数是否更好读」为准 |
| K7 | 工作量误判：C1 一项就可能吃掉大部分时间 | 半途而废、留下半拆状态 | 每项独立成提交，C1 做完先提交再动 C3 |
| K8 | 只切函数不切文件 → `agent_turn.cpp` 仍 1765 行，M2 白做 | 指标不动、重复劳动 | C1 的验收里明确要求文件也 ≤1500 行（§3.1） |

---

## 9. 待确认（只剩 N10）

**N10 本轮用哪把尺子**：§2.3 已给出「M1~M4 全程目标 vs 本轮最多能到的数」的差账。选 **(a)** 本轮按中间指标验收
（≥300 行函数 ≤9、无新增 ≥1500 行文件、重复 ≤2,300 行、总行数 ≤58,300），M1~M4 留作全程目标；还是 **(b)** 把收工线后挪。
未答复前按 (a) 执行（2026-12-13 用户说「开工」、未提出改成 (b)，即按 (a) 开工）。

**N11（已答复 2026-12-13）**：删死代码**本轮不做**（选 (b)）——与 N4 的零语义口径一致，C7 整体留后续轮次；
将来要做时先出候选清单、逐条列名字给用户确认再删。§9 现在只剩 N10。

---

## 10. 本轮执行清单（交给实现阶段，一项一提交）

| 序 | 项 | 做完的标志 | 提交信息必须写 |
| --- | --- | --- | --- |
| 0 | **开工前基线快照**（2026-12-13 已做完） | `.tea_agent_run/baseline/` 里有：`README.txt`（rev + 时间）、`defs-*.txt`（符号集合）、`binaries-*.md5`、`suite-baseline/results.tsv`（smoke 基线） | 不需要提交（`baseline/` 在 `.tea_agent_run/` 下，已被 gitignore） |
| 1 | C1 `run_turn` + `agent_turn.cpp` | `run_turn` ≤400 行、`agent_turn.cpp` ≤1500 行；A3 定义集合一致；A4 smoke 不新增失败；A5 SSE 序列一致 | 拆成哪几段、400 处置顺序未动、e2e 未跑（N6）、两项指标变化 |
| 2 | C3 路由样板去重 | 7 个路由文件内部重复 ≤ 少量；A3（新增 `inline` 逐个列出）；A4；A5 的 4xx 文案逐字相同 | 抽了哪几个 helper、各自被几处调用、重复行数 3,228 → ? |
| 3 | C2 七个 `install_*_routes` | 每个 `install_*` ≤300 行；A3；A4；A5 的路由对比全绿；A8 | 每个文件切成哪几个 `register_*`、注册顺序未动、≥300 行函数 17 → ? |

> 三项都完成后再看 A6：报一次全量测量（附录 A.1~A.4），决定下一轮是否继续 C8/C5/C7。

---

## 附录 A：测量命令（只读，可复现）

A.1~A.3 用下面这份脚本（本轮临时放在 `/tmp/measure_cpp.py`，**不入库**；想长期留着就放
`.tea_agent_run/scripts/measure_cpp.py` 并在 `agent.md` 里记一行）：

```python
# measure_cpp.py -- src/ 的体量测量（只读）
#   python3 measure_cpp.py          # 总量 + 单文件 + 函数体量
#   python3 measure_cpp.py --dups   # 重复 6 行窗口
import collections, glob, re, sys

def code_only(t):
    t = re.sub(r'//.*', '', t)
    t = re.sub(r'"(\\.|[^"\\])*"', '""', t)
    t = re.sub(r"'(\\.|[^'\\])*'", "''", t)
    return t

KEYWORDS = ('if','for','while','switch','return','else','case','#','using','typedef',
            'namespace','struct','class','enum','template','static_assert')

def functions(path):
    raw = open(path, encoding='utf-8', errors='replace').read().splitlines()
    code = [code_only(l) for l in raw]
    out, i = [], 0
    while i < len(code):
        head = code[i]
        if (re.match(r'^[A-Za-z_]', head) and '(' in head
                and not head.startswith(KEYWORDS) and not head.rstrip().endswith(';')):
            j, opened = i, -1
            while j < len(code) and j < i + 12:
                if '{' in code[j]:
                    opened = j; break
                if code[j].rstrip().endswith(';'):
                    break
                j += 1
            if opened >= 0:
                depth, k = 0, opened
                while k < len(code):
                    depth += code[k].count('{') - code[k].count('}')
                    if depth <= 0:
                        break
                    k += 1
                out.append((k - i + 1, i + 1, raw[i].strip()[:60]))
                i = k + 1; continue
        i += 1
    return out

def dups(files):
    seen = collections.defaultdict(list)
    for f in files:
        lines = [l.strip() for l in open(f, encoding='utf-8', errors='replace').read().splitlines()]
        for i in range(len(lines) - 5):
            w = lines[i:i + 6]
            if sum(len(x) for x in w) < 120:
                continue
            seen[hash('|'.join(w))].append((f, i + 1))
    groups = [v for v in seen.values() if len(v) > 1]
    per_file = collections.Counter(f for v in groups for f, _ in v)
    return groups, per_file

files = glob.glob('src/*.cpp') + glob.glob('src/*.h')
sizes = {f: len(open(f, errors='replace').read().splitlines()) for f in files}
print('total lines:', sum(sizes.values()))
print('files >=1000:', [(f, n) for f, n in sorted(sizes.items(), key=lambda kv: -kv[1]) if n >= 1000])
funcs = [(n, f, ln, sig) for f in glob.glob('src/*.cpp') for n, ln, sig in functions(f)]
funcs.sort(reverse=True)
print('top-level defs:', len(funcs), ' >=150:', sum(1 for x in funcs if x[0] >= 150),
      ' >=300:', sum(1 for x in funcs if x[0] >= 300))
for n, f, ln, sig in funcs[:20]:
    print(f'{n:5d}  {f}:{ln:5d}  {sig}')
if '--dups' in sys.argv:
    groups, per_file = dups(files)
    print('dup groups:', len(groups), ' redundant lines:', sum((len(v) - 1) * 6 for v in groups))
    print(per_file.most_common(12))
```

```sh
# A.1 总量与单文件体量
python3 /tmp/measure_cpp.py | head -2

# A.2 函数体量（顶层定义 ≥150/≥300 行的个数与明细）
#     口径：列 0 起头的定义，签名行到配对右花括号，字符串/字符字面量里的花括号先剔除。
python3 /tmp/measure_cpp.py | sed -n '3,24p'

# A.3 重复 6 行窗口（去空白后合计 ≥120 字符）
python3 /tmp/measure_cpp.py --dups | tail -2

# A.4 已定义符号集合（改动前后各导一份再 diff）
nm -C --defined-only build/CMakeFiles/tea_agent.dir/src/*.o \
  | awk 'NF>2 { $1=""; print }' | sed 's/^ *//' | sort -u > /tmp/defs_after.txt

# A.5 构建与回归
cmake --build build -j8
cmake --build build/tunnel -j8
setsid .tea_agent_run/scripts/run_suite.sh smoke > /tmp/suite.log 2>&1 &
```

> 附录里的数字只对 `e8c9e52` 这个基线成立；每项动工前按 A.1~A.4 复测一遍再改。

---

## 11. 进展（2026-12-13）

| 项 | 提交 | 结果 |
| --- | --- | --- |
| C1 | `10bb91a` | `run_turn` 1470 → 17 行（TurnRunner）；`agent_turn.cpp` 1765 → 17 行；新文件都 <1500。smoke 123/5/2，红的与基线逐条相同。**遗留**：`TurnRunner::run_tools` 313 行 |
| C3 第一步 | `900e95b` | 36 个路由处理器的「body + 工作区」前奏抽成 `route_input`(11) / `route_workspace`(25)；路由文件里的重复行 906 → 840，全仓 3,228 → 3,144 |
| C2 | `9a5374b` | 七个 `install_*_routes` 里的 **76 个**路由处理器抽成 `handle_*` 方法（22 个没搬：捕获非 `[this]` 或非标准 handler）；≥300 行函数 **17 → 12**；**总行数 59,369 → 59,756（+387）** |
| C2 续 | `5526152` | 上一轮没搬的 20 个也搬了（`install_config_routes` 473 → 300 行以下）；≥300 行函数 12 → 11 |
| C2 收尾 | `3d8ca30` | `TurnRunner::run_tools` 314 → 3 个函数、`handle_chat_chat` 464 → 3 个函数；**≥300 行函数 11 → 9（中间指标 ≤9 达成）**；总行数 59,756 → 59,902（+146） |

### M1 与 M4 打架（拆函数的代价）

C2 把 ≥300 行的函数从 17 个降到 12 个，**但总行数 +387**：每个 handler 多出签名、
调用和花括号。**拆函数必然加行数**，所以 M1（函数 ≤9 个 ≥300）与 M4（总行数 ≤58,300）
在同一轮里只能取一个。本轮取 M1 方向（函数粒度），M4 留给后面真正减代码的活
（去重、删死代码）。

**本轮范围内的 ≥300 行函数已清零**：中间指标「≥300 行 ≤9」达成（17 → 9）。
剩下的 9 个属于后续轮次（`main.cpp` 的 tea_agent_main、`subagent.cpp` 的 tool_subagent、
`config.cpp` 的 AppConfig::load、`server.cpp` 的 launch_turn、`workspace_bundle.cpp` 的
import_workspace_bundle，以及三个隧道文件——隧道按 N5 本轮不拆）。

### N12（本轮新增，要拍板）

**剩下的重复还要不要继续压？** C3 的中间指标是「重复 ≤2,300 行」，现在 3,144。剩下的重复**不是**那段前奏，
而是 7 个路由文件里 ~115 段各不相同的重复块（每段 6 行上下，分布在处理器体内）。
继续压只有两条路：

- **(a) 就此收手**：C3 的收益到此为止（−84 行），剩下的当正常代码密度接受；本轮先去 C2。
- **(b) 换成「注册即回调」的路由框架**：把 handler 改成统一的回调形态，让处理器体只写业务，
  样板由框架生成。**这是架构向的改动**（handler 的写法会变，路由表会重排），
  与本轮「零语义、只搬代码」的口径不同，需要单独一轮、单独拍板。

建议 (a)：先把 C2（七个 `install_*_routes` 切子函数，顺带切 `run_tools` 313 行）做完——
那一项的收益确定、风险低，还能把「≥300 行函数」从 17 降到 9；(b) 单独排一轮。
