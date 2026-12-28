# -*- coding: utf-8 -*-
"""toolkit_snake —— 参赛者（agent）的工具：写算法、提交、看结果、复盘、记经验。

这个对局的核心（用户定的）：**agent 不逐轮手动落子**。它写一份**算法代码**，
程序每轮执行代码来控制蛇的移动。所以这个工具**没有 move**——

    op="rules"     看契约：代码长什么样、view 里有什么、坐标怎么算
    op="submit"    提交算法代码（code=…）；提交前会做语法检查
    op="result"    看上一局的结果：名次、活了多久、怎么死的
    op="replay"    看上一局的回放（只留跟你有关的步）
    op="remember"  写下自己的经验/复盘（下一轮提示里会带回来）
    op="notes"     读回自己写过的东西

身份不来自模型：模块读环境变量 TEA_SNAKE_ROLE，自己的名字是配置定的，
模型说了不算（它只能往自己那份提交文件里写代码）。

环境变量（每个实例的 mcp.yaml 里都写着）：
    TEA_SNAKE_MATCH_DIR  对局共享目录
    TEA_SNAKE_ROLE       自己的名字
    TEA_SNAKE_LIB        snake 包的父目录（用来 import 契约与共享状态）

只用标准库，Python 3.6 兼容。
"""

import json
import os
import sys

_LIB = os.environ.get("TEA_SNAKE_LIB", "").strip()
if _LIB and _LIB not in sys.path:
    sys.path.insert(0, _LIB)

try:
    from snake import contract as _contract
    from snake import match as _match
except ImportError as _exc:      # pragma: no cover - 配置坏了才会走到
    _IMPORT_ERROR = "对局库没装上：%s" % _exc

    class _Missing(object):
        """库没装上时也能把工具加载起来——调用时报清楚原因。"""

        @staticmethod
        def contract_text():
            return _IMPORT_ERROR

        @staticmethod
        def validate_code(code):
            return False, _IMPORT_ERROR

    _contract = _Missing()
    _match = None


def _role():
    return (os.environ.get("TEA_SNAKE_ROLE", "") or "").strip()


def _dir():
    if _match is None:
        raise RuntimeError(_IMPORT_ERROR)
    return _match.match_dir()


def _my_result():
    """上一局里跟我有关的结果。"""
    result = _match.read_result(_dir())
    rows = result.get("standings") or []
    me = None
    for row in rows:
        if row.get("agent") == _role():
            me = row
            break
    return result, me


def _result_text():
    result, me = _my_result()
    if not result:
        return "还没有跑过局（裁判还没开跑）。"
    lines = []
    winner = result.get("winner")
    if winner:
        lines.append("上一局赢家：%s（共 %s 轮）" % (winner, result.get("rounds")))
    else:
        lines.append("上一局：%s 轮结束，没有赢家"
                     % (result.get("rounds") or "?"))
    if me:
        lines.append("你：第 %s 名，活了 %s 轮，长度 %s，杀了 %s%s"
                     % (me.get("rank"), me.get("alive_rounds"),
                        me.get("length"), me.get("kills"),
                        "" if me.get("alive") else "（阵亡于第 %s 轮）"
                        % (me.get("died_round") or "?")))
        if not me.get("alive") and me.get("cause"):
            lines.append("死因：%s" % me.get("cause"))
    else:
        rows = result.get("standings") or []
        lines.append("你不在上一局里（名次表：%s）"
                     % "、".join(str(r.get("agent")) for r in rows))
    errors = result.get("errors") or {}
    if _role() in errors:
        lines.append("你的代码出过这些错：")
        for item in errors[_role()]:
            lines.append("  - %s" % item)
    return "\n".join(lines)


def toolkit_snake(op="rules", code=None, note=None):
    """贪吃蛇对局（参赛者视角）：写算法、提交、看结果、复盘。

    op="rules"：看契约——你的代码长什么样、程序怎么喂局面、坐标怎么算。
    op="submit"：提交算法代码（code=…）。提交后裁判就能用它开局。
    op="result"：上一局的结果（名次、活了多久、怎么死的、代码报过什么错）。
    op="replay"：上一局的回放——只留跟你有关的步（你走了哪、什么时候死的）。
    op="remember"：写下自己的经验或复盘（note=…）。下一轮提示里会带回来。
    op="notes"：读回自己写过的东西。

    你的目标，按优先级：活得更久 > 更长 > 杀死对手。
    输了就改进代码再提交；赢了就把经验总结下来。
    """
    op = (op or "rules").strip().lower()

    if op == "rules":
        return _contract.contract_text()

    if op == "submit":
        if code is None:
            return "要提交什么？给 code=…（一整段 Python 代码）。"
        ok, error = _contract.validate_code(code)
        if not ok:
            return "代码没收下：%s\n改好了再交一次。" % error
        path = _match.save_submission(_dir(), _role(), code)
        if note:
            _match.append_note(_dir(), _role(), note)
        return ("收到了，%s 提交成功（%d 字节，存到 %s）。\n"
                "裁判会在下一局用这份代码。"
                % (_role(), len(code.encode("utf-8")), path))

    if op == "result":
        return _result_text()

    if op == "replay":
        result = _match.read_result(_dir())
        replay_path = result.get("replay_path")
        if not replay_path:
            return "还没有回放（上一局还没跑，或者跑的时候没记下来）。"
        from snake import arena as _arena
        return _arena.format_replay(replay_path, focus=_role())

    if op == "remember":
        if not note or not str(note).strip():
            return "要记什么？给 note=…（一句经验、一次复盘都行）。"
        _match.append_note(_dir(), _role(), str(note))
        return "记下了。下一轮你的提示里会带上它。"

    if op == "notes":
        lines = _match.read_notes(_dir(), _role())
        if not lines:
            return "你还没写过任何东西（op=remember 写一条试试）。"
        return "你写过的：\n" + "\n".join(lines)

    return ("不知道的动作 %r。只能是 rules / submit / result / replay / "
            "remember / notes。" % op)


def meta_toolkit_snake():
    return {
        "name": "toolkit_snake",
        "description": (
            "You are playing snake in a match against other agents - but you do NOT "
            "steer the snake yourself, move by move. You write an ALGORITHM: a Python "
            "file with a function decide(view) that returns \"up\", \"down\", \"left\" or "
            "\"right\". The program runs your code every round and that is what moves "
            "the snake. "
            "op=\"rules\" (the default): the contract - what your code must look like, "
            "what view contains, how coordinates work. op=\"submit\": submit your "
            "algorithm (code=...); it is syntax-checked before it is accepted. "
            "op=\"result\": the last match - your rank, how many rounds you survived, "
            "how you died, and any errors your code threw. op=\"replay\": the recorded "
            "steps of the last match, only the ones about you. op=\"remember\": write "
            "down an experience note or a post-mortem (note=...); it comes back in your "
            "next prompt. op=\"notes\": read back your own notes. "
            "Your goals, in priority order: survive longer, then be longer, then kill "
            "opponents. If you lost, improve your code and submit again; if you won, "
            "write down what worked. "
            "贪吃蛇对局：你写算法代码，程序执行代码来控制蛇。op=rules 看契约、"
            "op=submit 提交代码、op=result 看结果、op=replay 看回放、"
            "op=remember 记经验、op=notes 读回自己写的东西。"),
        "inputSchema": {
            "type": "object",
            "properties": {
                "op": {
                    "type": "string",
                    "enum": ["rules", "submit", "result", "replay",
                             "remember", "notes"],
                    "description": "rules: the contract. submit: hand in your code. "
                                   "result: how the last match went. replay: the "
                                   "recorded steps. remember: write a note. "
                                   "notes: read your notes.",
                },
                "code": {
                    "type": "string",
                    "description": "submit: your algorithm - Python source with "
                                   "def decide(view) returning a direction.",
                },
                "note": {
                    "type": "string",
                    "description": "remember: the experience or post-mortem to "
                                   "keep. submit: an optional note to store with "
                                   "the submission.",
                },
            },
        },
    }
