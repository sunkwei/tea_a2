# 需求说明：C++ 代码精简（第二轮）

日期：2026-12-13　状态：**待确认**（§9 的 N1~N9 未答复前不进入实现）
作者：需求分析（只出需求说明，不含架构与实现方案）
基线：`main` @ `e8c9e52`

---

## 0. 一句话

接着 2026-12-12 那四刀（`workspace.cpp` / `server.cpp` / `agent.cpp` / `tools.cpp` 各自拆成模块）**继续精简 `src/` 的 C++**：
把还剩下的「一个函数上千行」「一个文件只有一个巨型路由注册函数」「同一段样板复制十几遍」收掉，
**行为、对外接口、JSON 字段、CLI 参数、错误文案一律不变**，并且每条改动都要能说清「哪条用例验过」。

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

| 行数 | 位置 | 函数 |
| --- | --- | --- |
| 1470 | `agent_turn.cpp:294` | `Agent::run_turn` |
| 1446 | `tunnel_sidecar.cpp:655` | `main` |
| 1044 | `server_routes_config.cpp:8` | `install_config_routes` |
| 1036 | `server_routes_chat.cpp:7` | `install_chat_routes` |
| 700 | `server_routes_session.cpp:7` | `install_session_routes` |
| 556 | `main.cpp:380` | `tea_agent_main` |
| 529 | `server_routes_workspace.cpp:7` | `install_workspace_routes` |
| 516 | `server_routes_memory.cpp:8` | `install_memory_routes` |
| 450 | `server_routes_meta.cpp:8` | `install_meta_routes` |
| 429 | `subagent.cpp:336` | `tool_subagent` |
| 378 | `tunnel_broker.cpp:1284` | `main` |
| 355 | `tunnel_term.cpp:148` | `TerminalService::Impl::install_routes` |
| 351 | `server_routes_shell.cpp:7` | `install_shell_routes` |
| 339 | `config.cpp:538` | `AppConfig::load` |
| 305 | `server.cpp:575` | `launch_turn` |
| 303 | `tunnel_broker.cpp:978` | `run_account_command` |
| 302 | `workspace_bundle.cpp:542` | `import_workspace_bundle` |
| 287 | `http_winhttp.cpp:61` | `http_perform_winhttp`（Windows 专属，不在本轮） |

- **四个路由文件现在是「一个文件 = 一个顶层函数」**：`server_routes_config.cpp` 1052 行 / 1 个定义，
  `server_routes_chat.cpp` 1043 / 1，`server_routes_session.cpp` 708 / 1。上一轮切开了文件，但**函数本身没切**。
- 重复：**472 组**重复的 6 行窗口（去空白后合计 ≥120 字符），折算**约 3,228 行**是多余副本；
  热点文件 `server_routes_config.cpp` 68 组、`tools_search.cpp` 62、`workspace_bundle.cpp` 56、
  `server_routes_workspace.cpp` 54、`server_routes_session.cpp` 52、`server_routes_chat.cpp` 47。
  最极端的一处：`server_routes_memory.cpp` 里同一段 6 行样板出现在 **11 个**位置。

### 1.3 与「精简」有关的既有约束（别踩）

- `400` 的处置**顺序**是有意义的（`stream_options` → 上下文溢出 → 图片被拒 → 尾块被拒，见 `agent.md`），
  任何重排都会被 mock 测试抓住——`run_turn` 一动就撞这条。
- `web/` 嵌在构建期（改了必须重建二进制）；本轮不碰 `web/`、`sched/`、`tests/` 的语义。
- 上一轮实测：拆文件**不降总行数**（`workspace.cpp` 4866 → 四个文件合计 4875 行）。行数要降只能靠去重/删码。

---

## 2. 目标（可测）

把「精简」拆成四个可分别验收的维度——**做到哪一档由用户拍板（N2）**，下表是建议值，不是结论。

| # | 维度 | 基线 | 建议目标（待确认） | 度量口径 |
| --- | --- | --- | --- | --- |
| M1 | 单函数体量 | ≥300 行 17 个；最大 1470 | ≥300 行 ≤4 个；`run_turn` ≤400 | 附录 A.2 |
| M2 | 单文件体量 | ≥1500 行 7 个；≥1000 行 16 个 | 无 ≥1500 行；≥1000 行 ≤9 | 附录 A.1 |
| M3 | 重复样板 | 冗余 ≈3,228 行 | ≤1,200 行 | 附录 A.3 |
| M4 | 总行数 | 59,161 | ≤54,400（-8%） | 附录 A.1 |

> M4 是**结果指标**，不是手段：只搬代码/拆函数，总行数几乎不动；只有 M3（去重）与删死代码（§5 C7）会降行数。
> 这也是 N1 必须先定的原因。

---

## 3. 范围

### 3.1 这次做

1. `src/` 下 C++ 的**函数内拆分**（超长函数切子函数 / 按阶段切）与**文件切分**（沿用 R2、R3）。
2. 把重复样板抽成共用 helper（同文件内或 `*_internal.h`），**等价替换**，不改行为。
3. 死代码清理：**只删能证明「无引用、无入口、无测试依赖」的**，并且逐个点名（§5 C7）。
4. `CMakeLists.txt` 里为新增源文件补一行（拆分的必要副作用，不算「改配置」）。

### 3.2 这次不做

- 不改任何**对外契约**：HTTP 路径/方法/状态码、JSON 字段名与结构、SSE 事件名、工具名与 schema、
  CLI 参数、配置文件键名、错误码与错误文案、日志格式。
- 不改**行为**：不加功能、不做性能优化、不改并发模型、不改依赖（不新增第三方库、不换 httplib/nlohmann）。
- 不碰 `web/`、`sched/`、`tests/`、`docs/` 的语义（仅为文件清单做必要路径更新可以，见 N8）。
- 不做架构重新分层（不引入新抽象层、不重划 `Workspace`/`ApiServer` 的职责）。
- 不动隧道协议、MQTT 主题、认证与证书逻辑（只做函数内部的机械拆分；隧道进不进本轮见 N5）。
- 不拆 Windows 专属代码（`http_winhttp.cpp` 等），除非 N6 另有要求。
- 不升版本号、不发版（版本号改动属发版流程）。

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

## 5. 候选清单（按证据强度排序，取舍与顺序待 N1 确认）

| # | 对象 | 现状证据 | 建议做法（不含实现细节） | 本条怎么验收 |
| --- | --- | --- | --- | --- |
| C1 | `Agent::run_turn`（1470 行） | 全仓最长；一轮的准备、provider 调用、工具循环、收尾、错误处置全在一个函数 | 按「一轮的阶段」切子函数，**阶段顺序与 400 处置顺序不动** | 定义集合不变（A3）；`smoke_compaction_overflow`、`smoke_effort_chain`、`smoke_agent_doc` + e2e 的 chat/工具用例；C1 专项：同一请求改动前后 SSE 事件序列逐条相同（A5） |
| C2 | 七个巨型 `install_*_routes`（1044/1036/700/529/516/450/351） | 上一轮只切了文件，函数没切 | **同一文件内**按 URL 前缀/资源切子函数，注册顺序与 handler 内容不变 | 每个路由：`curl` 同一请求，改动前后 `status` + JSON 键集合 + 关键字段值一致；`smoke_api_docs`、`smoke_error_catalog`、`smoke_bind_urls` |
| C3 | 路由样板重复（`server_routes_memory.cpp` 同一 6 行块 ×11；全仓冗余 ≈3,228 行） | 附录 A.3 | 抽 helper（取工作区或 404、取 JSON body 或 400、分页参数解析…），重复块替换成一次调用 | 定义集合不变；C2 的接口对比全绿；**且**同一批 4xx 用例的 `error` 文案逐字相同（`smoke_error_catalog` 兜底） |
| C4 | 隧道两个 `main`（1446 / 378）+ `peer_loop` 351 + `run_account_command` 303 | 独立 CMake 工程；`install`/`usage`/子命令解析混在 `main` 里 | 按子命令/阶段切函数；**不动协议、认证、证书** | `cmake --build build/tunnel -j8` 零错误；`python3 tests/smoke_tunnel.py $(pwd)/build`；`smoke_broker_*` 系列 |
| C5 | `AppConfig::load` 339 + `config.cpp` 1299 | 一个函数读完所有配置段 | 按配置段切子函数（provider / settings / mcp / 隧道…），**解析顺序与默认值不变** | `smoke_config_quickstart`；同一份 `config.yaml` 改动前后 `GET /api/config`（脱敏后）逐字一致 |
| C6 | `html_export.cpp` 1692 / `export_conversation_html` 234 | 模板拼接与转义混在一起 | 模板拼接段与转义 helper 分开；**输出字节不变** | `smoke_export_html`、`smoke_export_merge`；同一会话导出文件 `sha256` 改动前后相同 |
| C7 | 死代码 | 目前**没有**可信清单（只查过 `grep TODO/FIXME`，0 条） | 先用 `-Wunused-function/-Wunused-variable` 与引用计数找候选，**逐个列名字**给用户确认再删 | 构建零新增 warning；删除清单逐条附「无引用证据」；全量 smoke + e2e 不新增失败；A3 允许的差异只含清单里的名字 |
| C8 | `server_internal.h` 2624 行 | 一个内部头装着 8 个路由模块共享的一切 | 按域拆成几个内部头（只搬声明），或收紧到「谁用谁声明」 | 编译零错误；A3 不变；`smoke_api_docs` 等 |
| C9 | `main.cpp` 1060 / `tea_agent_main` 556、`mcp.cpp` 1265、`platform_fs.cpp` 1147、`util.cpp` 1065 | 次一级体量 | 只做函数内拆分，不新增文件（除非 N3 同意） | 构建 + smoke 全量；`--help` 输出逐字不变 |

**建议推进顺序**（先拿最痛的两处，且各有强用例兜底）：C1 → C3（顺带覆盖 C2 的样板）→ C2 → C8 → C5 → C4 → C6 → C7 → C9。
**每完成一项就停、验、提交**，不要在一个提交里混两项。

---

## 6. 验收标准（每条写清输入、动作、期望）

> 通用前置：`git log` 里能找到本项的提交；提交信息含本项编号与验证结果；工作区无其他会话的改动混入。

**A1 构建（主工程）**
输入：改动后的工作树。动作：`cmake --build build -j8`。
期望：退出码 0；错误 0；**新增 warning 0**（与改动前同一命令的 warning 集合比较）。

**A2 构建（隧道工程）**
输入：同上。动作：`cmake --build build/tunnel -j8`。期望：退出码 0，错误 0。

**A3 定义集合不变（每个拆分提交必做）**
输入：改动前 `HEAD` 与改动后工作树各构建一次。
动作：按附录 A.4 各导出一份「已定义符号名集合」并 `diff`。
期望：**两份完全相同**；若本项含 C7 删死代码，差异必须**只含清单里点过名的符号**。

**A4 回归不新增失败**
输入：改动后的 `build/bin/tea_agent`。动作：`setsid .tea_agent_run/scripts/run_suite.sh smoke`（必须后台，见 `agent.md`）。
期望：与基线相比**新增失败 0**；基线已知失败逐条写出（格式：`<用例名> —— 改动前同样失败，原因：…`）。
隧道项另跑 `python3 tests/smoke_tunnel.py $(pwd)/build`，同口径。

**A5 行为一致（C1/C2/C3/C5/C6 各录一次）**
输入：`tests/fixtures/` 里现成的 workspace + 一串固定请求。
动作：改动前二进制录一遍响应，改动后同一串请求再录一遍。
期望：HTTP `status`、JSON **键集合与值**、SSE **事件序列（type + 顺序）**逐条相同；
天然不同的字段（时间戳、随机 id、耗时）不比较，且在验证记录里写出字段名。

**A6 量化指标达标**
输入：改动后的 `src/`。动作：附录 A.1/A.2/A.3 的测量。
期望：达到 §2 里**最终确认过的** M1~M4 数值（未确认前本条不成立）。

**A7 提交纪律**
输入：一个改动。动作：`git show --stat`。
期望：一个提交只碰一类东西（一个文件拆分 / 一类重复去重 / 一份死代码清单）；
`git add` 只点名本项文件；提交信息含「为什么 + 怎么保证等价 + 验了什么」。

**A8 对外契约不变（抽样）**
输入：改动后的二进制。动作：`GET /api/tools`、`GET /api/config`（脱敏）、`tea_agent --help`。
期望：三处输出与改动前**逐字相同**（工具顺序尤其不能变，见 R3）。

**A9 文档路径同步（若 N8 为「要」）**
输入：改动后的 `src/` 文件清单。动作：`grep -rn "src/[a-z_]*\.cpp" docs/ tea_a2_agent.md`。
期望：指向被删/改名文件的引用为 0；新文件出现在相应清单里。

---

## 7. 非功能需求

- **可读性优先于行数**：拆出来的函数名字要能说清「干什么」；不允许为了一两行服务的包装函数。
- **不引入新依赖、不改编译选项**；主工程全量构建时间增幅 ≤10%，`build/bin/tea_agent` 体积增幅 ≤2%。
- 新增代码的软约束：**单文件 ≤1200 行、单函数 ≤300 行**（存量按 M1/M2 逐步收）。
- `*_internal.h` 只放「确实被两个以上模块用到」的东西，且标 `inline`（沿用 R2）。
- 改动必须能在本机（Linux）完整验证；Windows 专属代码不拆。

---

## 8. 风险

| # | 风险 | 影响 | 缓解 |
| --- | --- | --- | --- |
| K1 | `run_turn` 的 400 处置顺序/状态机被无意重排 | 重试、压缩、图片拒绝等路径行为变化，mock 测试红 | 只做「整块搬进子函数」，不调顺序；A5 的 SSE 序列对比 |
| K2 | 去重时把「看着一样、其实不同」的样板合并（错误码/文案/边界差一点） | 4xx 语义变化，用户可见 | 合并前逐块 diff；`smoke_error_catalog` + A5 |
| K3 | e2e 在本机跑不了（无 `pwsh`，`tests/e2e.ps1` 是 PowerShell） | 覆盖率下降，回归只靠 smoke | N6 明确口径 |
| K4 | 上一轮已知红的 e2e 用例（`tea_a2_agent.md` 目录完整性，`tests/e2e.ps1:856`）被当成新问题 | 误报、返工 | A4 的基线失败清单写进每次提交信息 |
| K5 | 拆分把「文件内私有」的函数搬进共享头，破坏封装 | 后续改动面变大 | 只在同一模块内共享；跨模块共享要单列理由 |
| K6 | 行数指标驱动出「为减行数而压行」的代码 | 可读性下降 | M3/M4 只作结果指标；评审以「函数是否更好读」为准 |
| K7 | 工作量误判：C1 一项就可能吃掉大部分时间 | 半途而废、留下半拆状态 | 每项独立成提交，先做收益/风险最划算的 C1+C3 |

---

## 9. 待确认问题（N1~N9，未答复前不动手）

**N1 优先维度**：按哪种为主——(a) 拆超长函数/文件（结构，行数基本不变）、(b) 去重（行数会降）、(c) 删死代码（行数会降，先要清单）？还是三条都做、按 §5 建议顺序推进？

**N2 量化目标**：§2 的 M1~M4 建议值（≥300 行 ≤4 个、无 ≥1500 行文件、重复 ≤1200 行、总行数 ≤54,400）采纳吗？或给数字 / 「不设数字，看着顺眼为止」。

**N3 新增文件**：允许为拆分新增 `.cpp`（`CMakeLists.txt` 加一行）和 `*_internal.h` 吗？（上一轮允许，已有 `workspace_internal.h` / `server_internal.h` / `tools_internal.h`。）

**N4 等价标准**：去重时允许**改写内部实现**（合并等价分支、换循环写法）吗？还是必须「零语义改动」——只搬代码、只抽 helper、只删重复副本？

**N5 隧道是否在范围内**：`tunnel_sidecar.cpp` / `tunnel_broker.cpp` 是独立 CMake 工程、单独二进制、验证成本更高。本轮拆吗？不拆则 C4 移出。

**N6 验证口径**：本机**没有 `pwsh`**，`tests/e2e.ps1` 在这里跑不了。以「两个工程构建 + `run_suite.sh smoke` + 定义集合不变 + A5 行为对比」为准可以吗？还是必须由 Windows 那台跑完 e2e（158/159，已知红 1）才算过？

**N7 提交/推送节奏**：一项一个提交、每项验完就 push，还是攒一批？推送前按仓库约定 `git fetch` + `git rebase origin/main`。

**N8 文档同步**：拆分改名后，`docs/` 与 `tea_a2_agent.md` 里指向旧路径的行（如 `src/agent.cpp:1349`）顺带改，还是最后一次性清？

**N9 收工线**：这一轮做到哪儿算完——只做 C1~C3（最痛的三处），还是按 §5 顺序推到 C9？

---

## 附录 A：测量命令（只读，可复现）

A.1~A.4 用下面这份脚本（本轮临时放在 `/tmp/measure_cpp.py`，**不入库**；想长期留着就放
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

# A.4 已定义符号集合（拆分前后各导一份再 diff）
nm -C --defined-only build/CMakeFiles/tea_agent.dir/src/*.o \
  | awk 'NF>2 { $1=""; print }' | sed 's/^ *//' | sort -u > /tmp/defs_after.txt

# A.5 构建与回归
cmake --build build -j8
cmake --build build/tunnel -j8
setsid .tea_agent_run/scripts/run_suite.sh smoke > /tmp/suite.log 2>&1 &
python3 tests/smoke_tunnel.py "$(pwd)/build"
```

> 附录里的数字只对 `e8c9e52` 这个基线成立；实现前按 A.1~A.4 复测一遍再动。
