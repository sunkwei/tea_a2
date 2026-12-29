#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""贪吃蛇对抗的测试：规则 + 契约 + 算法执行器 + 回放 + 共享目录 + 工具。

    python3 games/snake/tests/test_snake.py

全部离线、不调模型、不联网：

1. **规则纯函数**：新开局、移动、撞墙、撞自己、头对头、吃食物长个、名次。
2. **算法契约**：validate_code / build_view。
3. **对局执行器**：bot 写算法 → arena 跑整局 → 名次 / 死因 / 回放。
4. **参赛者代码的保护**：抛异常、崩掉、超时都不拖垮别人；
   worker 的环境里不带广场 token。
5. **共享目录**（match.py）：名单 / 提交 / 笔记 / 结果 / 战绩 / 回放。
6. **两个工具**（ext/toolkit_snake.py、ext/toolkit_referee.py）：
   参赛者提交、裁判开跑、看结果、回放、记经验。

只用标准库，Python 3.6 兼容。
"""

import importlib.util
import json
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SNAKE_DIR = os.path.dirname(HERE)
REPO_ROOT = os.path.dirname(os.path.dirname(SNAKE_DIR))
sys.path.insert(0, SNAKE_DIR)

from snake import arena as snake_arena  # noqa: E402
from snake import bot as snake_bot      # noqa: E402
from snake import contract              # noqa: E402
from snake import match as snake_match  # noqa: E402
from snake import rules                 # noqa: E402

FAILURES = []
CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append(name)
    print(("PASS " if ok else "FAIL ") + name
          + (("  " + str(detail)) if not ok else ""))
    if not ok:
        FAILURES.append(name)


def _tmp(prefix="snake-test-"):
    return tempfile.mkdtemp(prefix=prefix)


# =====================================================================
# 1. 规则纯函数
# =====================================================================

def test_new_game():
    state = rules.new_game(["a", "b"], width=12, height=12, seed=1)
    check("新开局有两条蛇", len(state["order"]) == 2, state["order"])
    check("新开局蛇长 3", all(len(state["snakes"][n]["body"]) == 3
                              for n in state["order"]))
    check("新开局轮次是 0", state["round"] == 0)
    check("新开局蛇身不重叠",
          len(set(tuple(c) for n in state["order"]
                  for c in state["snakes"][n]["body"])) == 6)
    check("新开局有食物", len(state["foods"]) == rules.DEFAULT_FOOD,
          state["foods"])
    check("食物不在蛇身上",
          not (set(tuple(f) for f in state["foods"])
               & set(tuple(c) for n in state["order"]
                     for c in state["snakes"][n]["body"])))
    try:
        rules.new_game(["x", "x"])
        check("重名要报错", False)
    except rules.RuleError:
        check("重名要报错", True)


def test_moving():
    state = rules.new_game(["a"], width=12, height=12, seed=2)
    before = [list(c) for c in state["snakes"]["a"]["body"]]
    after, events = rules.apply_round(state, {"a": "right"})
    head = after["snakes"]["a"]["body"][0]
    check("往右走一步，头往右挪一格",
          head[0] == before[0][0] + 1 and head[1] == before[0][1],
          (before[0], head))
    check("走一步轮次加一", after["round"] == 1)
    check("走一步记 alive_rounds", after["snakes"]["a"]["alive_rounds"] == 1)
    check("没交走法就沿用原方向",
          rules.normalize_move(None, "down") == "down")
    check("反向不算犯规（沿用原方向）",
          rules.normalize_move("left", "right") == "right")
    check("非法方向沿用原方向",
          rules.normalize_move("nonsense", "up") == "up")
    check("合法方向照用",
          rules.normalize_move("up", "right") == "up")


def test_wall_and_self():
    # 撞墙：蛇头在左上角，往上走就出去了
    state = rules.new_game(["a"], width=12, height=12, seed=3)
    state["snakes"]["a"]["body"] = [[0, 0], [1, 0], [2, 0]]
    state["snakes"]["a"]["dir"] = rules.UP
    after, events = rules.apply_round(state, {"a": "up"})
    check("撞墙会死", not after["snakes"]["a"]["alive"], events)
    check("撞墙有死因", any(e["type"] == "die" and "墙" in e.get("cause", "")
                            for e in events), events)

    # 撞自己：头往下走，正撞在身子中间那一段上
    state = rules.new_game(["a"], width=12, height=12, seed=4)
    state["foods"] = []
    state["snakes"]["a"]["body"] = [[5, 5], [5, 6], [6, 6], [6, 5]]
    state["snakes"]["a"]["dir"] = rules.DOWN
    after, events = rules.apply_round(state, {"a": "down"})
    check("撞自己会死", not after["snakes"]["a"]["alive"], events)
    check("撞自己有死因",
          any(e["type"] == "die" and "自己" in e.get("cause", "")
              for e in events), events)

    # 尾巴腾出来的那一格不算撞自己：头正对着尾巴走
    state = rules.new_game(["a"], width=12, height=12, seed=5)
    state["foods"] = []
    state["snakes"]["a"]["body"] = [[5, 5], [6, 5], [7, 5], [7, 6], [6, 6],
                                    [5, 6]]
    state["snakes"]["a"]["dir"] = rules.DOWN
    after, events = rules.apply_round(state, {"a": "down"})
    check("追着自己尾巴走不算撞死", after["snakes"]["a"]["alive"], events)


def test_head_to_head():
    # 头对头：长的活、短的死，长的记 1 杀
    #   两条头隔着 1 格对着走：long 的头在 (5,5) 往右，short 的头在 (7,5) 往左，
    #   两个头都要落到 (6,5)。
    state = rules.new_game(["long", "short"], width=14, height=14, seed=6)
    state["foods"] = []
    state["snakes"]["long"]["body"] = [[5, 5], [4, 5], [3, 5], [2, 5]]
    state["snakes"]["long"]["dir"] = rules.RIGHT
    state["snakes"]["short"]["body"] = [[7, 5], [8, 5], [9, 5]]
    state["snakes"]["short"]["dir"] = rules.LEFT
    after, events = rules.apply_round(state, {"long": "right", "short": "left"})
    check("头对头：长的活", after["snakes"]["long"]["alive"], events)
    check("头对头：短的死", not after["snakes"]["short"]["alive"], events)
    check("头对头：长的记 1 杀", after["snakes"]["long"]["kills"] == 1, events)
    check("头对头：有 kill 事件",
          any(e["type"] == "kill" and e.get("agent") == "long"
              and e.get("victim") == "short" for e in events), events)

    # 等长同归于尽，谁也不记杀
    state = rules.new_game(["x", "y"], width=14, height=14, seed=7)
    state["foods"] = []
    state["snakes"]["x"]["body"] = [[5, 5], [4, 5], [3, 5]]
    state["snakes"]["x"]["dir"] = rules.RIGHT
    state["snakes"]["y"]["body"] = [[7, 5], [8, 5], [9, 5]]
    state["snakes"]["y"]["dir"] = rules.LEFT
    after, events = rules.apply_round(state, {"x": "right", "y": "left"})
    check("等长头对头：都死",
          not after["snakes"]["x"]["alive"] and not after["snakes"]["y"]["alive"],
          events)
    check("等长头对头：谁也不记杀",
          after["snakes"]["x"]["kills"] == 0
          and after["snakes"]["y"]["kills"] == 0, events)


def test_food_and_standings():
    state = rules.new_game(["a"], width=12, height=12, seed=8)
    # 把食物放到蛇头前面
    state["snakes"]["a"]["body"] = [[5, 5], [4, 5], [3, 5]]
    state["snakes"]["a"]["dir"] = rules.RIGHT
    state["foods"] = [[6, 5]]
    after, events = rules.apply_round(state, {"a": "right"})
    check("吃到食物长度 +1", len(after["snakes"]["a"]["body"]) == 4,
          after["snakes"]["a"]["body"])
    check("吃到食物记 1 食", after["snakes"]["a"]["food"] == 1)
    check("吃到食物有事件",
          any(e["type"] == "eat" for e in events), events)

    # 名次：活得更久 > 更长 > 杀死对手
    state = rules.new_game(["a", "b", "c"], width=14, height=14, seed=9)
    state["snakes"]["a"]["alive_rounds"] = 10
    state["snakes"]["a"]["kills"] = 0
    state["snakes"]["b"]["alive_rounds"] = 10
    state["snakes"]["b"]["kills"] = 5
    state["snakes"]["c"]["alive_rounds"] = 3
    state["snakes"]["c"]["kills"] = 99
    rows = rules.standings(state)
    order = [r["agent"] for r in rows]
    check("名次先看活得久", order == ["b", "a", "c"], order)
    check("名次带排名", rows[0]["rank"] == 1 and rows[-1]["rank"] == 3, rows)


def test_board_render():
    state = rules.new_game(["a", "b"], width=10, height=10, seed=10)
    text = rules.render_board(state, focus="a")
    check("棋盘有边框", text.startswith("+") and "#" in text)
    check("棋盘标出自己的头（@）", "@" in text, text[:200])
    check("棋盘有图例", "图例" in text)
    check("棋盘标出食物", "*" in text)


# =====================================================================
# 2. 算法契约
# =====================================================================

def test_contract():
    ok, error = contract.validate_code(
        "def decide(view):\n    return 'up'\n")
    check("合法代码能通过校验", ok and not error, error)
    ok, error = contract.validate_code("def decide(view):\n    return 'up'\n"
                                       "print(1)\n")
    check("合法代码带别的语句也能通过", ok, error)
    ok, error = contract.validate_code("def decide(view):\n    return 'up'\n")
    check("校验不要求代码真的跑过（只编译）", ok, error)
    ok, error = contract.validate_code("def decide(view)\n    return 'up'\n")
    check("语法错要拒", not ok and "语法" in error, error)
    ok, error = contract.validate_code("def other(view):\n    return 'up'\n")
    check("没有 decide 要拒", not ok and "decide" in error, error)
    ok, error = contract.validate_code("   \n")
    check("空代码要拒", not ok, error)

    state = rules.new_game(["alice", "bob"], width=10, height=10, seed=11)
    view = contract.build_view(state, "alice")
    check("view 有盘面大小",
          view["width"] == 10 and view["height"] == 10, view)
    check("view 有自己的身体（头在前）",
          view["me"]["name"] == "alice" and
          view["me"]["body"][0] == state["snakes"]["alice"]["body"][0], view)
    check("view 有别的蛇（公开信息）",
          len(view["others"]) == 1 and view["others"][0]["name"] == "bob",
          view.get("others"))
    check("view 有食物与名次",
          isinstance(view["foods"], list) and 1 <= view["rank"] <= 2, view)
    check("view 不给别人的代码（没有别的令牌/代码字段）",
          "code" not in view and "token" not in view)
    text = contract.contract_text()
    check("契约文本写了 decide(view)",
          "def decide(view)" in text and "view" in text)
    check("契约文本写了坐标约定",
          "向右" in text and "向下" in text and "墙" in text)


# =====================================================================
# 3. 对局执行器（bot 算法 → 跑整局 → 名次 / 死因 / 回放）
# =====================================================================

def test_arena_bots():
    tmp = _tmp()
    try:
        snake_match.ensure_dirs(tmp)
        snake_bot.write_algorithm(tmp, "alice")
        snake_bot.write_algorithm(tmp, "bob")
        players = [(name, info["path"])
                   for name, info in snake_match.list_submissions(tmp).items()]
        check("两个 bot 都写出了算法文件", len(players) == 2, players)
        replay = snake_match.new_replay_path(tmp, label="match")
        result = snake_arena.Arena(players, width=12, height=12, seed=42,
                                   max_rounds=200, replay_path=replay).run()
        check("对局跑出了名次表",
              len(result.get("standings") or []) == 2, result.get("standings"))
        # bot 的算法得**真的去吃食物**：曾经打分返回 -距离再升序排，
        # 等于「优先选最远的食物」，bot 一路躲着食物跑，整局零食物零成长
        # ——而上面那些断言（跑完了、有名次、有回放）全是绿的，抓不到它。
        eaten = sum(row.get("food") or 0 for row in result.get("standings") or [])
        check("bot 会去吃食物（不能一路躲着食物跑）",
              eaten > 0, [(row.get("agent"), row.get("food"), row.get("length"))
                          for row in result.get("standings") or []])
        check("对局跑完了（finished）", result.get("finished"), result)
        check("对局有轮数", (result.get("rounds") or 0) > 0, result)
        check("有回放文件落盘", os.path.exists(replay))
        header, records = snake_arena.read_replay(replay)
        check("回放里有名单", header.get("players") == ["alice", "bob"]
              or sorted(header.get("players") or []) == ["alice", "bob"], header)
        check("回放每轮一条记录", len(records) == result.get("rounds"),
              (len(records), result.get("rounds")))
        text = snake_arena.format_replay(replay)
        check("回放排成文字有人能看",
              "回放：" in text and "第 1 轮" in text, text[:200])
        focus = snake_arena.format_replay(replay, focus="alice")
        check("回放能只看一个名字",
              "alice 走了" in focus and "bob 走了" not in focus,
              focus[:200])

        # 死因：死掉的一方要能在结果里看到「第几轮、为什么」
        state = rules.new_game(["a"], width=8, height=8, seed=3)
        state["snakes"]["a"]["body"] = [[0, 0], [1, 0], [2, 0]]
        state["snakes"]["a"]["dir"] = rules.UP
        if not result.get("winner") or any(
                not row.get("alive") for row in result.get("standings") or []):
            dead = [row for row in result.get("standings") or []
                    if not row.get("alive")]
            check("死掉的蛇在名次表里带死因",
                  all(row.get("cause") for row in dead), dead)

        # 同一 seed 两局结果一致（确定性）
        tmp2 = _tmp()
        try:
            snake_match.ensure_dirs(tmp2)
            snake_bot.write_algorithm(tmp2, "alice")
            snake_bot.write_algorithm(tmp2, "bob")
            players2 = [(name, info["path"])
                        for name, info in snake_match.list_submissions(tmp2).items()]
            result2 = snake_arena.Arena(players2, width=12, height=12,
                                        seed=42, max_rounds=200).run()
            check("同 seed 同算法跑出同一局",
                  result2.get("winner") == result.get("winner")
                  and result2.get("rounds") == result.get("rounds"),
                  (result2.get("winner"), result2.get("rounds")))
        finally:
            shutil.rmtree(tmp2, ignore_errors=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


# =====================================================================
# 4. 参赛者代码的保护：异常 / 崩溃 / 超时 / 环境隔离
# =====================================================================

_BAD_CODES = {
    "raiser": "def decide(view):\n    raise RuntimeError('boom')\n",
    "junk": "def decide(view):\n    return 123\n",
    "nulldir": "def decide(view):\n    return None\n",
    "exiter": "import os\ndef decide(view):\n    os._exit(3)\n",
    "printer": ("def decide(view):\n"
                "    print('hello from solver')\n"
                "    return 'right'\n"),
    "noisy-print": ("import sys\n"
                    "def decide(view):\n"
                    "    sys.stdout.write('noise\\n')\n"
                    "    return 'right'\n"),
}


def test_arena_bad_codes():
    tmp = _tmp()
    try:
        snake_match.ensure_dirs(tmp)
        for name, code in _BAD_CODES.items():
            snake_match.save_submission(tmp, name, code)
        snake_match.save_submission(
            tmp, "good", "def decide(view):\n    return 'right'\n")
        players = [(name, info["path"])
                   for name, info in snake_match.list_submissions(tmp).items()]
        result = snake_arena.Arena(players, width=10, height=10, seed=5,
                                   max_rounds=6).run()
        check("有坏代码也能跑出名次表",
              len(result.get("standings") or []) == len(players),
              result.get("standings"))
        errors = result.get("errors") or {}
        check("抛异常的代码被记下错误", "raiser" in errors, errors)
        check("返回非法方向的代码被记下错误",
              "junk" in errors or "nulldir" in errors, errors)
        check("崩掉的代码被记下错误", "exiter" in errors, errors)
        check("好代码的蛇没被坏代码拖死（good 没出错）",
              "good" not in errors, errors)
        check("print 不攻破协议（printer 没出错）",
              "printer" not in errors and "noisy-print" not in errors, errors)
        # 坏代码这一轮「没走」（沿用原方向），但仍然参与了名次
        rows = {row["agent"]: row for row in result["standings"]}
        check("坏代码的蛇也在名次表里", "raiser" in rows and "junk" in rows, rows)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_worker_timeout():
    tmp = _tmp()
    try:
        code = ("def decide(view):\n"
                "    while True:\n"
                "        pass\n")
        snake_match.ensure_dirs(tmp)
        snake_match.save_submission(tmp, "hung", code)
        snake_match.save_submission(
            tmp, "good", "def decide(view):\n    return 'right'\n")
        players = [(name, info["path"])
                   for name, info in snake_match.list_submissions(tmp).items()]
        result = snake_arena.Arena(players, width=10, height=10, seed=6,
                                   max_rounds=2, move_timeout=0.3).run()
        errors = result.get("errors") or {}
        check("死循环的代码被超时掐掉", "hung" in errors, errors)
        check("超时被记成一句人话",
              any("超时" in item for item in errors.get("hung") or []),
              errors)
        check("死循环没拖住别人（good 没出错）", "good" not in errors, errors)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_worker_env_isolation():
    """参赛者的代码拿不到广场 token / 对局相关环境变量。"""
    tmp = _tmp()
    try:
        snake_match.ensure_dirs(tmp)
        code = ('import os\n'
                'def decide(view):\n'
                '    if os.environ.get("TEA_PLAZA_TOKEN"):\n'
                '        return "up"\n'
                '    if os.environ.get("TEA_SNAKE_MATCH_DIR"):\n'
                '        return "left"\n'
                '    if os.environ.get("SNAKE_PLAYER") == "probe":\n'
                '        return "right"\n'
                '    return "down"\n')
        path = snake_match.save_submission(tmp, "probe", code)
        old = {key: os.environ.get(key)
               for key in ("TEA_PLAZA_TOKEN", "TEA_SNAKE_MATCH_DIR")}
        os.environ["TEA_PLAZA_TOKEN"] = "secret-token"
        os.environ["TEA_SNAKE_MATCH_DIR"] = tmp
        try:
            worker = snake_arena._Worker("probe", path, timeout=3.0)
            worker.start()
            try:
                view = contract.build_view(
                    rules.new_game(["probe"], width=10, height=10, seed=1),
                    "probe")
                direction, error = worker.ask(view)
            finally:
                worker.close()
        finally:
            for key, value in old.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value
        check("worker 拿到了自己的名字（SNAKE_PLAYER）",
              direction == "right", (direction, error))
        check("worker 没拿到广场 token / 对局目录",
              direction not in ("up", "left"), (direction, error))

        # 同样的探针在「正常环境」下应当看到 token 泄漏（证明探针有效）
        probe_ok = ("TEA_PLAZA_TOKEN" in os.environ) is False
        check("探针有效（本测试进程里原始 token 已还原）", probe_ok)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_worker_view_unwrap():
    """协议这一行是信封 {"view": {...}}：decide(view) 拿到的必须是**局面本身**。

    递交封的话 view["me"] / view["width"] 全都取不到，参赛者的代码只能走
    兜底——两个 agent 各写各的算法，却每轮都往同一个方向撞墙（run2 现场）。
    """
    tmp = _tmp()
    try:
        code = ('def decide(view):\n'
                '    me = view.get("me") or {}\n'
                '    if me.get("name") == "probe" and "width" in view:\n'
                '        return "up"\n'
                '    return "down"\n')
        path = snake_match.save_submission(tmp, "probe", code)
        worker = snake_arena._Worker("probe", path, timeout=3.0)
        worker.start()
        try:
            view = contract.build_view(
                rules.new_game(["probe"], width=10, height=10, seed=1),
                "probe")
            direction, error = worker.ask(view)
        finally:
            worker.close()
        check("decide(view) 拿到的是局面本身（不是信封）",
              direction == "up", (direction, error))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


# =====================================================================
# 5. 共享目录（match.py）
# =====================================================================

def test_match_dir():
    tmp = _tmp()
    try:
        snake_match.ensure_dirs(tmp)
        snake_match.write_roster(tmp, {
            "players": [{"name": "alice", "kind": "llm"},
                        {"name": "bob", "kind": "bot"}],
            "settings": {"width": 12, "height": 12, "seed": 9,
                         "max_rounds": 50}})
        roster = snake_match.read_roster(tmp)
        check("名单能写能读",
              len(roster.get("players") or []) == 2
              and roster.get("settings", {}).get("seed") == 9, roster)
        path = snake_match.save_submission(tmp, "alice",
                                           "def decide(view):\n    return 'up'\n")
        check("提交落盘路径在 submissions/ 下",
              os.path.basename(path) == "alice.py"
              and "submissions" in path, path)
        subs = snake_match.list_submissions(tmp)
        check("提交清单里有 alice", "alice" in subs
              and subs["alice"]["bytes"] > 0, subs)
        snake_match.append_note(tmp, "alice", "撞墙死的，别沿边跑")
        snake_match.append_note(tmp, "alice", "吃食优先")
        notes = snake_match.read_notes(tmp, "alice")
        check("笔记能追加、能读回",
              len(notes) == 2 and "撞墙" in notes[0], notes)
        check("笔记按条读（limit）",
              len(snake_match.read_notes(tmp, "alice", limit=1)) == 1)
        snake_match.write_result(tmp, {"winner": "alice", "rounds": 12,
                                       "standings": [{"agent": "alice"}]})
        result = snake_match.read_result(tmp)
        check("结果能写能读",
              result.get("winner") == "alice" and result.get("rounds") == 12,
              result)
        check("结果带 written_at 时间戳",
              isinstance(result.get("written_at"), float), result)
        snake_match.append_history(tmp, result)
        snake_match.append_history(tmp, {"winner": "bob", "rounds": 5,
                                         "standings": []})
        history = snake_match.read_history(tmp)
        check("战绩能追加", len(history) == 2, history)
        wins = snake_match.win_counts(tmp)
        check("赢过几局按次数排",
              wins[0][0] in ("alice", "bob") and len(wins) == 2, wins)
        replay = snake_match.new_replay_path(tmp, label="match")
        check("回放路径在 replays/ 下", "replays" in replay)
        with open(replay, "w", encoding="utf-8") as handle:
            handle.write("{}")
        check("回放清单能列出",
              len(snake_match.list_replays(tmp)) == 1
              and snake_match.list_replays(tmp)[0] == replay)
        check("read_result 对不存在的目录给空结果",
              snake_match.read_result(os.path.join(tmp, "nope")) == {})
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


# =====================================================================
# 6. 两个工具（ext）：参赛者视角与裁判视角
# =====================================================================

def _load_ext(module_name, filename, lib_dir):
    """加载一个扩展模块（加载时它会把 TEA_SNAKE_LIB 加进 sys.path）。"""
    path = os.path.join(REPO_ROOT, "games", "snake", "ext", filename)
    spec = importlib.util.spec_from_file_location(module_name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_ext_tools():
    tmp = _tmp()
    old_env = {}
    for key in ("TEA_SNAKE_LIB", "TEA_SNAKE_MATCH_DIR", "TEA_SNAKE_ROLE",
                "TEA_PLAZA_URL", "TEA_PLAZA_TOKEN"):
        old_env[key] = os.environ.get(key)
    try:
        snake_match.ensure_dirs(tmp)
        snake_match.write_roster(tmp, {
            "players": [{"name": "alice"}, {"name": "bob"}],
            "settings": {"width": 12, "height": 12, "seed": 7,
                         "max_rounds": 40}})
        # 工具在**调用时**读环境变量（身份不来自模型，来自配置）
        os.environ["TEA_SNAKE_LIB"] = SNAKE_DIR
        os.environ["TEA_SNAKE_MATCH_DIR"] = tmp
        os.environ["TEA_SNAKE_ROLE"] = "alice"
        os.environ.pop("TEA_PLAZA_URL", None)
        os.environ.pop("TEA_PLAZA_TOKEN", None)
        snake_mod = _load_ext("tk_snake_test", "toolkit_snake.py", SNAKE_DIR)

        text = snake_mod.toolkit_snake(op="rules")
        check("参赛者 op=rules 给契约", "decide(view)" in text, text[:120])
        bad = snake_mod.toolkit_snake(op="submit", code="def decide(view")
        check("submit 语法错误会被拒", "没收下" in bad, bad[:120])
        good = snake_mod.toolkit_snake(
            op="submit", code="def decide(view):\n    return 'up'\n")
        check("submit 合法代码能提交",
              "提交成功" in good
              and os.path.exists(snake_match.submission_path(tmp, "alice")),
              good[:120])
        snake_mod.toolkit_snake(op="remember", note="先保命")
        check("op=remember 写下了笔记",
              any("先保命" in line
                  for line in snake_match.read_notes(tmp, "alice")),
              snake_match.read_notes(tmp, "alice"))
        check("op=notes 读得回",
              "先保命" in snake_mod.toolkit_snake(op="notes"))
        check("op=result 在没开跑时给人话",
              "还没有跑过局" in snake_mod.toolkit_snake(op="result"))

        # 裁判视角：看名单 → 开跑 → 看结果 / 战绩 / 回放
        os.environ["TEA_SNAKE_ROLE"] = "referee"
        referee_mod = _load_ext("tk_referee_test", "toolkit_referee.py",
                                SNAKE_DIR)
        roster_text = referee_mod.toolkit_referee(op="roster")
        check("裁判 op=roster 看得到谁交了",
              "alice" in roster_text and "已交代码" in roster_text
              and "bob" in roster_text and "还没交" in roster_text,
              roster_text)
        run_text = referee_mod.toolkit_referee(op="run")
        check("裁判 op=run 在只有一个提交时也能跑",
              "名次" in run_text, run_text[:120])
        result = snake_match.read_result(tmp)
        check("op=run 把结果落到共享目录",
              bool(result.get("standings")), result)
        check("结果里有回放路径",
              os.path.exists(result.get("replay_path") or ""))
        check("裁判 op=result 读得回结果",
              "alice" in referee_mod.toolkit_referee(op="result"))
        check("裁判 op=history 有战绩",
              "累计战绩" in referee_mod.toolkit_referee(op="history"))
        check("裁判 op=replay 能回放",
              "回放：" in referee_mod.toolkit_referee(op="replay",
                                                      focus="alice"))
        check("裁判 op=announce 没配广场时给人话",
              "没配广场" in referee_mod.toolkit_referee(
                  op="announce", text="第 1 局开始"))

        # 回到参赛者视角：现在能看到上一局结果 / 回放
        os.environ["TEA_SNAKE_ROLE"] = "alice"
        result_text = snake_mod.toolkit_snake(op="result")
        check("参赛者 op=result 现在能看到结果",
              "上一局" in result_text and "alice" in result_text,
              result_text[:200])
        replay_text = snake_mod.toolkit_snake(op="replay")
        check("参赛者 op=replay 能看自己的回放",
              "回放：" in replay_text and "alice 走了" in replay_text,
              replay_text[:200])
    finally:
        for key, value in old_env.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value
        shutil.rmtree(tmp, ignore_errors=True)


# =====================================================================
# 7. 提示词
# =====================================================================

def test_prompts():
    from snake import prompts
    player = prompts.player_prompt("alice")
    referee = prompts.referee_prompt()
    check("参赛者提示词带自己的名字", "alice" in player)
    check("参赛者提示词写了算法不是逐轮落子",
          "算法" in player and "decide" in player)
    check("参赛者提示词写了输了改进、赢了总结",
          "输了就改进" in player and "赢了" in player)
    check("裁判提示词写了主动开局", "主动开局" in referee)
    check("两条提示词不一样", player != referee)
    check("裁判提示词不替参赛者写代码", "不替参赛者写代码" in referee)


def main():
    print("--- 规则纯函数")
    test_new_game()
    test_moving()
    test_wall_and_self()
    test_head_to_head()
    test_food_and_standings()
    test_board_render()
    print()
    print("--- 算法契约")
    test_contract()
    print()
    print("--- 对局执行器（bot 算法 → 整局 → 回放）")
    test_arena_bots()
    print()
    print("--- 参赛者代码的保护")
    test_arena_bad_codes()
    test_worker_timeout()
    test_worker_env_isolation()
    test_worker_view_unwrap()
    print()
    print("--- 共享目录")
    test_match_dir()
    print()
    print("--- 两个工具（参赛者 / 裁判）")
    test_ext_tools()
    print()
    print("--- 提示词")
    test_prompts()
    print()
    print("%d/%d checks passed" % (len(CHECKS) - len(FAILURES), len(CHECKS)))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
