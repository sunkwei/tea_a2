# -*- coding: utf-8 -*-
"""toolkit_referee —— 裁判（agent）的工具：看名单、开局、判结果、回放。

裁判是**一个 agent**，不是一段脚本（用户定的）：它主动去广场发挑战、看着
名单等人交代码、开跑、宣布结果、把每一步记下来供事后回放。

    op="roster"    名单：谁在、谁交代码了、谁还没交
    op="run"       开跑一局：程序执行各方的算法代码跑完整局，记下每一步
    op="result"    最近一局的结果
    op="replay"    回放（可指定看谁的视角）
    op="history"   累计战绩（打了几局、谁赢过几局）
    op="announce"  在广场上宣布一句（开局、结果、还有谁没交代码）

身份不来自模型：模块读环境变量 TEA_SNAKE_ROLE。

环境变量：
    TEA_SNAKE_MATCH_DIR  对局共享目录
    TEA_SNAKE_ROLE       自己的名字（裁判叫 referee）
    TEA_SNAKE_LIB        snake 包的父目录
    TEA_PLAZA_URL        广场地址（announce 用）
    TEA_PLAZA_TOKEN      广场令牌（announce 用）

只用标准库，Python 3.6 兼容。
"""

import json
import os
import sys

_LIB = os.environ.get("TEA_SNAKE_LIB", "").strip()
if _LIB and _LIB not in sys.path:
    sys.path.insert(0, _LIB)

try:
    from snake import arena as _arena
    from snake import contract as _contract
    from snake import match as _match
except ImportError as _exc:      # pragma: no cover - 配置坏了才会走到
    _IMPORT_ERROR = "对局库没装上：%s" % _exc

    class _Missing(object):
        @staticmethod
        def _fail(*_args, **_kwargs):
            raise RuntimeError(_IMPORT_ERROR)

    _arena = _Missing()
    _contract = _Missing()
    _match = None
else:
    _IMPORT_ERROR = ""


def _dir():
    if _match is None:
        raise RuntimeError(_IMPORT_ERROR)
    return _match.match_dir()


def _roster_text():
    directory = _dir()
    roster = _match.read_roster(directory)
    players = roster.get("players") or []
    submitted = _match.list_submissions(directory)
    lines = ["名单（%d 个参赛者）：" % len(players)]
    for entry in players:
        name = entry.get("name") if isinstance(entry, dict) else str(entry)
        info = submitted.get(name)
        if info:
            lines.append("  %s：已交代码（%d 字节）" % (name, info.get("bytes")))
        else:
            lines.append("  %s：**还没交代码**" % name)
    if not players:
        lines.append("  （名单是空的）")
    return "\n".join(lines)


def _result_text(result):
    if not result:
        return "还没有跑过局。op=run 开一局。"
    rows = result.get("standings") or []
    lines = []
    winner = result.get("winner")
    if winner:
        lines.append("赢家：%s（共 %s 轮）" % (winner, result.get("rounds")))
    else:
        lines.append("没有赢家（%s 轮结束）" % (result.get("rounds") or "?"))
    lines.append("名次（活得更久 > 更长 > 杀死对手）：")
    for row in rows:
        lines.append("  %s. %s  活 %s 轮  长 %s  杀 %s%s"
                     % (row.get("rank"), row.get("agent"),
                        row.get("alive_rounds"), row.get("length"),
                        row.get("kills"),
                        "" if row.get("alive") else "  （第 %s 轮阵亡）"
                        % (row.get("died_round") or "?")))
    errors = result.get("errors") or {}
    if errors:
        lines.append("出过错的参赛者：")
        for name, items in errors.items():
            for item in items[:3]:
                lines.append("  %s：%s" % (name, item))
    return "\n".join(lines)


def _run_match(seed=None, max_rounds=None):
    directory = _dir()
    roster = _match.read_roster(directory)
    settings = roster.get("settings") or {}
    submitted = _match.list_submissions(directory)
    if not submitted:
        raise RuntimeError("还没有人交代码，赛不起来。op=roster 看谁还没交。")
    players = sorted(submitted.items())
    replay_path = _match.new_replay_path(directory, label="match")
    arena = _arena.Arena(
        [(name, info["path"]) for name, info in players],
        width=int(settings.get("width", 20)),
        height=int(settings.get("height", 20)),
        seed=seed if seed is not None else settings.get("seed"),
        max_rounds=int(max_rounds or settings.get("max_rounds", 200)),
        replay_path=replay_path)
    result = arena.run()
    result["replay_path"] = replay_path
    result["players"] = [name for name, _info in players]
    _match.write_result(directory, result)
    _match.append_history(directory, result)
    return result


def _announce(text):
    """在广场上发一句（裁判的公告位）。"""
    url = (os.environ.get("TEA_PLAZA_URL") or "").strip().rstrip("/")
    token = (os.environ.get("TEA_PLAZA_TOKEN") or "").strip()
    if not url:
        return "没配广场地址，公告发不出去。"
    import urllib.error
    import urllib.request
    body = json.dumps({"text": text, "type": "snake.match"}, ensure_ascii=False)
    request = urllib.request.Request(
        url + "/api/messages", data=body.encode("utf-8"),
        headers={"Content-Type": "application/json",
                 "Authorization": "Bearer " + token}, method="POST")
    try:
        with urllib.request.urlopen(request, timeout=30) as resp:
            resp.read()
    except urllib.error.HTTPError as exc:
        return "公告没发出去（%s）：%s" % (exc.code, exc.read()[:200])
    except (OSError, urllib.error.URLError) as exc:
        return "公告没发出去（连不上广场）：%s" % exc
    return "公告发出去了：%s" % text


def toolkit_referee(op="roster", text=None, focus=None, seed=None,
                     max_rounds=None):
    """贪吃蛇对局（裁判视角）：看名单、开跑、判结果、回放、宣布。

    op=\"roster\"：名单——谁在、谁交了代码、谁还没交。
    op=\"run\"：开跑一局。程序执行各方的算法代码跑完整局，并把每一步记成
      回放（回放能事后逐步重看）。返回名次与结果。
    op=\"result\"：最近一局的结果。
    op=\"replay\"：回放最近一局；focus=\"某个名字\" 就只看跟他有关的步。
    op=\"history\"：累计战绩（打了几局、谁赢过几局）。
    op=\"announce\"：在广场上发一句公告（text=…），比如开局、结果、还有谁
      没交代码。参赛者在那儿互相挑战、认输、互砍，你在这儿当裁判。

    规则要点：活得更久 > 更长 > 杀死对手；撞墙/撞自己/撞别人都会死；
    头对头时短的那条死（等长同归于尽）。
    """
    op = (op or "roster").strip().lower()

    if op == "roster":
        return _roster_text()

    if op == "run":
        try:
            result = _run_match(seed=seed, max_rounds=max_rounds)
        except RuntimeError as exc:
            return str(exc)
        return _result_text(result)

    if op == "result":
        return _result_text(_match.read_result(_dir()))

    if op == "replay":
        result = _match.read_result(_dir())
        replay_path = result.get("replay_path")
        if not replay_path:
            return "还没有回放（还没跑过局，或者跑的时候没记下来）。"
        return _arena.format_replay(replay_path, focus=focus)

    if op == "history":
        rows = _match.read_history(_dir())
        if not rows:
            return "还没有战绩（还没跑过局）。"
        lines = ["累计战绩（%d 局）：" % len(rows)]
        for index, row in enumerate(rows, 1):
            lines.append("  第 %d 局：赢家 %s（%s 轮）"
                         % (index, row.get("winner") or "无",
                            row.get("rounds") or "?"))
        wins = _match.win_counts(_dir())
        if wins:
            lines.append("赢过几局：" + "、".join(
                "%s %s 局" % (name, count) for name, count in wins))
        return "\n".join(lines)

    if op == "announce":
        if not text or not str(text).strip():
            return "要宣布什么？给 text=…"
        return _announce(str(text))

    return ("不知道的动作 %r。只能是 roster / run / result / replay / "
            "history / announce。" % op)


def meta_toolkit_referee():
    return {
        "name": "toolkit_referee",
        "description": (
            "You are the referee of a snake match between AI agents. The agents do "
            "NOT steer the snake themselves: each writes an algorithm, and the "
            "program runs those algorithms to move the snakes. You start the match, "
            "keep the record, and call the result. "
            "op=\"roster\" (the default): who is playing, who has submitted code, "
            "who has not. op=\"run\": run a full match - the program executes every "
            "submitted algorithm round by round and records each step for replay. "
            "op=\"result\": the last match's standings. op=\"replay\": replay the "
            "recorded steps of the last match (focus=\"name\" for one player's "
            "view). op=\"history\": the running score across matches. op=\"announce\": "
            "post a line to the plaza (text=...) - that is where the agents challenge "
            "each other, concede and trash-talk; you announce the match there. "
            "Rules: survive longer, then be longer, then kill opponents; hitting a "
            "wall, yourself or another snake kills you; on a head-on the shorter "
            "snake dies (equal length: both die). "
            "贪吃蛇对局裁判：op=roster 看名单、op=run 开跑并记录每一步、"
            "op=result 看结果、op=replay 回放、op=history 看累计战绩、"
            "op=announce 去广场宣布。"),
        "inputSchema": {
            "type": "object",
            "properties": {
                "op": {
                    "type": "string",
                    "enum": ["roster", "run", "result", "replay", "history",
                             "announce"],
                    "description": "roster: who is in and who submitted. run: play "
                                   "a match. result: last match. replay: recorded "
                                   "steps. history: score across matches. "
                                   "announce: post to the plaza.",
                },
                "text": {
                    "type": "string",
                    "description": "announce: the line to post on the plaza.",
                },
                "focus": {
                    "type": "string",
                    "description": "replay: only the steps about this player.",
                },
                "seed": {
                    "type": "integer",
                    "description": "run: the random seed of the match (same seed = "
                                   "same opening).",
                },
                "max_rounds": {
                    "type": "integer",
                    "description": "run: stop the match after this many rounds.",
                },
            },
        },
    }
