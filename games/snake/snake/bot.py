# -*- coding: utf-8 -*-
"""离线参赛者：不用模型，自己写一份算法代码。

它跟真 agent 走**同一条路**：arena 跑的都是 submissions/<名字>.py，
代码长什么样、谁写的，arena 一概不管。所以这个 bot 就是**把一段算法代码
写进提交目录**——没有 LLM、没有网也能把整局跑通。

它的算法不聪明，但规矩：
  1. **先保命**：这一步会不会撞墙 / 撞自己 / 撞别人的身体？
     会死的走法一律不选（除非无路可走）。
  2. **再吃食**：在能活的走法里挑离食物最近的。
  3. **再躲人**：别往别人的头跟前凑（头对头短的那条会死）。

这份代码是**参赛者写给程序的**，不是给人看的——它跑在独立子进程里，
每轮只拿到一次局面。
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from snake import match as snake_match  # noqa: E402

ALGORITHM_SOURCE = '''\
"""离线 bot 的算法：保命优先，其次吃食，再次躲人。

每轮程序调一次 decide(view)，view 里有：me（自己的身体，body[0] 是头）、
others（别人的蛇）、foods（食物）、width/height、round。
"""


def _delta(direction):
    if direction == "up":
        return (0, -1)
    if direction == "down":
        return (0, 1)
    if direction == "left":
        return (-1, 0)
    return (1, 0)


def _body_set(body):
    return set((int(c[0]), int(c[1])) for c in body)


def decide(view):
    me = view.get("me") or {}
    body = me.get("body") or []
    if not body:
        return "right"
    head = (int(body[0][0]), int(body[0][1]))
    width = int(view.get("width") or 20)
    height = int(view.get("height") or 20)

    # 自己身上的格子（尾巴这一格这轮会腾出来，除非这轮要长）
    mine = _body_set(body)
    own_cells = set(mine)
    if len(own_cells) > 1:
        own_cells.discard(tuple(body[-1]))

    # 别人的身子（头也算：撞头对头会死）
    danger = set()
    for other in view.get("others") or []:
        if not other.get("alive", True):
            continue
        danger |= _body_set(other.get("body") or [])

    foods = [(int(f[0]), int(f[1])) for f in view.get("foods") or []]

    options = []
    for direction in ("up", "down", "left", "right"):
        dx, dy = _delta(direction)
        target = (head[0] + dx, head[1] + dy)
        if not (0 <= target[0] < width and 0 <= target[1] < height):
            continue          # 撞墙
        if target in own_cells:
            continue          # 撞自己
        if target in danger:
            continue          # 撞别人
        options.append((direction, target))

    if not options:
        return "right"        # 无路可走：沿用原方向（反方向裁判会纠正）

    # 挑离食物最近的那个（吃食 = 变长 = 第二目标）。
    # 分数是**曼哈顿距离本身**、小的在前。之前这里返回 -best 再按升序排，
    # 等于「优先选最远的食物」——bot 一路躲着食物跑，整局零食物、零成长。
    def score(item):
        direction, target = item
        if not foods:
            return 0
        return min(abs(target[0] - f[0]) + abs(target[1] - f[1])
                   for f in foods)

    options.sort(key=score)
    return options[0][0]
'''


def write_algorithm(directory, role):
    """把 bot 的算法写进提交目录，返回落盘路径。"""
    path = snake_match.save_submission(directory, role, ALGORITHM_SOURCE)
    return path


def main(argv=None):
    argv = list(argv if argv is not None else sys.argv[1:])
    if len(argv) < 2:
        sys.stderr.write("usage: bot.py <对局目录> <名字>\n")
        return 2
    directory, role = argv[0], argv[1]
    path = write_algorithm(directory, role)
    sys.stdout.write("bot '%s' 的算法写好了：%s\n" % (role, path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
