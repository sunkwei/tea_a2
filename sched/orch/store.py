#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""编排服务自己的台账：工作组与项目。

两样东西，各一个目录：

  * **工作组**（groups/）：一组模型的角色配置。负责人一个，成员若干。
    这是「谁负责、谁干活」的配置，跟活儿无关，所以它活得比项目久。
  * **项目**（projects/）：一次任务在某个工作组里的完整生命周期。
    需求说明书、对话、预算、子任务、轮次、最终结果——全在一条记录里。

为什么记录不放工作区里：工作区是 agent 的地盘，模型的文件工具能改它；
编排自己的账本不该被模型改（`planning.plan_dir` 是同一个道理）。

写盘的方式是「先写临时文件再改名」：一个写了一半的 JSON，比一个旧一点的
JSON 糟糕得多——旧的那份还能读，新写坏的那份谁都读不了。

标准库 only。
"""

import json
import os
import tempfile
import threading
import time

# 项目走到哪一步了。这些是状态机的状态，UI 按它们画界面。
DRAFT = "draft"             # 刚建，还没开始对话
DIALOGUE = "dialogue"       # 正在跟负责人聊需求
AWAIT_SPEC = "await_spec"   # 负责人给了说明书，等人确认
CONFIRMED = "confirmed"     # 双方确认完了，等预算和死线
RUNNING = "running"         # 工作组在跑
REVIEWING = "reviewing"     # 跑完了，等人确认结果
DONE = "done"               # 结果被人确认了
FAILED = "failed"           # 出事了
STOPPED = "stopped"         # 人叫停的

# 项目没跑完就结束的几种原因（都带着原因写进记录，UI 显示它）。
REASON_DEADLINE = "deadline"           # 死线到了
REASON_BUDGET = "budget"               # token 预算用完了
REASON_STOPPED = "stopped"             # 人叫停
REASON_MAX_ROUNDS = "max_rounds"       # 轮次太多
REASON_ERROR = "error"                 # 出了别的问题


def now_iso():
    """现在，UTC，形如 2026-12-25T08:00:00Z。"""
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


class StoreError(Exception):
    """记录写不下去，或者读不出来。"""


def _write_json_atomic(path, payload):
    """把 payload 写成 JSON，写到 path。

    先写同目录的临时文件再改名：改名在同一个文件系统上是原子的，所以
    读的人要么看见旧的完整内容，要么看见新的完整内容，看不见半个。
    """
    folder = os.path.dirname(path) or "."
    os.makedirs(folder, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=folder, prefix=".tmp-")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(payload, f, ensure_ascii=False, indent=2)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def _read_json(path):
    try:
        with open(path, encoding="utf-8") as f:
            loaded = json.load(f)
    except (OSError, ValueError):
        return None
    return loaded if isinstance(loaded, dict) else None


def new_id(prefix):
    """一个短 id，前面是它是什么（wg=工作组，pr=项目，t=子任务）。"""
    return "%s_%s" % (prefix, os.urandom(6).hex())


class Store(object):
    """工作组与项目的记录。

    线程安全：引擎在后台线程里写，HTTP 线程在读，所以每一次改动都在
    同一把锁里落盘。
    """

    def __init__(self, root):
        self.root = os.path.abspath(os.path.expanduser(root))
        self.groups_dir = os.path.join(self.root, "groups")
        self.projects_dir = os.path.join(self.root, "projects")
        self.lock = threading.RLock()
        for folder in (self.groups_dir, self.projects_dir):
            try:
                os.makedirs(folder, exist_ok=True)
            except OSError as exc:
                raise StoreError("建不了目录 %s：%s" % (folder, exc))

    # ---- 工作组 ---------------------------------------------------------
    def _group_path(self, group_id):
        return os.path.join(self.groups_dir, "%s.json" % group_id)

    def save_group(self, group):
        with self.lock:
            group["updated_at"] = now_iso()
            group.setdefault("created_at", group["updated_at"])
            try:
                _write_json_atomic(self._group_path(group.get("id") or ""), group)
            except OSError as exc:
                raise StoreError("工作组写不下去：%s" % exc)
        return group

    def load_group(self, group_id):
        if not group_id:
            return None
        return _read_json(self._group_path(group_id))

    def list_groups(self):
        out = []
        try:
            names = os.listdir(self.groups_dir)
        except OSError:
            return out
        for name in names:
            if not name.endswith(".json"):
                continue
            group = _read_json(os.path.join(self.groups_dir, name))
            if group:
                out.append(group)
        out.sort(key=lambda g: (g.get("created_at") or "", g.get("id") or ""))
        return out

    def delete_group(self, group_id):
        with self.lock:
            try:
                os.unlink(self._group_path(group_id))
            except OSError:
                return False
        return True

    # ---- 项目 -----------------------------------------------------------
    def _project_path(self, project_id):
        return os.path.join(self.projects_dir, "%s.json" % project_id)

    def _events_path(self, project_id):
        return os.path.join(self.projects_dir, "%s.events.jsonl" % project_id)

    def save_project(self, project):
        with self.lock:
            project["updated_at"] = now_iso()
            project.setdefault("created_at", project["updated_at"])
            try:
                _write_json_atomic(self._project_path(project.get("id") or ""), project)
            except OSError as exc:
                raise StoreError("项目写不下去：%s" % exc)
        return project

    def load_project(self, project_id):
        if not project_id:
            return None
        return _read_json(self._project_path(project_id))

    def list_projects(self):
        out = []
        try:
            names = os.listdir(self.projects_dir)
        except OSError:
            return out
        for name in names:
            if not name.endswith(".json"):
                continue
            project = _read_json(os.path.join(self.projects_dir, name))
            if project:
                out.append(project)
        out.sort(key=lambda p: (p.get("created_at") or "", p.get("id") or ""), reverse=True)
        return out

    def delete_project(self, project_id):
        with self.lock:
            for path in (self._project_path(project_id), self._events_path(project_id)):
                try:
                    os.unlink(path)
                except OSError:
                    pass
        return True

    def update_project(self, project_id, **fields):
        """改几个字段（引擎在后台线程里用）。"""
        with self.lock:
            project = self.load_project(project_id)
            if project is None:
                return None
            project.update(fields)
            return self.save_project(project)

    # ---- 事件 -----------------------------------------------------------
    def append_event(self, project_id, event_type, payload=None):
        """记一件事。

        事件是给人和 UI 看的流水：谁做了什么、花了多少、为什么停了。
        它只追加，不改——改了就不是流水了。
        """
        event = {
            "id": new_id("ev"),
            "type": event_type,
            "at": now_iso(),
            "payload": payload if isinstance(payload, dict) else {},
        }
        with self.lock:
            try:
                with open(self._events_path(project_id), "a", encoding="utf-8") as f:
                    f.write(json.dumps(event, ensure_ascii=False) + "\n")
            except OSError:
                pass
        return event

    def events(self, project_id, since=""):
        """一个项目的事件流（新的在后）。`since` 是事件 id，跳过它之前的。"""
        out = []
        try:
            with open(self._events_path(project_id), encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        event = json.loads(line)
                    except ValueError:
                        continue
                    if since and str(event.get("id") or "") <= str(since):
                        continue
                    out.append(event)
        except OSError:
            pass
        return out
