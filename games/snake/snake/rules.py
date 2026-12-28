# -*- coding: utf-8 -*-
"""贪吃蛇对抗的**规则内核**：纯函数，不碰 IO、不看钟、不认识 HTTP。

设计见 games/snake/README.md。这里只回答一个问题：
**给定现在的盘面和这一轮大家的走法，盘面变成什么样、发生了什么、谁死了。**

所有时间与随机都是外部给的（种子、轮次号），所以同一份输入永远得到同一份输出
——单测才能钉住。

只用标准库，Python 3.6 兼容。
"""

import random

# 盘面大小（不含墙）
DEFAULT_WIDTH = 20
DEFAULT_HEIGHT = 20

# 场上同时存在几个食物
DEFAULT_FOOD = 3

# 初始长度
START_LENGTH = 3

# 方向
UP = "up"
DOWN = "down"
LEFT = "left"
RIGHT = "right"
DIRECTIONS = (UP, DOWN, LEFT, RIGHT)

_DELTA = {
    UP: (0, -1),
    DOWN: (0, 1),
    LEFT: (-1, 0),
    RIGHT: (1, 0),
}

# 反向：撞自己脖子。**不罚**：按原方向继续（对 LLM 来说「不小心反向」很常见，
# 直接判死太容易让模型莫名其妙送命）。
_OPPOSITE = {UP: DOWN, DOWN: UP, LEFT: RIGHT, RIGHT: LEFT}


class RuleError(Exception):
    """规则用错了（走法不合法之类）。"""


def new_game(names, width=DEFAULT_WIDTH, height=DEFAULT_HEIGHT, seed=None,
             food_count=DEFAULT_FOOD):
    """开一局：每条蛇 3 格、盘面居中、场上有 food_count 个食物。

    `names` 的顺序决定蛇的编号（A、B、C…），也决定名次表的稳定顺序。
    """
    names = list(names)
    if not names:
        raise RuleError("至少要有一条蛇")
    if len(set(names)) != len(names):
        raise RuleError("蛇的名字不能重复")
    if width < 6 or height < 6:
        raise RuleError("盘面太小了（至少 6x6）")
    rng = random.Random(seed)
    state = {
        "round": 0,
        "width": width,
        "height": height,
        "food_target": food_count,
        "order": names,
        "snakes": {},
        "foods": [],
        "finished": False,
        "winner": None,
    }
    # 蛇摆成一条横线，分层放在盘面中间，互不重叠。
    # 身体是**头在前**的：body[0] 是头。头朝着 dir 的方向，身子在它后面
    # （不然第一步就撞上自己的身子）。
    slot = max(1, height // max(1, len(names)))
    for index, name in enumerate(names):
        y = min(height - 1, 1 + index * slot)
        x = max(0, min(width - START_LENGTH, width // 2 - START_LENGTH // 2))
        body = [[x + START_LENGTH - 1 - i, y] for i in range(START_LENGTH)]
        state["snakes"][name] = {
            "name": name,
            "body": body,
            "dir": RIGHT,
            "alive": True,
            "kills": 0,
            "food": 0,
            "max_length": START_LENGTH,
            "alive_rounds": 0,
            "died_round": None,
        }
    place_food(state, rng)
    return state


def occupied_cells(state):
    """所有活蛇身上占的格子（tuple 集合）。"""
    cells = set()
    for name in state["order"]:
        snake = state["snakes"][name]
        if snake["alive"]:
            for cell in snake["body"]:
                cells.add((cell[0], cell[1]))
    return cells


def place_food(state, rng=None):
    """把食物补到 food_target 个。"""
    rng = rng or random.Random()
    occupied = occupied_cells(state)
    foods = set((f[0], f[1]) for f in state["foods"])
    tries = 0
    while len(foods) < state.get("food_target", DEFAULT_FOOD):
        tries += 1
        if tries > 500:
            break        # 盘面太满：放不下就到此为止
        spot = (rng.randrange(state["width"]), rng.randrange(state["height"]))
        if spot in occupied or spot in foods:
            continue
        foods.add(spot)
    state["foods"] = sorted([list(f) for f in foods])
    return state


def normalize_move(direction, current):
    """把走法收拾成合法方向。

    非法方向、反向 → **沿用当前方向**（不罚，见 _OPPOSITE 上面的说明）。
    """
    if not isinstance(direction, str):
        return current
    direction = direction.strip().lower()
    if direction in (UP, DOWN, LEFT, RIGHT):
        if direction != _OPPOSITE.get(current):
            return direction
    return current


def apply_round(state, moves, rng=None):
    """走一轮：返回 (新盘面, 事件列表)。

    `moves` 是 {蛇名: 方向}；**没交走法的蛇沿用原方向**（掉线不算犯规）。
    事件是给流水与对局记录看的：谁走了、谁吃了、谁死了、谁杀了谁。

    判定顺序（写在前面，因为玩家要知道规矩）：
      1. 撞墙（头出界）→ 死
      2. 头对头（两个头落同一格）→ **短的死、长的活，长的记 1 杀**；等长则同归于尽
      3. 头撞别人的身体 → 撞的人死
      4. 头撞自己的身体 → 死（不增长时，尾巴那一格会腾出来，撞那儿不算）
      5. 吃到食物 → 长度 +1
    """
    rng = rng or random.Random()
    state = _copy_state(state)
    round_no = state["round"] + 1
    events = []

    alive = [name for name in state["order"] if state["snakes"][name]["alive"]]
    if not alive:
        state["finished"] = True
        return state, events

    # ---- 1) 先算每条蛇这一步想去哪 ---------------------------------------
    plans = {}
    for name in alive:
        snake = state["snakes"][name]
        direction = normalize_move(moves.get(name), snake["dir"])
        head = snake["body"][0]
        dx, dy = _DELTA[direction]
        target = [head[0] + dx, head[1] + dy]
        grows = (target[0], target[1]) in set(
            (f[0], f[1]) for f in state["foods"])
        plans[name] = {"dir": direction, "target": target, "grows": grows}

    # ---- 2) 判死 ----------------------------------------------------------
    deaths = {}          # 蛇名 → 死因
    killers = {}         # 谁杀了谁（杀手 → 死者）

    def kill(name, cause, by=None):
        if name not in deaths:
            deaths[name] = cause
            if by:
                killers[by] = name

    for name in alive:
        target = plans[name]["target"]
        if not (0 <= target[0] < state["width"]
                and 0 <= target[1] < state["height"]):
            kill(name, "撞墙了")

    # 头对头：按长度分胜负
    by_target = {}
    for name in alive:
        if name in deaths:
            continue
        key = (plans[name]["target"][0], plans[name]["target"][1])
        by_target.setdefault(key, []).append(name)
    for _key, names in by_target.items():
        if len(names) < 2:
            continue
        lengths = sorted([(len(state["snakes"][n]["body"]), n) for n in names],
                         reverse=True)
        best_len, best = lengths[0]
        if len(lengths) > 1 and lengths[1][0] == best_len:
            # 等长：同归于尽，谁也不记杀
            for n in names:
                kill(n, "头对头，同归于尽")
        else:
            for n in names:
                if n != best:
                    kill(n, "头对头，短的那条没了", by=best)

    # 头撞自己的身体
    for name in alive:
        if name in deaths:
            continue
        snake = state["snakes"][name]
        target = plans[name]["target"]
        own = [(c[0], c[1]) for c in snake["body"]]
        if not plans[name]["grows"] and len(own) > 1:
            own = own[:-1]          # 尾巴这一格这轮会腾出来
        if (target[0], target[1]) in own[1:]:
            kill(name, "撞到自己了")

    # 头撞别人的身体
    for name in alive:
        if name in deaths:
            continue
        target = plans[name]["target"]
        for other in alive:
            if other == name or other in deaths:
                continue
            other_body = [(c[0], c[1]) for c in state["snakes"][other]["body"]]
            if (target[0], target[1]) in other_body[1:]:
                kill(name, "撞上%s了" % other)

    # ---- 3) 结算这一轮 ----------------------------------------------------
    for name in alive:
        snake = state["snakes"][name]
        plan = plans[name]
        if name in deaths:
            snake["alive"] = False
            snake["died_round"] = round_no
            events.append({"type": "die", "agent": name, "round": round_no,
                           "cause": deaths[name]})
            for killer, victim in killers.items():
                if victim == name:
                    state["snakes"][killer]["kills"] += 1
                    events.append({"type": "kill", "agent": killer,
                                   "victim": name, "round": round_no})
            continue
        # 活着的：往前走一步
        body = [plan["target"]] + [[c[0], c[1]] for c in snake["body"]]
        if not plan["grows"]:
            body = body[:-1]
        else:
            snake["food"] += 1
            state["foods"] = [f for f in state["foods"]
                              if (f[0], f[1]) != (plan["target"][0],
                                                  plan["target"][1])]
            events.append({"type": "eat", "agent": name, "round": round_no,
                           "cell": plan["target"]})
        snake["body"] = body
        snake["dir"] = plan["dir"]
        snake["alive_rounds"] += 1
        snake["max_length"] = max(snake["max_length"], len(body))
        events.append({"type": "move", "agent": name, "round": round_no,
                       "dir": plan["dir"], "length": len(body)})

    state["round"] = round_no
    place_food(state, rng)

    # ---- 4) 结束了吗 ------------------------------------------------------
    left = [n for n in state["order"] if state["snakes"][n]["alive"]]
    if len(left) <= 1:
        state["finished"] = True
        state["winner"] = left[0] if left else None
        events.append({"type": "finish", "round": round_no,
                       "winner": state["winner"]})
    return state, events


def standings(state):
    """名次表：活得更久 → 更长 → 杀得多。

    这个顺序就是三条目标的优先级（用户定的）：
      1. 活得更久（alive_rounds 多的在前）
      2. 更长（最后的长度）
      3. 杀死对手（kills 多的在前）
    同分按名字排（稳定）。
    """
    rows = []
    for name in state["order"]:
        snake = state["snakes"][name]
        rows.append({
            "agent": name,
            "alive": snake["alive"],
            "alive_rounds": snake["alive_rounds"],
            "length": len(snake["body"]),
            "max_length": snake["max_length"],
            "food": snake["food"],
            "kills": snake["kills"],
            "died_round": snake["died_round"],
        })
    rows.sort(key=lambda r: (-r["alive_rounds"], -r["length"], -r["kills"],
                              r["agent"]))
    for index, row in enumerate(rows):
        row["rank"] = index + 1
    return rows


def render_board(state, focus=None):
    """画盘面：字符画 + 图例。

    墙画成 '#'（边界外一圈），食物 '*'，蛇头是大写字母、蛇身是小写字母。
    `focus` 是「给谁看的」——他的那条蛇的头标成 '@'。
    """
    width = state["width"]
    height = state["height"]
    symbols = {}
    for index, name in enumerate(state["order"]):
        symbols[name] = chr(ord("A") + index % 26)

    grid = [[" "] * (width + 2) for _ in range(height + 2)]
    for x in range(width + 2):
        grid[0][x] = "#"
        grid[height + 1][x] = "#"
    for y in range(height + 2):
        grid[y][0] = "#"
        grid[y][width + 1] = "#"

    for food in state["foods"]:
        grid[food[1] + 1][food[0] + 1] = "*"

    for name in state["order"]:
        snake = state["snakes"][name]
        if not snake["alive"]:
            continue
        letter = symbols[name]
        for index, cell in enumerate(snake["body"]):
            mark = letter if index == 0 else letter.lower()
            if name == focus and index == 0:
                mark = "@"
            grid[cell[1] + 1][cell[0] + 1] = mark

    lines = ["+" + "-" * (width + 2) + "+"]
    for row in grid:
        lines.append("|" + "".join(row) + "|")
    lines.append("+" + "-" * (width + 2) + "+")

    legend = ["图例: * = 食物, 大写字母 = 蛇头, 小写 = 蛇身, @ = 你"]
    if focus:
        legend.append("  你的蛇是 %s" % symbols.get(focus, "?"))
    for name in state["order"]:
        snake = state["snakes"][name]
        legend.append("  %s = %s（长度 %d%s）"
                     % (symbols[name], name, len(snake["body"]),
                        "" if snake["alive"] else "，已阵亡"))
    return "\n".join(lines + legend)


def summary_text(state):
    """一句话总结现在的局面（给 agent 看，也给流水看）。"""
    rows = standings(state)
    parts = ["第 %d 轮" % state["round"]]
    for row in rows:
        parts.append("%s 活%s轮 长%d 杀%d" % (
            row["agent"], row["alive_rounds"], row["length"], row["kills"]))
    if state.get("finished"):
        parts.append("（对局已结束，赢家：%s）" % (state.get("winner") or "无"))
    return " | ".join(parts)


def _copy_state(state):
    """深拷贝一份盘面（规则不修改传进来的东西）。"""
    copy = {
        "round": state["round"],
        "width": state["width"],
        "height": state["height"],
        "food_target": state.get("food_target", DEFAULT_FOOD),
        "order": list(state["order"]),
        "snakes": {},
        "foods": [list(f) for f in state["foods"]],
        "finished": state.get("finished", False),
        "winner": state.get("winner"),
    }
    for name in state["order"]:
        snake = state["snakes"][name]
        copy["snakes"][name] = {
            "name": name,
            "body": [list(c) for c in snake["body"]],
            "dir": snake["dir"],
            "alive": snake["alive"],
            "kills": snake["kills"],
            "food": snake["food"],
            "max_length": snake["max_length"],
            "alive_rounds": snake["alive_rounds"],
            "died_round": snake["died_round"],
        }
    return copy
