# 工作区与运行时存储

## 工作区与运行时存储

每个工作区在自己目录下有一个 `.tea_agent_run/`，agent 的全部状态都在里面：

```
<workspace>/.tea_agent_run/
├── meta.json                 # 工作区元信息
├── logs/agent.log            # 该工作区日志
├── sessions/
│   ├── index.json            # 会话索引（标题/时间/条数）
│   └── <session_id>.json     # 完整会话（reasoning、工具调用与结果；分叉会话带 forked_from/fork_turn）
├── memory/memory.json        # 长期记忆（结构化条目）
├── journal/YYYY-MM-DD.md      # 日记层：一天一页（见 [memory-design.md](memory-design.md)）
├── knowledge/<slug>.md        # 主题层：一主题一页；knowledge/index.md 是它们的目录
├── agent.md                  # 本工作区的经验（注入 prompt，见下）
├── system_prompt.md          # 工作区级 system prompt 覆盖（空 = 用默认，见下）
├── roles/<id>.yaml           # 角色（阶段档案）：人设 + 规矩 + 边界，见下
├── scripts/                  # 可复用脚本，跨会话保留
├── merges.jsonl              # 合并记录（tools/merge_work_area.py 每次合并留一行）
├── trajectories/<sid>.jsonl  # 每轮轨迹，一轮一行（见 [轨迹](api.md#轨迹每一轮实际做了什么的审计记录)）
├── tmp/                      # toolkit_exec 的临时脚本
└── artifacts/                # 预留产物目录
```

### 并发：同一个工作区可以同时跑好几轮

每个进行中的轮次都有自己的 worker 线程，`turns` 表按 session id 索引，所以在同一台设备上
**不同会话可以真正并行**（实测三个会话同时对话，事件确实交错）。但上面这些状态文件几乎都是
「读文件 → 改一处 → 整份写回」，两个轮次同时写就会互相覆盖。修法是两条：

**1. 一个进程级的锁，护住所有 read-modify-write**

```cpp
// src/workspace.cpp
std::recursive_mutex& state_mutex();      // 进程级；recursive 是因为入口互相调用
using StateLock = std::lock_guard<std::recursive_mutex>;
```

`memory.json`、`sessions/index.json`、`settings.yaml`、`agent.md`、会话文件、workspaces.json
的写入点全部进这把锁。为什么是一把全局锁而不是每个 `Workspace` 一把：`Workspace` 对象很便宜、
每个请求都会新建，而且两个对象完全可能指向同一个目录——per-object 锁等于没锁。临界区只碰几 KB
JSON，相对一次模型请求可以忽略。

**2. 写入走「临时文件 + rename」**

```cpp
bool write_file_atomic(const std::string& path, const std::string& data, std::string* err);
// 写 <path>.tmp-<pid>-<n>，然后 rename 覆盖 <path>
```

`write_file` 原来是 `CREATE_ALWAYS`（先截断再写），并发读者可能读到半个 JSON，进程在中间
崩掉会整份丢失。rename 是原子的：读者要么看到旧的完整文件，要么看到新的完整文件。临时文件放在
目标旁边（rename 只在同一文件系统内原子，`%TEMP%` 经常是另一个盘）。

会话轨迹（`trajectories/*.jsonl`）另有一套：它是追加写的，为省 IO 会**原地刷新最后一行**，
所以读函数也拿同一把文件锁，避免读到写了一半的行。

**代价**：同一工作区的两轮在「落盘」这一刻会互相等几微秒，其余时间完全并行。

**3. 传输层也要跟得上：SSE 占用的是 HTTP 线程**

`cpp-httplib` 给每个请求分配一个线程，而一条 SSE 会一直占用它直到这一轮结束。线程池原来是写死的
32 个，于是"同时跟 32 个窗口"就等于"服务器不接受任何新请求"（实测 `/api/health` 超时）。
现在池子是 `ThreadPool(16, TEA_AGENT_HTTP_THREADS_MAX=128, 1024)`：基础 16 个常驻，按需增加，
空闲 3 秒回收；单个轮次的跟随者上限 8，同时在跑的轮次上限 24。写超时也从 10 分钟收到 2 分钟，
一条死连接不能扣着一个线程那么久。

**回归测试**：`python3 tests/smoke_concurrency.py`（13 项）。它同时发 24 个 memory 写入、
16 个会话创建，中间还挂着一轮正在跑的对话，最后核对「每个 200 都在盘上」「index.json 与
会话文件一一对应」「没有残留 `.tmp-*`」。用修复前的二进制跑会挂 4 项——24 个写入只剩 2 条。

### 记忆的权重：会衰减，也会被重申加强

`memory.json` 的条目不只是文本，还带一个权重。**年龄按绝对时间算**（从 `decay_anchor`
起，被读取、被注入都不刷新它），半衰期 14 天：

    weight_effective = weight_base × 0.5^(age / 14 天)

| 档位 | 条件 | 怎么注入 |
| --- | --- | --- |
| 手动 | `source=user` | `w=1`、永不衰减、**每轮全注入**（≤20 条，不占强档预算） |
| 强 | `≥ 0.75` | 每轮注入，按权重降序取前 24 条 |
| 中 | `0.5 < w < 0.75` | 按相关性注入 ≤14 条（与最近一条用户消息 / 本轮任务做 2-gram 覆盖率，≥0.30；一条都不命中时按权重降序） |
| 弱 | `≤ 0.5` | 每轮抽 2 条（伪随机，`seed = 工作区 id + UTC 日期`，按权重加权） |

- **谁写的决定永久的还是不永久的**：记忆页 / `POST /api/workspaces/{id}/memory` 是**人**
  写的（`source=user`）；`toolkit_memory op=add` 是 **agent** 写的（`w0=0.90`，会衰减）。
- **相似就合并，不新增**：归一化后完全相同，或 `min(长度) ≥ 12` 且 2-gram Jaccard ≥ 0.60
  且共享 2-gram ≥ 6 时合并；**数字不同的两条不算相似**（「端口 8080」和「端口 9090」是两个
  事实），长度 < 12 的短记事只认完全相同（否则 `note-00` / `note-01` 会被并成一条）。合并后
  `w_base = min(1, max(两条) + 0.20)`，年龄基准一并前移——**最多 24 小时一次、累计 6 次**：
  重申能让一条记忆活下来，但不是无限续命。agent 的条目采用新表述；**手动条目永远保留用户
  的原文**，agent 的表述进 `merged_from`。
- **条数上限**：手动 ≤ 20（超出时挤出「最久没被确认」的一条），自动 ≤ 100（超出时淘汰
  `weight_effective` 最低的，平手淘汰更久没被确认的）。挤出不等于消失：被挤出的条目写进
  `memory/evicted.jsonl`（保留最近 200 行），`GET …/memory` 的 `evicted` 和记忆页的
  「已挤出」都能查。
- **老文件直接能用**：没有 `source` / `weight_base` 的条目按「人写的、永久」解释，`GET`
  不改写磁盘；下一次写入才把这些字段固化下来。
- 回归：`python tests/smoke_memory_weights.py`（见文件头的清单）。

### agent.md：工作区的「经验」，而不只是「事实」

`memory.json` 记的是**事实与偏好**（「这个项目用 yarn，不用 npm」）；`agent.md` 记的是
**怎么在这个工作区干活**，由 agent 自己维护：

- 踩过的坑：`- 2026-… cargo test 需要先导出 TEA_ARCH，否则链接失败`
- 可复用的命令/脚本：临时写的一次性验证脚本放进 `.tea_agent_run/scripts/`，把路径记在这里
- 项目约定：生成代码的位置、测试怎么跑、哪些目录别碰

它和 `instructions.md` 的区别是**谁写**：instructions 是人写给 agent 的硬规则，进程生命周期内
只读一次（保证 prompt 前缀稳定）；agent.md 是 agent 写给下一个会话的，每轮读取，所以同一轮里
`toolkit_agent_doc op=append` 之后，后续那次模型请求就已经能看到新条目。

默认模板给出四个小节（Overview / Commands & scripts worth reusing / Pitfalls / Conventions）。
两条硬约束：

- **有上限**：文件 32 KB，注入 prompt 的那部分再截到 6 KB。超过上限时 `op=append` 直接报错并
  要求用 `op=replace` 合并/删除过期条目，绝不静默把 prompt 撑大。
- **截断留头也留尾**：注入副本超预算时，头部（索引）与尾部（最新的条目）都保留，中段省略——
  `op=append` 写在文件末尾，只留头的话新写的条目反而第一条就消失。
- **它是索引，不是文档**：一行一条，写清「是什么」+「细节在哪」（文件、小节、记忆条目）。
  细节写在被指向的地方；写在这里的段落每轮都要付钱。
- **可人工维护**：内置 UI 的「记忆」页上方就是它的编辑框（带未保存提示与还原），
  `GET/PUT /api/workspaces/{id}/agent-doc` 也能直接读写；文件本身就是纯 Markdown，
  用编辑器改也行。

### system prompt：工作区可编辑的人设

`<workspace>/.tea_agent_run/system_prompt.md` 是该工作区的 system prompt 覆盖，和
`instructions.md` 分开：instructions 是**追加**的硬规则，这个文件则**整体替换**默认人设
（「You are tea_agent…」那一段）。环境探测、工作区指令、agent.md、记忆等小节仍然自动追加在
后面，所以它只决定「你是谁、按什么风格工作」。

优先级从具体到通用：

1. `<workspace>/.tea_agent_run/system_prompt.md`（每次请求重新读取）；
2. 该工作区 `settings.yaml` 的 `system_prompt`（打开工作区时加载）；
3. 机器级默认（`tea_agent.yaml` 的 `system_prompt`，否则内置规则）。

内置 UI 的「设置 → 系统提示词」提供编辑框、还原、恢复默认和「预览」（完整拼好的提示词），
`GET/PUT /api/workspaces/{id}/system-prompt` 也能读写。因为第 1 项每轮重新读取，**保存后
下一次模型请求就生效**，不用重启，也不用改会话。文件上限 64 KB，超限直接 400/报错，不会
悄悄撑大每一轮请求。

编辑框里显示的一直是**当前真正生效的人设**：有工作区覆盖就是覆盖内容，没有就是默认提示词
（不是空的输入框）。接口里对应的字段是 `current_prompt` 与 `source`
（`workspace` / `settings.yaml` / `builtin`），`content` 仍然是磁盘上那份覆盖（空 = 没有）。
因此：

- 打开面板就能看到模型此刻拿到的人设；改一个字保存即成为本工作区覆盖；
- 「恢复默认」把编辑框换回默认文本，保存后服务端发现内容与默认一致，就删除覆盖
  （`system_prompt.md` 变成空文件）——以后机器级默认改了，这里还会跟着变；
- 保存空白（或与默认完全相同的文本）同样等于「没有覆盖」，不会把今天的默认值钉死在
  工作区里。

### 角色：这个工作区的「阶段档案」

一个项目往往分阶段：先分析，再设计，再开发，再测试。每个阶段想要的东西不一样——
分析阶段只想读代码，开发阶段要能改文件，测试阶段只想跑测试还不能提交。**角色**就是
把这些差异写成一份可切换的档案：

```
<workspace>/.tea_agent_run/roles/<id>.yaml    # 角色定义（一份一个文件）
<workspace>/.tea_agent_run/settings.yaml       # settings.role: <id>（当前角色）
```

一份角色是 YAML：

```yaml
name: 开发                      # 显示名（省略就是 id）
description: 写代码、跑测试        # 一句话说明
system_prompt: |                # 替换人设（整体替换默认人格那一段）
  你是本项目的开发者：先读代码，再改代码。
checklist: |                   # 本阶段的规矩，追加在人设之后
  改代码前先跑一次现有测试。
tools:                         # 这一阶段能用的工具（省略 = 不额外限制）
  - toolkit_exec
  - toolkit_file
  - "mcp__*"                    # 结尾的 * 表示一族工具
read_only: true                # 只读阶段：文件工具不能写、建、删、移动
exec:                          # 这一阶段的命令围栏
  deny:
    - "git push *"
model:                         # 这一阶段用哪个模型（省略 = 用机器的默认）
  provider: deepseek
  model: deepseek-chat
limits:                        # 这一阶段的预算（省略 = 用机器的上限）
  max_iterations: 120
reasoning_effort: low          # 这一阶段钉死思考档位（省略 = 用模型/机器的设置）
```

- `tools` 里的一项要么是工具名，要么是**一族**（结尾一个 `*`，例如 `mcp__*` 是所有
  MCP 服务器的工具）。清单与调用方给的取交集，角色只能让它更短。
- `read_only: true` 是**工具层**的保证：`toolkit_file` 的 write/append/mkdir/delete/move
  一律被拒（不只是提示词里说一句「别改文件」）。
- `reasoning_effort:`（`low` / `medium` / `high` / `xhigh` / …）钉死这一阶段的思考档位：
  它**压过**模型级与全局设置，但**压不过**这一轮请求体里显式给的 `reasoning_effort`
  （调用方更具体）。模型没声明 `supports_reasoning: true` 时这个字段不上线
  （不认识的字段会让网关回 400）。
- 一个文件也可以写**好几个**角色（YAML 的列表，每一项自己带 `id:`）——一份文件一个角色
  是为了好编辑，列表是给人一口气写完五个角色用的：

```yaml
- id: analysis
  name: 需求分析
  read_only: true
- id: dev
  name: 开发
  tools: [toolkit_exec, toolkit_file]
```

角色文件**只放在工作区里**（没有全局角色库）：同一个工作区里的阶段是这个项目的事。
机器级 `tea_agent.yaml` 里也可以写 `role:`，那只是**默认指针**，角色文件仍然要在
工作区里存在，否则每一轮都会在日志里说「这个角色不存在」。

四条规则：

1. **只有使用者能切**。网页里是你，另一个 a2 用 API 驱动这台机器时也是你。**agent 自己
   没有这个工具**——能自己升格的阶段，也能自己松绑。
2. **切换从下一轮生效**。角色在一轮开始时定下并冻结：正在跑的那一轮保持它开始时的角色，
   不会中途换人设。指针每轮开始时重读，所以切换不用重开工作区。
3. **角色只收紧，不放宽**。工具是「角色允许的」∩「调用方允许的」，命令要同时过了角色
   的围栏和这一轮自己的围栏，预算取更小的那个，模型是调用方没点名时才用角色指定的。
   工作区的设置永远压得住角色。
4. **agent.md 不按角色拆**。经验（构建命令、目录约定、路径陷阱）大部分与阶段无关，
   拆开就变成几份互相看不见的碎片。经验的**归属**记在角色上（谁在哪个阶段踩的坑），
   但文件只有一份。

一层角色块的顺序（拼在 persona 之后）：

```
Current role: 开发 (dev) - 写代码、跑测试
Rules of this stage:
改代码前先跑一次现有测试。
Tools available in this stage: toolkit_exec, toolkit_file
Commands this stage must not run: git push *
```

接口：

| 接口 | 干什么 |
| --- | --- |
| `GET /api/workspaces/{id}/roles` | 列出这个工作区的角色：`roles[]`、`current`（当前角色）、`errors`（读不出来的角色文件） |
| `GET /api/workspaces/{id}/roles/{name}` | 一个角色的解析结果 + 原始 YAML（`content`）；内置模板没有文件，`content` 是模板本身 |
| `PUT /api/workspaces/{id}/roles/{name}` | 写角色：`{"content":"<YAML>"}`。**先解析再写**：读不出来的角色文件不会落盘 |
| `DELETE /api/workspaces/{id}/roles/{name}` | 删角色（删的是**工作区里的文件**；内置模板删不掉：它不是文件）；当前角色指向它时，指针一并清掉 |
| `POST /api/workspaces/{id}/roles/{name}/copy` | **复制**一个角色成新的（`{"as":"新id"}`，不给就自动取 `<id>-copy`）；副本是工作区里的普通角色 |
| `POST /api/workspaces/{id}/role` | **切换**：`{"role":"dev"}`（空串 = 取消角色）。写进 settings.yaml，下一轮生效 |
| `POST /api/chat` | 额外可带 `role`：**这一轮**用哪个角色，不动工作区的指针；角色不存在 → 400 |

网页上：顶栏有一个「角色」徽标（和「模型」一样是下拉），点一下换角色；「设置 → 角色」
里可以新建、编辑（YAML）、删除、设为当前。

### 内置的六个角色

agent 自带六个角色，**它们是程序里的模板，不是工作区里的文件**：工作区只放你自己做的
角色。要改内置角色，先**复制**一份（`POST /api/workspaces/{id}/roles/{name}/copy`）——
副本落在 `roles/<新id>.yaml`，是**普通角色**（可写、可删、能当当前角色），显示名带
「（副本）」；复制拿到的永远是**原始模板**。工作区里有一个与内置角色**同名**的文件时，
那个文件就是你的版本（盖住模板）；删掉它，模板就回来。内置角色本身**不能删**
（它不是文件）。

| id | 名字 | 干什么 | 结构化的限制 |
| --- | --- | --- | --- |
| `analysis` | 需求分析 | 澄清需求、定义范围、拆用户故事、识别风险与验收标准 | 能写文件（产出需求说明）、能 `git add/commit/push`；围栏挡住 `rm` / `git reset` / `git clean` 与**强推** |
| `design` | 项目设计 | 把已确认的需求变成架构、模块、接口、数据模型与技术方案 | 能写文件、能 `git add/commit/push`；围栏挡住 `rm -rf` / `git reset` / `git clean` 与**强推** |
| `dev` | 开发 | 按需求与设计实现代码，保证可运行、可读、可测 | 能 `git add/commit/push`；围栏只挡**强推**；工具表里带 `mcp__*`（扩展层的工具照常用） |
| `test` | 测试 | 测试计划、用例、执行验证、缺陷报告、回归跟踪 | 能写测试代码与报告、能 `git add/commit/push`；围栏挡住 `git reset --hard` 与**强推**；工具表里有 `toolkit_load_image`（核对界面截图） |
| `abab` | 阿巴阿巴 | 只回答问题：能记事、能看图 | 工具表只有 `toolkit_memory` + `toolkit_load_image` 两个；`reasoning_effort: low` 把思考档位钉死；没有围栏（它压根不能跑命令） |
| `ops` | 运维 | 部署、监控、告警、日志、容量、安全与回滚 | **git 只读**：能 `status` / `diff` / `log` / `show`，不能 `add` / `commit` / `push` / `pull` / `merge` / `rebase` / `reset` / `checkout` / `stash` / …；工具表里有 `toolkit_load_image`、`toolkit_fleet`（机群） |

每个角色的「工具/能力」清单是按 a2 **真实存在**的工具写的
（`toolkit_exec` / `toolkit_file` / `toolkit_workspace_search` /
`toolkit_history_search` / `toolkit_memory` / `toolkit_todo` / `toolkit_task` /
`toolkit_agent_doc` / `toolkit_load_image` / `toolkit_search` / `toolkit_fetch` /
`toolkit_exec` / `toolkit_fleet`），写一个 a2 没有的工具，模型是没法照做的。

> 围栏是**前缀匹配**：模式 `"git push *"` 匹配 `git push origin main`，但**不**匹配
> `sudo git push …`，也**不**匹配 `git push --force-with-lease …`（安全变体，故意放行）。
> 围栏是「阶段不许做」的声明，不是沙箱 —— 所以提示词里也写明了「推之前先 `fetch` +
> `rebase`，不要 `--force`」。

回归：`python3 tests/smoke_role.py`、`node tests/ui_role.mjs`。

### 只读的工作区：路径在，写不进去

工作区**能读**不等于**能用**：会话、日志、记忆都在 `<工作区>/.tea_agent_run/` 里。进程
被沙箱框住（只允许写某一个目录）、目录在只读挂载上、或者 ACL 里有拒绝项时，路径在、
内容读得到，但会话写不进去。

这种工作区在列表里会标出来（下拉里那一行写「只读」，悬停能看到原因）：

```bash
curl -s http://127.0.0.1:8383/api/workspaces | jq '.workspaces[] | {name, writable, write_error}'
# {"name":"proj","writable":true}
# {"name":"locked","writable":false,"write_error":"cannot create /srv/locked/.tea_agent_run: Windows error 5: 拒绝访问。"}
```

`writable` 是**真的写了一次**才知道的（在 `.tea_agent_run` 里建目录、试写一个临时文件），
不是猜的；`write_error` 带着操作系统自己的话。

添加工作区时如果写不进去，这条登记**照样加上**（路径本身是对的），但回答里带 `warning`，
把两件「以后才会出事」的事当场说清楚：

- `the workspace cannot be written to: …`：工作区登记成功，但里面的会话都会失败；
- `the workspace index could not be saved (…)`：索引 `workspaces.json` 没写成功，
  **这次登记重启后就没了**——换个能写的目录、或者给进程写权限，再重新添加一次。

回归：`python tests/smoke_workspace_writable.py`（6 项）、
`python tests/smoke_workspace_add_warning.py`（16 项）。

### tea home 写不进去：启动时就说

家目录是用户自己的，进程理应能往里写。但**沙箱**（或者低完整性级别的进程）会拦下来：
ACL 看着是「完全控制」，Windows 的强制性完整性控制却不许低完整性进程写高完整性对象，
报错是 `Windows error 5: 拒绝访问`。这种情况以前只有日志里一句 WARN，界面上完全看不出来。

现在启动时就会检查一次，并在横幅和控制台里直说：

```
warning: the tea home is not writable: C:\Users\Hetin\.tea_agent
         (cannot open for writing: ... (Windows error 5: 拒绝访问。))
         the workspace index and the global log cannot be written;
         point --tea-home at a writable directory, or start the agent
         with normal integrity (a low-integrity process may not write there).
```

- 横幅里多一行 `Tea home    : …   NOT WRITABLE: <原因>`；
- `GET /api/health` 带 `tea_home_writable` 与 `tea_home_error`，网页顶部挂一条横幅；
- **两条出路**：把 `--tea-home` 指到一个写得进去的目录（agent 的状态可以放在工作区里，
  例如 `<工作区>/.tea_agent_run/home`），或者用正常完整性级别启动这个进程。

### 写不进去的项目，照样能当工作区用

项目目录写不进去（沙箱、只读挂载、ACL 拒绝项）时，**运行数据不必跟着项目走**：
会话、日志、记忆、`agent.md` 会搬到 tea home 里的 `<tea_home>/workspaces/<工作区 id>/`，
这个工作区照常能开对话、能搜索、能记笔记。列表里那一行的悬停提示会写明运行数据在哪儿，
`GET /api/workspaces` 的 `run_dir` 字段也指向它（索引里记着，重启后不变）。

搬过去的是**新数据**：项目里原来那份 `.tea_agent_run` 留在原地，不会被自动搬走。

项目文件**本身**的写入仍然由操作系统说话——app 改不了那个（**用正常完整性级别运行进程**
才行；别去降目录标签，理由见下一节）。

### 被沙箱框住时：别用降标签来换写权限

进程被沙箱框住（只能写某一棵目录）时，它写别处会得到 `Windows error 5: 拒绝访问`——
而 ACL 看着是「完全控制」，因为挡住它的**不是权限，是完整性级别**：Windows 不许低完整性
进程写高完整性对象（no write up）。家目录、别的项目目录默认都是 medium，所以写不进去。

**不要为了让低完整性进程写得进去，就把目标目录的标签降到 Low**（`icacls /setintegritylevel
"(OI)(CI)L"`）。副作用很硬：标签成 Low 之后 Windows 会把这些目录里的文件当成「来自 Internet」
——从资源管理器或开始菜单启动里面的任何东西都弹一次「打开文件 - 安全警告」（未知发布者），
文件复制出去也带着这份名声；家目录降一次，就是**每个**程序都弹一次（这台机器上真出过一次）。

按代价从低到高：

- **用正常完整性级别启动这个进程**：`scripts/start-local.ps1` 继承你启动它那个 shell
  的级别（从资源管理器/自己的终端起，就是正常的；被沙箱的启动器拉起来，就是 low）。
- **让运行数据离开项目**：只读的项目照样能当工作区用——运行数据（会话、日志、记忆）会搬到
  tea home 里的 `<tea_home>/workspaces/<工作区 id>/`，见上一节。
- **真要临时放行，也得回滚**：只降你确实要写的**子目录**，绝不降 `C:\Users\<你>`；用完拿
  `scripts/restore-normal-integrity.cmd <目录>`（管理员运行）把标签设回 Medium、撤掉那条
  `S-1-16-4096` 授权。

### 合并两个工作区：把一份 `.tea_agent_run` 并进另一份

工作区搬家（换机器、换盘），或者两台机器各干了一半想把历史收到一处时，**不能直接拷目录**：
目标里已经有自己的会话、自己的记忆，直接拷会把更新的那份覆盖掉。

`tools/merge_work_area.py` 做的是「合并」：

```bash
# 先看看会做什么（不碰任何文件）
python tools/merge_work_area.py /old/project/.tea_agent_run ./.tea_agent_run --dry-run

# 真合并
python tools/merge_work_area.py /old/project/.tea_agent_run ./.tea_agent_run
```

两个参数都是 `.tea_agent_run` 目录；给工作区根目录也行，脚本会自己找。合并的内容：

| 类别 | 合并方式 |
| --- | --- |
| `sessions/` | 会话文件拷过去，`index.json` 用两边的会话重建；**目标里已有的会话 id 会改名**（`--conflict skip` / `overwrite` 可换策略），分叉会话的 `forked_from` 跟着改成新 id，它的轨迹文件也一起改名 |
| `memory/memory.json` | 记忆条目追加；**同 id 或同文本的条目不重复**。同文本的两条取更强的 `weight_base`，但**不续期**（拷贝一份存档不等于用户又确认了一次）；合并后超过 20/100 条只报告、不删除 |
| `trajectories/<sid>.jsonl` | 轨迹按轮合并（同一个 `turn_id` 取新的一条），记录里的 `session_id` / `workspace_id` 改成目标工作区的 |
| `agent.md` | 按小节合并，**已有的行不重复**；超过 32 KB 上限时保持目标原样并报错 |
| `artifacts/` | 把合并进来的对话引用的图片拷过去（`--copy-all-artifacts` 拷整个目录） |
| `audit/` | 哈希链文件**换个名字整份拷过去**——每份文件是一条独立的链，拼链会断 |
| `logs/agent.log` | 追加到目标日志后面（带一行标记，重复跑不会追加两次） |
| `scripts/` | 目标没有的脚本才拷，不覆盖 |

几条保证：

- **只读源目录**：源 `.tea_agent_run` 一个字节都不动；
- **可重复执行**：第二遍是空操作（已存在的会话、记忆、行、图片都跳过），中断了直接重跑就行；
- **不覆盖目标已有内容**：`index.json`、`memory.json` 走「读-改-写」，目标自己的条目都留着；
- **坏掉的 `index.json` 不会让目标自己的会话消失**：索引读不出来时按会话文件重建；
- **有备份**：被替换的文件先复制到 `<to>/.merge-backups/<时间戳>/`（`--no-backup` 关闭）。

每次合并在 `<to>/merges.jsonl` 留一行（时间、来源、目标、合了几个会话）。
`--only sessions,memory` / `--skip audit,logs` 可以只合一部分，`--json` 打印机器可读的报告。

回归：`python tests/smoke_merge_work_area.py`（51 项）。

### 没有工作区的时候：家目录顶上

刚装好、还没配 provider 的机器上一个工作区都没有；配好 provider（快捷通道或上传
`provider.yaml`）之后，如果**索引还是空的**，服务端就把 **`$HOME`（家目录）注册成一个
工作区**：对话、文件、记忆都要有个落脚的地方，默认就用家目录，省得第一次用还要先去建
一个目录。落进 `workspaces.json`（所以重启后还在），`.tea_agent_run/` 当场建出来。

**已经有工作区的机器不受影响**：原来那个不会被改动，也不会在旁边再加一个家目录。
响应里多一个 `workspace` 字段（新工作区的 JSON）；没建就不带这个字段。

### 路径可以写成 `$HOME`

注册工作区时，路径里的 `~` / `$HOME` / `${HOME}`（Windows 上还有 `%USERPROFILE%`）会先被
展开成**服务端那台机器**的用户目录——人敲的是自己眼前那个路径，agent 干活的是它自己那台
机器。展开在 `expand_user()`（`src/platform_fs.cpp`）里做，所以命令行、HTTP 接口和界面
表单是同一套规则：

```bash
# 这两条是同一个工作区（$HOME 在服务端展开）
curl -X POST http://127.0.0.1:8383/api/workspaces \
     -H 'Content-Type: application/json' -d '{"path":"$HOME/projects/demo"}'
build/bin/tea_agent --workspace '$HOME/projects/demo'
```

- `$HOME` 后面必须**不是变量名的一部分**：`$HOMEDIR/x` 是另一个变量（相对路径，仍然拒绝）。
- 索引（`workspaces.json`）里存的是**展开后**的绝对路径：界面、文件工具和边界检查看到的
  都是真路径，不会再有 `$HOME` 这种要靠猜的东西。
- 展开出来的目录不存在时，界面会问「要不要建」，`create: true` 也可以让服务端直接建。

```bash
# 手动加一个真正的项目目录（命令行也一样）
curl -X POST http://127.0.0.1:8383/api/workspaces \
     -H 'Content-Type: application/json' -d '{"path":"/home/me/project"}'
```

### 删除工作区：只是把它从列表里摘掉

左上角工作区下拉里，每一行右边有一个「✕」。点它会先弹一个确认框（写明是哪个路径、
**文件不会被删**），确认后：

- 该工作区从索引（tea home 里的 `workspaces.json`）里删掉，下拉列表和侧栏同步刷新；
- 删的是当前工作区时，页面自动落到剩下的第一个工作区；一个都不剩就回到「还没有工作区」
  的空态；
- **项目目录和其中的 `.tea_agent_run` 一个字节都不动**：会话、记忆、`agent.md` 都还在，
  以后重新添加同一个路径就能接着用。

真要把文件也删干净，用设置页的「危险操作 → 销毁…」（见下）。

```bash
# 同样的事，命令行也行
curl -X DELETE http://127.0.0.1:8383/api/workspaces/<id>
```

### 销毁：把这个 agent 留下的痕迹全部删掉

设置页最下方有「危险操作 → 销毁…」。确认框里会先列出**这台机器上具体要删哪些路径**，再问
一句「是否真的彻底删除痕迹？」，确认后删除：

- tea home（`$HOME/.tea_agent` 或 `--tea-home`）：`provider.yaml`、`tea_agent.yaml`、
  `workspaces.json`、全局日志；
- 索引里每个工作区的 `.tea_agent_run`：会话、轨迹、记忆、`agent.md`、`system_prompt.md`、
  `scripts/`、该工作区日志。

**项目目录本身不会被删**，只删其中的 `.tea_agent_run`。删除后进程回到「没有 provider.yaml」
的首次运行状态：`/api/health` 的 `config_loaded=false`，页面刷新后弹出上传配置的对话框，
内存里的工作区索引一并清空（不会因为一次 `last_used_at` 更新又把旧条目写回去）。

```bash
# 先看会删什么（不动文件）
curl -s http://127.0.0.1:8383/api/destroy | jq
# 再确认执行；不带 confirm 一律 400，有轮次在跑则 409
curl -s -X POST http://127.0.0.1:8383/api/destroy   -H 'Content-Type: application/json' -d '{"confirm":"destroy"}'
# {"ok":true,"tea_home":"/home/me/.tea_agent","removed":[…],"skipped":[…],"failed":[]}
```

两个实现细节值得一提：

- **先关日志句柄再删目录**。全局日志就在 tea home 里，Windows 不允许删除仍被打开的文件
  （`ERROR_ACCESS_DENIED`），POSIX 上删掉也只是「已 unlink」，空间要到进程退出才回来。所以
  `Logger::close_files()` 先关掉全局与所有工作区 sink；之后日志只走终端。
- **失败不中断，逐条报告**。某个目录删不掉（权限、占用）时其余目录照删，`failed[]` 里带上
  路径与原因，UI 会把它们列出来，而不是笼统说一句「删除失败」。

`$HOME/.tea_agent/`（可用 `--tea-home` 覆盖）只放三类东西，**不改动任何既有文件**，
因此可以和别的 agent 实现共用同一个配置目录：

| 文件 | 用途 |
| --- | --- |
| `provider.yaml` | provider / 模型 / api_key（只读） |
| `workspaces.json` | 工作区索引：id、名称、路径、创建/最近使用时间、会话数（也记着上次的可写标记，启动时会重新探测） |
| `logs/tea_agent.log` | 全局日志（>8MB 自动轮转） |
| `tea_agent.yaml` | 可选，C++ 版专属 settings 覆盖 |

### 导出会话：一个能拷走的 HTML 文件

对话页右上角的**导出**按钮（`GET /api/sessions/{sid}/export`）把当前会话写成一个
**自包含的 HTML 文件**：CSS 内联、图片内联成 `data:` URL、没有任何外部引用。把它拷到
U 盘或另一台电脑，双击即可在浏览器里离线阅读——那台机器上没装 tea_agent、也没有网络，
照样能看。

文件里有什么：

- 每条消息（用户 / 助手 / 工具）；Markdown 渲染成标题、列表、代码块、表格、引用；
- 模型的 `reasoning`、每次工具调用的参数、以及**所有工具输出**都折叠在 `<details>` 里，
  默认全部收起——导出的是一份可读的记录，不是把每个 `ls` 的结果铺满一屏；
- 收起时摘要仍说明「是什么」：工具输出那行带状态、字节数和首行预览（`输出 · 79 B ·
  [ 88%] Linking…`），调用那行带参数预览；要看全文点开即可；
- 工具输出单条超过 8 KB 会截断，并在原处注明原始字节数；
- 会话里所有图片：内联成 `data:` URL（单张上限 8 MB、总计 40 MB；超出的显示成说明文字，
  而不是把文件撑到几个 GB）；
- 页眉：工作区名与路径、会话 id、创建/更新时间、导出时的 tea_agent 版本；
- 会话的**任务列表**（如果有）：同样的进度条与三态标记，导出的记录因此能一眼看出做到哪一步；
- **本轮产出的文件清单**（文件名 / 类型 / 大小）。这是静态快照，不含文件本体，也不会写出
  指向本机的死链接——需要文件请从 Web UI 的「下载」取。

**被中断的一轮和接着做完的那一轮，是一次会话。** 一轮被中断（点了中断，或进程被杀、重启）
之后，人往往回来说一句「继续」——那其实是同一件事。导出时这两轮**并成一条会话**：标题写成
「第 1-2 条会话」并标一个「含中断」，续做那轮的提问文字不再重复出现（它的图片仍在），
回答取做完那一轮的。页眉因此写成「整个主题（7 轮 · 6 条会话，1 处续做已合并）」，并说明
合并了几处。判定看的是轨迹文件里的 `cancelled` / `partial`（会话文件本身不记这件事），
文件末尾的 JSON 块**一条消息都没少**——导入回来还是原来那几轮。

配色跟随系统的深浅色（`prefers-color-scheme`），两边都保证正文字号与对比度：所有颜色走
CSS 变量，深色只在 `:root` 上覆盖——早期版本把深色规则写在浅色规则之前，同优先级下后写的
浅色声明获胜，于是出现「深色页面 + 白底卡片 + 灰字几乎看不见」。`tests/ui_session_export.mjs`
现在会真的在两种配色下读取计算样式与对比度，把这条钉住。

两个安全细节：模型回答里的 HTML 一律转义（`<script>` 只显示成文字），链接只保留
`http(s)` / `mailto` / 锚点，`javascript:` 之类的退化成纯文本。

文件末尾还有一个 `<script type="application/json" id="tea-session-data">` 区块，装着完整
会话（含图片数据），所以同一个文件**还能导入回来**：会话列表旁的 **⤒** 按钮，或者

```bash
# 把导出的 .html 原样 POST 回去，恢复成一个新会话
curl -s -X POST http://127.0.0.1:8383/api/workspaces/<ws_id>/sessions/import \
  -H 'Content-Type: text/html' --data-binary @tea_agent-xxx.html
# {"ok":true,"session":{"id":"s_...","title":"..."},"messages":7}
```

导入总是**新建**会话（重复导入不会覆盖原会话）；图片会写进目标工作区的
`artifacts/images/` 并重写路径，所以在另一台机器上恢复出来的对话照样看得见图。也可以
只发会话 JSON（`{"messages":[...]}`）。

---


---

← 回到 [README](../README.md) · 命令清单见 [使用手册](tea_a2_manual.md)
