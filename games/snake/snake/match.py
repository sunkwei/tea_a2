# -*- coding: utf-8 -*-
"""对局共享状态：一个目录，所有实例都看它。

这个目录是「参赛者 ↔ 裁判」之间唯一的交接点（不是 HTTP，是文件）：

    <match_dir>/
        roster.json        名单 + 这一局的设置（盘面大小、种子、谁在哪个地址）
        submissions/       每个参赛者提交的算法代码（<名字>.py）
        notes/             每个参赛者自己的笔记（经验、复盘）——任务专属的记忆
        replays/           每局的执行步骤（回放用）
        result.json        最近一局的结果
        history.json       每一局的结果（一局一条，裁判用来算战绩）

为什么用目录而不是 HTTP：所有实例在同一台机器上，文件是最省事的交接方式，
而且**每一步都落盘**——裁判事后能回放，参赛者能自己复盘。

身份不靠自称：谁往 submissions/ 里写文件，名字就是文件名的前缀（裁判只认
自己发的命令，但代码是参赛者自己写的，arena 跑的就是它）。

只用标准库，Python 3.6 兼容。
"""

import json
import os
import time

ROSTER = "roster.json"
SUBMISSIONS = "submissions"
NOTES = "notes"
REPLAYS = "replays"
RESULT = "result.json"
HISTORY = "history.json"


def match_dir():
    """环境变量指的共享目录（每个实例的 mcp.yaml 里都写着它）。"""
    path = os.environ.get("TEA_SNAKE_MATCH_DIR", "").strip()
    if not path:
        raise RuntimeError("没有 TEA_SNAKE_MATCH_DIR：对局目录没配好")
    return path


def path_of(directory, *parts):
    return os.path.join(directory, *parts)


def ensure_dirs(directory):
    for name in (SUBMISSIONS, NOTES, REPLAYS):
        target = os.path.join(directory, name)
        if not os.path.isdir(target):
            os.makedirs(target)
    return directory


# ---------------------------------------------------------------------------
# 名单与设置
# ---------------------------------------------------------------------------

def write_roster(directory, roster):
    """写名单。roster = {"players": [...], "settings": {...}}。"""
    ensure_dirs(directory)
    payload = dict(roster)
    payload["written_at"] = time.time()
    with open(os.path.join(directory, ROSTER), "w", encoding="utf-8") as handle:
        json.dump(payload, handle, ensure_ascii=False, indent=2)
    return os.path.join(directory, ROSTER)


def read_roster(directory):
    path = os.path.join(directory, ROSTER)
    if not os.path.exists(path):
        return {}
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (IOError, OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


# ---------------------------------------------------------------------------
# 提交与笔记
# ---------------------------------------------------------------------------

def submission_path(directory, role):
    return os.path.join(directory, SUBMISSIONS, role + ".py")


def save_submission(directory, role, code):
    """保存一份提交的代码。返回落盘路径。"""
    ensure_dirs(directory)
    path = submission_path(directory, role)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as handle:
        handle.write(code)
    os.replace(tmp, path)
    return path


def read_submission(directory, role):
    path = submission_path(directory, role)
    if not os.path.exists(path):
        return ""
    try:
        with open(path, "r", encoding="utf-8") as handle:
            return handle.read()
    except (IOError, OSError):
        return ""


def list_submissions(directory):
    """谁提交了代码。返回 {名字: {"path":…, "bytes":…, "mtime":…}}。"""
    out = {}
    folder = os.path.join(directory, SUBMISSIONS)
    if not os.path.isdir(folder):
        return out
    for name in sorted(os.listdir(folder)):
        if not name.endswith(".py"):
            continue
        path = os.path.join(folder, name)
        try:
            stat = os.stat(path)
        except OSError:
            continue
        out[name[:-3]] = {"path": path, "bytes": stat.st_size,
                          "mtime": stat.st_mtime}
    return out


def notes_path(directory, role):
    return os.path.join(directory, NOTES, role + ".md")


def append_note(directory, role, text):
    """给某个参赛者追加一条笔记（它自己的经验/复盘）。"""
    ensure_dirs(directory)
    path = notes_path(directory, role)
    stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    with open(path, "a", encoding="utf-8") as handle:
        handle.write("- [%s] %s\n" % (stamp, text.strip()))
    return path


def read_notes(directory, role, limit=None):
    path = notes_path(directory, role)
    if not os.path.exists(path):
        return []
    try:
        with open(path, "r", encoding="utf-8") as handle:
            lines = [line.rstrip("\n") for line in handle if line.strip()]
    except (IOError, OSError):
        return []
    if limit and limit > 0:
        lines = lines[-limit:]
    return lines


# ---------------------------------------------------------------------------
# 结果与回放
# ---------------------------------------------------------------------------

def result_path(directory):
    return os.path.join(directory, RESULT)


def write_result(directory, result):
    ensure_dirs(directory)
    payload = dict(result)
    payload["written_at"] = time.time()
    path = result_path(directory)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as handle:
        json.dump(payload, handle, ensure_ascii=False, indent=2)
    os.replace(tmp, path)
    return path


def read_result(directory):
    path = result_path(directory)
    if not os.path.exists(path):
        return {}
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (IOError, OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def replay_dir(directory):
    return os.path.join(directory, REPLAYS)


def new_replay_path(directory, label=None):
    """一个新回放文件的路径（带时间戳，天然唯一）。"""
    ensure_dirs(directory)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    if label:
        stamp = "%s-%s" % (label, stamp)
    return os.path.join(replay_dir(directory), "replay-%s.jsonl" % stamp)


def list_replays(directory):
    folder = replay_dir(directory)
    if not os.path.isdir(folder):
        return []
    out = []
    for name in sorted(os.listdir(folder)):
        if name.endswith(".jsonl"):
            out.append(os.path.join(folder, name))
    return out


# ---------------------------------------------------------------------------
# 累计战绩
# ---------------------------------------------------------------------------

def history_path(directory):
    return os.path.join(directory, HISTORY)


def append_history(directory, result):
    """把一局的结果记进战绩（裁判用来算谁赢过几局）。"""
    ensure_dirs(directory)
    rows = read_history(directory)
    row = {
        "winner": result.get("winner"),
        "rounds": result.get("rounds"),
        "standings": result.get("standings") or [],
        "at": time.time(),
    }
    rows.append(row)
    path = history_path(directory)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as handle:
        json.dump(rows, handle, ensure_ascii=False, indent=2)
    os.replace(tmp, path)
    return path


def read_history(directory):
    path = history_path(directory)
    if not os.path.exists(path):
        return []
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (IOError, OSError, ValueError):
        return []
    return data if isinstance(data, list) else []


def win_counts(directory):
    """谁赢过几局。返回 [(名字, 次数), …]，多的在前。"""
    counts = {}
    for row in read_history(directory):
        winner = row.get("winner")
        if winner:
            counts[winner] = counts.get(winner, 0) + 1
    return sorted(counts.items(), key=lambda item: (-item[1], item[0]))
