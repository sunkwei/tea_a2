# -*- coding: utf-8 -*-
"""对局执行器：程序跑 agent 提交的算法，替蛇移动，并把每一步记下来。

这个对局的核心（用户定的）：**agent 不逐轮手动落子**。agent 提交一份
**算法代码**（见 contract.py），程序每轮把局面喂给代码，代码回一个方向。
所以：

  * 一局跑完只要几毫秒——没有模型调用，没有等待；
  * 胜负是真的：代码写得好就赢，写得差就撞墙死；
  * 输了有据可查：replay 里记着每一步（谁走了哪、撞了什么）。

## 谁在跑

每个参赛者一个**独立子进程**（worker.py）：进程之间不共享内存，一个的代码
崩了/死循环了，别的照跑，裁判也照跑。它超时或崩了 → 这一轮算它没走
（沿用原方向），下一轮重新起一个。

## 记什么

replay 是一个 JSONL 文件，一行一轮：

    {"round": 3, "moves": {"alice": "up"}, "events": [...], "board": "..."}

裁判据此回放（`read_replay` / `format_replay`），也据此给参赛者复盘：
「你第 7 轮撞墙了，方向是 up，墙在 x=0」。

只用标准库，Python 3.6 兼容。
"""

import json
import os
import queue
import random
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from snake import contract  # noqa: E402
from snake import rules    # noqa: E402
from snake import worker   # noqa: E402

# 一次 decide 的超时（秒）。超了就算这轮没走。
DEFAULT_MOVE_TIMEOUT = 2.0
# 一次对局最多多少轮
DEFAULT_MAX_ROUNDS = 200
# 起 worker 的等待（秒）
WORKER_START_TIMEOUT = 10.0


class ArenaError(Exception):
    """对局跑不起来（代码不在、起不来……）。"""


class _Worker(object):
    """一个参赛者的代码进程。

    对外只有两个动作：`ask(view)` 拿方向，`close()` 收摊。内部用一条读线程
    把 stdout 的行塞进队列——这样超时就是「队列里等不到」，不用 select
    （Windows 上 select 不能管普通管道）。
    """

    def __init__(self, name, code_path, timeout=DEFAULT_MOVE_TIMEOUT):
        self.name = name
        self.code_path = code_path
        self.timeout = timeout
        self.proc = None
        self.lines = None
        self._thread = None
        self.errors = []          # 出错/超时的历史（复盘时给参赛者看）

    # ---- 生命周期 --------------------------------------------------------

    def start(self):
        if not os.path.exists(self.code_path):
            raise ArenaError("%s 没有可运行的代码：%s"
                             % (self.name, self.code_path))
        cmd = [sys.executable, "-u", worker.__file__, self.code_path]
        # 参赛者的代码是**别人写的**，跑的又是裁判/编排器的环境：
        # 只给它一份最小环境（连 TEA_PLAZA_TOKEN 都不带），免得它摸到
        # 身份令牌或者对局目录以外的线索。
        env = {}
        for key in ("PATH", "SYSTEMROOT", "SYSTEMDRIVE", "WINDIR", "TEMP",
                    "TMP", "HOME", "LANG", "LC_ALL", "LD_LIBRARY_PATH"):
            if key in os.environ:
                env[key] = os.environ[key]
        env["SNAKE_PLAYER"] = self.name
        env["PYTHONIOENCODING"] = "utf-8"
        try:
            self.proc = subprocess.Popen(
                cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, env=env, cwd=os.path.dirname(
                    os.path.abspath(self.code_path)))
        except OSError as exc:
            raise ArenaError("%s 的代码起不来：%s" % (self.name, exc))
        self.lines = queue.Queue()
        self._thread = threading.Thread(target=self._pump, daemon=True)
        self._thread.start()

    def _pump(self):
        """把 worker 的 stdout 逐行搬进队列。"""
        try:
            for raw in iter(self.proc.stdout.readline, b""):
                text = raw.decode("utf-8", "replace").strip()
                if text:
                    self.lines.put(text)
        except (IOError, OSError, ValueError):
            pass
        self.lines.put(None)      # 结束哨兵

    def close(self):
        if self.proc is None:
            return
        try:
            self.proc.stdin.close()
        except (IOError, OSError, ValueError):
            pass
        try:
            self.proc.terminate()
            self.proc.wait(timeout=5)
        except Exception:  # noqa: BLE001 - 收摊失败不影响结果
            try:
                self.proc.kill()
            except Exception:  # noqa: BLE001
                pass
        self.proc = None

    # ---- 走一步 ----------------------------------------------------------

    def ask(self, view):
        """问一次方向。返回 (direction, error)。

        direction 是 "up"/"down"/"left"/"right" 之一，或者是 None（这轮没走）。
        """
        if self.proc is None:
            self.start()
        payload = json.dumps({"view": view}, ensure_ascii=False)
        try:
            self.proc.stdin.write((payload + "\n").encode("utf-8"))
            self.proc.stdin.flush()
        except (IOError, OSError, ValueError) as exc:
            message = "写给 %s 的代码失败：%s" % (self.name, exc)
            self.errors.append(message)
            self.close()
            return None, message

        deadline = time.time() + self.timeout
        while True:
            remaining = deadline - time.time()
            if remaining <= 0:
                message = ("%s 的代码超时（%.1f 秒没回），这轮算它没走。"
                           % (self.name, self.timeout))
                self.errors.append(message)
                self.close()      # 它可能卡死了，重起一个
                return None, message
            try:
                line = self.lines.get(timeout=remaining)
            except queue.Empty:
                continue
            if line is None:
                message = "%s 的代码退出了（崩了？），这轮算它没走。" % self.name
                self.errors.append(message)
                self.close()
                return None, message
            try:
                reply = json.loads(line)
            except ValueError:
                message = "%s 的代码回的不是 JSON：%s" % (self.name, line[:120])
                self.errors.append(message)
                return None, message
            if reply.get("error"):
                message = "%s 的代码报错：%s" % (self.name, reply["error"])
                self.errors.append(message)
                return None, message
            direction = reply.get("dir")
            if not isinstance(direction, str):
                message = "%s 的代码没回方向（回了 %r）。" % (self.name, direction)
                self.errors.append(message)
                return None, message
            return direction, ""


class Arena(object):
    """一局：跑所有参赛者的代码，逐轮推进，记账。

    `players` 是 [(名字, 代码路径), …]。名字就是棋盘上的角色名。
    """

    def __init__(self, players, width=rules.DEFAULT_WIDTH,
                 height=rules.DEFAULT_HEIGHT, seed=None,
                 max_rounds=DEFAULT_MAX_ROUNDS,
                 move_timeout=DEFAULT_MOVE_TIMEOUT,
                 replay_path=None):
        self.players = list(players)
        if not self.players:
            raise ArenaError("至少要有一个参赛者")
        names = [name for name, _path in self.players]
        if len(set(names)) != len(names):
            raise ArenaError("参赛者的名字不能重复")
        self.width = width
        self.height = height
        self.seed = seed
        self.max_rounds = max_rounds
        self.move_timeout = move_timeout
        self.replay_path = replay_path
        self.records = []          # 每轮一条（回放就是它）
        self.errors = {}           # 名字 → 出错历史

    def run(self):
        """跑完一局。返回结果字典。"""
        names = [name for name, _path in self.players]
        state = rules.new_game(names, width=self.width, height=self.height,
                                seed=self.seed)
        rng = random.Random((self.seed or 0) + 1)
        workers = {}
        for name, code_path in self.players:
            workers[name] = _Worker(name, code_path,
                                     timeout=self.move_timeout)
        try:
            for worker_obj in workers.values():
                worker_obj.start()
            while not state.get("finished") and state["round"] < self.max_rounds:
                moves = {}
                round_errors = {}
                for name in names:
                    snake = state["snakes"][name]
                    if not snake["alive"]:
                        continue
                    view = contract.build_view(state, name)
                    direction, error = workers[name].ask(view)
                    if direction:
                        moves[name] = direction
                    if error:
                        round_errors[name] = error
                state, events = rules.apply_round(state, moves, rng)
                self.records.append({
                    "round": state["round"],
                    "moves": moves,
                    "errors": round_errors,
                    "events": events,
                    "board": rules.render_board(state),
                    "summary": rules.summary_text(state),
                })
            for name, worker_obj in workers.items():
                if worker_obj.errors:
                    self.errors[name] = list(worker_obj.errors)
        finally:
            for worker_obj in workers.values():
                worker_obj.close()

        # 谁怎么死的：输了的那一方要能说清「第几轮、为什么」，
        # 才谈得上改进。
        deaths = {}
        for record in self.records:
            for event in record.get("events") or []:
                if event.get("type") == "die":
                    deaths[event.get("agent")] = {
                        "round": event.get("round"),
                        "cause": event.get("cause") or "",
                    }
        standings = rules.standings(state)
        for row in standings:
            death = deaths.get(row["agent"])
            row["cause"] = death["cause"] if death else ""

        result = {
            "winner": state.get("winner"),
            "finished": bool(state.get("finished")),
            "rounds": state["round"],
            "standings": standings,
            "deaths": deaths,
            "errors": self.errors,
            "replay_path": self.replay_path,
            "seed": self.seed,
        }
        if self.replay_path:
            write_replay(self.replay_path, self.records, {
                "players": names,
                "width": self.width,
                "height": self.height,
                "seed": self.seed,
                "winner": state.get("winner"),
                "rounds": state["round"],
            })
        return result


# ---------------------------------------------------------------------------
# 回放
# ---------------------------------------------------------------------------

def write_replay(path, records, header=None):
    """把这一局的每一步写成一个 JSONL 文件。"""
    directory = os.path.dirname(os.path.abspath(path))
    if directory and not os.path.isdir(directory):
        os.makedirs(directory)
    with open(path, "w", encoding="utf-8") as handle:
        head = {"kind": "header"}
        head.update(header or {})
        handle.write(json.dumps(head, ensure_ascii=False) + "\n")
        for record in records:
            item = {"kind": "round"}
            item.update(record)
            handle.write(json.dumps(item, ensure_ascii=False) + "\n")
    return path


def read_replay(path):
    """读一个 replay 文件。返回 (header, records)。"""
    header = {}
    records = []
    if not os.path.exists(path):
        raise ArenaError("没有这个回放文件：%s" % path)
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            line = line.strip()
            if not line:
                continue
            try:
                item = json.loads(line)
            except ValueError:
                continue
            if item.get("kind") == "header":
                header = item
            else:
                records.append(item)
    return header, records


def format_replay(path, focus=None, limit=None):
    """把 replay 排成人能读的文字（裁判回放、参赛者复盘都用它）。

    `focus` 是「给谁看的」：只留跟他有关的走法与事件。
    """
    header, records = read_replay(path)
    lines = []
    players = header.get("players") or []
    lines.append("回放：%s" % ("、".join(players) if players else "（不知谁）"))
    if header.get("winner"):
        lines.append("赢家：%s（共 %s 轮）"
                     % (header.get("winner"), header.get("rounds")))
    lines.append("")
    if limit and limit > 0 and len(records) > limit:
        shown = records[-limit:]
        skipped = len(records) - len(shown)
        lines.append("（前 %d 轮略过，只看最后 %d 轮）" % (skipped, len(shown)))
    else:
        shown = records
    for record in shown:
        lines.append("第 %s 轮" % record.get("round"))
        moves = record.get("moves") or {}
        if focus:
            mine = moves.get(focus)
            lines.append("  %s 走了 %s" % (focus, mine or "没走（沿用原方向）"))
            for name, error in (record.get("errors") or {}).items():
                if name == focus:
                    lines.append("  出错：%s" % error)
        else:
            if moves:
                lines.append("  走法：%s" % "、".join(
                    "%s→%s" % (name, direction)
                    for name, direction in sorted(moves.items())))
            for name, error in (record.get("errors") or {}).items():
                lines.append("  %s 出错：%s" % (name, error))
        for event in record.get("events") or []:
            kind = event.get("type")
            if kind == "eat":
                lines.append("  %s 吃到食物，长度 %s"
                             % (event.get("agent"), event.get("length")))
            elif kind == "die":
                lines.append("  **%s 死了**：%s"
                             % (event.get("agent"), event.get("cause")))
            elif kind == "kill":
                lines.append("  %s 杀了 %s"
                             % (event.get("agent"), event.get("victim")))
            elif kind == "finish":
                lines.append("  对局结束，赢家：%s" % (event.get("winner") or "无"))
        lines.append("")
    return "\n".join(lines).rstrip()
