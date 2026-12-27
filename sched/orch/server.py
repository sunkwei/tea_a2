#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""编排服务的 HTTP 层：接口 + 那一页网页。

这一层是薄的：它只做三件事——

  1. 把浏览器的话翻译成引擎的话（反过来说也翻译回来）；
  2. 从 agent（机制层）读出「有哪些提供商、哪些模型」，给网页的选单用；
  3. 把同一个页面发出去（单页界面，没有第二份）。

接口的形状跟队列那边一样：一个信封
``{code, message, request_id, data}``。code 为 0 是成功。

启动：

    python3 sched/orch/server.py                  # 8291
    python3 sched/orch/server.py --port 8291 --agent http://127.0.0.1:8383

标准库 only。
"""

import argparse
import json
import os
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from a2_ext_py import ApiError, Client  # noqa: E402

from . import store as st  # noqa: E402
from .engine import Engine, OrchestratorError  # noqa: E402

try:
    # Python 3.7+
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True

DEFAULT_AGENT = os.environ.get("TEA_AGENT_URL", "http://127.0.0.1:8383")
DEFAULT_PORT = int(os.environ.get("TEA_ORCH_PORT", "8291"))
DEFAULT_HOST = os.environ.get("TEA_ORCH_HOST", "127.0.0.1")
DEFAULT_DATA_DIR = os.path.expanduser(os.environ.get(
    "TEA_ORCH_DATA", os.path.join("~", ".tea_agent", "orch")))

CODE_OK = 0
CODE_BAD_REQUEST = 40001
CODE_NOT_FOUND = 40401
CODE_CONFLICT = 40901
CODE_INTERNAL = 50001

ERROR_CODES = {
    "bad_request": CODE_BAD_REQUEST,
    "not_found": CODE_NOT_FOUND,
    "conflict": CODE_CONFLICT,
    "internal": CODE_INTERNAL,
}

UI_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ui.html")


def log(message):
    print("[orch] %s" % message, flush=True)


class GroupError(Exception):
    """工作组的配置有问题。"""


def normalize_group(body, existing=None):
    """把浏览器发来的工作组配置收拾干净。

    该有的字段一个都不能少：负责人必须有供应商和模型，成员同理。
    「模型」这一层是这一层的核心——工作组就是一组模型的角色安排，
    没有模型的工作组什么也干不了。
    """
    body = body if isinstance(body, dict) else {}
    name = str(body.get("name") or "").strip()
    if not name:
        raise GroupError("工作组得有个名字")

    lead = body.get("lead") or {}
    if not isinstance(lead, dict):
        raise GroupError("负责人得是一个对象")
    lead_provider = str(lead.get("provider") or "").strip()
    lead_model = str(lead.get("model") or "").strip()
    if not lead_provider or not lead_model:
        raise GroupError("负责人得指明供应商和模型")

    raw_members = body.get("members") or []
    if not isinstance(raw_members, (list, tuple)):
        raise GroupError("成员得是一个列表")
    members = []
    seen = set()
    for index, one in enumerate(raw_members, 1):
        if not isinstance(one, dict):
            raise GroupError("第 %d 个成员不是一个对象" % index)
        provider = str(one.get("provider") or "").strip()
        model = str(one.get("model") or "").strip()
        if not provider or not model:
            raise GroupError("第 %d 个成员得指明供应商和模型" % index)
        member_id = str(one.get("id") or "").strip()
        if not member_id:
            member_id = "m%d" % index
        if member_id in seen:
            raise GroupError("两个成员用了同一个 id：%s" % member_id)
        seen.add(member_id)
        members.append({
            "id": member_id,
            "name": str(one.get("name") or member_id).strip(),
            "provider": provider,
            "model": model,
        })

    group = {
        "name": name,
        "description": str(body.get("description") or "").strip(),
        "lead": {"provider": lead_provider, "model": lead_model},
        "members": members,
        "workspace": str(body.get("workspace") or "").strip(),
    }
    if existing:
        group["id"] = existing.get("id")
        group["created_at"] = existing.get("created_at")
    return group


class App(object):
    """服务本体：记录、引擎、agent 客户端。"""

    def __init__(self, args):
        self.args = args
        self.store = st.Store(args.data_dir)
        self.agent = Client(args.agent, timeout=60)
        self.engine = Engine(self.store, self.agent, args)
        self.page = None
        self.lock = threading.RLock()

    def page_html(self):
        """那一页网页（静态文件，在脚本旁边）。读一次就够。"""
        if self.page is None:
            try:
                with open(UI_FILE, encoding="utf-8") as f:
                    self.page = f.read()
            except OSError:
                self.page = ""
        return self.page

    # ---- 提供商与模型（从 agent 读） ------------------------------------
    def providers(self):
        """agent 知道哪些提供商、哪些模型。

        这一段是「从 tea_a2 读取有哪些提供商，哪些模型」那条要求：
        网页上的选单就是从这里来的，agent 换了模型，这里立刻跟着变。
        """
        try:
            body = self.agent.providers()
        except ApiError as exc:
            return {"providers": [], "agent_ok": False, "error": str(exc)}
        body = body if isinstance(body, dict) else {}
        out = []
        for one in body.get("providers") or []:
            if not isinstance(one, dict):
                continue
            info = one.get("model_info") or {}
            models = []
            for model in one.get("models") or []:
                if not isinstance(model, dict):
                    model = {"id": str(model)}
                detail = info.get(model.get("id")) or {}
                models.append({
                    "id": model.get("id") or "",
                    "max_context_tokens": detail.get("max_context_tokens") or 0,
                    "supports_tools": detail.get("supports_tools", True),
                })
            out.append({
                "name": one.get("name") or "",
                "default_model": one.get("default_model") or "",
                "models": models,
                "has_key": bool(one.get("has_key")),
                "supports_usage": bool(one.get("supports_usage")),
            })
        return {"providers": out, "agent_ok": True,
                "active": body.get("active") or {}}

    def provider_models(self, provider):
        """问某个供应商现在有什么模型（真的去问一遍那个供应商）。"""
        try:
            body = self.agent.provider_models(provider)
        except ApiError as exc:
            raise OrchestratorError("问不了 %s 的模型：%s" % (provider, exc))
        body = body if isinstance(body, dict) else {}
        return {
            "provider": body.get("provider") or provider,
            "models": [{"id": one.get("id") or "",
                        "max_context_tokens": one.get("max_context_tokens") or 0}
                       for one in (body.get("models") or [])
                       if isinstance(one, dict)],
            "current": [{"id": one.get("id") or ""}
                        for one in (body.get("current") or [])
                        if isinstance(one, dict)],
        }

    # ---- 工作组 ---------------------------------------------------------
    def list_groups(self):
        return self.store.list_groups()

    def save_group(self, body, group_id=""):
        existing = self.store.load_group(group_id) if group_id else None
        group = normalize_group(body, existing)
        if not existing:
            group["id"] = st.new_id("wg")
        return self.store.save_group(group)

    # ---- 工作区 -----------------------------------------------------------
    def list_workspaces(self):
        """agent 那边的工作区（可以复用的那些）。

        这是 agent 的索引，不是我们的：我们只是转一下，好让页面上能
        让人挑一个已有的工作区来干活。
        """
        try:
            rows = self.agent.workspaces()
        except ApiError as exc:
            return {"workspaces": [], "agent_ok": False, "error": str(exc)}
        out = []
        for one in rows or []:
            if not isinstance(one, dict):
                continue
            out.append({"id": one.get("id") or "",
                        "name": one.get("name") or "",
                        "path": one.get("path") or "",
                        "last_used_at": one.get("last_used_at") or 0})
        return {"workspaces": out, "agent_ok": True}

    def create_workspace(self, body):
        """在 agent 那边新建一个工作区。

        目录不存在就建（agent 的 `create: true`）。路径得是完整路径——
        `~` 和 `$HOME` 由 agent 自己展开（那是它能干活的那个家目录）。
        """
        body = body if isinstance(body, dict) else {}
        path = str(body.get("path") or "").strip()
        if not path:
            raise OrchestratorError("新工作区得给一个路径")
        name = str(body.get("name") or "").strip()
        try:
            entry = self.agent.register_workspace(path, name, create=True)
        except ApiError as exc:
            raise OrchestratorError("工作区建不了：%s" % exc)
        entry = entry if isinstance(entry, dict) else {}
        return {"id": entry.get("id") or "", "name": entry.get("name") or name,
                "path": entry.get("path") or path,
                "warning": entry.get("warning") or ""}

    def _resolve_workspace(self, body, group):
        """这个项目用哪个工作区。

        顺序：**项目指定的 > 组里写的**。指定有两种：

        - `workspace_id`：复用 agent 那边已有的工作区；
        - `workspace_path`：新建一个（目录不存在就建）。

        两种都不给就用组里写的；组里也没写就报错——创建任务的时候
        就得先说清楚活儿在哪儿干。
        """
        body = body if isinstance(body, dict) else {}
        wanted = str(body.get("workspace_id") or "").strip()
        if wanted:
            for one in self.list_workspaces().get("workspaces") or []:
                if one.get("id") == wanted or one.get("name") == wanted:
                    return {"workspace_id": one.get("id") or "",
                            "workspace_name": one.get("name") or "",
                            "workspace_path": one.get("path") or ""}
            raise OrchestratorError("agent 那边没有这个工作区：%s" % wanted)
        path = str(body.get("workspace_path") or "").strip()
        if path:
            made = self.create_workspace({"path": path,
                                          "name": body.get("workspace_name")})
            return {"workspace_id": made.get("id") or "",
                    "workspace_name": made.get("name") or "",
                    "workspace_path": made.get("path") or path}
        wanted = str((group or {}).get("workspace") or "").strip()
        if wanted:
            for one in self.list_workspaces().get("workspaces") or []:
                if one.get("id") == wanted or one.get("name") == wanted:
                    return {"workspace_id": one.get("id") or "",
                            "workspace_name": one.get("name") or "",
                            "workspace_path": one.get("path") or ""}
            raise OrchestratorError("这个工作组写的工作区 agent 那边没有：%s" % wanted)
        raise OrchestratorError("得先指定一个工作区：复用已有的，或者新建一个")

    def delete_group(self, group_id):
        # 有项目在用这个组，就不让删：删了，那些项目的负责人就没了。
        for project in self.store.list_projects():
            if project.get("group_id") == group_id:
                raise OrchestratorError("这个工作组还有项目在用，删不了")
        return self.store.delete_group(group_id)

    # ---- 项目 -----------------------------------------------------------
    def list_projects(self):
        return self.store.list_projects()

    def create_project(self, body):
        body = body if isinstance(body, dict) else {}
        group_id = str(body.get("group_id") or "").strip()
        if not group_id:
            raise OrchestratorError("得先选一个工作组")
        group = self.store.load_group(group_id)
        if group is None:
            raise OrchestratorError("没有这个工作组：%s" % group_id)
        title = str(body.get("title") or "").strip()
        if not title:
            raise OrchestratorError("任务得有个标题")
        brief = str(body.get("brief") or "").strip()
        if not brief:
            raise OrchestratorError("任务得说清楚要做什么")
        # 活儿在哪儿干：先定下来。复用已有的，或者新建一个。
        where = self._resolve_workspace(body, group)
        project = {
            "id": st.new_id("pr"),
            "group_id": group_id,
            "group_name": group.get("name") or "",
            "title": title,
            "workspace_id": where["workspace_id"],
            "workspace_name": where["workspace_name"],
            "workspace_path": where["workspace_path"],
            "status": st.DRAFT,
            "conversation": [],
            "spec": "",
            "spec_confirmed": False,
            "spec_usage": 0,
            "run_usage": 0,
            "budget": {"max_tokens": 0, "deadline": ""},
            "deadline_at": 0,
            "subtasks": [],
            "results": [],
            "round": 0,
            "final": "",
            "error": "",
            "stop_reason": "",
            "events": [],
        }
        self.store.save_project(project)
        self.store.append_event(project["id"], "created",
                                {"title": title, "group": group.get("name"),
                                 "workspace": where["workspace_name"]
                                 or where["workspace_path"]})
        # 第一句话直接进对话：委托人已经把需求说出来了。
        self.engine.talk(project["id"], brief)
        return self.store.load_project(project["id"])

    def project_view(self, project):
        """项目给界面看的形状（记录原样，再补几个算好的字段）。"""
        view = dict(project)
        view["group_name"] = project.get("group_name") or ""
        budget = project.get("budget") or {}
        max_tokens = int(budget.get("max_tokens") or 0)
        run_usage = int(project.get("run_usage") or 0)
        view["tokens_left"] = (max(0, max_tokens - run_usage) if max_tokens else None)
        view["tokens_pct"] = (int(run_usage * 100 / max_tokens) if max_tokens else None)
        deadline_at = float(project.get("deadline_at") or 0)
        view["deadline_left_s"] = (int(deadline_at - time.time())
                                   if deadline_at else None)
        return view

    def confirm_result(self, project_id, body):
        """人确认结果。

        这是最后一道闸：负责人交的活儿，人看过才算数。确认之后项目
        才算 done；不确认就还能打回去让工作组再干一轮。
        """
        project = self.engine.project(project_id)
        if project.get("status") != st.REVIEWING:
            raise OrchestratorError("这个项目还没到可以确认结果的时候")
        body = body if isinstance(body, dict) else {}
        accept = bool(body.get("accept"))
        note = str(body.get("note") or "").strip()
        if accept:
            project["status"] = st.DONE
            project["finished_at"] = st.now_iso()
            self.store.save_project(project)
            self.store.append_event(project_id, "result_accepted",
                                    {"note": note})
            return project
        # 打回：把意见记下来，重新开一轮（需求还在，预算还在）。
        project["status"] = st.CONFIRMED
        project["final"] = ""
        project["results"] = []
        project["round"] = 0
        project["error"] = ""
        project["stop_reason"] = ""
        project["rework_note"] = note
        self.store.save_project(project)
        self.store.append_event(project_id, "result_rejected", {"note": note})
        return project


class Handler(BaseHTTPRequestHandler):
    """HTTP 接口 + 那一页网页。"""

    server_version = "orch/0.1"

    def log_message(self, *args):
        pass

    @property
    def app(self):
        return self.server.app

    def _request_id(self):
        return "req_%s" % os.urandom(6).hex()

    def _json(self, status, payload):
        body = {"code": CODE_OK, "message": "ok", "request_id": self._request_id(),
                "data": payload}
        raw = json.dumps(body, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        self.wfile.write(raw)

    def _error(self, status, code, message):
        numeric = ERROR_CODES.get(code, CODE_INTERNAL)
        body = {"code": numeric, "message": message,
                "request_id": self._request_id(),
                "data": {"error": {"code": code, "message": message}}}
        raw = json.dumps(body, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        self.wfile.write(raw)

    def _body(self):
        length = int(self.headers.get("Content-Length", "0") or 0)
        raw = self.rfile.read(length) if length else b""
        if not raw:
            return {}
        try:
            return json.loads(raw)
        except ValueError:
            return None

    def _page(self):
        html = self.app.page_html()
        if not html:
            return self._error(404, "not_found",
                               "网页文件（ui.html）不在脚本旁边")
        raw = html.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    # ---- 路由 -----------------------------------------------------------
    def do_GET(self):  # noqa: N802
        path = urllib.parse.urlparse(self.path).path
        if path in ("/", "/ui", "/index.html"):
            return self._page()
        if path == "/api/health":
            return self._json(200, {"ok": True, "version": "0.1.0"})
        if path == "/api/providers":
            return self._json(200, self.app.providers())
        if path.startswith("/api/providers/"):
            rest = path[len("/api/providers/"):]
            if rest.endswith("/models"):
                provider = rest[:-len("/models")]
                try:
                    return self._json(200, self.app.provider_models(
                        urllib.parse.unquote(provider)))
                except OrchestratorError as exc:
                    return self._error(400, "bad_request", str(exc))
            return self._error(404, "not_found", "没有这个接口")
        if path == "/api/workspaces":
            return self._json(200, self.app.list_workspaces())
        if path == "/api/groups":
            return self._json(200, {"groups": self.app.list_groups()})
        if path.startswith("/api/groups/"):
            group_id = path[len("/api/groups/"):]
            group = self.app.store.load_group(group_id)
            if group is None:
                return self._error(404, "not_found", "没有这个工作组")
            return self._json(200, group)
        if path == "/api/projects":
            projects = [self.app.project_view(p)
                        for p in self.app.list_projects()]
            return self._json(200, {"projects": projects})
        if path.startswith("/api/projects/"):
            rest = path[len("/api/projects/"):]
            if "/" in rest:
                project_id, action = rest.split("/", 1)
                if action == "events":
                    project = self.app.store.load_project(project_id)
                    if project is None:
                        return self._error(404, "not_found", "没有这个项目")
                    return self._json(200, {"events": project.get("events") or []})
                return self._error(404, "not_found", "没有这个动作")
            project = self.app.store.load_project(rest)
            if project is None:
                return self._error(404, "not_found", "没有这个项目")
            return self._json(200, self.app.project_view(project))
        return self._error(404, "not_found", "没有这个接口：%s" % path)

    def do_POST(self):  # noqa: N802
        path = urllib.parse.urlparse(self.path).path
        body = self._body()
        if body is None:
            return self._error(400, "bad_request", "请求体不是 JSON")
        try:
            return self._post(path, body)
        except (GroupError, OrchestratorError) as exc:
            return self._error(400, "bad_request", str(exc))
        except st.StoreError as exc:
            return self._error(500, "internal", str(exc))
        except Exception as exc:  # noqa: BLE001
            log("接口 %s 出错：%s" % (path, exc))
            return self._error(500, "internal", str(exc))

    def _post(self, path, body):
        app = self.app
        if path == "/api/groups":
            group = app.save_group(body)
            return self._json(200, group)
        if path.startswith("/api/groups/"):
            group_id = path[len("/api/groups/"):]
            group = app.save_group(body, group_id)
            return self._json(200, group)
        if path == "/api/workspaces":
            try:
                made = app.create_workspace(body)
            except OrchestratorError as exc:
                return self._error(400, "bad_request", str(exc))
            return self._json(200, made)
        if path == "/api/projects":
            project = app.create_project(body)
            return self._json(200, app.project_view(project))
        if path.startswith("/api/projects/"):
            rest = path[len("/api/projects/"):]
            if "/" not in rest:
                return self._error(404, "not_found", "没有这个动作")
            project_id, action = rest.split("/", 1)
            engine = app.engine
            if action == "message":
                text = str(body.get("text") or "").strip()
                if not text:
                    raise OrchestratorError("说点什么吧")
                answer = engine.talk(project_id, text)
                return self._json(200, answer)
            if action == "confirm-spec":
                project = engine.confirm_spec(project_id, body.get("spec"))
                return self._json(200, app.project_view(project))
            if action == "budget":
                project = engine.set_budget(project_id, body.get("max_tokens"),
                                            body.get("deadline"))
                return self._json(200, app.project_view(project))
            if action == "start":
                project = engine.start(project_id)
                return self._json(200, app.project_view(project))
            if action == "stop":
                engine.stop(project_id)
                return self._json(200, {"ok": True})
            if action == "confirm-result":
                project = app.confirm_result(project_id, body)
                return self._json(200, app.project_view(project))
            return self._error(404, "not_found", "没有这个动作")
        return self._error(404, "not_found", "没有这个接口：%s" % path)

    def do_DELETE(self):  # noqa: N802
        path = urllib.parse.urlparse(self.path).path
        try:
            if path.startswith("/api/groups/"):
                self.app.delete_group(path[len("/api/groups/"):])
                return self._json(200, {"ok": True})
            if path.startswith("/api/projects/"):
                self.app.store.delete_project(path[len("/api/projects/"):])
                return self._json(200, {"ok": True})
        except (GroupError, OrchestratorError) as exc:
            return self._error(400, "bad_request", str(exc))
        return self._error(404, "not_found", "没有这个接口")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="任务编排服务：工作组、负责人、成员、需求与进度。")
    parser.add_argument("--agent", default=DEFAULT_AGENT,
                        help="agent 的 HTTP API（默认 %s）" % DEFAULT_AGENT)
    parser.add_argument("--host", default=DEFAULT_HOST, help="监听地址")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT,
                        help="监听端口（默认 %d）" % DEFAULT_PORT)
    parser.add_argument("--data-dir", default=DEFAULT_DATA_DIR,
                        help="记录放在哪（默认 %s）" % DEFAULT_DATA_DIR)
    args = parser.parse_args(argv)

    app = App(args)
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.app = app
    server.daemon_threads = True
    log("编排服务：http://%s:%d  （记录在 %s）"
        % (args.host, args.port, app.store.root))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        log("停了")
    return 0


if __name__ == "__main__":
    sys.exit(main())
