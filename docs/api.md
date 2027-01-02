# HTTP 接口

> 这一页讲**每个接口的字段与语义**。要直接敲命令，看
> [使用手册](tea_a2_manual.md)。

## 给上层 Agent 用的接口

所有响应是 JSON，错误统一为 `{"error":{"code":"…","message":"…"}}`。核心就两类：同步查询 + 一条 SSE 流。

| 方法 | 路径 | 用途 |
| --- | --- | --- |
| `GET` | `/api/health` | 探活、版本（`2.1.0`）、当前 provider/model、传输引擎、`tea_home`、`config_loaded`、`tea_home_writable`（进程能不能写进 tea home）与 `tea_home_error`（不能写的原因）。另带 `limits`：**这一轮的预算**（`max_iterations` / `max_wall_ms` / `max_tool_calls` / `max_total_tokens`）——上层（任务队列）照着它给每个任务分预算 |
| `GET` | `/api/doc` | **这份文档自己**。默认返回渲染好的网页（设备上没网、没仓库也能读）；`?format=md` 返回 Markdown 原文，`?format=json` 返回 `{ok, version, title, markdown, html}`。文档是**编译进二进制**的（`docs/api.md`），所以它跟这个二进制说的是同一件事 |
| `POST` | `/api/tools/call` | **调一个网页工具，不要模型**：`{"tool":"toolkit_search","arguments":{"query":"…"}}` → `{ok, tool, provider, output, elapsed_ms}`。走的是 provider 自己的搜索端点（DeepSeek 的 `/v1/tools/search` 那一类）。只有 `toolkit_search` / `toolkit_fetch` 两个——别的工具要工作区、要会话，属于一轮对话，不属于一次调用 |
| `GET` | `/api/status` | **机群通道**：这台设备的结构化快照（名称、**`instance_id`**、版本、运行时长、系统、CPU、内存、磁盘、工作区数、进行中的轮次）。只读；没配 `--api-token` 时开放，配了就要带令牌 |
| `GET` | `/api/capabilities` | **这台机器能做什么**：`{version, git_hash, features{async_turns, turn_handles, limits, policy, approvals, idempotency, exec_fence, task_context, task_reports, turn_artifacts, turn_checkpoint, turn_recovery, mcp, request_id, error_catalog, tool_error_catalog}, limits{max_active_turns, max_subscribers, max_sse, max_tool_output}, routes[{method, path, since}]}`。上层（任务队列）读一次，按 `features` 降级——没有 `async_turns` 就退回「一条 SSE 撑到底」的老路。队列与 agent 的**字段级契约**见 `docs/task-contract.md`（机器可读：`docs/task-contract.schema.json`） |
| `GET` | `/api/errors` | **错误目录**：每一个接口可能回的错误，带 `{code, http, retryable, retry_after, meaning, hint}`。调用方**查表**就行，不必去读英文消息猜「这个能不能重试」 |
| `GET` | `/api/tool-errors` | **工具诊断目录**：工具调用失败时会回的诊断，带 `{code, meaning, hint, retryable}`。同一个 `code` 也会出现在 `tool_result` 事件的 `error` 字段里（和轨迹的 `error` 字段）——程序**查表**就知道「这个能不能重试」「怎么修」，不必去读英文文案 |
| `POST` | `/api/exec` | **机群通道**：在这台设备上跑一条命令，**不经过模型**，返回退出码和输出。**没配 `--api-token` 时这个路由不存在（404）**；配了就要带 `Authorization: Bearer <token>`（或 `X-Api-Token`） |
| `GET` | `/api/workspaces` | 工作区索引（`index_path` + `workspaces[]`）。**按「最近用过的在前」排**（一轮跑在哪个工作区里，就把哪个挪到前面；`last_used_at` 是那个时间戳，毫秒精度，所以同一秒里用过两个也能分出来。没用过的按登记顺序）。每条带 `writable`（这个工作区进程**能不能写**）与 `write_error`（不能写的原因，带着操作系统自己的话）；`run_dir` 是运行数据的位置——项目目录写不进去时它落在 tea home 里 |
| `POST` | `/api/workspaces` | 注册工作区 `{"path":"…","name":"…"}`（可加 `"create":true` 让服务端先把目录建出来）。路径里的 `~` / `$HOME` / `${HOME}`（Windows 上还有 `%USERPROFILE%`）会先展开成**服务端那台机器**的用户目录，索引里存的是展开后的绝对路径；相对路径仍然拒绝。回答里带 `warning` 就说明工作区写不进去、或者索引 `workspaces.json` 没写成功（重启后这条登记就没了） |
| `GET` | `/api/workspaces/{id}/tree?path=` | 列目录 |
| `GET` | `/api/dirs?path=` | **列这台机器上的目录**（网页里那个目录浏览器用）：`path` 缺省是服务端家目录，列的是**子目录**（文件不列 —— 文件不能当工作区），`~`/`$HOME` 会展开成服务端那台机器的用户目录。列出来的是**服务端**的路径，所以浏览器上看到的路径后端一定打得开：WSL2 上前端拿到的是 `/mnt/c/Users/me/...` 这种 Linux 路径，不是浏览器那台 Windows 的 `C:\Users\me\...`（后者在 WSL2 后端根本打不开） |
| `GET` | `/api/workspaces/{id}/search?q=` | **在工作区里搜东西**：文件名 + 文件内容。默认按原样逐字节比较（**不做正则/模糊匹配**）。`scope=name\|content\|both`（默认 both）、`exact=1`（完全匹配：路径整串相等 / 整行相等）、`case=1`（区分大小写）、`path=`（只搜这个子目录）、`limit=`（最多几条，默认 100）、`regex=1`（查询串当 **ECMAScript 正则**，只匹配文件内容；默认关着） |
| `GET` / `PUT` | `/api/workspaces/{id}/file` | 读 / 写文件。`GET` 的回答里除了 `path` / `size` / `truncated` / `content`，还有 `binary`：文件里头 8 KB 有 NUL 字节就是 true（预览页据此说「预览不了」而不是显示一屏乱码） |
| `GET` | `/api/workspaces/{id}/raw?path=` | 读文件原始字节（图片 / PDF 等，**16 MB 上限**，用于在页面里显示） |
| `GET` | `/api/workspaces/{id}/download?path=` | 以附件形式下载文件（`Content-Disposition: attachment`），**从磁盘流式发送、无 16 MB 限制**；`&inline=1` 改为在浏览器里直接打开（视频 / PDF） |
| `GET` | `/api/workspaces/{id}/sessions/search?q=` | **搜历史对话**：会话标题 + 说过的内容 + 轨迹里的工具输出。查询串按原样逐字节比较。`scope=all\|title\|messages\|trajectory`（默认 all）、`exact=1`（完全匹配）、`case=1`、`limit=` |
| `GET` / `POST` | `/api/workspaces/{id}/sessions` | 会话列表 / 新建 |
| `GET` | `/api/sessions/{sid}` | 取完整会话（含 reasoning、工具调用与结果）；另外带 `summary_upto` / `summary_bytes`——前面有多少条消息已经折成摘要 |
| `GET` / `PUT` | `/api/sessions/{sid}/todos` | 任务列表：GET 随 `/api/sessions/{sid}` 一起返回；PUT 用 `{"items":[…]}` 整体替换，或 `{"index":n,"status":"…"}` 改一条（`index` **从 1 起算**）。计划在轮次结束时关掉，两轮之间 `todos` 是空的、步骤在 `todo_carry` 里；这时 PUT 改的是 `todo_carry`（改完它就变回活着的计划） |
| `PATCH` / `DELETE` | `/api/sessions/{sid}` | 重命名（`{"title":"…"}`）/ 删除会话 |
| `POST` | `/api/sessions/{sid}/fork` | 从某一轮分叉出新会话：`{"message_index":N}` 是父会话里某条**用户消息**的下标，复制到该轮结束（含回答与工具结果）；省略或负数 = 复制整个会话。返回 `session`（带 `forked_from` / `fork_turn`）与复制后的 `messages`；父会话不变 |
| `GET` | `/api/sessions/{sid}/export` | 导出成单个自包含 HTML（CSS/图片内联，离线可读，末尾带可导入的会话 JSON）。**不带参数 = 整段会话**（含工具输出）；`?scope=turn&detail=brief&turn=N` 只要**第 N 条问答**（N 从 1 起算，省略 = 最新一条），`?scope=topic&detail=brief` 是**整个主题**的问答；`detail=full` 再加上思考过程与工具调用（**只记参数与成功与否，不带输出**）。回答头带 `X-Export-Scope` / `X-Export-Detail`。**被中断的一轮与接着做完的那一轮会并成一条会话**（标题写成「第 1-2 条会话」，页头写「X 轮 · Y 条会话，Z 处续做已合并」；判定看轨迹文件里的 `cancelled` / `partial`，文件末尾的 JSON 块一条消息都不少） |
| `POST` | `/api/workspaces/{id}/sessions/import` | 导入导出的 `.html`（原样或 `{"html":"…"}`）或会话 JSON，新建一个会话；重复导入不会覆盖 |
| `POST` | `/api/workspaces/{id}/gc` | **历史清理**：按年龄删掉太旧的会话与轨迹、把冷数据 gzip 起来、run_dir 超预算时按最旧优先删会话。body 可以覆盖上限：`{"dry_run":true}` 只报告不动手，`{"max_age_days":30,"max_bytes":104857600,"compress_after_days":7,"keep_recent":5}`。回答里有 `bytes_before/after`、`freed_bytes`、`sessions_removed`、`trajectories_removed`、`sessions_compressed`、`compressed_saved`、`usage`（sessions / trajectories / 其它各占多少） |
| `GET` | `/api/sessions/{sid}/trajectory` | 每轮轨迹摘要，最新在前；`?full=1` 带步骤与文件变更，`?format=jsonl` 原始 JSONL |
| `GET` | `/api/workspaces/{id}/tokens` | **这个工作区累计用掉的 token**：`prompt_tokens`（输入，每次模型请求的 prompt 累加）、`cached_tokens`（其中命中前缀缓存的部分，是输入的子集）、`completion_tokens`（输出）、`uncached_tokens`（未命中缓存的输入 = 输入 − 缓存）、`total_tokens`（输入 + 输出），另有 `turns` / `sessions` / `estimated_turns`。由 `trajectories/` 下所有会话轨迹的 `steps[kind=model].tokens` 汇总（未收尾轮次 turn 级 `usage` 为 0，但步骤里的数照算），按文件 `size`+`mtime` 缓存，只重读变过的那个会话。网页侧栏「本工作区 tokens」就显示这三个数，每个会话结束后刷新 |
| `GET` | `/api/turns` | **最近的回合句柄**，最新在前（跑着的与刚跑完的都在里面，finished 的最多留 64 个）。另外还带上**没正常结束的那几轮**（从磁盘记录里恢复出来的，带 `recovered:true`） |
| `GET` | `/api/recovery` | **没正常结束的那几轮**：被中断的（进程重启/崩溃/断电）与失败的（provider 报错）。回答 `{"turns":[…],"count":N}`；`?refresh=1` 强制重扫一遍记录 |
| `GET` | `/api/turns/{turn_id}` | **一个回合现在怎么样**：`state`（`running` / `done` / `failed` / `stopped` / `budget` / `interrupted`）、`result`（模型的回答）、`usage`、`metrics`、`iterations`、`stop_reason`、`trajectory_id`、`files_changed`（这一轮动过的文件）、`elapsed_ms`、`last_seq`。**没正常结束的那一轮**（被中断/失败）在进程重启后句柄仍然答得上：句柄找不到就回落到磁盘上的记录（轨迹文件），回答里带 `recovered:true` |
| `POST` | `/api/turns/{turn_id}/stop` | **精确停这一轮**（不用知道 session_id）。回答 `{"ok":true,"cancelled":true,"state":"stopping"}`。停会**结束正在执行的工具**：`toolkit_exec` 杀掉整个进程组、MCP 工具结束服务器进程（下次用时重开）、模型请求 / 网页工具 / 机群请求的等待也会被打断——正常情况下几秒内就结束，只有不可中断的外部调用才会拖到客户端兜底 |
| `POST` | `/api/turns/{turn_id}/approvals/{approval_id}` | **回答一次审批请求**：body `{"decision":"allow_once"|"allow_always"|"deny"}`。回合在动作执行前发出 `approval_required`（带 `approval_id`/`tool`/`arguments`/`rule_id`/`reason`/`timeout_ms`/`expires_at`）并挂起；批准后继续原动作，拒绝/过期/被停则动作不执行。`allow_always` 把规则 id 记到 `<tea_home>/approvals_always.json`，之后同名规则不再询问。未知/已判决的审批分别答 404 `unknown_approval` / 409 `already_decided`；决策错 400 `bad_request`；`GET /api/turns/{turn_id}` 的 `pending_approvals` 列出当前挂起的审批。规则随回合下发：`POST /api/chat` 的 `policy.approvals{rules[{id,tools,patterns,action,reason,timeout_ms}],default_action,timeout_ms}`，格式错答 400 `invalid_policy` |
| `GET` | `/api/turns/{turn_id}/events?since=` | **这一轮的事件流**：回放 `since` 之后的事件（`since` 省略 = 全部），然后继续直播；轮次已经跑完也能读（回放缓冲区还在）。每一帧带 `seq`，断线以后拿最后一个 `seq` 接回来就行 |
| `GET` | `/api/turns/{turn_id}/trajectory` | 单轮完整轨迹（`turn_id` 即 `done` 事件的 `trajectory_id`，也即这一轮的**句柄**） |
| `GET` / `POST` | `/api/workspaces/{id}/memory` | 工作区长期记忆。`GET` 的每条带 `tier`（`manual`/`strong`/`medium`/`weak`）、`source`、`weight_base`、`weight_effective`（14 天半衰）、`age_days`、`last_write`、`merge_count`；顶层带 `limits`（`manual_cap` 20 / `agent_cap` 100 / 注入预算 24+14+2）与 `evicted`（最近 20 条被挤出的）。`POST {"text":"…"}` 是**人写的记忆**（永久、不衰减），返回 `note` / `merged_into`（相似条目被合并时的 id）/ `evicted`。`DELETE …/memory/{id}` 删一条 |
| `GET` | `/api/workspaces/{id}/knowledge` | **主题页**（记忆的主题层）：`pages[]` 每页带 `slug` / `title` / `description`（来自 `knowledge/index.md`）/ `mtime` / `bytes` / `links[]` / `is_index`；顶层带 `dir`。页由 agent 用文件工具写，人也能在这里改 |
| `GET` / `PUT` / `DELETE` | `/api/workspaces/{id}/knowledge/{slug}` | 读 / 写 / 删一页主题页。`PUT {"content":"…"}` 落盘到 `.tea_agent_run/knowledge/<slug>.md`（文件名只允许字母数字、短横线、下划线和点；页大小上限 512 KB）。`DELETE` 删一页 |
| `GET` | `/api/workspaces/{id}/journal` | **日记**（记忆的日记层）：`days[]` 每项带 `date`（`YYYY-MM-DD`）/ `title` / `bytes` / `mtime`，新的在前；`nightly` 是夜间日记的状态：`enabled`（是否开启，默认 `false`）/ `hour`（`journal_nightly_hour`，默认 23）/ `date` / `at` / `session_id` / `turn_id` / `outcome` / `attempts` / `stop_reason` |
| `GET` / `PUT` / `POST` | `/api/workspaces/{id}/journal/nightly` | **夜间日记**（每天到点自动发一轮写当天日记的模型调用，消耗 token；**默认关闭**）：`GET` 查询（`enabled` / `hour` / `date` / `at` / `session_id` / `turn_id` / `outcome` / `attempts` / `stop_reason`）；`PUT {"enabled":true\|false}` 开启/关闭，写进工作区的 `settings.yaml` 的 `journal_nightly_enabled`（开启时旧值 `journal_nightly_hour: -1` 会被复位到 23）；`POST` 立刻手动补写一轮（可带 `{"date":"YYYY-MM-DD"}`，默认今天，不受开关限制）。curl：查询 `curl -s http://127.0.0.1:8383/api/workspaces/<id>/journal/nightly`；开启 `curl -s -X PUT -H 'Content-Type: application/json' -d '{"enabled":true}' http://127.0.0.1:8383/api/workspaces/<id>/journal/nightly`；关闭把 `true` 改成 `false` |
| `GET` / `PUT` | `/api/workspaces/{id}/journal/{date}` | 读 / 写某一天的日记页（`.tea_agent_run/journal/<date>.md`）。**页大小上限 64 KB**（`PUT` 超了报 400 `too big … 64 KB is the ceiling`；agent 用 `toolkit_file` 写同一页也是这道闸）。`GET` 多一个 `truncated` 字段：页面比读上限大时为 `true`，表示拿到的只是页头 |
| `POST` | `/api/llm/chat` | **一次模型调用**（无 agent loop、不执行工具）；见下面的「原语层」 |
| `POST` | `/api/chat` | agent loop 本身；带 `task_id` + `task_context` 时，这一轮就是「在做某个排队任务」，模型会用 `toolkit_task` 汇报进度。带 **`Idempotency-Key`** 时，同一个键的同一个请求**只做一次**（见下「幂等键」） |
| `GET` | `/api/workspaces/{id}/logs?tail=300` | 运行日志尾部 |
| `POST` | `/api/config` | 上传完整 `provider.yaml`（原始 YAML 或 `{"yaml":"…"}`）；先校验再替换，校验失败不会覆盖现有文件。设置页的「重置 provider」走的就是它。配置成功后，**这台机器还没有任何工作区**时，服务端会把 **`$HOME` 注册成一个工作区**（对话、文件、记忆都要有个落脚的地方，默认就用家目录），响应里多一个 `workspace` 字段；已经注册过工作区的机器**不受影响**：原来那个不会被改动，也不会再多出一个。 |
| `POST` | `/api/config/reload` | **重新读一遍磁盘上的** `provider.yaml` 并热加载（文件是手写或从别处拷过来的时候用；光刷新网页没用，配置在服务端的内存里）。先校验再替换：文件不存在 → 404 `config_missing`，文件坏了 → 400 `invalid_config`（**当前配置不动**）；有轮次在跑时 409 |
| `GET` | `/api/config/quickstart` | 首次运行快捷通道的**周知提供商清单**：`{"providers":[{"id","name","api_url","key_hint","hint"}]}`。现有的：`deepseek`、`minimax`、`mimo`（小米 MiMo）、`aliyun`（阿里云百炼）、`tencent`（腾讯云混元）、`opencode`（opencode Go，订阅）、`opencode-zen`（opencode Zen，按量付费）、`baidu`（百度千帆）、`ollama`（Ollama Cloud）、`openai`、`openrouter`、`moonshot`、`zhipu`、`siliconflow`。`api_url` 是默认端点（`mimo` 为空：由 key 的形状决定，见下）。前端下拉就取自这里。 |
| `POST` | `/api/config/quickstart` | 首次运行快捷通道：`{"provider":"deepseek","api_key":"sk-…"}`（可选 `api_url` 覆盖默认端点）→ **先校验 key**：拿这个 key 问 `{api_url}/models`（一次请求里既查 key 又取回模型列表）；key 被拒（HTTP 401/403）→ 400 `invalid_key`，端点不通/给的不是模型列表 → 502 `models_failed`，**两种情况都不写任何文件**；key 通过 → 生成并应用只含该 provider 的配置，`models:` 就是提供方列出的模型（上下文窗口、输出上限、工具/推理/视觉能力照它答的写），`preferred_model`（DeepSeek `deepseek-flash`、MiniMax `MiniMax-M3.1-Flash`、MiMo `mimo-v2.6-flash`）排第一因此是默认模型 —— 文件里不写 `default_model:` 也没有 `roles:`；响应 `{ok,path,provider,model,models[]}`，key 不会出现在任何响应里。**生成的配置不查额度**（`supports_usage` 关着）：批量部署时每台设备都去问额度会把账号弄进风控；上传的 `provider.yaml` 不受此限。MiMo 的网关由 key 形状决定：`sk-…` → `api.xiaomimimo.com`，`tp-…`/`ttp-…` → `token-plan-cn.xiaomimimo.com`（显式 `api_url` 仍优先）。配置成功后，**这台机器还没有任何工作区**时，服务端会把 **`$HOME` 注册成一个工作区**（对话、文件、记忆都要有个落脚的地方，默认就用家目录），响应里多一个 `workspace` 字段；已经注册过工作区的机器**不受影响**：原来那个不会被改动，也不会再多出一个。 |
| `GET` | `/api/workspaces/{id}/prompt` | **下一轮真正会发给模型的东西**：`system_prompt` 是稳定的头部（人设、角色、环境、工作区指令），`tail_context` 是每轮会变的那一块（工作区经验、记忆条目、主题页目录、任务列表）——它**不再放在头部**，这样它变了只废掉缓存的尾巴，不废掉整段对话 |
| `GET` / `PUT` | `/api/workspaces/{id}/system-prompt` | 读 / 写工作区 system prompt：`current_prompt` 是真正生效的人设，`source` 是 `workspace`/`settings.yaml`/`builtin`，`content` 是磁盘上的覆盖（空 = 无覆盖） |
| `GET` | `/api/workspaces/{id}/roles` | 这个工作区的**角色**（阶段档案）：`roles[]`（每个角色的解析结果：人设、规矩、工具表、`read_only`、围栏、模型、预算、思考档位 `reasoning_effort`）、`current`（当前角色）、`current_id`、`errors`（读不出来的角色文件）。见下「角色」 |
| `GET` / `PUT` / `DELETE` | `/api/workspaces/{id}/roles/{name}` | 读 / 写 / 删一个角色。PUT 的 body 是 `{"content":"<YAML>"}`，**先解析再写**（读不出来的角色文件不落盘）；GET 除了解析结果还带原始 YAML（`content`） |
| `POST` | `/api/workspaces/{id}/roles/{name}/copy` | **复制一个角色**：内置角色是程序里的模板，要改先复制。body 可带 `{"as":"新id"}`（不给就自动取 `<id>-copy`）；副本落在工作区的 `roles/` 里，是**普通角色**（可写可删）。复制内置角色拿到的永远是**原始模板** |
| `POST` | `/api/workspaces/{id}/role` | **切换当前角色**：`{"role":"dev"}`（空串 = 取消）。写进工作区的 settings.yaml，**从下一轮生效**（正在跑的那一轮不变） |
| `GET` | `/api/destroy` | 预览「销毁」会删除的路径（tea home + 每个工作区的 `.tea_agent_run`），不动任何文件 |
| `POST` | `/api/destroy` | **不可逆**：删除 tea home 与所有已索引工作区的 `.tea_agent_run`；必须带 `{"confirm":"destroy"}`，否则 400；有轮次在跑时 409 |
| `GET` | `/api/workspaces/{id}/archive?path=` | 把目录打成 zip 下载（默认 `.tea_agent_run`）；`X-Archive-Entries` / `X-Archive-Skipped` / `X-Archive-Uncompressed` 报打包结果 |
| `GET` | `/api/workspaces/{id}/bundle` | **工作区包**：这个工作区的全部内容（主题 / 轨迹 / 图片 / 记忆）打成一个 zip 下载；`X-Bundle-Sessions` / `X-Bundle-Trajectories` / `X-Bundle-Images` / `X-Bundle-Notes` 报装进去多少。见下「工作区包」 |
| `POST` | `/api/workspaces/{id}/bundle/import` | **导入工作区包**：body 就是那个 zip。**冲突保留本地**（本地已有的主题、轨迹、记忆都不动），回答里说清搬过来几个、留下几个。见下「工作区包」 |
| `GET` | `/api/tools` | 工具定义与 JSON Schema（**含 MCP 服务器提供的工具**，名字是 `mcp__<服务器>__<工具>`） |
| `GET` | `/api/mcp/servers` | 每个 MCP 服务器的状态与它提供的工具：`{configured, enabled, path, file_exists, servers:[{name, command, args, enabled, connected, protocol_version, server_name, tool_count, tools:[…], error}]}`。`path` 是配置文件（和 provider.yaml 同目录的 `mcp.yaml`）；文件不在时 `file_exists:false` |
| `POST` | `/api/mcp/refresh` | **重新读一遍 `mcp.yaml`** 并把所有 MCP 服务器停掉再启动一遍（改完文件后用），返回同上的状态。文件坏了 → 400 `invalid_mcp_config`（正在跑的服务器不受影响） |
| `POST` | `/api/mcp/servers/{name}/call` | 不用模型，直接调一个 MCP 工具：`{"tool":"mcp__<服务器>__<工具>","arguments":{…}}` → `{ok, tool, is_error, text, images, result}`。工具不存在或服务器连不上 → 502 `mcp_call_failed` |
| `GET` | `/api/providers` | provider 清单与能力标记（`supports_search` / `supports_fetch` / `supports_usage`），**不含 key**；另有 `search_provider` 对象：独立搜索 provider（`provider.yaml` 顶层 `search:` 段）的名字、能力与错误信息 |
| `GET` | `/api/providers/{name}/usage` | 查该 provider 的订阅额度（provider 声明了 `supports_usage` 才有）；用 provider 自己的 key 去查，key 不下发。上游失败返回 502 与原因 |
| `GET` | `/api/providers/{name}/models` | 问这个 provider 现在提供哪些模型：服务端用 provider 自己的 key 去问 `GET {api_url}/v1/models`（key 不下发）。返回每个模型的默认配置、来源、新增了哪些、哪些已经不再提供。上游失败返回 502 与原因 |
| `POST` | `/api/providers/{name}/models` | 把确认后的模型列表写进 `provider.yaml`：`{"models":[{"id":…,"max_context_tokens":…,"max_output_tokens":…,"supports_tools":…,"supports_reasoning":…,"supports_vision":…}]}`。**只改这个 provider 的 `models:` 块**（别的 provider、注释、settings 块原样保留），先校验再替换 |
| **`POST`** | **`/api/chat`** | **SSE 流式对话（主入口）**。该会话已有轮次在跑时**默认排队**：返回 `200` + `{"queued":{…},"turn_running":true}`（JSON，不是 SSE）。排队消息**默认等这一轮跑完**，然后自己开**新一轮**；带 `{"insert":"now"}` 则由正在跑的这一轮在下一次模型请求之前采纳它（见下「插话：两种时机」）。要替换正在跑的那一轮，带 `{"interrupt": true}`。`workspace_id` 之外也可用 `workspace` 给工作区**名字**（或路径 / id，服务端解析）；`title` 给这次新开的会话命名（如 `自检`）。可带 `limits`（这一轮的预算，见下）、`tools`（这一轮允许用的工具）、`allow_paths`（这一轮额外可碰的目录）、`policy`（这一轮的**策略**，见下「策略与围栏」）、`task_id` / `task_context`（这一轮在做哪个排队任务）、`async`（**提交完就撒手**：见下「回合句柄」） |
| `POST` | `/api/chat/stop` | 中断当前轮次（对所有人）。**必须带 `{"session_id":"…"}`**，否则 `cancelled` 一直是 false。会结束正在执行的工具（见 `/api/turns/{turn_id}/stop`），并丢弃这一轮里还没被采纳的排队消息（以 `queue_unconsumed` 退回给调用方） |
| `POST` | `/api/chat/queue` | 把消息排进这个会话的队列。**默认等正在跑的那一轮结束**（然后开新一轮）；带 `{"insert":"now"}` 由那一轮在下一次模型请求之前采纳。没有轮次在跑时，这条消息**自己开一轮**（不再报 409） |
| `POST` | `/api/chat/queue/cancel` | 取消一条（带 `id`）或全部排队消息 |
| `GET` | `/api/chat/queue?session_id=` | 查看这个会话的排队消息（每条带 `insert`：`after` / `now`） |
| `GET` | `/api/chat/turn?session_id=` | 这个会话是否还有轮次在跑（`running` / `last_seq` / `oldest_seq` / `dropped` / `subscribers`）。**没有轮次在跑时**，如果上一轮被中断/失败，回答里多一个 `recovered`（从轨迹与会话记录里恢复出来的那一轮：`state` / `error` / `steps` / `pending_message` / `sources`） |
| `GET` | `/api/chat/turns` | 所有还在跑的轮次（含 `workspace_id` 与 `subscribers`），最近开始的在前 |
| `POST` | `/api/chat/attach` | 接回正在跑的轮次：回放 `since` 之后的事件，然后继续直播。跟随者超过上限时 `429 too_many_subscribers` |

### 角色：这个工作区的「阶段档案」

一个项目分阶段（分析 / 设计 / 开发 / 测试），每阶段想要的东西不一样。**角色**把这些差异
写成一份可切换的档案：人设、阶段规矩、工具、命令围栏、模型、预算。文件在
`<workspace>/.tea_agent_run/roles/<id>.yaml`，当前角色是指在工作区 settings.yaml 里的
一个指针（`settings.role`）。

- **只有使用者能切**：网页里是你，另一个 a2 用 API 驱动这台机器时也是你。agent 自己没有
  这个工具——能自己升格的阶段也能自己松绑。
- **切换从下一轮生效**：角色在一轮开始时定下并冻结；指针每轮重读，所以切换不用重开工作区。
- **角色只收紧，不放宽**：工具取交集，命令要同时过了角色和这一轮两道围栏，预算取更小的
  那个；工作区的设置永远压得住角色。
- `POST /api/chat` 额外可带 `role`：**这一轮**用哪个角色，不动工作区的指针；角色不存在 → 400。
- 一个角色文件可以写一个角色（映射），也可以写**几个**（列表，每项带 `id:`）。
- 角色里的 `read_only: true` 是工具层的保证：文件工具的写/建/删/移一律被拒。
- **agent 自带六个角色**（需求分析 / 项目设计 / 开发 / 测试 / 运维 / 阿巴阿巴）：它们是**程序里的
  模板**，不是工作区文件。要改先 `POST .../roles/{name}/copy` 复制一份——副本是工作区
  里的普通角色。内置角色不能直接改、也不能删（它不是文件）；工作区里与它同名的文件是你的
  版本（盖住模板），删掉它模板就回来。
- **四个产出型阶段**（需求分析 / 项目设计 / 开发 / 测试）可以 `git add` / `commit` /
  `push`（**强推**被角色的命令围栏挡住）；**运维**阶段的 git 是**只读**的
  （能 `status` / `diff` / `log`，不能 `add` / `commit` / `push` / `pull` / `merge` …）。

```bash
# 切到「开发」这个角色（下一轮生效）
curl -s -X POST $B/api/workspaces/ws_x/role -H 'Content-Type: application/json' \
  -d '{"role":"dev"}'

# 这一轮临时用「测试」角色
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_x","message":"跑一遍测试","role":"qa"}'
```

完整的格式与字段见 [工作区与运行时存储](workspace.md#角色这个工作区的阶段档案)。

### 策略与围栏：这一轮能做什么

文件工具本来就有围栏（工作区 + `allow_paths`），**命令工具没有**——一轮被限制了目录，
照样能跑一条碰别处的命令。现在策略可以一起说：

```bash
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' -d '{
  "workspace_id":"ws_x","message":"把依赖装上",
  "policy":{"exec":{"allow":["npm *","git *"],"deny":["rm -rf *","curl *"]}}}'
```

- `deny` **先看**：命中的命令**根本不跑**，工具回一句「策略不许」；
- `allow` 非空时，**清单外**的命令都不跑；
- 模式是**前缀**：`"npm *"` 匹配 `npm install`（也匹配 `npm` 本身），`"git status"` 匹配
  那一整条；`"npm *"` **不**匹配 `sudo npm install`；
- **不给 `policy` 就什么都不围**（现在的开放语义不变，老用法什么都不受影响）；
- 围栏是**这一轮**的事：下一轮又开了。

**这一轮能用的工具**有两个地方可以写，顶层的 `tools` 优先：

```bash
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' -d '{
  "workspace_id":"ws_x","message":"跑一下测试",
  "tools":["toolkit_exec","toolkit_file"]}'
```

- 顶层 `tools` 是工具名的清单；`policy.tools` 同样有效（任务队列就是这么发的，
  可以是清单也可以是 `"a, b; c"` 这样的字符串）；
- **顶层给了空清单 `[]` = 一个工具都不给**（纯聊天）；**不给这个字段** = 用常规那套工具。
  `policy.tools` 的空清单按任务队列的约定算「没这个字段」（还是常规那套工具）。
- 角色也会限制工具（见上「角色」）：两者取交集，角色只能让清单更短。

### 幂等键：同一个请求问两次，就是一个请求

会重试的调用方（队列、看门狗、信号不好的手机）最怕的一件事：**重试把活儿做两遍**——
多烧一次钱，多跑一遍命令。所以写请求可以带一个 **`Idempotency-Key`**（头里或 body 的
`idempotency_key` 字段里都行，任务队列两个都带）：

```bash
# 第一次：202 + 句柄
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' \
  -H 'Idempotency-Key: task-42-1' \
  -d '{"workspace_id":"ws_x","message":"把 README 翻译成英文","async":true}'
# {"ok":true,"turn_id":"t_…","session_id":"s_…", …}

# 再来一次（网络超时了、队列重试了）：**同一个答案**，那一轮没有重跑
curl -s -X POST $B/api/chat -H 'Content-Type: application/json' \
  -H 'Idempotency-Key: task-42-1' \
  -d '{"workspace_id":"ws_x","message":"把 README 翻译成英文","async":true}'
# {"ok":true,"turn_id":"t_…"（同一个）, …}
```

规矩：

- **同一个键 + 同一个请求** → 同一个答案（同一个 `turn_id`），**活儿只做一次**。
  不带 `async` 的流式那条路也一样：重试会**接回**已经在跑的那一轮，不是再开一轮。
- **同一个键 + 不同的请求** → `409 idempotency_conflict`。这不是重试，是拿错了钥匙：
  照着回答会给调用方别人的答案。
- **不带键** → 一切照旧，每次请求都是新的一轮。
- 答案记在 **tea home** 里（`<tea_home>/idempotency/`，与 `workspaces.json` 同级），
  **重启也不丢**：队列崩了再起来，重发同一个请求，拿回的还是那一轮。
- 只记住**成功**的答案（2xx）。失败的那次可以重试——重试必须还能再来一次。
- 记 24 小时。

### 请求 id 与错误目录

**每个回答都带一个请求 id**（`X-Request-Id` 头）：调用方自己带了就**回显**（可以
自己编一个 trace id），没带就**生成**一个（`req_` 开头）。同一个 id 还会出现在：

- **错误体里**：`{"error":{"code","message","retryable","hint","request_id"}}`；
- **每一帧 SSE 里**（`request_id` 字段）——一帧事件因此能追回到发起它的那次调用。

所以「客户端说它卡住了」这件事，可以用这一个字符串在日志里查到底。

**错误目录**（`GET /api/errors`）：接口能回的每一个错误，都有一行说明：

```jsonc
{"code": "too_many_turns", "http": 429, "retryable": true, "retry_after": 5,
 "meaning": "this server is already running as many turns as it allows",
 "hint": "wait for one to finish, then try again"}
```

`retryable` 是给程序看的（「能不能再来一次」），`meaning`/`hint` 是给人看的。
**429 一律带 `Retry-After`**（秒）。目录里的每一行都对着源码核过：
`tests/smoke_error_catalog.py` 读 `src/server.cpp`，确认**每一个能发出去的错误码都在
目录里、状态也一样**，反过来目录里也不许有发不出去的条目。

### 传输：答案可以压缩

隧道（`tea_a2 tunnel`）把这些字节原样搬到手机信号或 VPN 上，所以**能不搬的字节就不搬**：
客户端说它能解压（`Accept-Encoding: gzip`），服务端就把答案压成 gzip 再发。

- **客户端明确要才压**：`Accept-Encoding: gzip` 或 `*` 才压；`gzip;q=0`、
  `identity`、或者干脆不带头 → 原样发。
- **只压文本类**：JSON、HTML、JS/CSS、Markdown、XML、ndjson…… 图片、zip 这类
  已经压过的不压（压了反而更大）。
- **回答带 `Content-Encoding: gzip` 与 `Vary: Accept-Encoding`**：中间缓存要按
  `Accept-Encoding` 分开存。
- **SSE 流也压，而且压完还是流**：回合的事件流边跑边发，每一帧压完立刻 flush
  出去，浏览器解压后看到的帧和没压时一模一样（`Transfer-Encoding: chunked` 不变）。
- **压不划算就不压**：压完更大（小 JSON、随机二进制）就原样发。

省了多少（首页与 app.js）：`/` 31 KB → 8.9 KB，`/app.js` 359 KB → 108 KB，
大约**七成**。对面只有 4G 信号时，这就是「能用」和「不能用」的差别。

> 这是**传输层**的事，和历史数据的 gzip（`POST /api/workspaces/{id}/gc` 把冷数据
> 压成 `.json.gz` 存盘）是两回事。

### 回合句柄：提交完可以撒手

`POST /api/chat` 默认是一条 SSE 流**撑到底**：客户端不 disconnect，连接就一直占着。
对浏览器没问题，对**调度方**（任务队列）有两个麻烦：连接被代理掐了，队列会把任务判死，
而 agent 那边这一轮**还在跑、还在烧 token**；队列进程重启也一样——没人能停它。

所以有一对接口：**提交**与**回头来取**。

```bash
# 1) 提交完就走：202 + 句柄（不是流）
curl -s -X POST http://127.0.0.1:8383/api/chat \
  -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_x","message":"把 README 翻译成英文","async":true}'
# {"ok":true,"turn_id":"t_1a2b3c4d5e6f","session_id":"s_…","state":"running",
#  "status_url":"/api/turns/t_1a2b3c4d5e6f","events_url":"/api/turns/t_1a2b3c4d5e6f/events"}

# 2) 回头问：这一轮怎么样了
curl -s http://127.0.0.1:8383/api/turns/t_1a2b3c4d5e6f
# {"ok":true,"state":"done","result":"…","usage":{…},"iterations":3,
#  "trajectory_id":"t_1a2b3c4d5e6f","elapsed_ms":4213, …}

# 3) 想看过程：事件流（回放 + 直播），断了拿最后一个 seq 接回来
curl -s 'http://127.0.0.1:8383/api/turns/t_1a2b3c4d5e6f/events?since=0'

# 4) 想停：精确停这一轮（不用知道 session_id）
curl -s -X POST http://127.0.0.1:8383/api/turns/t_1a2b3c4d5e6f/stop
```

几条约定：

- **句柄就是审计 id**。`turn_id` 与 `done` 事件里的 `trajectory_id`、轨迹文件里的 `turn_id`
  是同一个字符串，所以「这一轮怎么样了」与「这一轮干了什么」用同一个 id 查。
- **状态有五种**：`running`（还在跑）、`done`（正常答完）、`failed`（出错）、
  `stopped`（被停了，或模型在原地打转被拦下）、`budget`（**撞到预算了，不是失败**——
  做到的部分算数，做完的事写进对话了）。
- **不传 `async` 就还是老样子**：一条 SSE 流，行为一个字没变。现有的客户端不用改。
- 会话上已经有轮次在跑时，异步提交**排队**，回答里带的是**正在跑的那一轮**的句柄
  （`queued` 字段说明这是排队不是新开的一轮）。
- 句柄在轮次跑完后**还留一会儿**（最多 64 个），所以「提交完去干别的，回头来问」
  是成立的；再久以前的就查不到了（404 `unknown_turn`）。

### 中断之后：状态从记录里恢复

一轮会话可以因为不是程序自己的原因而结束：

- **SSE 断了**（页面刷新、笔记本睡了、隧道闪断）——这一轮**照样跑完**，客户端拿最后一个
  `seq` 接回去就行（见下面「断线重连」）。这一层不需要恢复；
- **provider 报错**——这一轮**失败**，错误帧里写着原因，轨迹里也记着；
- **机器没了**（进程被杀、断电、重启）——这一轮**连同进程的记忆一起没了**。

第三种是这里要说的：**http（a2）恢复之后，它应该尽量把状态找回来**。找得回来的东西有三个：

| 来源 | 它知道什么 |
| --- | --- |
| **轨迹文件**（`<run_dir>/trajectories/<session>.jsonl`） | 那一轮跑到哪一步、用了多少 token、动了哪些文件、provider 报了什么错。**进程死在半路 → 这一行永远停在 `partial`**（没有收尾记录） |
| **会话记录**（`<run_dir>/sessions/<session>.json`） | 用户问了什么、模型答了什么。**最后一条是用户消息 → 那一轮没有回答**（哪怕轨迹里连行都没写下来） |
| **日志**（`<run_dir>/logs/agent.log`） | 「turn finished ok=… / elapsed_ms=…」这类收尾行 |

于是：

```bash
# 这一轮现在怎么样？（**没正常结束的那一轮**，进程重启之后照样答得上）
curl -s http://127.0.0.1:8383/api/turns/t_1a2b3c4d5e6f
# {"ok":true,"turn_id":"t_…","state":"interrupted","running":false,"recovered":true,
#  "partial":true,"iterations":2,"steps":5,"usage":{…},"files_changed":[…],
#  "started_at":"2026-11-18T02:26:34.240Z","sources":["trajectory"]}

# 哪些轮次没正常结束？
curl -s http://127.0.0.1:8383/api/recovery
# {"ok":true,"count":2,"turns":[{"turn_id":"t_…","state":"interrupted",…},
#                                {"turn_id":"t_…","state":"failed","error":"HTTP 500: …",…}]}

# 这个会话的上一轮怎么了？（没有轮次在跑的时候）
curl -s 'http://127.0.0.1:8383/api/chat/turn?session_id=s_xxx'
# {"ok":true,"running":false,"session_id":"s_xxx",
#  "recovered":{"state":"interrupted","pending_message":"把这一轮做完",
#               "sources":["transcript","trajectory"], …}}
```

**恢复的是状态，不是结果**：模型的那段回答不在轨迹里（在会话记录里），所以恢复出来的
东西是「这一轮怎么了、做到哪一步」，不是「答案是什么」。**它也不会替你重跑**——被切断的
活儿可能已经做了一半，没人叫你别重跑，那就别重跑；网页上会给一个「重新问一次」，
把那句没被回答的话放回输入框，**发不发由人决定**。

界面上：会话里最后一轮被中断/失败时，对话顶部会出现一条提示（写清楚是中断还是失败、
做到几步、provider 说了什么），旁边的「重新问一次」把那句请求放回输入框。

### 工作区：能不能写进去

一个工作区**能读**不等于**能用**：会话文件、日志、记忆都写在 `<工作区>/.tea_agent_run/`
里。进程被沙箱框住（只允许写某一个目录）、目录在只读挂载上、或者 ACL 里有拒绝项时，路径
在、内容读得到，但会话写不进去——这种工作区在列表里会标出来，而不是等到第一次发消息
才炸：

```bash
curl -s http://127.0.0.1:8383/api/workspaces | jq '.workspaces[] | {name, writable, write_error}'
# {"name":"proj","writable":true}
# {"name":"locked","writable":false,"write_error":"cannot create /srv/locked/.tea_agent_run: Windows error 5: 拒绝访问。"}
```

- `writable`：服务端**真的写了一次**（在 `.tea_agent_run` 里建目录、试写一个临时文件）才知道，
  所以它不猜；
- `write_error`：不能写的原因，带着操作系统自己的话（`Access is denied` / `拒绝访问`）。

`POST /api/workspaces` 的回答里如果带 `warning`，说的是同一件事的两面：

| `warning` 里的内容 | 意思 |
| --- | --- |
| `the workspace cannot be written to: …` | 工作区登记成功了，但**写不进去**：里面的会话都会失败 |
| `the workspace index could not be saved (…)` | 索引 `workspaces.json` **没写成功**：这次登记**重启后就没了** |

回归：`python tests/smoke_workspace_writable.py`（6 项）、
`python tests/smoke_workspace_add_warning.py`（13 项）。

### 工作区包：把一个工作区搬到另一台设备

一个**工作区包**是一个 zip，里面是这个工作区的全部对话资料：每个主题（会话）的完整记录、
每一轮的轨迹、贴进对话里的图片，还有记忆条目。拷到另一台设备上
导入，那边的会话列表就多出这些主题——**id 不变**，主题链接（`?s=…`）还是原来那个。

| 动作 | 接口 | 说明 |
| --- | --- | --- |
| 导出 | `GET /api/workspaces/{id}/bundle` | 回答一个 zip（`Content-Disposition: attachment`）；响应头报装进去多少 |
| 导入 | `POST /api/workspaces/{id}/bundle/import` | body 就是那个 zip；回答一份报告 |

```bash
# 导出
curl -s -o ws.zip http://127.0.0.1:8383/api/workspaces/ws_x/bundle

# 导入到另一台设备（同一个包可以导进多台）
curl -s -X POST --data-binary @ws.zip \
  -H 'Content-Type: application/zip' \
  http://127.0.0.1:8383/api/workspaces/ws_y/bundle/import
# {"ok":true,"sessions":12,"sessions_conflict":0,"trajectories":12,"images":3,

```

**冲突保留本地的**：本地已经有的主题、轨迹、记忆条目**都不动**，报告里说清留了哪些
（`sessions_conflict` / `notes_conflict` / `conflicts[]`）。所以同一个包导入两次，第二次
什么也不会变；把 A 设备的主题搬进 B 设备，B 设备自己的同名主题还在。

包里有什么（自己写脚本时按这个来）：

```
manifest.json              清单：导出时间、工作区、每个主题的元信息
sessions/<id>.json         主题的完整记录（消息 / 计划 / 摘要 / 产出），与磁盘上逐字节相同
trajectories/<id>.jsonl    每轮的轨迹（工具名、原始参数、输出）
images/<topic>/<name>      贴进对话里的图片（消息里只存路径，字节在这里）
memory.json                记忆条目
```

导入时有两处会**改写**（其余逐字节还原）：

- **图片的路径**：消息里存的是「这张图在这台机器上的哪儿」。导入时按本机的位置改写，
  所以一份从别的设备搬来的包也能用。本地已经有同名但内容不同的图时，导入的那张另存一个
  名字，两张都在（报告的 `warnings` 里说）。
- **记忆条目**：按 id 合并，本地有同 id 的就保留本地那份。


放进去；本地已经有内容了，就保留本地的。

界面上是文件页右上角的「导出工作区包」与「导入工作区包」（见 [用起来](using.md)）。

**同一个格式也有一个独立的命令行工具**：`tools/workspace_bundle.py`（纯标准库，
设备上有 Python 就能用，不用升级 agent）。它与服务端说的是同一种包——工具导出的包，
服务端能导入；服务端导出的包，工具能导入：

```bash
python tools/workspace_bundle.py export /path/to/workspace -o ws.zip
python tools/workspace_bundle.py inspect ws.zip          # 看看包里有什么
python tools/workspace_bundle.py import /path/to/other    ws.zip
```

规矩一样：**本地的数据说了算**（本地已有的主题、轨迹、记忆都不动，报告里说清留了哪些）。

回归：`python tests/smoke_workspace_bundle.py`（49 项，服务端那一半）、
`python tests/smoke_workspace_bundle_tool.py`（36 项，工具那一半 + 两边互通）。

## 机器对机器（级联：一台 a2 控制另一台）

**没有单独的机器通道。** 另一台 tea_a2 驱动这一台，用的就是上面那些普通路由——
`POST /api/chat`（SSE）、`POST /api/chat/stop`、`GET /api/status`、`POST /api/exec`……
和网页端走的是同一条路。

会话用 **`?s=<session_id>`** 寻址：这是网页主题链接本来就在用的那个短写法
（`http://<机器>:<端口>/?s=<会话>`），所以**一个地址，人和机器都能用**：

- `GET /api/chat/turn?s=s_xxx` —— 这个会话还有轮次在跑吗
- `POST /api/chat/stop?s=s_xxx` —— 停掉它
- `POST /api/chat?s=s_xxx` —— 接着这个会话说（body 里给 `session_id` 也一样，body 优先）

老的 `?session_id=` 长写法仍然认。用法见 [peer.md](peer.md)。

### 防环：`X-A2-Instance` 与 `X-A2-Chain`

两个 a2 互相驱动时，A→A、A→B→A 会串成环（每跳占一条 SSE 线程，一直烧 token）。
所以每个实例有身份，每个请求带链：

| 头 | 方向 | 内容 |
| --- | --- | --- |
| `X-A2-Instance` | **回答** | 回答者的实例号 `i_<12hex>`（进程启动时生成；`/api/status` 里也叫 `instance_id`） |
| `X-A2-Chain` | 请求 + 回答 | 这个请求**已经经过**哪些实例，逗号分隔。回答里是「收到的链 + 自己」 |

驱动另一台 a2 时把收到的链带上（`toolkit_exec` 里就是 `$TEA_A2_CHAIN`）。
**链里出现本实例** → 立刻 `409 loop_detected`（在 `pre_route` 里拒绝，路由和模型都不进）；
链长度 ≥ 8 也按环拒绝。开始一条新链路（人 → a2）时**不带这个头**。

```bash
# 问对端自己的 agent（SSE）；会话用 ?s= 寻址
curl -N -X POST "http://peer:8383/api/chat?s=s_9f2c1a4b" \
     -H "Content-Type: application/json" \
     -d '{"workspace_id":"ws_9f2c","message":"这台机器现在有什么在跑？"}'
```

`/api/status` 和 `/api/exec` 仍然是**机群通道**：没配 `--api-token` 时它们不存在（404），
配了就要带 `Authorization: Bearer <token>`（或 `X-Api-Token`），常数时间比对。

## 机群通道（服务器管 40 台设备）

`--api-token <secret>`（或环境变量 `TEA_AGENT_API_TOKEN`）打开的通道，供学校服务器
统一管理设备。**没配令牌时 `/api/exec` 根本不存在**（404），默认安装不多出任何
新的攻击面。详见 [fleet.md](fleet.md)。

### 设备侧

```bash
curl -X POST http://device:8383/api/exec \
     -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
     -d '{"command": "apt-get -y upgrade", "timeout_ms": 600000, "cwd": ""}'
```

```json
{"ok": true, "exit_code": 0, "output": "...", "elapsed_ms": 4210,
 "timed_out": false, "truncated": false, "shell": "sh"}
```

`command` 必填；`timeout_ms` 默认 60000、上限 600000；`cwd` 相对路径按 `tea_home`
解析，绝对路径照用。输出上限是 `max_tool_output`。

### 机群服务侧（服务器上，`sched/fleet_server.py`，默认 127.0.0.1:8290）

所有路由都要带 `Authorization: Bearer <token>`（或 `X-Api-Token`）。响应用统一信封
`{code, message, request_id, data}`。

| 方法 | 路径 | 干什么 |
| --- | --- | --- |
| `GET` | `/api/fleet/health` | 服务还在吗 |
| `GET` | `/api/fleet/devices` | 台账（可带 `groups` / `devices` / `labels` 过滤） |
| `GET` | `/api/fleet/status` | 最近一次采集的结果 |
| `GET` | `/api/fleet/report` | 今天的日报（`data.markdown`） |
| `GET` | `/api/fleet/history` | 某天的原始记录（`?day=`） |
| `GET` | `/api/fleet/audit` | 审计日志（`?limit=`） |
| `GET` | `/api/fleet/jobs` | 最近的任务 |
| `GET` | `/api/fleet/job/{id}` | 一个任务的进度 |
| `POST` | `/api/fleet/collect` | 现在采集一次 |
| `POST` | `/api/fleet/exec` | 批量执行命令，**返回 job id，异步跑** |
| `POST` | `/api/fleet/upgrade` | 批量升级，同上 |
| `POST` | `/api/fleet/ask` | 让**设备自己的 a2** 回答一个 prompt |

`exec` / `upgrade` 的请求体：

```jsonc
{
  "command": "systemctl restart nginx",   // exec 用；upgrade 用 "package"
  "groups": ["classroom-a"],              // 可选：选哪些设备
  "devices": ["class-a-01"],              // 可选
  "labels": {"room": "3-201"},            // 可选
  "canary": 1,                            // 先试几台；它们失败就别动其余的
  "batch_size": 5,                        // 一批几台
  "pause_s": 30,                          // 批与批之间停几秒
  "max_failure_rate": 0.2,                // 失败率超过这个就停
  "verify": "systemctl is-active nginx",  // 升完要过的检查
  "rollback": "apt-get install -y nginx=1.20.1-1",  // 失败时的回滚
  "dry_run": false
}
```

---

### 历史搜索（`GET /api/workspaces/{id}/sessions/search`）

搜**这个工作区里发生过什么**：会话标题、说过的话、想过的、调用过的工具，以及**轨迹**
（命令的输出在那里）。

```bash
curl -s "http://127.0.0.1:8383/api/workspaces/$WS/sessions/search?q=水獭" | jq
```

```json
{
  "query": "水獭",
  "scope": "all",
  "exact": false,
  "case_sensitive": false,
  "count": 2,
  "sessions_scanned": 17,
  "truncated": false,
  "sessions_skipped": false,
  "results": [
    {
      "session_id": "s_9f2c1a",
      "title": "关于水獭的讨论",
      "created_at": "2026-10-29T07:00:00Z",
      "updated_at": "2026-10-29T07:10:00Z",
      "message_count": 12,
      "hits": 3,
      "title_hit": true,
      "snippets": [
        { "kind": "title", "text": "关于水獭的讨论" },
        { "kind": "message", "role": "user", "index": 4, "text": "…水獭到底吃什么？…" },
        { "kind": "trajectory", "tool": "toolkit_exec", "text": "…水獭吃鱼…" }
      ]
    }
  ]
}
```

| 参数 | 取值 | 意思 |
| --- | --- | --- |
| `q` | 必填 | 查询串。**按原样逐字节比较**（同文件搜索：不是正则、不做模糊匹配） |
| `scope` | `all`（默认）/ `title` / `messages` / `trajectory` | 搜标题、搜对话、搜轨迹，还是都搜 |
| `exact` | `1` | **完全匹配**：标题整串相等，或某一整行相等 |
| `case` | `1` | 区分大小写（默认不区分，只折 ASCII 大写） |
| `limit` | 数字 | 最多返回几个会话（默认 50，上限 200） |

`snippets[].kind` 说明命中来自哪里：`title`（标题）、`message`（对话里的一条消息）、
`summary`（被压缩成摘要的那段）、`tool_call`（模型发起的工具调用）、`trajectory`
（轨迹里的工具输出）。`message`/`tool_call` 带 `index`（消息在会话里的下标），
网页据此跳到那一条。

**有上限**：最多读 200 个会话、单会话超过 4 MB 只读标题、每个会话最多 5 条片段；
撞到上限时 `truncated` / `sessions_skipped` 为 true——**结果不完整时要说出来**。

网页的入口在**侧栏「会话」上面那个搜索框**（回车搜索，Esc 返回）；agent 那边是
`toolkit_history_search` 工具。

---

### 工作区搜索（`GET /api/workspaces/{id}/search`）

在工作区里搜文件：**文件名**和**文件内容**一起搜。

```bash
curl -s "http://127.0.0.1:8383/api/workspaces/$WS/search?q=toolkit_workspace_search" | jq
```

**`regex=1`** 把查询串换成 ECMAScript 正则（只匹配**文件内容**，路径不参与）：

```bash
curl -s "http://127.0.0.1:8383/api/workspaces/$WS/search?q=TODO%7CFIXME&scope=content&regex=1" | jq
```

正则编译不过 → `400 bad_request`（`invalid regular expression: …`）——**不会静默当成
字面量**。正则式 ≤ 256 字符，单次搜索最多看 20 万行（按**行数**算，单行特别长时挡不住
回溯——给准 `path=`，别写 `(a+)+b`）。

```json
{
  "query": "toolkit_workspace_search",
  "scope": "both",
  "exact": false,
  "case_sensitive": false,
  "path": "",
  "root": "/home/me/project",
  "count": 2,
  "files_scanned": 318,
  "truncated": false,
  "files_skipped": false,
  "results": [
    {
      "path": "src/tools.cpp",
      "name": "tools.cpp",
      "type": "file",
      "size": 91233,
      "mtime": "2026-10-29T07:16:02Z",
      "hits": 3,
      "name_hit": false,
      "lines": [417, 2330, 2848],
      "samples": ["ToolResult tool_workspace_search(...)", "..."],
      "preview": "ToolResult tool_workspace_search(...)"
    }
  ]
}
```

**匹配规则**（就是「完全字符串匹配」，没有别的花样）：

| 参数 | 取值 | 意思 |
| --- | --- | --- |
| `q` | 必填 | 查询串。**按原样逐字节比较**：不是正则、不是通配符、不是模糊匹配。查 `.*` 就是找字面量 `.*` |
| `scope` | `both`（默认）/ `name` / `content` | 搜文件名、搜文件内容，还是两个都搜 |
| `exact` | `1` | **完全匹配**：路径（或者文件名）必须整串相等；内容则是整行相等。不带这个参数时是「包含」 |
| `case` | `1` | 区分大小写（默认不区分，只折 ASCII 大写） |
| `path` | 子目录 | 只在这个子目录里搜（工作区相对路径） |
| `limit` | 数字 | 最多返回几条（默认 100，上限 500） |

几个要说清楚的边界：

- **只搜工作区里面**：路径不会跑出工作区根目录；`.tea_agent_run`、`node_modules`、`.git` 这些目录**不参与**搜索。
- **有上限**：最多访问 10000 个文件、目录深度 12、单次最多读 32 MB 文本、单文件超过 2 MB 只搜文件名不搜内容、二进制文件（按扩展名或内容里有 NUL 字节）不搜内容。撞到上限时 `truncated` / `files_skipped` 为 true——**结果不完整时要说出来，不能装作这就是全部**。
- `hits` 是内容命中的处数，`lines` 是命中的行号（1 起），`samples` / `preview` 是命中的那几行原文。

网页的「文件」页左上角就是它（`文件` → 搜索框 → 回车）；agent 那边是 `toolkit_workspace_search` 工具。

---

## 终端（这台机器上的 shell）

这组接口**不经过模型**：浏览器直接驱动这台机器上的一个 shell（Linux/macOS 上是
bash / `$SHELL`，Windows 上是 PowerShell），它跑在一个真正的终端上（pty / ConPTY），
所以行编辑、历史、颜色、Ctrl+C 都和命令行里一样。

| 方法 | 路径 | 作用 |
| --- | --- | --- |
| `GET` | `/api/shell` | 这台机器能不能给终端：`available` / `platform` / `backend`（`pty` / `conpty`）/ `shell` / `reason`（不能的时候为什么），以及上传上限 `upload_max_bytes` / `upload_max_text`（默认 100 MB，见下），以及分块大小 `upload_chunk_bytes` |
| `GET` | `/api/shell/sessions` | 当前所有会话 |
| `POST` | `/api/shell/session` | 开一个会话：`{"workspace_id":"…","cols":100,"rows":30}`；工作区给了就以它为当前目录。返回 `id` |
| `GET` | `/api/shell/session/{id}` | 会话状态：shell、当前目录、行列、pid、是否还在跑、退出码 |
| `POST` | `/api/shell/session/{id}/input` | 把用户敲的东西送进去：`{"data":"…"}`（普通文本，控制字符用 JSON 转义）或 `{"data_b64":"…"}`（原始字节） |
| `GET` | `/api/shell/session/{id}/output?cursor=&wait=` | 读输出：`data_b64` 是从 `cursor` 之后的字节，`cursor` 是新的游标；`wait=20000` 表示没有输出就等到超时（长轮询，空闲时零流量）；`ended` / `exit_code` 说明 shell 有没有自己退出；`resync` 表示缓冲区丢过字节，客户端要重画 |
| `POST` | `/api/shell/session/{id}/resize` | 改终端大小：`{"cols":120,"rows":40}` |
| `DELETE` | `/api/shell/session/{id}` | 结束这个会话（shell 会被关掉） |
| `POST` | `/api/shell/session/{id}/upload?name=&dir=` | **上传**：请求体就是文件本身（原始字节，不 base64）。落在会话的目录（shell 启动时所在的工作区，没工作区就是服务端的当前目录），`dir` 指定别的目录（绝对路径，或相对会话目录）。文件名只取最后一段，`../..` 走不出去。**上限 100 MB**，可用 `TEA_AGENT_UPLOAD_MB` 按机器改。请求体**边收边写盘**（内存占用与文件大小无关），先写临时文件、最后一个字节到了才改名到目标名；超过上限时按 `Content-Length` 在 body 发出之前就回 `413 too_large` 并关连接（不会白传一遍），临时文件也不会留下 |
| `POST` | `/api/shell/session/{id}/upload/chunk?name=&dir=&upload_id=&offset=&total=` | **分块上传**：请求体是文件的一块（原始字节），`offset` 是这块在文件里的起始偏移，`total` 是整个文件的大小，`upload_id` 把同一次上传的各块归在一起（`[A-Za-z0-9_-]`，≤32）。块必须按顺序到：服务端把它写进目标旁边的暂存文件（`.<name>.<upload_id>.part`），响应里的 `bytes` 是**这台机器真正落盘的字节数**（不是浏览器写给本地 socket 的字节），前端据此画进度条。`committed=true` 时最后一块到了，文件已经原子改名到目标名，`path` 是最终路径。`offset` 比已落盘的字节大（中间有空洞）时回 `409 upload_conflict`，响应里仍带 `bytes`（远端已有多少），客户端从那里续传即可。单块最大 1 MB（`upload_chunk_bytes()`，上限现在 `GET /api/shell` 的 `upload_chunk_bytes` 里也给了） |
| `POST` | `/api/shell/session/{id}/upload/cancel?name=&dir=&upload_id=` | 放弃一次分块上传：删掉它的暂存文件（目标文件不动） |
| `GET` | `/api/shell/session/{id}/file?path=` | **下载**：把文件作为附件发回去（流式，大的文件也不占内存）。相对路径按会话的目录算，绝对路径直接用。shell 能看整个机器，下载也一样 |

环境变量 `TEA_AGENT_SHELL=off` 可以把整个功能关掉（`GET /api/shell` 会说为什么）；
`TEA_AGENT_SHELL_BIN` 指定用哪个程序当 shell（默认 Windows 上是 `powershell.exe`，
有 PowerShell 7 时优先用它；POSIX 上是 `$SHELL`）。

**权限**：shell 以**运行 tea_agent 的那个用户**的身份执行——它是运维用的入口，权限边界就是
那个用户的权限，接口本身不做鉴权。访问控制靠部署那一侧（默认绑 `127.0.0.1`，或者自己
在前面加一层认证）。上传与下载同理：能进这个会话的人，就能把文件放上去、拿下来。

#### token 用量与「缓存命中率」：为什么有的提供方一开始拿不到

指标栏的「缓存命中率」来自 provider 自己报的数字，不是本地估算。但**只有流式响应里带了
`usage` 的请求才有这些数字**，而 OpenAI 兼容网关大多要你显式开口：

```jsonc
// 请求体里多这一段
"stream_options": { "include_usage": true }
```

MiniMax 的文档写得很直白（`platform.minimax.cn/docs/api-reference/text-chat-openai`）：
`stream_options.include_usage` 默认 **false**——「是否在流式响应中包含 token 用量」。不传这一句，
流里的 `usage` 就是 `null`，于是 tea_a2 只能本地估算，指标栏显示「provider 未返回缓存字段」。
传了之后，用量长这样（同一份文档的响应示例）：

```json
"usage": {
  "total_tokens": 473,
  "total_characters": 0,
  "prompt_tokens": 170,
  "completion_tokens": 303,
  "prompt_tokens_details": { "cached_tokens": 157 }   // ← 前缀缓存命中
}
```

`prompt_tokens_details.cached_tokens` 正是 OpenAI 的写法，tea_a2 认；DeepSeek 那种
`prompt_cache_hit_tokens` 也认（见 `src/llm.cpp` 的 `parse_usage_into`）。

**现在的行为**：

- 默认**会**带 `stream_options.include_usage`（`settings.stream_include_usage`，默认 `true`）——
  否则大多数网关的用量与缓存命中率都是拿不到的；
- 某个网关不认这个字段、会回 400 时，tea_a2 记下“这个提供方不支持”，去掉字段重试一次，
  这一轮照常完成，之后也不再发它（只有这一次多一个来回）；
- 想按 provider 单独控制，在 provider 块里写 `stream_include_usage: true|false`（不写=跟随全局）；
- 不用流式（`settings.stream: false`）时不会有这个字段，用量在响应体里，MiniMax 也会给。

### 一次完整的「远程操控」长这样

```bash
# 1) 找到工作区
curl -s http://device:8383/api/workspaces | jq -r '.workspaces[0].id'

# 2) 下发任务，边跑边收
curl -N -X POST http://device:8383/api/chat \
  -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","message":"检查 /etc/tea 下的配置文件，把端口改成 9000 并重启服务"}'
```

SSE 每行 `data: {json}`，按 `type` 分派：

| `type` | 含义 |
| --- | --- |
| `start` | 本轮开始（session / provider / model / `messages_before`）。这一轮是从哪条排队消息起来的，带 `queue_id`（直接发的是没有这个字段） |
| `reasoning_delta` | 思考流 |
| `content_delta` | 正文增量 |
| `tool_args_delta` | 工具调用参数的流式增量（只用于进度/速度统计，不当正文渲染） |
| `tool_call` | 模型请求的工具（`id` / `name` / `arguments`） |
| `tool_start` | 即将执行，带 `started_at`（什么时候开始，ISO8601 UTC）和 `timeout_ms`（这一次的上限，毫秒；0 = 这个工具自己没有上限） |
| `tool_result` | `ok` / `elapsed_ms` / `output` / `truncated`，外加跟 `tool_start` 一样的 `started_at` / `timeout_ms` |
| `iteration_end` | 单轮结束，带 `usage` 与 `metrics` |
| `repeat_warning` | 模型连着几次给出**同一个调用、同一个结果**（`count` 是已经连续重复的次数，`detail` 是重复的是哪个调用）。它可能是在等一个还没变的东西（构建还在跑、端口还没起来）——内核分不出「等」与「打转」，所以**这一轮不掐断**，只提醒它把等待变成看得见的差异（命令里带上时间/计数）。被提醒过的那个调用再原样重复，才判定打转并停这一轮（阈值 ≤ 2 时没有提醒这一步） |
| `compaction` | 上下文被压缩：`covered_messages`（折掉的条数）/ `summary_bytes` / `live_tokens` / `trigger_tokens`，`dropped: true` 表示摘要没生成成、那一段旧消息被直接丢弃。回合内部也会发（长回合每轮都查压力） |
| `queue_queued` | 有新消息进了这个会话的队列（`id` / `content` / `insert` / `pending`）。同一会话的其它窗口据此更新排队条 |
| `queue_adopted` | 正在跑的这一轮采纳了一条「立即插入」的消息（`id` / `content` / `iteration` / `pending` / `insert`）。它在下一次模型请求之前进入上下文 |
| `queue_unconsumed` | **用户叫停**时还没生效的排队消息（`items[]`），客户端应放回输入框 |
| `queue_dropped` | 交接开不了新一轮（活跃轮次到顶），那条消息放回了队列（`id` / `reason`） |
| `turn_handover` | 这一轮自己结束了，队列里的下一条消息**接手**（`next_turn_id` / `queue_id` / `remaining` / `session_id`）。客户端据此跟到新一轮 |
| `budget` | 这一轮的预算到点了（`limit` 是撞到的那条：iterations / wall_ms / tool_calls / total_tokens；带 `budget` 与 `budget_used`）。**不是失败**：这一轮是正常结束的 |
| `done` | 全部结束，带整轮的 `usage` / `metrics` / `content` / `trajectory_id`。`stop_reason` 说明它为什么停（`""` = 模型自己收尾，`budget` = 预算到点，`repeated_output` = 模型在原地打转：同一个工具、同样的参数、连回来的结果也一样，**提醒过它一次之后仍然原样重复**，带 `repeated_output: true` 与 `repeated_detail`（重复的是哪个调用）；`budget` / `budget_used` 是这一轮的预算和用量。**结果在变的调用不算重复**（轮询构建、等服务起来），那些轮次跑到模型自己收尾 |
| `stopped` | 被 `/api/chat/stop` 中断。正在执行的工具已经被结束（命令进程组被杀、MCP 服务器进程被杀、卡住的模型/网页请求被断开），这一轮不会自己接着跑 |
| `error` | `message` / `detail`，外加 `request`（被拒请求的规模：`messages` / `tool_calls` / `bytes`，修过结构时还有 `repaired`） |
| `ping` | 空闲心跳（15s），用于判断链路存活 |
| `resync` | 回放缓冲溢出：重新拉一次 `/api/sessions/{sid}`，再从 `oldest_seq` 接着收 |
| `subagent` | 这一轮把任务拆给了子 agent（`toolkit_subagent`）：`phase` 说明走到哪一步了——`plan`（拆好了：`tasks[]` 带 `index`/`title`/`mode`/`prompt`，另有 `pool` 与 `goal`）、`start`（一个子任务开跑：`index`/`title`/`mode`/`session_id`）、`delta`（**子任务自己的一个字**：`index`/`session_id`/`kind`（`content`/`reasoning`）/`text`）、`tool`（子任务里的一次工具调用：`index`/`name`/`stage`（`call`/`start`/`result`）/`ok`/`elapsed_ms`）、`final`（子任务自己收尾：`index`/`content`/`cancelled`）、`result`（一个子任务结束：`index`/`ok`/`cancelled`/`elapsed_ms`/`chars`/`artifacts[]`）、`done`（全结束：`ok_count`/`total`/`failed`/`elapsed_ms`）。子任务说的话**转发**（包成 `type=subagent`，带 `index` 与 `session_id`），网页上点子 agent 那一行就能看它的实时会话。这些事件**不会**把父轮次判成结束：子任务自己的 `done` 改名成 `final`，父轮次还是看 `done` |

每帧都带一个从 1 递增的 `seq`（`ping` 除外），断线重连靠它对齐。

上层 agent 只需要：发一条 `POST /api/chat`，读 SSE，看 `tool_result` 有没成功，`done` 结束。
需要打断就调 `/api/chat/stop`——它会结束这一轮和正在执行的工具（命令进程组、MCP 调用的服务器进程、
卡住的 HTTP 等待），已产生的会话照样落盘；只有不可中断的外部调用才会拖到客户端超时。

### 一轮的预算：`limits`（到点是正常结束，不是失败）

一轮是循环：模型要工具 → 工具回答 → 模型再要工具。预算就是**这一轮最多能花多少**：

```bash
curl -N -X POST http://127.0.0.1:8383/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_x","message":"把 README 的例子跑一遍",
       "limits":{"max_iterations":8,"max_wall_ms":300000,
                 "max_tool_calls":40,"max_total_tokens":200000}}'
```

| 键 | 意思 | 0 = |
| --- | --- | --- |
| `max_iterations` | 几轮模型调用 | 不限 |
| `max_wall_ms` | 这一轮的墙钟（毫秒） | 不限 |
| `max_tool_calls` | 几次工具调用 | 不限 |
| `max_total_tokens` | 这一轮的 token（提示 + 生成，逐轮累加） | 不限 |

规矩三条：

1. **请求只能收紧，不能放宽。** 机器自己的上限（设置里的 `max_iterations` 等）是天花板，
   请求给的值只能比它更小。这样「这台机器一轮最多花多少」是机器说了算，调用方
   （比如任务队列）只能在这个范围里再切一刀。
2. **到点是正常结束。** `done` 事件带 `stop_reason: "budget"` 与 `budget_used`，
   另有一条 `budget` 事件说明撞到的是哪一条。**不是 error**——调用方要能分清
   「活干完了」和「没地方了」。
3. **写错会报错。** 不认识的键 → `400 bad_request`（错误里点名是哪个键），
   值不是整数 → `400`。

机器自己的上限写在设置里（`max_iterations` / `max_wall_ms` / `max_tool_calls` /
`max_total_tokens`，`max_iterations` 默认 **300**），`GET /api/health` 的 `limits`
报的就是当前生效的那一套。工具调用撞到上限时，那一次调用不会执行——但它仍然有
一个回答（provider 不接受没有结果的工具调用）。

同一轮里还有两个「权限」参数，**都是强制执行的**（不是只把工具藏起来）：

| 参数 | 意思 | 越界时 |
| --- | --- | --- |
| `tools` | 这一轮允许用的工具名（空 = 通常那套） | 清单外的工具**不执行**，模型得到一句「这一轮不准用这个工具」 |
| `allow_paths` | 这一轮额外可以碰的目录（工作区本身一直可以） | 文件工具照旧被围栏挡住（`toolkit_exec` 不受此限） |

```bash
curl -N -X POST http://127.0.0.1:8383/api/chat -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_x","message":"只准用文件工具",
       "tools":["toolkit_file","toolkit_task"],
       "limits":{"max_iterations":8}}'
```

### 工具跑多久：三个数（什么时候开始 / 用了多久 / 上限多少）

一个跑三分钟的构建，在界面上和一个卡死的 agent 一模一样：只有一行转圈。用户没法判断
「还在干活」还是「已经死了」，也没法判断「再等一分钟值不值」。

所以每次工具调用都报三个数：

- **`started_at`**（`tool_start` 与 `tool_result` 都带）——这次调用**什么时候开始**，
  ISO8601 UTC（毫秒精度）。
- **`elapsed_ms`**（`tool_result`）——这次调用**用了多久**（服务端量的）。
- **`timeout_ms`**（`tool_start` 与 `tool_result` 都带）——这次调用的**上限**，
  就是工具自己真正在用的那个截止时间（毫秒）。**0 = 这个工具没有自己的上限**
  （读文件、记笔记这类毫秒级的工具），不是「没有上限」，是「不用等」。

`timeout_ms` 不是猜的，是各工具报上来的那份真值：`toolkit_exec` 用命令自己拿到的
`timeout_ms`（没写就用配置的 `command_timeout_ms`），web 工具用它们的读超时，
`toolkit_fleet` 用 15 分钟，
MCP 工具用那个 MCP 服务器在 `mcp.yaml` 里的 `timeout_ms`。

跑着的调用，服务端**不会**再说话（它在等工具返回）。界面上那个「已用 Xs」是浏览器
自己按 `started_at` 走的秒针，所以它会一直跳——工具还在跑，用户就知道它还活着。

### 这份文档在哪儿：`GET /api/doc`

设备上可能没有网、没有仓库、连 `docs/` 目录都没有——但**要查接口的人手上只有这个设备**。
所以 `docs/api.md` 在**编译期就进了二进制**（跟网页资源一起），`GET /api/doc` 从二进制里读出来：

```bash
curl -s http://127.0.0.1:8383/api/doc | head -40          # 渲染好的网页
curl -s http://127.0.0.1:8383/api/doc?format=md           # Markdown 原文
curl -s http://127.0.0.1:8383/api/doc?format=json         # {ok, version, title, markdown, html}
```

- 默认返回 **HTML**（自带的样式，深浅色跟着系统走），浏览器直接打开就能读；
- `?format=md` 返回 Markdown 原文（`Accept: text/markdown` 也一样，不用带查询串）；
- `?format=json` 一次给全：版本号、Markdown、渲染好的 HTML——脚本不用自己挑格式；
- 别的 `format` 是 400（不认识的格式不静默当成 html）。

**二进制里的是哪一份**：编译时的那一份。所以改了 `docs/api.md` 却没重新编译，
`/api/doc` 给的还是旧的——测试 `tests/smoke_api_docs.py` 会发现（它比对字节）。

**这份文档不能落后于代码**：`tests/smoke_api_docs.py` 还会把 `src/server.cpp` 里注册的
每一条路由跟这份文档对一遍——**代码里有、文档里没写的路由**算失败。

### 断线重连：关掉页面不会取消这一轮

轮次的生命周期和那条 HTTP 连接是**分开**的。浏览器关掉、笔记本合盖、换台机器打开 UI，服务端
那一轮照跑到底——断开只是少了一个订阅者。取消只有三条途径：`POST /api/chat/stop`、
`POST /api/chat {"interrupt": true}`（显式替换，且会等旧 worker 收尾）、服务端进程退出。

为此每帧都带一个递增的 `seq`，服务端把这一轮发出的帧原样留在一个有上限的回放缓冲里（8 MB，
超了丢最旧的，并让客户端 `resync`）。重新打开页面时 UI 做三件事：

1. `GET /api/chat/turn?session_id=…` 问一句「这个会话还有轮次在跑吗」；
2. 有就 `POST /api/chat/attach` 接回去：先回放这一轮从 `seq 1` 开始的全部事件，再继续直播，
   直到 `done` / `stopped`；
3. `start` 里的 `messages_before` 说明落盘历史到哪儿为止——回放会把这一轮已经存盘的前几次
   迭代重新画进 live 气泡，所以客户端先把超出这个下标的消息截掉，屏幕上不会出现两份。

```bash
# 还在跑吗？跑到第几帧了？
curl -s 'http://device:8383/api/chat/turn?session_id=s_xxx'
# {"ok":true,"running":true,"session_id":"s_xxx","last_seq":137,"oldest_seq":1,
#  "buffered":137,"dropped":0,"pending":0,"started_at":"...","workspace_id":"ws_xxx"}

# 接回去：从 seq 42 之后继续（0 或省略 = 从头回放）
curl -N -X POST http://device:8383/api/chat/attach \
  -H 'Content-Type: application/json' -d '{"session_id":"s_xxx","since":42}'
```

轮次刚结束、还没被回收时 attach 依然可用（把尾巴放完就 `done`）；已经回收则返回
`404 no_active_turn`，这时 `/api/sessions/{sid}` 就是最终状态。排队消息也一起回来：
`GET /api/chat/queue?session_id=` 列出的条目仍然挂在服务端那一轮的队列里，等它采纳。

**换一台机器接着看**也是同一条路：轮次属于服务端、按 session 归属，跟发起它的那个浏览器没有
关系。把主题链接（`/?s=<session_id>`，见下一节）贴到另一台机器上打开即可；不带链接的冷启动
页面**不会**被"谁在跑就跳到谁"拽走，而是在侧栏把正在跑的会话标成「· 进行中」，点一下才接上。

```bash
curl -s http://device:8383/api/chat/turns
# {"ok":true,"turns":[{"running":true,"session_id":"s_xxx","workspace_id":"ws_xxx",
#   "started_at":"...","last_seq":137,"oldest_seq":1,"buffered":137,"dropped":0,
#   "pending":0,"subscribers":2}]}
```

`subscribers` 是此刻有多少个浏览器正跟着这一轮（含发起它的那个）。它同时是一个上限：
每个跟随者都占着一个 HTTP 线程，所以超过 `TEA_AGENT_MAX_SUBSCRIBERS`（默认 8）的 attach
会被 `429 too_many_subscribers` 拒绝，而不是把整个服务拖死。

**多个客户端同时看一轮**是允许的、而且是鼓励的用法：每个连接有自己的回放游标，
所以在台式机上发起一个长任务、拿着笔记本走过去接着看，两边看到的是同一条流；任意一边都能
插话（`queue_queued` 会同时出现在两边）。

跟着看和打断它是两件事，所以输入框右侧有两个按钮：

| 按钮 | 作用 |
| --- | --- |
| **离开** | 只断开自己这条流：服务端照跑，别人也不受影响。侧栏里那个会话标出「· 进行中」，点一下重新接上 |
| **停止** | 取消这一轮（对所有人）：在下一个模型/工具边界停住，已产生的内容照样落盘 |

这个页面从不被一轮"锁住"：跟随中切工作区、开新会话、点别的会话都会自动「离开」（服务端照跑），
不需要先按停止。

注意：默认只监听 `127.0.0.1`，另一台机器要连得上，得用 `--host 0.0.0.0`（或反向代理）启动。
`--host 0.0.0.0` 意味着同一网段的任何人都能发消息、改配置、甚至销毁状态，所以只在内网使用，
或者挡一层带鉴权的反向代理。

### 多主题并行：一个 server，几个浏览器

一台设备、一个 `tea_a2`、两三个浏览器，各自看自己的主题——这是预期用法，不是"多个客户端抢一个
会话"。**主题就是一个会话**；同时看一个主题的多个窗口则是同一轮次的多个订阅者，看到的内容完全
一样。

**主题有地址**：`/?s=<session_id>`。地址栏跟着当前会话走（打开 / 新建 / 分叉都会更新），顶栏
右侧的「复制链接」把这条地址放进剪贴板，贴到另一个浏览器或另一台机器上打开就是同一个会话，
带着正在跑的那一轮直接接上。刷新页面也仍然停在这个主题上，不会跳到"最近更新的那个会话"。

启动时的落点顺序（`web/app.js`）：

1. 地址栏的 `?s=`（最明确，跨机器/贴链接都靠它）；
2. 本标签页上次看的会话（`sessionStorage`，两个窗口各记各的）；
3. 上次的工作区（`localStorage`），再不行就是索引里的第一个工作区。

**刻意不再做的事**：以前冷启动会问 `GET /api/chat/turns`，谁在跑就跳到谁的工作区和会话。多主题
并行时这条规则很烦人——另开一个窗口想看点别的，一打开就被拽到别人正在跑的任务上。现在正在跑
的会话只在侧栏标「· 进行中（你已离开）」，点一下才接上；工作区、会话、URL 都不会被它改掉。

**跟随中也能走去别处**：切工作区、开新会话、点别的会话都会自动「离开」（断开本页那条 SSE，
服务端照跑），不需要先按停止，也不会丢掉别人的任务。回到那个会话（点它的行，或用它的
`?s=` 链接）就重新接上，回放从 `seq 1` 开始，屏幕上的内容和一直开着那边一样。

**上限与保护**（都是环境变量，默认值适合两三台机器）：

| 变量 | 默认 | 作用 |
| --- | --- | --- |
| `TEA_AGENT_HTTP_THREADS_MAX` | 128 | HTTP 线程池上限（基础 16 个，按需增长、空闲回收）。每个跟随中的 SSE 都占一个线程，所以这个值同时决定了"同时能跟多少个窗口" |
| `TEA_AGENT_MAX_SUBSCRIBERS` | 8 | 单个轮次的跟随者上限，超出 `429 too_many_subscribers` |
| `TEA_AGENT_MAX_ACTIVE_TURNS` | 24 | 同时在跑的轮次上限，超出 `429 too_many_turns` |

改造前线程池固定 32 个、且不回收：实测打开第 32 条 SSE 之后 `/api/health` 直接超时，整个页面
（包括"停止"按钮）都失灵。现在池子上限可调，跟随者也有上限，被拒绝的只是一个多余的标签页。

**两条写路径的规矩**：

- 同一个会话：新消息默认排队（见下一节），要顶掉正在跑的那一轮必须显式 `interrupt`，而且
  服务端会等旧 worker 收尾落盘后才开新一轮——否则旧的那份 `Session` 会把新消息覆盖掉。
- 任务列表、改名、删除会话：轮次进行中一律 `409 turn_running`，因为 worker 会在下一次迭代把
  改动写回去。等它结束再来。

回归测试：`python3 tests/smoke_multi_session.py`（23 项：三个会话并行、晚到跟随者回放一致、
默认排队与 `interrupt`、写操作 409、跟随者上限、三个主题各带一个跟随者）、
`node tests/ui_two_clients.mjs`、`node tests/ui_second_client.mjs`（冷启动不被拽走）、
`node tests/ui_topic_url.mjs`（同一浏览器的两个标签页各看各的主题，刷新仍在原主题）。

### 插话：轮次进行中追加消息（两种时机）

一轮可能跑很久（长工具、多轮迭代、思考模型）。这段时间里**再发一条 `POST /api/chat` 不会
顶掉它**：消息进入**这个会话的**队列。队列有两条道，消息走哪一条由 `insert` 决定：

| `insert` | 什么时候生效 | 说明 |
| --- | --- | --- |
| `after`（**默认**） | **等这一轮跑完**，然后自己开**新一轮** | 正在跑的那一轮完全不受影响：它的工具、它的答案都不变 |
| `now` | **立即插入**：正在跑的这一轮在下一次模型请求之前采纳它 | 消息作为一条普通 user 消息进上下文，**模型决定的下一轮工具调用已经知道它** |

`insert` 写错（比如 `"soon"`）→ `400 bad_request`：拼错的参数不能当默认值。

这是为"一个主题、多个窗口"服务的默认行为——另一个浏览器不能因为手快就把别人正在看的任务
扔掉。响应因此有两种形状：

```bash
# 轮次进行中：200 + JSON，消息排队，没有新开轮次
curl -s -X POST http://device:8383/api/chat \
  -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","session_id":"s_xxx","message":"顺便把日志级别改成 debug"}'
# {"ok":true,"session_id":"s_xxx","workspace_id":"ws_xxx","turn_running":true,
#  "queued":{"id":"q_...","content":"...","insert":"after"},"pending":1}

# 立即插入：同一轮在下一次模型请求之前采纳它
curl -s -X POST http://device:8383/api/chat \
  -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","session_id":"s_xxx","message":"先别动那个文件","insert":"now"}'

# 明确要求顶掉正在跑的那一轮（对所有人）：服务端先取消、等旧 worker 收尾并落盘，
# 再重新读取会话、开始新一轮。15 秒内停不下来（比如卡在长工具里）返回 409 turn_still_running。
curl -s -N -X POST http://device:8383/api/chat \
  -H 'Content-Type: application/json' \
  -d '{"workspace_id":"ws_xxx","session_id":"s_xxx","message":"换个方向","interrupt":true}'

# 只想排队，不需要 SSE 的客户端可以直接用这个接口
curl -s -X POST http://device:8383/api/chat/queue \
  -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx","message":"顺便把日志级别改成 debug"}'
# {"ok":true,"queued":{"id":"q_...","content":"...","insert":"after"},"pending":1,
#  "turn_running":true,"turn_id":"t_..."}

# 采纳前可以取消：带 id 取消一条，不带 id 取消全部
curl -s -X POST http://device:8383/api/chat/queue/cancel \
  -H 'Content-Type: application/json' \
  -d '{"session_id":"s_xxx","id":"q_..."}'

# 队列里现在有什么
curl -s 'http://device:8383/api/chat/queue?session_id=s_xxx'
# {"ok":true,"pending":1,"items":[{"id":"q_...","content":"...","insert":"after"}]}
```

**队列挂在会话上，不在轮次上**：「等这轮结束」的消息必须活过这一轮。它什么时候跑：

- **这一轮自己结束**（答完 / 到预算 / 报错）→ **交接**：队列里最早的一条开**新一轮**，
  旧的那条流上发 `turn_handover`（带新轮次的 id），客户端跟过去就行。
- **用户叫停**（`/api/chat/stop`、`interrupt`）→ **退回**：还没生效的消息原样退回
  （`queue_unconsumed`），客户端放回输入框。叫停 = 什么都别自动开始。

为什么 `interrupt` 要等旧 worker：那个 worker 手里攥着自己那份 `Session`，结束时会整份写回。
在它停之前启动新一轮，新一轮写下的问题与回答会被旧的那份覆盖掉（修复前可稳定复现：新一轮
的 SSE 明明 `done` 了，磁盘上却没有它的消息）。等待的代价只有一次轮次的收尾时间。

SSE 上的对应事件：

| `type` | 含义 |
| --- | --- |
| `queue_queued` | 有新消息进了队列（`id` / `content` / `insert` / `pending`）。同一会话的其它窗口据此更新排队条 |
| `queue_adopted` | 正在跑的这一轮采纳了一条「立即插入」的消息（`id` / `content` / `iteration` / `pending`）。该消息已落盘为 user 消息 |
| `queue_unconsumed` | 用户叫停时还没生效的消息，`items[]` 原样退回，客户端应放回输入框 |
| `queue_dropped` | 交接开不了新一轮（活跃轮次到顶），那条消息放回了队列（`id` / `reason`） |
| `turn_handover` | 这一轮自己结束了，队列里的下一条接手（`next_turn_id` / `queue_id` / `remaining` / `session_id`） |
| `artifacts` | 本轮产出了新文件：`items[]`（`path` / `bytes` / `kind` / `tool` / `turn`）。UI 用它把下载链接补到回答下面 |
| `todo` | 任务列表变了：`items[]`（`{id,text,status}`）、`total`、`done`。UI 用它实时更新进度条，不需要等轮次结束。轮次结束、计划被关掉时 `items` 为空，`carried[]` 是这一轮没做完的步骤（下一轮会接回来）；下一轮接回计划时 `resumed: true` |
| `tool_images` | `toolkit_load_image` 把图片附加进了对话：`content` 是那条 user 消息的文本，`images[]` 是 `{path, mime}`。客户端应把它插进当前对话（图片走 `/raw`），与本轮结束时回读会话的结果一致 |

几条刻意的约束：

- **「立即插入」不打断正在执行的工具**，也不撤销模型已经决定的工具调用：它的保证是
  「下一次模型请求之前生效」。第一轮例外——那一轮的工具调用是消息到达之前就定好的。
- **只收文本**。图片必须在请求时解码、校验并落到工作区，`/api/chat` 已经为「开始一轮」做了
  这些；排队路径（包括 `/api/chat` 的默认排队）带 `images` 会明确返回 `400/409
  images_not_queued`，而不是静默丢掉。
- **没有轮次在跑时，`/api/chat/queue` 自己开一轮**（不再返回 `409 no_active_turn`）：
  轮次恰好在这一刻结束也不能把用户的字吞掉。会话这个服务端根本没见过 → `404 not_found`。
- **队列在内存里**：服务重启即丢（已知限制）。
- **任务列表 / 改名 / 删除在轮次进行中会被拒绝（`409 turn_running`）**：这些写操作也是
  "读文件 → 改一处 → 整份写回"，正在跑的 worker 会在下一次迭代把改动覆盖回去。等它结束再来。

内置 Web UI 把这条路径做成了输入框行为：输入框旁边有一个**插话时机**的按钮
（`⏳ 等这轮结束` ⇄ `⚡ 立即插入`，点一下切换，选择记在这个浏览器里）；生成中按 **Enter**
按当前时机排队（输入框上方显示排队条，每条都带着自己的时机标签，都能点 × 取消），
**Alt+Enter** = 立即插入（不管按钮现在是什么），`Shift+Enter` 仍是换行，右侧是「停止」，
旁边还有一个「离开」（只停止跟随、不中断轮次）。

### `metrics`：指标栏的数据来源

`iteration_end` 与 `done` 都带一个 `metrics` 块，内置 UI 用它渲染输入框下方的
「输出速度 / 缓存命中率 / 上下文用量」：

```json
{
  "max_context_tokens": 128000,  // 模型窗口；模型没配 max_context_tokens 时为 0
  "context_tokens": 8642,        // 本轮单次请求最大的 prompt tokens（不是各轮累加）
  "output_tokens": 512,          // 本轮生成的 tokens（多轮工具调用累加）
  "ttft_ms": 640,                // 首字延迟
  "generation_ms": 2140,         // 生成窗口（首字→最后一个增量），t/s 的分母
  "elapsed_ms": 3120,            // 整轮耗时，含工具执行
  "estimated": false             // true：provider 没回 usage，这些数字是本地估算
}
```

输出速度 = `output_tokens / generation_ms`。用生成窗口而不是整轮耗时，是因为后者包含
网络排队与工具执行时间，会把 t/s 压得没有意义；窗口短于 250ms（单块响应、非流式）时
退回整轮耗时。多轮工具调用时两边都是**各轮之和**，所以 `done` 里的 t/s 是「纯生成时间」
的吞吐，而 `elapsed_ms` 会大得多（工具执行不在里面）。

UI 在生成过程中显示的是 `≈` 前缀的**实时估算**：把本轮收到的 `content_delta` /
`reasoning_delta` / `tool_args_delta` 按字符折算成 token，除以「本轮首字→现在」的窗口
（窗口在每次 `iteration_end` 重置，因此工具执行时间同样不计入）。服务端数字到达后立刻
换成真实值——两边的口径一致，实时值不会长时间偏离最终值。

provider 只在 `stream_options.include_usage` 打开时才回传 usage。没回传时后端用同一个
token 估算器补上 `context_tokens` / `output_tokens` 并置 `estimated: true`，UI 用「≈」
标出来；缓存命中率无法估算，于是显示 `—` 而不是编一个数字。每轮日志里也有一行：

```
turn finished ok=true iterations=4 elapsed_ms=3120 output_tokens=512 ttft_ms=640 gen_ms=2140 context=128/128000
```

### 流式渲染的预算：别让 UI 成为瓶颈

SSE 的 delta 比屏幕刷新还密（一个 30 KB 的回答能有几百条）。如果每条 delta 都重建气泡，
工作量就是「段落数 × delta 数」，主线程被占满，Firefox 会直接弹出「此网页拖慢了您的
firefox，可停止此页面」。内置 UI 现在按三条规则做：

1. **一帧一次**：delta 只置脏，真正的渲染在 `requestAnimationFrame` 里做一次，连续 10 条
   delta 合并成一次 DOM 操作。rAF 会被浏览器挂起（后台/被遮挡的标签页，headless 下导航回来
   也可能不再产生帧），所以旁边挂一个 200ms 看门狗：帧来了走帧、看门狗自动取消，帧不来也
   保证每 200ms 至少画一次——事件在收、`state.live` 在长、画面却一动不动是最坏的组合。
2. **只改变化的那部分**：气泡的「结构」（段落数、工具行状态、思考行有无、是否已结束）
   变了才整块重建；纯文字增长只重画最后一个段落 + 思考面板，之前的段落和工具行保持
   原来的 DOM 节点，不会被重新解析、重新创建。
3. **指标栏只写变了的项**：每 500ms 的指标刷新逐项比较，`textContent`/`style.width` 没变
   就不写；贴底滚动也只在真的偏移时才写 `scrollTop`。

同一段 320 条 delta 的流（`tests/ui_render_perf.mjs`）：整块重建从 **324 次降到 4 次**，
样式与布局时间从 ~420ms 降到 ~170ms。

### 子 agent：一轮里并行干几件事（`toolkit_subagent`）

模型手里有整段对话，「这个任务该不该拆」它自己最清楚。所以**不是内核偷偷把简单任务摊成
四个**，而是模型自己决定调不调 `toolkit_subagent`：

```jsonc
{"goal": "整个任务，一两句话",              // 必填
 "tasks": [                                 // 可选：模型已经想好的「闭包」子任务
   {"title": "查清楚 X 在哪儿实现", "prompt": "……", "mode": "ro"},
   {"title": "改掉 Y", "prompt": "……", "mode": "rw"}]}
```

规矩四条：

1. **闭包**：每个子任务的 prompt 写清楚做什么、在哪儿做、做成什么样。子 agent **看不到**
   这段对话，所以它得能独立做完。
2. **`mode`**：`ro` = 只读（可以跟别的只读任务并排跑）；`rw` = 会写文件或跑会改东西的命令
   （**独占**跑：它跑的时候没有别的子任务在跑，它在跑的时候也不许别人起）。拿不准就标
   `rw`——只读的任务标成 `rw` 只是多占一个位置，会写的任务标成 `ro` 就写不了。
3. **不给 `tasks` 就拆一次**：内核自己调一次模型把任务拆开。模型判断「这其实是一件事」时
   会交回「你自己做」，父模型就照常自己干。
4. **子 agent 不能再套娃**：子轮次看不到 `toolkit_subagent` 这个工具，工具本身也拒。

子 agent **继承父轮次的 provider 与 model**（本版不支持给子任务换模型），用**自己的会话**
（`subagent: <title>`，事后能翻）与自己的轨迹文件。父模型最后拿到的是一份排好序的清单
（每份结果标了来自哪个子任务、成功的还是失败的），**汇总由父模型做**——它手里有用户原话和
前面所有上下文，再单独发一次汇总请求只会更贵。

池的大小与上限按工作区覆盖：

```yaml
settings:
  subagent_pool_size: 4              # 池子里最多几个子 agent 同时跑；0 = 不提供这个工具
  subagent_max_tasks: 6              # 一次最多拆几步
  subagent_task_max_iterations: 60   # 一个子任务最多几次模型调用（0 = 用机器的 ceilings）
  subagent_max_result_chars: 8000    # 交给父模型时单个结果截到多少字符
```

子任务花掉的 token **算父轮次的**（`done` 事件带 `subagent_tokens`）——一轮通过池子买来的
一百次模型调用不能看起来像没花钱。过程走 SSE 的 `subagent` 事件（见上面的事件表）。

### 轨迹：每一轮「实际做了什么」的审计记录

会话记录（`/api/sessions/{sid}`）回答「说了什么」，轨迹回答「做了什么」：每一次模型
迭代、每一次工具调用的原始参数与真实输出、上下文压缩、以及工具**自己回报**的文件改动。
被上层 agent 远程操控时，这是唯一不用反推聊天记录的证据链。

- 位置：`<workspace>/.tea_agent_run/trajectories/<session_id>.jsonl`，**一轮一行**。
- 一行 = 一个 turn 对象：`turn_id` / `session_id` / `workspace_id` / `provider` / `model` /
  `started_at` / `finished_at` / `ok` / `iterations` / `usage{prompt,completion,total,cached}`
  / `steps[]` / `files_changed[]`。另外：`task_id`（这一轮在做哪个排队任务，空 = 普通对话）、
  `stop_reason`（这一轮为什么停：`budget` / `repeated_output` / `cancelled`）、
  `repeated_output`（模型在原地打转被闸住）、`budget`（这一轮的预算上限）。
- 步骤 `kind`：
  - `model`：`reasoning_chars` / `content_chars` / 请求的 `tool_calls` 名字 /
    `tokens{prompt,completion,cached}` / `ttft_ms`（provider 没回 usage 时标 `usage_estimated`）；
  - `tool`：`name` / `arguments`（模型发出的原始 JSON 字符串）/ `ok` / `exit_code` /
    `truncated` / `output_filter` + `dropped_lines` / `output`（按上限截断并留标记）；
  - `compaction`：`covered_messages` / `summary_bytes`（`dropped: true` 表示摘要没生成成，
    那一段旧消息被直接丢弃了）。
- `files_changed` 只写工具真实回报的结果：`toolkit_file` 的 write/append/delete/move 带
  `path`（写入还带 `bytes` 与 `size`），`toolkit_exec` 只带 `command`——不猜路径。
- 增量落盘：turn 一开始就写头行，之后每一步**原地刷新同一行**（同偏移重写 + 截断），
  因此进程被 kill 或断电时文件里仍是最后一份完整快照。读入时按 `turn_id` 取最后一条，
  尾部被写坏的半行会被跳过；`?full=1` 里未完成的轮次带 `"partial": true`。
- 文件里不含任何 api_key，API 响应也不含。

```bash
# SSE 的 done 事件直接给出 id，不需要轮询
curl -N -X POST http://device:8383/api/chat -d '{"workspace_id":"ws_x","message":"..."}'
# data: {"type":"done",...,"trajectory_id":"t_1a2b3c4d5e6f"}

curl -s http://device:8383/api/sessions/s_9f8e7d/trajectory            # 摘要，最新在前
curl -s 'http://device:8383/api/sessions/s_9f8e7d/trajectory?full=1'   # 带 steps / files_changed
curl -s http://device:8383/api/turns/t_1a2b3c4d5e6f/trajectory         # 单轮完整轨迹
curl -s 'http://device:8383/api/sessions/s_9f8e7d/trajectory?format=jsonl'  # 原始 JSONL
```

默认视图（摘要）：

```json
[{"turn_id":"t_1a2b3c4d5e6f","started_at":"2026-01-01T00:00:00.000Z","elapsed_ms":4213,
  "ok":true,"iterations":4,"steps":7,
  "usage":{"prompt_tokens":1843,"completion_tokens":512,"total_tokens":2355,"cached_tokens":1024},
  "files_changed":1,"partial":false}]
```

内置 UI 在每条助手回复上方显示一行折叠的「轨迹」（例如 `4 步 · 1.2 s · 284 tok`），
展开后是步骤时间线（模型 / 工具 / 压缩）、工具参数与实际输出、以及本轮改动过的文件与
字节数。

留存与上限，按工作区覆盖（`<workspace>/.tea_agent_run/settings.yaml`）：

```yaml
settings:
  enable_trajectory: true           # false => 完全不写轨迹
  trajectory_step_max_bytes: 8192   # 单条工具输出保留多少字节（超出留截断标记）
  trajectory_max_turns: 200         # 每个会话文件最多留几轮
  trajectory_max_bytes: 8388608     # 每个会话文件最多多少字节（默认 8 MB）
```

超出上限时**从最旧的轮次删起**，并在工作区日志里写清删了什么：

```
trajectory: pruned 1 turn(s) from s_9f8e7d.jsonl (kept 1 turn(s), 629 bytes; limits 1 turns / 8388608 bytes)
```

#### 历史留存：整个 run_dir 的账

上面那几个上限只管**一个文件**。整个工作区的历史（会话记录 + 轨迹）是唯一只增不减的
东西：会话记录其实比轨迹还大（一场长对话动辄几 MB），而它**本来一个上限都没有**。
所以另有一套「按整个 run_dir 算」的留存设置，写在同一份 `settings.yaml` 里：

```yaml
settings:
  subagent_pool_size: 4              # 池子里最多几个子 agent 同时跑；0 = 不提供这个工具
  subagent_max_tasks: 6              # 一次最多拆几步
  subagent_task_max_iterations: 60   # 一个子任务最多几次模型调用（0 = 用机器的 ceilings）
  subagent_max_result_chars: 8000    # 交给父模型时单个结果截到多少字符
```

```yaml
settings:
  history_max_age_days: 0        # 超过多少天的会话与轨迹删掉（0 = 永远留着）
  history_max_bytes: 0            # run_dir 最多占多少字节，超了就按最旧优先删会话（0 = 不限）
  history_compress_after_days: 0  # 多少天没动过的数据 gzip 起来（0 = 不压）
  history_keep_recent: 5          # 最新 N 个会话永远不动
```

三件事各管一头：**太旧的删掉**、**冷数据压起来而不是删掉**、**超预算的按最旧删**。
压起来的那些是普通的 gzip 文件（`gunzip` 能读），读的时候服务端自动解压——会话记录
被压过，界面照旧能打开、能搜。

清理有两个入口：

* `POST /api/workspaces/{id}/gc`（见上面的路由表）：手动清一次，`{"dry_run":true}` 先看
  它打算做什么；
* 设了上面任一项之后，**每轮跑完会自动清一次**（同一工作区最多 10 分钟一次，不吵人）。

服务没开的时候也能清（设备上「磁盘满了」不是启动服务的时刻）：

```bash
tea_agent --gc                      # 按设置清理所有已登记的工作区
tea_agent --gc --gc-dry-run         # 只报告
tea_agent --gc --max-age-days 30 --compress-after-days 7 --max-bytes 104857600
```


---

### 查模型：问 provider 有哪些模型，回填 provider.yaml

`provider.yaml` 里的 `models:` 块是手写的：provider 上了新模型、模型改了上下文窗口，
都得人去改文件。设置页每个 provider 上的「**更新模型**」按钮做这件事：

1. `GET /api/providers/{name}/models` —— 服务端拿 provider 自己的 key 去问
   `GET {api_url}/v1/models`（跟聊天接口同一个地址推导规则：`…/v1` → `…/v1/models`，
   裸域名 → `…/v1/models`）。回答的形状不统一，tea_a2 都读：

   | 上游的回答 | 怎么读 |
   | --- | --- |
   | `{"data":[{"id":…}]}`（OpenAI 系） | `id` 就是模型名 |
   | `{"models":[{"name":…}]}`（Ollama） | `name` 就是模型名 |
   | `{"model-name":{…}}`（一张裸表） | 键就是模型名 |
   | `{"data":["a","b"]}` | 字符串就是模型名 |

   模型名之外的数字，各家放在不同的地方，tea_a2 挨个找：`context_length` /
   `max_context_tokens` / `context_window` / `max_input_tokens` / `max_model_len`
   （上下文），`max_completion_tokens` / `max_output_tokens`（输出上限），
   `supported_parameters` / `capabilities` / `modalities`（工具、思考、视觉）。
   找不到就看内置表（`deepseek-chat`、`gpt-4o` 这类常见模型），再不行就按名字猜
   （`-reasoner` 会思考，`-vl` 能看图），最后留空由人来填。

   回答长这样：

   ```json
   {"ok":true,"provider":"DeepSeek","url":"https://api.deepseek.com/v1/models",
    "models":[{"id":"deepseek-chat","max_context_tokens":128000,"max_output_tokens":8192,
               "supports_tools":true,"supports_reasoning":false,"supports_vision":false,
               "note":"","source":"provider","in_config":true}],
    "current":[{"id":"deepseek-chat","max_context_tokens":128000,"…":"…"}],
    "added":["deepseek-v3.2"],"removed":["deepseek-coder"],
    "warnings":["provider.yaml lists models the provider does not offer: deepseek-coder"]}
   ```

   `source` 说明这个模型的数字是**从哪来的**：`provider`（上游说的）、`config`
   （provider.yaml 里本来就有的）、`builtin`（内置表）、`guess`（按名字猜的）、
   `default`（都不知道）。`added` 是新出现的模型，`removed` 是文件里有、但上游已经
   不提供的模型。

2. 用户在对话框里改完，确认之后 `POST /api/providers/{name}/models`，body 是
   `{"models":[…]}`——**要写进去的最终列表**（顺序 = 顺序，第一个就是默认模型）。

   写入只动这个 provider 的 `models:` 块：别的 provider 和注释原样保留
   （provider.yaml 是给人看的文件，不能因为点了一次按钮就重排它）。
   写完先校验（拿临时文件试加载），通过才替换并热加载配置；轮次正在跑时 409。

   请求里没带的字段沿用文件里原来的值：采样参数（`temperature` / `top_p`）和
   `reasoning_effort` 是用户自己调过的，不该被一次列表更新抹掉。

> 提供方没有这个接口时（返回 404、不是 JSON、或者空列表），`GET` 会得到 502 和
> 一句人话原因，界面照实显示——不会静默地把列表清空。

---

### 改模型配置：PUT /api/providers/{name}/models

`GET /api/providers` 里每个 provider 都带一张 `model_info` 表：模型名 → 这个模型的
完整配置。设置页的「**模型配置**」对话框就是它渲染出来的：

```json
{"providers":[{"name":"deepseek","models":["deepseek-chat","deepseek-reasoner"],
  "model_info":{
    "deepseek-chat":{"max_context_tokens":128000,"max_output_tokens":8192,
      "supports_tools":true,"supports_reasoning":false,"supports_vision":false,
      "reasoning_effort":"auto","has_temperature":false,"temperature":0.7,
      "has_top_p":false,"top_p":0.9,"has_top_k":false,"top_k":0,
      "has_frequency_penalty":false,"frequency_penalty":0,
      "has_presence_penalty":false,"presence_penalty":0,
      "has_seed":false,"seed":0,"note":""}}}]}
```

`has_*` 说的是「这个值到底设了没有」——采样参数**没设**和**设成 0**是两回事：
没设的参数不会进到请求里（网关不认识的字段会回 400），设成 0 会。

写回去用 `PUT /api/providers/{name}/models`，body 是 `{"models":[…]}`。和上面那个
`POST` 不同，这个是**就地改**，不是换掉整个列表：

| 请求里的写法 | 意思 |
| --- | --- |
| `{"id":"deepseek-chat"}` | 只改这一个模型；请求里没带的字段保持文件里的原值 |
| `{"id":"x","temperature":null}` | 清掉这个值（那一行从 yaml 里消失） |
| `{"id":"x","remove":true}` | 把这个模型从 provider 里去掉 |
| `{"id":"x","default":true}` | 把它挪到第一位——第一个模型就是这个 provider 的默认模型 |
| 请求里没提到的模型 | 原样留着，位置也不变 |

能改的字段：`max_context_tokens`、`max_output_tokens`、`reasoning_effort`、
`temperature`、`top_p`、`top_k`、`frequency_penalty`、`presence_penalty`、`seed`、
`supports_tools`、`supports_reasoning`、`supports_vision`、`note`。

```bash
curl -s -X PUT http://127.0.0.1:8383/api/providers/deepseek/models \
     -H 'Content-Type: application/json' \
     -d '{"models":[{"id":"deepseek-reasoner","max_context_tokens":131072,
                      "max_output_tokens":65536,"reasoning_effort":"high",
                      "supports_reasoning":true,"temperature":0.3,"top_k":40,
                      "default":true}]}'
```

写完同样只动这个 provider 的 `models:` 块，先校验再替换，然后热加载。
值不合法（`temperature: 5`、`top_p: 3`、`top_k: -1`、重复的模型名、把模型全删光）
会得到 400，**文件一个字都不会动**。

> **模型级的 `auto` 是「跟随全局设置」，不是「一定不发这个字段」**：模型级写了
> `auto`（或留空）就落到全局那层（`<tea_home>/tea_agent.yaml` 的
> `settings.reasoning_effort`；agent 轮次还叠加工作区 `.tea_agent_run/settings.yaml`），
> 全局那层也是 `auto` 时这个字段才真的不上线，由 provider 用它自己的默认。
>
> 另外思考强度只有在这个模型自己声明了 `supports_reasoning: true`、而且强度不是
> `auto` 的时候，才会真的进到请求里（`reasoning_effort` 字段）。一个不会思考的
> 模型不该被要求思考，而一个不认识的字段会让网关回 400。

---

### MCP

**和 provider.yaml 同目录**的 `mcp.yaml` 里配的 MCP 服务器（Model Context Protocol）是
独立的程序：agent 启动它们，用 stdio 上的 JSON-RPC 跟它们说话，它们提供的工具变成模型
可以调用的工具（见 docs/config.md 的「MCP 服务器」一节）。这三个接口可以在没有模型的
情况下检查它们：

| 接口 | 干什么 |
| --- | --- |
| `GET /api/mcp/servers` | 每个服务器的状态（连上了没有、协议版本、它自称是谁）、它提供的工具、连不上时的原因 |
| `POST /api/mcp/refresh` | 重新连接所有服务器 |
| `POST /api/mcp/servers/{name}/call` | 直接调一个工具 |

```bash
curl -s http://127.0.0.1:8383/api/mcp/servers
curl -s -X POST http://127.0.0.1:8383/api/mcp/refresh
curl -s -X POST http://127.0.0.1:8383/api/mcp/servers/uiautomation/call \
     -H 'Content-Type: application/json' \
     -d '{"tool":"mcp__uiautomation__SearchElements","arguments":{"name":"OK"}}'
```

两条规矩（实测）：

- **工具名必须写全名** `mcp__<服务器>__<工具>`。写短名 → `502 mcp_call_failed`
  （`there is no MCP tool called '…'`）。
- **这条路由是拿服务端的工具清单查名字的**，而那份清单是**握手时读的那一份**。
  服务器在运行中长出新工具（扩展层正是这么做的），要
  `POST /api/mcp/refresh` 之后才调得动。**对话里不需要这一步**：每一轮迭代之前
  服务端会**重新问一遍**每个 MCP 服务器「你现在能做什么」（不重启服务器，状态不丢），
  所以模型存了一个工具、reload 一下，**同一轮里就能用**。

### 扩展层：工具可以长出来（不用改 C++）

`tea_a2` 自带一个扩展层（`sched/a2_ext_py/toolkit/`，它**就是一个 MCP 服务器**）：
一个模块（一个 `.py` 文件）加载之后就是 agent 的工具，**服务端一行 C++ 都不用改**。

```yaml
# ~/.tea_agent/mcp.yaml（provider.yaml 旁边）
servers:
  a2ext:
    command: "python3"
    args: ["/path/to/tea_a2/sched/a2_ext_py/toolkit/mcp_server.py",
           "--modules", "/home/you/.tea_agent/ext",
           "--agent-url", "http://127.0.0.1:8383"]
```

模块的约定只有两条：文件叫 `toolkit_<名字>.py`，里面有两个东西——函数
`toolkit_<名字>()` 和它的说明 `meta_toolkit_<名字>()`。模型看到的工具名是
`mcp__a2ext__toolkit_<名字>`。

扩展服务器另外给模型四个**元工具**：

| 工具 | 做什么 |
| --- | --- |
| `toolkit_save` | 存一个工具（名字、说明、代码）。保存前会检查：名字前缀、schema、代码能不能解析、函数在不在、缺哪些依赖 |
| `toolkit_reload` | 重新加载所有模块（坏的会**报出来**，不悄悄丢掉） |
| `toolkit_list_versions` | 一个工具有哪些旧版本 |
| `toolkit_rollback` | 退回某个旧版本 |

模块住在**用户自己的目录**（默认 `~/.tea_agent/ext/`）：不在发版包里（升级不覆盖），
也不在任何工作区里（模型的 `toolkit_file` 够不着）。每次保存都有审计
（`~/.tea_agent/ext-audit.jsonl`，含代码本身）。不想让模型存工具时，
用 `--no-save` 启动扩展服务器即可。

完整说明（含「什么时候该合并回 C++」）见 [a2_ext_py](a2_ext_py.md)。

### 语音输入

Web UI 的麦克风按钮把录好的音频交给服务端转写，转写服务在 provider.yaml 的 `asr:` 段里
配置（见 docs/config.md）。服务端只做转发，所以这两个接口也可以直接用：

| 接口 | 干什么 |
| --- | --- |
| `GET /api/asr/status` | 转写服务配了没有：`{configured, url, funasr_ws, model, streaming, error}`。没配时 `error` 说明原因。`streaming` 是探活结果（`funasr_ws` 指向的 FunASR 2pass websocket server 现在连得上，结果缓存 2 秒）。 |
| `POST /api/asr/transcribe` | 请求体是**原始 WAV 字节**（`Content-Type: audio/wav`），返回 `{ok, text, elapsed_ms}`。只配了 `funasr_ws` 时走 websocket 流式转写（PCM 分块流过去取 `final`）。 |

```bash
# 转写一个 wav 文件
curl --data-binary @hello.wav -H 'Content-Type: audio/wav' \
     http://127.0.0.1:8383/api/asr/transcribe
# {"ok":true,"text":"开饭时间早上9点至下午5点。","elapsed_ms":181}
```

- 音频必须是 WAV（RIFF/WAVE）。浏览器录完会在页面里解码、重采样成 16 kHz 单声道
  再发过来——SenseVoice 正好要这个格式，服务端不用做转换。
- 没配 `asr:` 段 → 400 `asr_not_configured`；转写服务挂了或拒绝 → 502 `asr_failed`，
  里面是服务自己的原话（比如「model not loaded」）。
- 不是 WAV 的请求体在**转发之前**就被拒了（400 `bad_request`），不会白跑一趟服务。

#### 流式语音输入（FunASR 2pass websocket server）

`asr:` 段配了 `funasr_ws: ws(s)://host:port` 且探活通过（`streaming: true`）时，Web UI 走这条路：
浏览器把麦克风重采样成 16 kHz 单声道 s16le PCM 推给服务端，服务端对一个录音开一条到
`funasr-wss-server-2pass` 的 websocket。文字只填进输入框，**用户自己按 Enter 发送或排队**
（不自动发）。

| 接口 | 干什么 |
| --- | --- |
| `POST /api/asr/stream/start` | 可选 JSON `{wav_name}` → `{ok, session, sample_rate:16000, chunk_size:[5,10,5]}`；给 FunASR 发开场消息 `mode=2pass/is_speaking=true` |
| `POST /api/asr/stream/chunk?session=ID` | 请求体是**原始 PCM**（16 kHz 单声道 s16le，建议 100 ms = 3200 B 一块），转成 binary websocket 帧转发 |
| `POST /api/asr/stream/finish?session=ID` | 告诉 FunASR `is_speaking=false`，句尾纠正随后到 |
| `GET /api/asr/stream/events?session=ID&since=N` | `{ok, session, events:[{seq,is_final,mode,text}], partial, final, done, error, seq}`：`partial` = 已确认句子 + 当前句的在线片段；`final` = 整段录音的纠正文本（`is_final=true` 时 `done=true`） |
| `POST /api/asr/stream/cancel?session=ID` | 立刻结束并清理会话 |

- 未知/已取消的会话 → 404 `not_found`；没配 `funasr_ws` → 400 `asr_not_configured`；
  连不上 FunASR → 502 `asr_failed`。空闲 120 秒或已完成的会话在下次 start 时清掉。
- 与 FunASR 2pass 的线协议（runtime/websocket/bin/funasr-wss-server-2pass）：
  文本帧开场 `{"mode":"2pass","wav_name":...,"is_speaking":true,"wav_format":"pcm","chunk_size":[5,10,5],"audio_fs":16000}`；
  二进制帧 PCM；文本帧结束 `{"is_speaking":false,"wav_name":...}`。
  服务端回文本帧：`mode=2pass-online`（`is_final=false`）= 当前句的增量片段（追加）；
  `mode=2pass-offline`（`is_final=false`）= VAD 断句时该句的**整句**二遍纠错文本
  （替换该句的在线片段，**不是**追加——追加会重叠）；`is_final=true` 的收尾消息 `text`
  只含**最后一句**（常以上一句的标点开头；在静音里结束时可能为空），所以最终文本 =
  已确认句 + 收尾这一句。

### 朗读回复（TTS websocket server）

`tts:` 段配了 `ws:` 指向一个 TTS websocket server（`sched/tts_server.py`，sherpa-onnx 语音模型）
且探活通过（`/api/providers` 的 `tts.available: true`）时，Web UI 输入框旁出现「朗读回复」开关；
开着时每轮 AI 的最终回答（`done`）会被合成成 WAV 播放（被停掉的半截话不读）。

| 接口 | 干什么 |
| --- | --- |
| `GET /api/tts/status` | `{configured, ws, available, speed, sid, probe_error, error}`：`available` 是 websocket 探活结果（缓存 2 秒） |
| `POST /api/tts/synthesize` | 请求体 JSON `{"text": "..."}`（或 `Content-Type: text/plain` 的原始文本；上限 8000 字节）→ 成功返回 `audio/wav`（16-bit 单声道，采样率按 TTS 服务报的），带 `X-Tts-Elapsed-Ms`、`X-Tts-Sample-Rate` |

```bash
curl -s -X POST http://127.0.0.1:8383/api/tts/synthesize \
     -H 'Content-Type: application/json' -d '{"text":"你好，世界"}' -o hello.wav
```

- 没配 `tts:` 段 / ws 不合法 → 400 `tts_not_configured`；空文本或超长 → 400 `bad_request`；
  TTS 服务连不上或报错 → 502 `tts_failed`。
- 与 `sched/tts_server.py` 的线协议：文本帧 `{"text":"...","speed":1.0,"sid":0}` →
  文本帧 `{"type":"audio_start","sample_rate":16000,"channels":1,"format":"pcm_s16le","samples":N,"id":1}`
  → 若干 binary 帧（s16le 单声道 PCM）→ 文本帧 `{"type":"audio_end","id":1,"elapsed_ms":...}`；
  失败回 `{"type":"error","message":"..."}`。另有 `{"type":"ping"}` → `{"type":"pong"}`。

### 原语层：给脚本用的 API

产品是「聊天」和「任务队列」；**原语**是「一次模型调用」「一条记录」「一个事件」。
策略——什么时候开工、做什么、什么时候停、通知谁——应该写在脚本里，而不是长在服务端里。

| 接口 | 干什么 |
| --- | --- |
| `POST /api/llm/chat` | **一次模型调用**：没有 agent loop，不执行任何工具。`{prompt\|messages, system, provider, model, tools, stream, ...旋钮}`。不流式时返回 `{content, reasoning, tool_calls[], usage, elapsed_ms, knobs}`；流式时是 SSE（`content_delta` / `reasoning_delta`，最后一条 `done` 带全部结果）。`tools` 原样透传——协议归调用方，服务端只负责把请求送出去。旋钮见下面的「一次调用能带哪些旋钮」。 |
| `POST /api/chat` | agent loop 本身也是原语：多带 `system_prompt`（换掉人设，设备事实/工作区指令仍在）、`tools`（只给模型这几个工具，给 `[]` 就是纯聊天）、`task_id` + `task_context`（这一轮在做某个排队任务，模型会据此汇报进度）、**旋钮**（跟 `/api/llm/chat` 同一套，只对这一轮生效）。 |
| `GET /api/providers/{name}/usage` | 这个 provider 的额度（5 小时窗口 + 每周窗口）；provider 没声明额度端点时是 400。 |

### 网页搜索：DeepSeek 的 search / fetch 怎么用

DeepSeek 的搜索和抓取**不是模型自己执行的工具**，而是 provider 上的两个端点
（`/v1/tools/search` 与 `/v1/tools/fetch`）。tea_a2 自己调这两个端点，把结果当工具结果
喂回模型。开着的是 provider 级的开关：

```yaml
providers:
  DeepSeek:
    supports_search: true      # 放开 toolkit_search
    supports_fetch: true       # 放开 toolkit_fetch
```

在 `/api/chat`（agent loop）里，这两个工具跟别的工具一样给模型用。
**`/api/llm/chat` 是原语层，它不执行任何工具**——所以要在这条路上用搜索，有两条路：

**① 脚本自己转（机制层的做法）**

```bash
# 模型说要搜什么
curl -s -X POST $B/api/llm/chat -H 'Content-Type: application/json' \
  -d '{"prompt":"搜一下 tea_a2","tools":[{"type":"function","function":{
        "name":"toolkit_search","description":"搜索网页",
        "parameters":{"type":"object","properties":{"query":{"type":"string"}}}}}]}'
# → {"tool_calls":[{"name":"toolkit_search","arguments":{"query":"tea_a2"}}], …}

# 脚本自己去跑这个工具
curl -s -X POST $B/api/tools/call -H 'Content-Type: application/json' \
  -d '{"tool":"toolkit_search","arguments":{"query":"tea_a2"}}'
# → {"ok":true,"tool":"toolkit_search","output":"1 result(s) for: tea_a2 …"}

# 把结果喂回去，模型接着回答
curl -s -X POST $B/api/llm/chat -H 'Content-Type: application/json' \
  -d '{"messages":[{"role":"user","content":"搜一下 tea_a2"},
                    {"role":"assistant","content":"","tool_calls":[
                       {"id":"call_1","type":"function","function":{"name":"toolkit_search",
                        "arguments":"{\"query\":\"tea_a2\"}"}}]},
                    {"role":"tool","tool_call_id":"call_1","name":"toolkit_search",
                     "content":"1 result(s) for: tea_a2 …"}]}'
```

**② 一次调用就完事（`web_tools: true`）**

```bash
curl -s -X POST $B/api/llm/chat -H 'Content-Type: application/json' \
  -d '{"prompt":"搜一下 tea_a2","web_tools":true}'
```

服务端把 provider 能提供的网页工具（`toolkit_search` / `toolkit_fetch`）告诉模型；
模型要搜索时，**服务端替它调那个端点**，把结果喂回去，模型接着回答。最多 4 轮。

回答里带一段 `web_tool_calls`，说的是服务端替模型做了什么：

```json
{"content": "我搜到了，这是答案。",
 "web_tool_calls": [{"tool": "toolkit_search", "ok": true, "elapsed_ms": 412,
                     "arguments": {"query": "tea_a2"}, "output": "1 result(s) …"}]}
```

**只有网页工具会被执行**：模型要是调了别的工具，那个调用照旧回到调用方手里
（这条路由答应的是「一次模型调用」，不是「一个 agent」）。没开 `web_tools` 时，
服务端一个工具都不执行——这是这条路由的约定。

流式（`"stream": true`）也一样：最后的 `done` 帧里带着 `web_tool_calls`。

> 搜索是**按次计费**的（provider 每次调用都收钱）。`web_tools: true` 的调用因此有一个
> 轮数上限（4 轮），`/api/tools/call` 一次只算一次。

### 一次调用能带哪些旋钮

机制接口要给出足够的策略组合：调用方要能一次说清「用哪个模型、别思考、随机性多低」，
不用去改这台机器的配置。

`POST /api/llm/chat`（以及 `POST /api/chat` 的这一轮）接受：

| 旋钮 | 取值 | 说明 |
| --- | --- | --- |
| `reasoning_effort` | `auto` / `none` / `off` / `minimal` / `low` / `medium` / `high` / `xhigh` / `ultra` / `max` | **思考强度**。`auto`（和不传）是「**不发这个字段**」，provider 用它自己的默认；`none` / `off` 是「不思考」。值原样上线，网关认什么就是什么——**实测（2026-12-08）：DeepSeek 与 MiniMax 都只认 `none`**，写 `off` 会 400；小米 MiMo 也只认 `none`。`ultra` 是 DeepSeek 自己的档位 |
| `temperature` | 0–2 | 采样温度 |
| `top_p` | 0–1 | 核采样 |
| `top_k` | 0–1000000 | 只取前 k 个（vLLM / Ollama 一类网关）；0 = 不设 |
| `frequency_penalty` / `presence_penalty` | -2–2 | 频率 / 存在惩罚 |
| `seed` | 0–2147483647 | 随机种子（0 也是真种子，只有 `null` 才是不设） |
| `max_tokens` | 整数 | 单次输出上限 |

**优先级**：请求体 > 机器设置（`tea_agent.yaml` 的 `settings:`）> 模型自己的配置
（`provider.yaml` 的 `models:` 块）。**没人设的旋钮不会出现在请求里**——网关不认识某个
字段会回 400。

> **`reasoning_effort` 是唯一的例外**：它是**模型级优先**（模型自己配的值胜过全局设置），
> 且模型级写 `auto` 表示「跟随全局」，不是「不发这个字段」。其余旋钮都是全局设置优先、
> 模型配置兜底。

**`null` 是「清掉」**：请求体里写 `"temperature": null`，这个字段就离开请求了，
哪怕模型配置里设了它。

**写错了会报错，不会被悄悄忽略**：`{"temperature": "很冷"}` 是 400（并说清楚是哪个
旋钮、应该是什么），不是一个「设了但没生效」。

**响应里带 `knobs`**：这一次真正发出去的是什么。`knobs.reasoning_effort` 是实际的值，
`knobs.reasoning_effort_sent` 说明这个字段**有没有真的上线**（`auto` 就是没有）。
其余旋钮同理，没设的就是 `null`。调用方可以据此确认「我说的禁思考，真的禁了」。

一个例子（Firefox 翻译插件）：要便宜、不要思考、翻译要稳定：

```json
{"prompt": "把这段译成中文：…", "model": "deepseek-chat",
 "reasoning_effort": "off", "temperature": 0.2, "max_tokens": 512}
```

> 「不思考」能不能真做到，取决于那个网关认不认这个值：认，就关掉了；不认，它会**忽略**
> 这个字段（模型照样思考）或者**报错**（小米 MiMo 收到 `off` 是 400：*reasoning_effort must
> be one of 'none', 'low', 'medium' or 'high'*）。响应里的 `knobs.reasoning_effort_sent` 只能
> 证明**字段上线了**，证明不了网关照做了。
>
> **实测（2026-12-08，对着真网关打）**：
>
> | 网关 / 模型 | 「不思考」怎么写 | 结果 |
> |---|---|---|
> | DeepSeek `deepseek-flash` | `reasoning_effort: none` | 关掉了（思考 616 字 → 0 字） |
> | DeepSeek | `reasoning_effort: off` | **400**（*unknown variant `off`*） |
> | MiniMax `MiniMax-M3` | `extra_body: {thinking: {type: disabled}}` | 关掉了（366 字 → 0 字） |
> | MiniMax `MiniMax-M3` | `reasoning_effort: none` | **没关掉**（照样思考） |
> | MiniMax `MiniMax-M3.1-Flash` / `M4` | 任何写法 | **400**（*requires adaptive thinking*）——关不掉 |
>
> 也就是说：**`none` 是多数网关认的拼法，`off` 基本没人认**；而 MiniMax 那两个
> adaptive-thinking 的模型**根本关不掉思考**（只能换模型）。要绝对不思考，只能选一个
> 本来就不思考的模型。

`sched/tea_api.py` 是这两层接口的客户端（纯标准库，设备上跑得起来）：`Tea` 说 agent 的
原语层，`Queue` 说任务队列（任务相关的接口住在 Python 侧的队列上，不在 agent 上）：

```python
from tea_api import Tea, Queue

tea = Tea("http://127.0.0.1:8383")
quota = tea.usage("minimax")              # 额度

queue = Queue("http://127.0.0.1:8283")
task = queue.create_task("do the thing")
queue.start_task(task["id"])
for event in queue.events():              # 订阅，而不是轮询
    if event["type"] == "task_done":
        notify(event["task"])             # 通知怎么发，是你的事
```

`Queue` 会把队列的信封（`{code, message, request_id, data}`）拆开：`data` 里的东西直接
给你，`code` 非零就抛 `ApiError`。带一把项目钥匙就只看得见那个项目。

### 任务队列：另一个服务（`sched/task_server.py`，默认 127.0.0.1:8283）

任务相关的接口**不住在 agent 上**，住在队列（Python 侧，纯标准库）上：队列自己记任务
记录、发事件、查额度，再通过 `POST /api/chat` 驱动 agent 的轮次。

| 方法 | 路径 | 干什么 |
| --- | --- | --- |
| `GET` | `/api/tasks?workspace_id=&status=` | 队列（每种状态的计数） |
| `POST` | `/api/tasks` | 排一个任务：`{prompt, title?, workspace_id?（或 workspace?，写路径也行）, provider?, model?, model_params?, not_before?（或 start_at）, allow_paths?, meta?, mode?（`"ro"` 只读 / `"rw"` 会写，默认 rw）}` |
| `GET` | `/api/tasks/{id}` | 一个任务：状态、进度、结果、**生成物（每个带下载链接）** |
| `GET` | `/api/tasks/{id}/download?path=` | 下载这个任务产出的一个文件（队列代为伺服，agent 在别的机器上也点得开；只服务这个任务**真产出过**的文件） |
| `GET` | `/api/tasks/{id}/export?format=zip` | 整包结果（`manifest.json` / `final_answer.md` / `conversation.jsonl` / `events.jsonl` / `artifacts/`） |
| `POST` | `/api/tasks/{id}/start` / `/cancel` / `/confirm` / `/retry` | 现在就做 / 停掉 / 回答「问你呢」/ 重做一个失败的 |
| `GET` | `/api/workspaces` | 任务可以放在哪些工作区里（agent 的 + 队列自己的） |
| `GET` | `/api/providers` | agent 认识的 provider 和它们的模型（队列网页的下拉框是它们画的） |
| `GET` | `/api/events` | 事件流（SSE）：`task_created` / `task_done` / `task_failed` / `task_waiting_confirmation` / … |
| `GET` | `/api/health` | 队列自己、它连着的 agent、额度还剩多少、指标 |

`model_params` 是**这一轮**的模型旋钮（`temperature` / `top_p` / `top_k` /
`frequency_penalty` / `presence_penalty` / `seed` / `max_tokens` / `reasoning_effort`）——
和上面那张旋钮表是同一套，只对这一轮生效；写错名字或者超范围当场 400（不会等到开工
才发现）。`not_before` 认 `"+5"`、`"23:30"`、`"+30m"`、`"+2d"`、绝对的
`"2026-10-24T09:00:00Z"`，也认**本机时间** `"2026-10-24T09:30"`。

队列的完整说明在 `docs/tasks.md`；队列自己的网页在 <http://127.0.0.1:8283/>——一张表把
上面的设置填一遍，做完的任务卡上就是最终回答和**生成物的下载链接**。

### 项目钥匙：门不是万能钥匙

队列给每个项目发一把钥匙（`POST /api/projects {"workspace_id": "ws_…"}`，本机操作者才能发，
幂等：同一个项目永远是同一把）。带上钥匙（`Authorization: Bearer <key>`）之后：

| 看到的东西 | 带钥匙的人看到什么 |
| --- | --- |
| `GET /api/tasks` | 只有自己项目的任务（`counts` 也只数自己项目的） |
| `GET /api/tasks/{id}`、`/events`、`/export` | 自己项目的随便看；别人的 → `403` |
| `GET /api/audit` | 只有自己项目的行（`submit` 那行里带着提示词） |
| `GET /api/projects` | 只有自己那一条（名册不是公共的） |
| `GET /api/events`（SSE） | 只有自己项目的事件 |

**不带钥匙 = 本机操作者**，什么都看得到（队列就在本机，操作者是主人）。

**带了钥匙就必须是真的钥匙**：不属于任何项目的钥匙 → `401`。
以前写错一个字符会静默变成「本机操作者」，也就是一把万能钥匙——那不是安全，是没报错。

一把钥匙只能开自己项目：带钥匙的人不能再领别的项目的钥匙（`403`）。

> 注意：项目钥匙守的是**队列**这一层，它背后的 agent 接口（`/api/workspaces`、`/api/chat`）
> 还没有钥匙的概念——要真正做到「项目之间互相看不见」，agent 那一层也得按项目分。

---


---

← 回到 [README](../README.md)

---

← 回到 [README](../README.md) · 命令清单见 [使用手册](tea_a2_manual.md)
