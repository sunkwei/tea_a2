# -*- coding: utf-8 -*-
"""算法契约：agent 提交的代码长什么样，程序怎么喂局面、怎么收答案。

这个对局的核心（用户定的）：**agent 不逐轮手动落子**。它写一份**算法代码**，
程序每轮把局面喂给这段代码，代码回一个方向——由**程序**来控制蛇的移动。

提交的代码：一份 Python 文件，里面定义

    def decide(view):
        ...              # 返回 "up" / "down" / "left" / "right"

`view` 是这一轮的局面（见 build_view）。程序在一个**独立子进程**里跑它，
每轮通过 stdin/stdout 递 JSON——所以这段代码可以自己留状态（模块级变量），
写得再慢也拖不住裁判（超时就算这轮没走）。

坐标：x 向右（0..width-1），y 向下（0..height-1），墙在边界之外。
蛇身 body[0] 是头。

只用标准库，Python 3.6 兼容。
"""

import os

# 方向
UP = "up"
DOWN = "down"
LEFT = "left"
RIGHT = "right"
DIRECTIONS = (UP, DOWN, LEFT, RIGHT)

# 提交的代码里必须有的函数名
ENTRY_POINT = "decide"

# 代码文件的扩展名（提交时按这个存）
SUFFIX = ".py"


class ContractError(Exception):
    """提交的代码不合约（编译不过、没有 decide……）。"""


def code_path(directory, role):
    """某个参赛者在提交目录里的代码文件路径。"""
    return os.path.join(directory, role + SUFFIX)


def validate_code(code):
    """只做编译检查：**能编译**就是合法提交（跑起来再出错也算合法）。

    返回 (ok, error)。错误信息是给人看的，直接进模型的话它能改。
    """
    if not isinstance(code, str) or not code.strip():
        return False, "代码是空的。"
    try:
        compile(code, "<submitted>", "exec")
    except SyntaxError as exc:
        return False, "语法错误：第 %s 行 %s" % (exc.lineno, exc.msg)
    except Exception as exc:  # noqa: BLE001 - 编译可能抛任何东西
        return False, "编译不过：%s" % exc
    if ("def %s(" % ENTRY_POINT) not in code:
        return False, ("代码里没有 `def %s(view):` 这个函数——"
                       "程序靠它拿方向。" % ENTRY_POINT)
    return True, ""


def build_view(state, role):
    """这一轮喂给某个参赛者的局面。

    只给「这个参赛者该知道的」：自己的蛇、别人的蛇（公开信息：都在同一块
    盘面上）、食物、名次。不给别的参赛者的代码，也不给令牌。
    """
    me = state["snakes"][role]
    others = []
    for name in state["order"]:
        if name == role:
            continue
        snake = state["snakes"][name]
        others.append({
            "name": name,
            "alive": bool(snake["alive"]),
            "length": len(snake["body"]),
            "body": [list(cell) for cell in snake["body"]],
        })
    rows = rules_standings(state)
    rank = 0
    alive_rounds = 0
    for row in rows:
        if row["agent"] == role:
            rank = int(row["rank"])
            alive_rounds = int(row["alive_rounds"])
    return {
        "round": int(state["round"]) + 1,
        "width": int(state["width"]),
        "height": int(state["height"]),
        "me": {
            "name": role,
            "alive": bool(me["alive"]),
            "dir": me["dir"],
            "length": len(me["body"]),
            "body": [list(cell) for cell in me["body"]],
        },
        "others": others,
        "foods": [list(food) for food in state["foods"]],
        "rank": rank,
        "alive_rounds": alive_rounds,
    }


def rules_standings(state):
    """名次表（延迟 import，免得这个模块和 rules 互相 import）。"""
    from snake import rules
    return rules.standings(state)


SKELETON = '''\
def decide(view):
    """view 里有：width/height/round/me/others/foods/rank/alive_rounds。

    me["body"][0] 是你的头，body 是从头到尾的格子 [[x, y], ...]。
    x 向右（0..width-1），y 向下（0..height-1），墙在边界之外。
    返回 "up" / "down" / "left" / "right" 之一。
    """
    me = view["me"]
    head = me["body"][0]
    width = view["width"]
    height = view["height"]

    # 最笨但安全的一招：挑一个不会立刻出界的方向。
    options = []
    for direction, (dx, dy) in (("up", (0, -1)), ("down", (0, 1)),
                                 ("left", (-1, 0)), ("right", (1, 0))):
        nx = head[0] + dx
        ny = head[1] + dy
        if 0 <= nx < width and 0 <= ny < height:
            options.append(direction)
    if not options:
        return "right"
    return options[0]
'''


def contract_text():
    """给模型看的完整说明（工具描述与提示词里都用这一份，避免两处漂移）。"""
    return (
        "你在参加一场贪吃蛇对抗赛。**你不逐轮手动按方向**——你写的是一份"
        "**算法代码**，程序每轮执行你的代码来控制你的蛇。\n"
        "\n"
        "## 你要交什么\n"
        "一个 Python 文件，里面有且必须有这个函数：\n"
        "\n"
        "```python\n"
        "%s"
        "```\n"
        "\n"
        "程序每轮调用一次 `decide(view)`，拿它返回的方向移动你的蛇。\n"
        "\n"
        "## view 里有什么\n"
        "- `width` / `height`：盘面大小（墙在边界之外）\n"
        "- `round`：这是第几轮（从 1 开始）\n"
        "- `me`：你自己——`me[\"body\"][0]` 是**头**，`body` 是从头到尾的格子\n"
        "  `[[x, y], ...]`；`me[\"dir\"]` 是你现在朝的方向；`me[\"length\"]` 是长度\n"
        "- `others`：别的蛇（`name` / `alive` / `length` / `body`）——都在同一块\n"
        "  盘面上，这是公开信息\n"
        "- `foods`：食物位置 `[[x, y], ...]`\n"
        "- `rank` / `alive_rounds`：你当前的名次与已存活轮数\n"
        "\n"
        "## 坐标\n"
        "x **向右**增大（0..width-1），y **向下**增大（0..height-1）。\n"
        "上 = y-1，下 = y+1，左 = x-1，右 = x+1。\n"
        "\n"
        "## 规矩\n"
        "1. 撞墙、撞自己的身体、撞别人的身体 → **你死**；头对头时**短的那条死**\n"
        "   （等长则同归于尽）。\n"
        "2. 吃到食物长度 +1。\n"
        "3. 名次优先级：**活得更久 > 更长 > 杀死对手**。\n"
        "4. 你的代码在**独立子进程**里跑：模块级变量可以当跨轮的状态用；\n"
        "   但**别 print**（输出通道是协议，print 会被挪走），别读别的 agent 的\n"
        "   文件（拿不到，也不需要）。\n"
        "5. 超时（%.0f 秒）、崩溃、抛异常 → **这一轮算你没走**（沿用原方向）。\n"
        "\n"
        "## 怎么用\n"
        "写好代码，用 `toolkit_snake(op=\"submit\", code=...)` 提交；\n"
        "提交完程序就会用你的代码开局。\n"
    ) % (SKELETON, 2.0)
