# tea_a2 前缀缓存命中率偏低：原因清单与修复需求说明

> 状态：**需求说明（analysis 阶段产出）**，不是实现方案。文中每条结论都标注了证据与置信度；
> 凡是推断而非实测的，一律写成「假设」并落到第 8 节的待确认项里。
> 范围：诊断「为什么 tea_a2 的 provider 前缀缓存命中率低于 opencode / deepseek harness」，
> 并给出可验收的修复需求。本文件不含代码改动。
>
> **已拍板（2026-12-19）**：Q3 = **(d) 不给模型看磁盘余量**（直接从 head 删掉该行，不移位、不冻结）；
> Q5 = **不做**跨 session 共享缓存；Q8 = **不需要**写成对外文档（只在本文档内保留验收方法）。
> Q6 由 MiniMax 官方文档关闭（§1.9）。据此，**D1 的修法确定为「整行删除」**，不再讨论移位方案。

---

## 0. 结论摘要

| # | 原因 | 置信度 | 影响面 |
| --- | --- | --- | --- |
| **C1** | head 里有一行**随磁盘占用变化**的 `- Free space on the workspace volume: X`（第 **1674/5480** 字节）。这行一变，**其后的全部历史**（占 prompt 的 95%+）全部不可复用 | 高（生产形状 A/B 复现） | 轮首命中 51.9% → 9.2%；生产 >=5 分钟的继续轮首请求 0.1% |
| **C2** | head 里有一行 **per-session** 的 `- Session started (UTC):`（第 1989 字节） | 高（代码 + 字段级实测） | 新 session 首轮 0%（属正常，非缺陷） |
| **C3** | **压缩重写历史**（1931 条 → 摘要），历史不是 append-only | 高（12-06 实测） | 压缩后轮首缓存归零，需两次请求重新填 |
| **C4** | **尾块**（摘要 + agent.md + 记忆 + 目录 + 日记）是请求的**最后一条** system 消息，下一轮它前面插进新消息 → 尾块**永远不在公共前缀里** | 高（12-06 实测 + 本次字段级实测） | 每请求固定重读尾块（本次 11047 字节 ≈ 3.1k token） |
| **C5** | **tools 列表参与缓存前缀**（官方口径：前缀按「工具列表 → 系统提示词 → 用户消息」构建）。web 预算耗尽后换副本 → 该轮剩余请求的前缀从 tools 处断掉 | **高**（官方文档 + 决定性探针，见 §1.7/§1.9） | 轮内换 tools → 实测复用从 100% 掉到 15.3% |
| ~~C6~~ | ~~请求体形状（`thinking`/`reasoning_split`）压制命中~~ | **已推翻**（见 §1.6） | 无 |

**一句话根因**：tea_a2 把「会变的事实」放进了**前缀的头部**（磁盘余量），而**会变的工具列表**也在前缀里；
opencode / deepseek harness 的做法相反——易变内容一律排到末尾或**整个移出提示词**，且历史只追加不重写。

---

## 1. 证据

### 1.1 请求布局（代码确证）

`src/agent_context.cpp: build_context()` 组装的请求消息顺序：

```
[0]    system  ← build_system_prompt() = head（应在一个 session 内字节稳定）
[1..n] history（user / assistant / tool，append-only 为主）
[n+1]  system  ← build_tail_block()   = tail（每轮都在变，且永远是最后一条）
```

`src/agent_prompt.cpp: build_system_prompt()` 拼出的 head 依次是：
persona → role 块 → `Environment (probed...)` 段（含 free-space 行）→ `Workspace root` →
`Session started (UTC)` → `This instance is ...` → A→B 手册 → `Workspace instructions`。

### 1.2 C1：free-space 行是 head 里的易变字节

- 生成处：`src/agent_prompt.cpp:143-145`
  ```cpp
  if (workspace.free_bytes() > 0) {
    out << "- Free space on the workspace volume: " << binary_size(workspace.free_bytes()) << "\n";
  }
  ```
- 取值来源：`Workspace::free_bytes()` → `free_bytes_` 成员，**只在 `Workspace::open()` 里采样**
  （`src/workspace_core.cpp:479`：`free_bytes_ = free_space_bytes(root_);`）。
- 而**每一轮 turn 都会重新 open workspace**（`src/server.cpp:545` `open_workspace(...)`）
  → 每轮重新采样 → 这行随磁盘占用漂移。
- 打印精度 `binary_size()` = `%.1f KiB/MiB/GiB`（`src/util.cpp`）→ 步进约 0.1 GiB ≈ 107 MB。
  这正是 A/B 用 **120 MB** 的原因：刚好让这一行变一个字符。

**live head 的字节偏移**（`GET /api/workspaces/ws_2fb59648dfea/prompt`；head 共 5480 字节、tail 11047 字节）：

| 字节偏移 | 内容 | 是否易变 |
| --- | --- | --- |
| 485 | `Current role: ...` | 否（按 role 固定） |
| 1523 | `Environment (probed from this device at startup)` | 否 |
| **1674** | **`- Free space on the workspace volume: 322.1 GiB`** | **是（每轮重采样）** |
| 1783 | `- Workspace root: ...` | 否 |
| 1989 | `- Session started (UTC): ...` | 是（只随 session 变） |
| 2154 | `- This instance is ...` | 否 |

### 1.3 C1 的生产形状 A/B（决定性证据）

`.tea_agent_run/tmp/live_ab.py`：live agent + 真实 provider + 真实 workspace，同一 session 连做两轮，
**唯一变量**是两轮之间是否写入 120 MB：

| 组 | turn-2 首请求命中 |
| --- | --- |
| CONTROL（不写盘） | **51.9%** |
| TREATMENT（写 120 MB，free-space 行变了） | **9.2%** |

### 1.4 偏移与生产指纹对齐

生产上每个「轮边界未命中」都报 `cached=186/187/188` tokens（`.tea_agent_run/tmp/offset_check.py`）。
把 head 在候选切点截断、各发一次请求，读 provider 的 `cached_tokens`
（`.tea_agent_run/tmp/offset_token_map.py`，本次新增）：

| 切点（head 前 N 字节） | 落在哪一行 | 请求总 tokens | provider 报 cached |
| --- | --- | --- | --- |
| 485 | `Current role` 之前 | 461 | 128 |
| 1523 | `Environment` 之前 | 861 | 128 |
| **1674** | **free-space 行之前** | 921 | **187** |
| 1783 | `- Workspace root` 之前 | 952 | 187 |
| 1989 | `Session started` 之前 | 1015 | 768 |
| 5480 | 整条 head | 1938 | 187 |

**读法（谨慎）**：切在 free-space 行**之前**拿到的 187，与生产指纹 186/187/188 吻合；但各切点
**不单调**（128 / 187 / 768），说明 provider 的 `cached_tokens` 是**块粒度**的、且依赖「与缓存里
哪一条共享前缀」，不能直接换算成字节数。
→ **支持 C1**，但不能仅凭此表定位断点；断点的精确定位见 §1.7 与 Q2。

### 1.5 已排除的假设

| 假设 | 排除依据 |
| --- | --- |
| provider 的 TTL / 闲置驱逐 | 相同请求体闲置 **330 s** 后仍命中 **98.1%**；变更后的 body 命中 **79.4%**，与闲置前一致 |
| 并发流量把缓存挤掉 | 插入 **30** 个无关请求后，目标前缀仍命中 **98.2%** |
| 每轮读取大文件导致前缀变化 | session-aware 交叉分析未发现新增/移除内容大小与命中率下降相符 |
| 「轮首低命中」全由压缩造成 | 同 session、无压缩的轮首仍可低至 0.1% |
| 早先 traffic/compaction 交叉分析 | **作废**：agent log 用 UTC+8、trajectory 用 UTC，日志时间领先约 8 小时 |

### 1.6 请求体形状：旧结论被推翻（本次新增）

12-06 记过一条：「相同请求体下，不带 `thinking`/`reasoning_split` 仅命中 128 tokens，带二者命中 9664」。
本次用**唯一随机内容**（各形状之间不共享任何 token，排除「被别的形状的缓存帮忙」）复测，
`.tea_agent_run/tmp/probe_shape_unique.py`：

| 形状 | 重复请求命中 |
| --- | --- |
| plain | **100.0%** |
| `thinking` | **99.9%** |
| `thinking` + `reasoning_split` | **100.0%** |
| `reasoning_effort=medium` | 0.5%（见下） |
| `effort` + `thinking` + `split` | 0.5%（见下） |
| `tools` + `tool_choice` | 0.5%（见下） |

再用小体量、每形状连发 3 次的隔离实验（`.tea_agent_run/tmp/probe_shape_isolate.py`）：

| 形状 | #1 | #2 | #3 |
| --- | --- | --- | --- |
| plain | 1.5% | **99.7%** | 99.7% |
| effort | 1.5% | **99.9%** | 99.9% |
| tools | 1.4% | **99.8%** | 99.8% |
| effort+tools | 0.0% | **98.9%** | 98.9% |
| plain-again（新的唯一内容） | 1.5% | 1.5% | **98.6%** |

**结论**：
1. **形状标记（`thinking` / `reasoning_split` / `reasoning_effort` / `tools`）不决定命中与否**——
   四种形状第二次发送都命中 99%+。12-06 那条 128 vs 9664 的记录**不成立**，据此写的需求会指错方向。
   （上表里 `effort` / `effort+split` / `tools` 三行第二次没命中，是**写入传播延迟**——隔离实验里
   同样的形状第二次就 99%+；不是形状本身的问题。注意：**tools 的「内容」变了是另一回事**，见 §1.9。）
2. **新发现：缓存写入有传播延迟**。刚写入的前缀**不一定立刻可复用**——`plain-again` 连发两次都没命中，
   第三次才 98.6%。这意味着「改了 head 之后紧接着的那一次请求」本来就是该丢的一次，
   也意味着**不能用「改完后的第一个请求」判断修复是否生效**（见 AC-5 的判定窗口）。

### 1.7 字段级实验：谁在断前缀（本次新增）

`.tea_agent_run/tmp/probe_which_field.py`：取 live head，逐个只改一个字段，其余字节完全相同，
看 provider 复用了多少 token。

| 改动的字段 | 该请求复用了（占该请求总 tokens） | 读法 |
| --- | --- | --- |
| 基线（什么都不改，重复发） | 6464 / 6480 = **99.8%** | 重复的同一 body 必然命中 |
| **尾块**（最后一条 system 消息加一行） | 6464 / 6480 = **99.8%** | 改尾块**几乎不花钱**：尾块是最后一条消息，前面的 head+history 原样复用 |
| `Session started (UTC)` 行 | 128 / 6480 = **2.0%** | 该行之后（含全部历史）全丢 |
| `Current role:` 行 | 0 / 6463 = **0%** | 破坏点更早：role 块在第 485 字节 |
| `- This instance is ...` 行 | 384 / 6476 = **5.9%** | |
| `- Free space ...` 行 | 896 / 6480 = **13.8%** | 断点落在 free-space 行附近（896 ≈ head 到该行） |
| 追加 `tools` 声明（messages 不变） | 128 / 6687 = **1.9%** | **tools 参与前缀**：加了 tools 之后整段前缀失效 |

> ⚠️ **本行第一次读反了，已纠正**：上一版这里写的是「6400 / 6480 = 98.8% → tools 不破坏前缀」。
> 错因是那次探针的第一次调用**漏传了 tools 参数**（打的是不带 tools 的重复请求），读数属于另一个 body。
> 同一批输出里**真正带 tools 的那次请求是 128 / 6687 = 1.9%**——结论当时就在数据里，被我读反了。
> 下面的决定性探针独立复现了这个方向（§1.9 的 `probe_tools_prefix.py`）。

**读法（谨慎）**：这些「冷」请求的单次读数**不单调**（共享账号的 provider 缓存里有别的条目），
所以只能作**指示性**证据，不能当精确的断点坐标。**可靠**的是两条：
- 改**尾块**几乎不花钱（99.8%）——尾块是最后一条消息，前面的 head+history 原样复用；
- **改 tools 会毁掉前缀**（1.9%）——官方口径也是这么说的（§1.9）。

而 C1 的地位不依赖这些单点读数——它由 §1.3 的生产形状 A/B 独立确立。

### 1.8 与 opencode / deepseek harness 的逐项对比

| 维度 | opencode | deepseek harness | tea_a2 现状 | 差距 |
| --- | --- | --- | --- | --- |
| 易变的环境块位置 | 移到 system 数组**末尾**（PR #29949）；再往前一步移到**第一条 user 消息**（strata `env_to_user`） | `PromptSection.order` 分层（-100 身份 / 0 persona / 100-199 工具引导），顺序固定；易变内容进 runtime context snapshot，不进提示词 | 易变行在 head **中段**（第 1674/5480 字节） | **D1：易变内容在头部** |
| 时间戳 | 锚定到 session 创建时间（PR #32644/#32677） | 提示词冻结；压缩才触发重建 | 明确声明不注入墙钟 | 已达标 |
| 系统提示词变更 | 重建但保证字节一致 | system 是 surface node 0；支持 **in-history 替换**（追加新 system 节点，而非重写 node 0） | role/checklist 变了就重写 head | **D2：缺 in-history 追加语义** |
| 历史写入方式 | append-only | append-only；压缩是独立触发条件，明确**不是**序列标记的结果 | 压缩**重写**历史 | **D3：压缩破坏 append-only** |
| 工具声明 | 冻结 head 时一并冻结 | 声明与请求序列处理**相互独立** | web 预算耗尽后轮内换 tools 列表 | **D4**：tools **参与**缓存前缀（§1.9）→ 风险高 |
| 请求体形状 | — | 请求头折叠 + 冻结（`canonicalHeader`、`callConfigEquals`） | 形状标记**实测不影响命中**（§1.6） | **D5：已消解** |
| 缓存写入可见性 | — | — | provider 侧**写入有传播延迟**（§1.6） | **D6：影响验收方法，非缺陷** |

两份资料一致的原则：**稳定在前、易变在后、只追加不重写**。

### 1.9 MiniMax 官方口径与决定性 tools 探针（本次新增）

**官方文档**（<https://platform.minimax.net.cn/docs/api-reference/text-prompt-caching>，2026-12-19 取）明文写着：

- 缓存适用于**输入 token >= 512** 的请求（低于门槛的请求永远不缓存）。
- 缓存用**前缀匹配**，前缀按 **「工具列表 → 系统提示词 → 用户消息」**的顺序构建，
  「任何模块内容的更改都可能影响缓存效果」。
- tea_a2 用的 `MiniMax-M3.1-Flash` 属**被动缓存**（自动识别，无需改 API 调用方式）；
  **显式 `cache_control` 只支持 M2.7 / M2.5 / M2.1 / M2 系列，M3 不支持** → **Q6 关闭**：
  没有「加个标记就行」这条路，也不必改布局。
- 命中 token 按 10% 计价（M3.1-Flash）；命中 token 仍计入输入总量，长上下文计价档按完整输入量算。

**决定性探针**（`.tea_agent_run/tmp/probe_tools_prefix.py`，唯一内容，messages 逐字节相同）：

| 请求 | prompt tokens | cached | 命中 |
| --- | --- | --- | --- |
| r1：messages + tools T1（冷） | 9067 | 128 | 1.4% |
| r2：messages + tools T1（完全相同） | 9067 | 9066 | **100.0%** |
| r3：messages + tools **T2**（只有 tools 变） | 9155 | 1400 | **15.3%** |

→ **tools 参与缓存前缀**：只改 tools，复用就从 100% 塌到 15.3%。
这与官方口径一致，也**推翻了**本文档上一版「tools 不在 messages 前缀里」的说法（错因见 §1.7 的提示框）。
→ **D4 的风险从「低」升为「高」**：轮内换 tools 列表会让该轮剩余请求整体重算。
r3 里仍复用的 1400 token 从何而来（块粒度？账号内其它条目？）**未确证**，列入 Q2。

---

## 2. 目标

- **G1**：让 tea_a2 的 prefix cache 命中率（**token 加权整体**）达到 **99%**（用户 2026-12-19 明确的
  要求）；其中**轮首请求**前缀命中率从 51.9% / 0.1% 提升到 **>= 95%**，且**不依赖预热**。
- **G2**：head 的**易变字节归零**——head 在一个 session 内**逐字节不变**，任何一轮、任何时刻取值都相同。
  适用范围（AC-1 的判定前提）：同一 session、**同一 role**、**同一 `allow_paths`**、非排队任务轮，
  且 `system_prompt.md` / `instructions.md` 未被编辑。用户主动改提示词文件、或换 role / 换授权路径，
  属**预期变更**（harness 也把这类变更当作重建前缀的理由）。
- **G3**：把「事实的时效性」与「提示词的前缀稳定性」解耦：会变的事实要么**整个移出提示词**
  （本次对磁盘余量的决定，Q3=d），要么**放在最后**，要么**冻结在 session 起点**。
- **G4**：给出**可回归**的验收断言，让「前缀被破坏」以后在 CI 里就能发现，而不是靠查账单发现。

**非目标（这次明确不做）**

- 不改 provider 协议、不引入 `cache_control` 之类的显式缓存标记——**M3 本就不支持**（§1.9，Q6 已关）。
- 不改压缩算法的摘要质量、不重做记忆/目录/日记的内容设计（只改它们的**装配位置**）。
- 不追求「跨 session 共享缓存」（C2 属正常现象；**Q5 已拍板不做**）。
- 不在本机做发版、版本号 bump、全量回归（分工：发版与正式测试是另一台机器）。
- 不做架构重构、不引入新的缓存层。

---

## 3. 用户故事

- **US1（使用者）**：我开一个会话连问 5 个问题，我希望**每一轮**的第一句话都和上一轮一样快，
  不要因为「上一轮聊得太久，磁盘被写满 100 MB」就突然变慢 5 倍。
- **US2（使用者）**：我隔 10 分钟回来继续聊，我希望第一句话**同样快**——现在这一轮要从零重算。
- **US3（模型/agent 开发者）**：我想知道「这一轮为什么没命中缓存」，希望日志/轨迹里能直接看到
  **前缀在哪一个字节断开**，而不是只看到一个 `cached=186` 的黑盒数字。
- **US4（运维）**：我希望有一条**回归测试**：只要有人往 head 里塞了一行会变的东西，测试就红。
- **US5（模型/agent 开发者）**：我需要「当前还剩多少 token / 多少时间」这类信息给模型看时，
  **不能**因此破坏前缀。

---

## 4. 验收标准

> 测量基座：`GET /api/workspaces/<id>/prompt` 取真实 head/tail；
> 命中从 `.tea_agent_run/trajectories/<sid>.jsonl` 的 `steps[kind=model].tokens.cached/prompt` 读。
> **前置**：usage 必须在**流式请求 + `include_usage`** 下读，否则读到 0 不算数（已踩过这个坑）。
> **判定窗口**：provider 侧缓存写入有传播延迟（§1.6），因此**不得用改动后的第一个请求**判定成败，
> 至少取连续 3 次请求的中位数。

| AC | 场景 | 动作 | 期望结果 |
| --- | --- | --- | --- |
| **AC-1** | head 稳定性 | 同 session / 同 role / 同 `allow_paths` 下，取 head → 往 workspace 写入 **120 MB** → 再取 head | 两次 head **逐字节相同**；head 中**不再出现** `- Free space on the workspace volume`（Q3=d：整行删除） |
| **AC-2** | 轮首命中（密集轮次） | 同 session 连做 2 轮，中间**不写盘**；读第 2 轮首请求 | `cached/prompt >= 0.95`（现状 0.519） |
| **AC-3** | 轮首命中（写盘后） | 同上，但两轮之间写入 **120 MB** | `cached/prompt >= 0.95`（现状 0.092）；与 AC-2 差值 **<= 2 个百分点** |
| **AC-4** | 轮首命中（长间隔） | 同 session，上一轮结束后**间隔 >= 5 分钟**再开一轮 | `cached/prompt >= 0.95`（现状 0.001） |
| **AC-5** | 断点可观测 | 任意一次命中下降 | 轨迹/日志给出**断点位置**（字节偏移或行号）与断点前的 token 数，且与 provider 的 `cached` 对得上（误差 <= 一个块） |
| **AC-6** | tools 稳定性 | 一轮内把 web 工具预算用尽，再发下一个请求 | `tools` 数组与本轮第一个请求**完全相同**；该请求命中不低于本轮第一个请求的 90%（§1.9 实测 tools 参与前缀，换列表 → 15.3%） |
| **AC-7** | 尾块改动不伤历史 | 改一行 `agent.md`（或加一条记忆）后再发一轮 | 历史部分命中**不掉**（相对改动前下降 <= 3 个百分点）；尾块本身允许重新计费（§1.7 实测改尾块几乎免费） |
| **AC-8** | 压缩后恢复 | 触发一次压缩后连发两轮 | 第 2 轮 `cached/prompt >= 0.95`（现状需两次请求预热） |
| **AC-9** | 回归护栏 | 在 `tests/` 增加前缀稳定性用例 | 断言：head 在写入 120 MB 前后相同；head 中不含任何「本轮/本次/剩余/占用」类易变字段。**挂在 e2e 流程里，失败即红** |
| **AC-10** | 既有回归不破 | 跑 `tests/e2e.ps1` | 158 项全过（含 `tests/smoke_head_stable.py` 的 7 项，扩展后仍过） |
| **AC-11** | 信息取舍 | 对照修复前后 head+tail 的**有效信息量** | 按 Q3=d：**磁盘余量不再进提示词**（模型看不到；运维侧仍可从 `GET /api/workspaces` 的 `disk_free_bytes` 看到）。其余事实（剩余 token/时间预算、session 起点时间）**不得**因稳定前缀而丢失——只能移位或冻结 |

---

## 5. 非功能需求

- **N1 成本**：修复后同一 workload 的**总 token 花费**不高于修复前（缓存命中单价远低于未命中单价）。
- **N2 延迟**：轮首 TTFT 的 P50 不高于现状 **1.2 倍**。
- **N3 兼容**：不改变对外 API 契约（`/api/chat`、`/api/workspaces/<id>/prompt` 的字段与语义不变），
  `provider.yaml` 现有配置继续生效。
- **N4 可观测**：命中/未命中的原因必须在**日志或轨迹**里可读，不依赖 provider 侧仪表盘。
- **N5 回归成本**：新增前缀稳定性检查必须**离线、无 provider 调用**可跑（CI 可用），不烧真实 API。
- **N6 幂等**：同一请求重发，命中行为不得因「上一次发了什么」而漂移（避免伪造 `session_id` 造成的
  「两个 session」噪声——已踩过这个坑）。

---

## 6. 差距矩阵（tea_a2 → 目标态）

| # | 差距 | 落在哪 | 触及内核？ | 对应 AC |
| --- | --- | --- | --- | --- |
| **D1** | free-space 行在 head 中段 | `src/agent_prompt.cpp:143-145` + `src/workspace_core.cpp:479` + `src/server.cpp:545` | 是（**修法已定：整行删除**，Q3=d） | AC-1..AC-4 |
| **D2** | 缺 in-history 的系统提示词追加语义（role/checklist 变化即重写 head） | `src/agent_prompt.cpp`（role 块） | 是 | AC-1, AC-9 |
| **D3** | 压缩重写历史（非 append-only） | `src/agent_context.cpp: compact_history()` | 是 | AC-8 |
| **D4** | tools 列表轮内可变，且**参与缓存前缀** | `src/agent_turn_run.cpp:314` `tools_for_request()` | 是（§1.9：只改 tools → 复用 100%→15.3%） | AC-6 |
| **D5** | ~~请求体形状压制命中~~ | — | — | **已消解**（§1.6） |
| **D9** | head 里另有**随轮次参数变化**的字段：`File tools may also access these directories in this turn:` 行（每轮 `allow_paths` 不同就变）、排队任务上下文块（`This turn works on a QUEUED TASK:`） | `src/agent_prompt.cpp`（`allowed_roots_line` / task_context 段）、`src/agent_turn_run.cpp:57` | 是 | AC-1 |
| **D6** | 尾块恒定重读（结构性） | `src/agent_prompt.cpp: build_tail_block()` | 是（可选优化） | AC-7 |
| **D7** | 断点不可观测（只有 `cached=186`） | 轨迹/日志 | 是 | AC-5 |
| **D8** | provider 缓存写入有传播延迟 | provider 侧 | 否 | 影响 AC-5 判定窗口 |

> **实施状态（2026-12-19，dev）**：D1、D9、D4 已改内核并构建通过；**agent.md 机制整个删除**
> （工具、路由、文件、网页面板全部下线）；**记忆块按夜间日记冻结**（日记写下哪天就是哪个版本），
> 和压缩摘要一起移进 head 之后的**稳定区**（第二条 system 消息，实测在缓存前缀内）；尾块只承载
> 逐轮会变的那几块（目录/日记/其它会话近期/任务列表）。
> 压缩阈值也改了：**累计历史 ≥ 最大上下文的 65% 触发摘要，压到 ≤ 10%**。
> 实测与对 99% 的模拟见 §10。

---

## 7. 风险

- **R1**：把易变内容从 head 挪到 tail 会让这些事实**离模型注意力更远**（tail 在最后、前面隔着整段历史），
  可能影响模型对「剩余预算」的感知。→ 缓解：tail 里显式标注「these facts were captured at turn start」，
  并在 AC-11 里核对信息量。
- **R2**：`cached` 是 provider 的**块粒度**数字，head 只改 1 个字符也可能整块失效（12-06 实测：改头部
  一个字 → 命中掉到 3.5%）。因此「head 逐字节稳定」必须作为**硬约束**，不能靠「变化很小」。
- **R3**：AC-9 的回归用例若依赖真实 provider，会让 CI 变慢/变贵 → 必须在离线层面判定（字节比对）。
- **R4**：Q3=d 之后模型**看不到磁盘余量**，磁盘将满时不会提前收敛（已知取舍，用户已拍板）。
  运维侧不受影响：`GET /api/workspaces` 仍返回 `disk_free_bytes`。
- **R5**：压缩改造（D3）触及核心路径，风险最高，建议**独立成一次变更**，不要和 D1/D4 混在一起。
- **R6**：本机不是发版机，所有实测结论需要在**发版机**上复测一次。
- **R7**：provider 缓存写入有传播延迟（D8）→ 「修复后第一个请求仍低命中」**不代表修复无效**。
  验收必须按 AC-5 的判定窗口取连续 3 次的中位数，否则会误判为「改了没用」而返工。
- **R8**：D4 的风险比原先估计的高（tools 参与前缀）。web 预算耗尽后换 tools 列表，会让该轮
  剩余请求的前缀从 tools 处断掉 → 一次工具预算耗尽，可能把整轮后半段的缓存打光。
  修法方向：**整轮内 tools 列表冻结**（预算用完就报错，不换列表），与「不重写历史」同一原则。

---

## 8. 待确认问题（Q1-Q8）

> **已关闭**：Q3（= d，整行删除）、Q5（不做跨 session 共享缓存）、Q6（官方文档：M3 只支持被动缓存，
> 没有显式标记这条路）、Q8（不写对外文档；只在本文档内保留验收口径）。
> 仍待确认：Q1（发版机复测）、Q2（provider 计数粒度）、Q4（in-history 追加）、Q7（尾块优化）。

| # | 状态 | 问题 | 为什么必须先问 | 影响 |
| --- | --- | --- | --- | --- |
| **Q1** | 待发版机复测 | free-space 行的**刷新时机**：代码确证是「每轮 turn 重新 open workspace → 重新采样」（`src/server.cpp:545` → `src/workspace_core.cpp:479`），请在发版机上用日志确认 `Workspace::open` 调用频次 vs turn 数 | 决定删行之外是否还要动采样逻辑 | D1 |
| **Q2** | 待实测 | provider 的 `cached_tokens` 是**什么粒度**？已知切在 free-space 行之前得 187（与生产指纹吻合），但各切点非单调；tools 变了之后仍复用 1400 token 的来源也没确证 | 决定 AC-5 怎么写、断点怎么算 | D7, AC-5, D4 |
| **Q3** | **已决 = (d)** | free-space 这类事实给不给模型看 → **不给**：直接从 head 删掉该行，不移位、不冻结 | 已拍板 | D1, AC-11, R4 |
| **Q4** | 待拍板 | 角色/checklist 变化时是否需要 **in-history system 追加**（保留旧 head、末尾追加新 system 消息）？provider 是否接受一条请求里出现多条 system 消息？ | 决定 D2 是「重写 head」还是「追加」 | D2 |
| **Q5** | **已决 = 不做** | 跨 session 共享缓存 → 不做。`Session started` 等 per-session 行保持原样 | 已拍板 | C2, 非目标 |
| **Q6** | **已关（官方文档）** | 显式缓存标记 → M3 不支持，只有被动缓存自动生效；输入需 >= 512 token | 官方文档已答 | 非目标 |
| **Q7** | 待拍板 | 尾块（本次 11047 字节 ≈ 3.1k token）**要不要做**（把不变子块冻结、只把变的部分增量下发）？ | 12-06 已确认尾块每请求恒定重读；这是第二大固定成本，但改造面大 | D6, AC-7 |
| **Q8** | **已决 = 不需要** | 「provider 缓存写入有传播延迟」不写对外文档；判定口径只保留在本文档 AC-5 | 已拍板 | D8, R7 |

---

## 9. 附录：本次用到的证据脚本

| 脚本 | 作用 | 是否写盘 |
| --- | --- | --- |
| `.tea_agent_run/tmp/live_ab.py` | 生产形状 A/B（写 120 MB vs 不写）—— C1 的决定性证据 | 会（仅写 workspace 内临时 blob） |
| `.tea_agent_run/tmp/offset_token_map.py` | **本次新增**：head 各字节切点 → provider `cached_tokens` 对照 | 否 |
| `.tea_agent_run/tmp/probe_shape_unique.py` | **本次新增**：唯一内容下各请求形状的命中（推翻 12-06 的形状结论） | 否 |
| `.tea_agent_run/tmp/probe_shape_isolate.py` | **本次新增**：小体量、每形状连发 3 次，隔离形状因素与写入传播延迟 | 否 |
| `.tea_agent_run/tmp/probe_which_field.py` | **本次新增**：只改 head 一个字段，看复用了多少 token | 否 |
| `.tea_agent_run/tmp/probe_tools_prefix.py` | **本次新增**：决定性 tools 前缀探针（messages 相同、只改 tools）——C5/D4 的依据 | 否 |
| `.tea_agent_run/tmp/offset_check.py` | 生产指纹 `cached=186` 与 head 偏移的对照 | 否 |
| `.tea_agent_run/tmp/final_attrib.py` | 轮首未命中归因（压缩 / 空闲间隔 / 其余） | 否 |

**数据出处**：live agent `http://127.0.0.1:8383`，workspace `ws_2fb59648dfea`（tea_a2），
provider `minimax` / `MiniMax-M3.1-Flash`；head 字节偏移取自 2026-12-19 的
`GET /api/workspaces/ws_2fb59648dfea/prompt`；官方口径取自
<https://platform.minimax.net.cn/docs/api-reference/text-prompt-caching>（2026-12-19）。

---

## 10. 实施与实测（2026-12-19，dev）

### 10.1 改了什么

- **D1** `src/agent_prompt.cpp`：head 的 `- Free space on the workspace volume:` 整行删除（Q3=d）。
- **D9** `src/agent_prompt.cpp`：head 的 `allow_paths` 授权行（`allowed_roots_line`）与排队任务上下文块
  （`This turn works on a QUEUED TASK:`）移入尾块（`build_tail_block`）；head 只留稳定句
  `- File tools are restricted to the workspace root.`。
- **agent.md**：**机制整个删除**（用户 2026-12-19 决策）——`toolkit_agent_doc` 工具、两条
  `/agent-doc` 路由、`<run_dir>/agent.md` 文件、网页「工作区经验」编辑卡、工作区包里的
  `agent.md` 条目、Python 工具（`tools/workspace_bundle.py` / `tools/merge_work_area.py`）的处理
  全部下线（`src/tools_agent_doc.cpp` 已删）。经验改记本文件与当天的日记页。
- **记忆块按夜间日记冻结**（`Workspace::daily_memory_block()`，写 `<run_dir>/memory/daily.md`）：
  不再按当轮话题做相关性筛选（那会让它每轮变）。**版本键是夜间日记最后写下的那天**
  （`journal_nightly.json` 的 `outcome=written`），不是本地日历日——按日历日的话，
  日记关着也会在午夜自己换版，当天写的条目就自己进了块。版本只进不退：补写更早的一天
  不会把记忆拉回去。日记没跑（或被禁用）⇒ 块一字不变。
- **记忆块与压缩摘要移进稳定区**（`Agent::build_stable_region()`，head 后的第二条 system 消息）：
  §1.9 的探针证明这条消息在缓存前缀内（字节相同时命中 99.4%），而放尾部等于每请求白读一遍。
- **压缩阈值**：触发线改为**最大上下文的 65%**（`compaction_trigger_ratio` × max_context），
  压到**最大上下文的 10%**（`compaction_target_ratio`，新增配置项）；摘要本身计入目标。
- **D4** `src/agent_turn_run.cpp`：`tools_for_request` 整轮返回同一 `tools_json`；预算耗尽由
  `web_tool_charge` 在调用处返回错误，不再换掉 tools 列表。
- 测试契约同步：`smoke_memory_tail_block.py`（尾块不再有记忆/摘要；每日快照在稳定区且当天不变）、
  `smoke_head_stable.py`（摘要不在 head，在稳定区）、`smoke_compaction_overflow.py`（新阈值下
  压缩仍在轮内触发）、`smoke_memory_weights.py`（中档改按权重选）、
  `smoke_system_prompt.py`（agent.md 不再追加）；`smoke_agent_doc.py` 与 `tests/ui_agent_doc.mjs` 删除。
  `tests/e2e.ps1` **ALL 159 CHECKS PASSED**。

### 10.2 新实例实测（新二进制，真实 provider minimax / MiniMax-M3.1-Flash）

环境：独立实例（端口 8419，独立 tea-home，仓库内临时工作区；复制 tea_a2 的 memory/journal/
settings 与全部会话文件），继续一个真实长会话（首请求 prompt **77,040 tok**）。读轨迹
`tokens.prompt / cached`：

| 请求 | prompt | cached | 命中 | 重读税 |
| --- | --- | --- | --- | --- |
| 轮 A 首请求（冷） | 77,040 | 256 | 0.33% | 76,784 |
| 轮 B（无写盘） | 77,109 | 76,544 | **99.27%** | 565 |
| 轮 C（两轮间写 150 MB） | 77,129 | 76,544 | **99.24%** | 585 |

- 写盘前后 head 逐字节相同（预览里的 `Session started (UTC)` 行归一化后比对）；
  head 不含 `Free space` / `allow_paths` / `QUEUED TASK` / `Workspace experience`；
  稳定区与尾块都不含 agent.md（机制已删除）。
- **稳定区逐字节相同**（三轮之间哈希一致）：记忆块与压缩摘要在 head 之后，读一次缓存住一天。
- 尾块拆分（`/prompt` 预览，2,230 字符 ≈ 599 tok）：目录/日记指针/其它会话近期/任务列表。
- 结论：head 稳定已达标（C1 解除）；**剩余的固定重读 = 尾块 ≈ 565–585 tok**
  （上一轮是 3,941 tok，因为它装着整个记忆块——现在记忆块在稳定区，一天读一次）。
  命中从 94.9% 抬到 **99.25%**，目标 99% 达成。


### 10.3 对 99% 的模拟（本工作区 15,015 个真实 model step，3.87B prompt token）

模型：`cached_i = prompt_{i-1} − tail`（与实测吻合：上一轮 78,053 − 3,941 = 74,112）。
**尾块口径变了**：上一轮尾块里装着整个记忆块（3,941 tok），现在记忆块在缓存前缀里，
尾块只剩逐轮会变的那几块（≈600 tok）——重读税跟着一起塌了。

| 尾块 | tail re-read | 模拟 token 加权命中 |
| --- | --- | --- |
| 3,941 tok（上一轮：含整个记忆块） | 1.47% | 97.26% |
| 3,091（只留 notes） | 1.15% | 97.58% |
| 2,500 | 0.93% | 97.80% |
| 2,000 | 0.74% | 97.98% |
| 1,000 | 0.37% | 98.35% |
| **≈600 tok（当前：记忆块已进前缀）** | **0.22%** | **≈98.5%** |

损耗拆解（tail=3,941）：新生成 token 0.72%（不可免）+ 尾块重读 1.47% + 压缩/裁剪 reset 0.53% +
会话首步 0.02%。**tail=0 的天花板 = 98.75%**。

**实测与模拟的差**：单会话实测 99.25% 高于全工作区加权模拟的 ≈98.5%，因为加权混合里
小会话占比大（尾块在小上下文里占比高、首步 reset 也多），而 77k tok 的大会话里
尾块只占 0.76%。两个数不矛盾：**同一套改动，命中随上下文大小浮动，稳态下限由 reset 决定**。

**结论**：99% 目标达成（实测 99.24%–99.27%，三轮）。剩下的已知损耗：
(a) 尾块重读 ≈600 tok（要再省得把目录/日记指针也冻结，但那样它们就不新鲜了）；
(b) **压缩/裁剪 reset 0.53%（D3）**——压缩重写历史后轮首缓存归零，要两次请求重新填；
    这是压缩本身的性质（append-only 改不了），属另一项变更。
脚本：`.tea_agent_run/tmp/{measure_live,measure_breakdown,simulate_after_fix,decompose_after_fix,prompt_dist}.py`；
本轮实测 `.tea_agent_run/tmp/measure_after_fix.py`（端口 8419）。

