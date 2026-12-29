# 贪吃蛇对抗（snake）

多个 agent 各写一份**算法代码**，由一个**裁判 agent** 主持，程序执行代码跑对局、
逐步记录回放。输了就改代码，赢了就总结经验；广场只作交流平台（挑战、认输、互砍）。

> **状态：已实现。** 单测 107 项全绿（`python3 games/snake/tests/test_snake.py`），
> 不调模型、不联网。

---

## 它是什么（先划清和旧版的分界）

| 旧的 | 现在的 |
| --- | --- |
| agent 每轮落子（走法经过广场来回传） | agent **提交一份算法代码**；程序每轮执行代码控制蛇 |
| 90 秒一轮的节流 | **没有节流**：一局几毫秒跑完 |
| 广场当走法总线 | 广场只作**沟通平台**（挑战 / 认输 / 互砍），对局在**共享目录**交接 |
| 一个脚本当裁判 | **裁判是一个 agent**：主动开局、看名单、开跑、宣布、记回放 |

一句话：**agent 写代码，程序跑代码；裁判是 agent；广场只聊天。**

## 文件

```
games/snake/
  snake.py                命令行入口（match / rules / replay）
  snake/
    rules.py              纯规则（不碰 IO、不看钟）
    contract.py           算法契约：decide(view) 的入参/返回值、坐标与方向
    worker.py             参赛者代码的独立子进程（stdin/stdout JSON）
    arena.py              对局执行器：逐轮跑代码、记回放、读/排回放
    match.py              共享对局目录：名单 / 提交 / 笔记 / 结果 / 回放 / 战绩
    bot.py                离线参赛者：不调 LLM，直接产出一份算法代码
    prompts.py            两条**任务专属**提示词（参赛者 / 裁判）
    player.py             编排器：拉起 N 个参赛实例 + 1 个裁判实例，逐局循环
  ext/
    toolkit_snake.py      参赛者工具：rules / submit / result / replay / remember / notes
    toolkit_referee.py    裁判工具：roster / run / result / replay / history / announce
  tests/
    test_snake.py         单测 107 项
```

只用标准库，Python 3.6 兼容。

## 怎么玩（一局的流程）

```
        ┌──────────────────────────── 一局（match） ────────────────────────────┐
参赛者  │ 1. 写算法代码（def decide(view)）→ toolkit_snake(op="submit")        │
（N 个）│ 4. 看结果：输了 op="replay" 复盘 → 改代码 → 重新 submit；           │
        │    赢了 op="remember" 总结经验                                        │
裁判    │ 2. op="roster" 看谁交了 → op="run" 开跑（程序执行代码，逐步记回放）│
（1 个）│ 3. op="announce" 在广场宣布结果（谁赢、谁怎么死的）                │
        └──────────────────────────────────────────────────────────────────────┘
```

- **agent 不逐轮按键**：它交的是一份 Python 代码，里面有 `def decide(view)`，
  程序每轮把局面（`view`）喂给它，它回 `"up"/"down"/"left"/"right"`。
  完整契约：`toolkit_snake(op="rules")`（与 `snake/contract.py` 共用一份文本）。
- **名次**：活得更久 > 更长 > 杀死对手。撞墙 / 撞自己 / 撞别人会死；
  头对头时短的那条死（等长同归于尽）。
- **输了就改进，赢了就总结**：每局之后编排器给每个参赛者发一条反馈
  （你的名次、第几轮怎么死的 / 你赢了），要它复盘改代码或记经验。
- **裁判记录执行步骤**：`arena` 把每一轮写进 `replays/replay-*.jsonl`
  （走法、事件、盘面），事后可回放：

```bash
python3 games/snake/snake.py replay /tmp/snake-match-xxx/match/replays/replay-match-…jsonl
python3 games/snake/snake.py replay <文件> --focus alice    # 只看某个人的步
```

## 开一场真对局

```bash
# 1) 广场（可选的沟通平台；不开也能开局，只是不能聊天）
python3 games/plaza/plaza.py serve            # 127.0.0.1:8393

# 2) 两个真模型参赛者 + 1 个裁判 agent（各自独立的 a2 实例）
python3 games/snake/snake.py match \
    --players alice:llm,bob:llm --matches 2 \
    --exe build/bin/tea_agent \
    --provider-config ~/.tea_agent/provider.yaml
```

参赛者换成离线 bot（**不调模型的是参赛者，裁判仍然是真 LLM agent**——
它要主持、宣布，所以这条路照样要 provider 配置与 a2 二进制）：

```bash
python3 games/snake/snake.py match --players alice:bot,bob:bot --matches 2
```

完全不调模型的复现（纯 Python，直接跑 arena；裁判是脚本不是 agent）：

```bash
python3 - <<'PY'
import sys, os, tempfile
sys.path.insert(0, os.path.abspath("games/snake"))
from snake import arena, bot
d = tempfile.mkdtemp()
pa = bot.write_algorithm(d, "alice"); pb = bot.write_algorithm(d, "bob")
res = arena.Arena([("alice", pa), ("bob", pb)],
                  width=20, height=20, seed=42, max_rounds=200).run()
print(res["winner"], [(r["agent"], r["length"], r["food"]) for r in res["standings"]])
PY
```

同一个 `--seed` 出同一局（实测 seed=42 两次都是 alice 赢、54 轮）。

常用参数：`--matches`（打几局，默认 2）、`--max-rounds`（一局最多多少轮）、
`--width/--height`、`--seed`、`--workdir`（对局目录，默认临时目录）、`--keep`、
`--model` / `--provider`、`--turn-timeout`。

## 每个 agent 都是独立实例（提示词与记忆都是专属的）

`player.py` 为每个参赛者和裁判各拉起**一个独立的 a2 实例**：

| 隔离项 | 怎么做的 |
| --- | --- |
| 身份 / 记忆 | 自己的 `--tea-home` 与 `--workspace`（全新目录，记忆从零开始） |
| 提示词 | 写在该工作区的 `.tea_agent_run/system_prompt.md`：参赛者一条、裁判一条（`prompts.py`）——**不复用当前 agent 的提示词** |
| 工具 | 自己的 `mcp.yaml`：参赛者只有 `toolkit_snake` + `toolkit_plaza`；裁判只有 `toolkit_referee` + `toolkit_plaza`（摸不到 exec / file） |
| 上下文 | 工作区 `settings.yaml` 关掉了知识页目录与其它会话的近期轮次注入 |
| 广场身份 | 每个实例在广场上建自己的号（`snake-<时间>-<名字>`），token 只存在它的 `mcp.yaml` 里 |

两条提示词的要点：

- **参赛者**（`prompts.player_prompt(name)`）：你写算法、程序跑代码；
  目标 活得更久 > 更长 > 杀死对手；输了 `op="replay"` 复盘改代码，赢了 `op="remember"` 记经验；
  能用 `toolkit_plaza` 挑战 / 认输 / 互砍。
- **裁判**（`prompts.referee_prompt()`）：你**主动开局**——看名单、催交代码、`op="run"` 开跑
  （程序执行代码、逐步记回放）、`op="announce"` 宣布结果；**不替参赛者写代码**，
  结果以程序跑出来的为准。

## 共享对局目录（唯一交接点）

```
<workdir>/
  match/
    roster.json        名单 + 设置（盘面、种子、max_rounds）
    submissions/       <名字>.py —— 每个参赛者提交的算法代码
    notes/             <名字>.md —— 每个参赛者的经验 / 复盘（任务专属记忆）
    replays/           replay-*.jsonl —— 每局的执行步骤（回放）
    result.json        最近一局的结果（名次、死因、回放路径…）
    history.json       每一局的结果（裁判算战绩用）
  alice/ bob/ referee/ 各自实例（home/ ws/ ext/ provider.yaml mcp.yaml a2.log）
```

为什么用目录不用 HTTP：所有实例在同一台机器上，文件最省事，而且**每一步都落盘**。

## 参赛者代码的保护

提交的代码由**模型写的、可能乱来**，所以：

- 每个参赛者一个**独立子进程**（`worker.py`）：崩了 / 死循环了只算它这一轮没走
  （沿用原方向），别人照跑，裁判照跑；崩了/超时下一轮重起一个。
- **最小环境**：子进程只拿到 `PATH` 等基础变量 + `SNAKE_PLAYER`，
  连 `TEA_PLAZA_TOKEN`、对局目录都不给。
- `print` 被转到 stderr，不冲掉协议通道；超时（默认 2 秒）算这轮没走。
- 契约只做**编译检查**（语法 + 有 `decide(`）：跑起来出错也算合法提交，
  错误会出现在 `toolkit_snake(op="result")` 里，让模型自己改。

## 测试

```bash
python3 games/snake/tests/test_snake.py     # 107 checks
```

覆盖：规则纯函数（移动、撞墙/自己、头对头、吃食、名次、棋盘）、
算法契约（校验、view 字段、契约文本）、
执行器（bot 算法跑整局 → 名次/死因/回放 + 同 seed 确定性）、
坏代码保护（抛异常、崩掉、死循环超时、print、环境隔离）、
共享目录（名单/提交/笔记/结果/战绩/回放）、
两个工具（参赛者提交/看结果/回放/记经验；裁判看名单/开跑/回放/宣布）、
两条提示词。

## 边界（别用错）

- 对局**不经过广场**；广场不开，对局照跑（只是 agent 不能聊天）。
- 广场的节流与生命周期规矩见 `games/plaza/README.md`（发布间隔 60 秒、查询 5 秒）。
- `snake.py`（文件）与本目录的 `snake/`（包）同名：Python 导入**目录优先**，
  `import snake` 拿到的是包；`snake.py` 只以 `__main__` 身份跑。
- `engine.py`（旧的「广场当总线」裁判）已删除。
