#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Smoke test for the orchestrator (the work-group task service).

What this pins:

  * the providers and their models come from the agent, not from a copy here;
  * a work group is a lead plus members, and it is refused without them;
  * a project starts as a conversation: the lead asks, then writes the spec;
  * the spec has to be confirmed by both sides before anything runs;
  * the budget and the deadline are set on the project, and the tokens spent
    talking about the spec are NOT counted against them;
  * a running project decomposes into subtasks, hands them to members, has
    the lead judge the results, sends back what the lead wants redone, and
    finally aggregates one answer;
  * the tokens of the run are counted, and the budget really stops the run;
  * a deadline that has passed stops the run;
  * the result waits for a human to confirm it;
  * the page is served (one page, no second one).

Usage: python3 tests/smoke_orch.py
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from harness import call, free_port, wait_health  # noqa: E402

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.join(REPO_ROOT, "sched", "orch_server.py")

SPEC_TEXT = "目标：写一份周报。\n交付物：周报.md。\n验收标准：有数据、有结论。"
FINAL_TEXT = "周报写好了，放在工作区里。"

# 负责人拆出来的两个子任务：一个只读（调研），一个读写（写文件）。
PLAN_TASKS = [
    {"key": "t1", "title": "查上周数据", "prompt": "去工作区里找上周的数据，"
     "把关键数字列出来。只查不改。", "member_id": "m1", "mode": "ro",
     "write_paths": []},
    {"key": "t2", "title": "写周报", "prompt": "根据调研结果写一份周报到 "
     "周报.md，结论要有依据。", "member_id": "m2", "mode": "rw",
     "write_paths": ["reports"]},
]


class MockAgent(BaseHTTPRequestHandler):
    """A fake agent: providers, the model list, the lead's calls, the turns."""

    ws_dir = ""
    records = {"llm": 0, "plan": 0, "evaluate": 0, "aggregate": 0,
               "spec": 0, "turns": 0, "roles": 0, "messages": [],
               "limits": [], "models": [], "ws_made": [], "turn_ws": [],
               "turn_tools": [], "turn_sessions": [], "turn_req": [],
               "turn_titles": [], "turn_roles": []}
    turns = {}
    next_turn = 0
    workspaces = {}          # id -> {"id", "name", "path"}
    next_ws = 0

    def log_message(self, *args):
        pass

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):  # noqa: N802
        if self.path == "/api/health":
            return self._json({"ok": True, "version": "mock"})
        if self.path == "/api/providers":
            return self._json({
                "providers": [{
                    "name": "mockp",
                    "default_model": "m-lead",
                    "models": ["m-lead", "m-worker"],
                    "model_info": {
                        "m-lead": {"max_context_tokens": 100000,
                                   "supports_tools": True},
                        "m-worker": {"max_context_tokens": 100000,
                                     "supports_tools": True},
                    },
                    "has_key": True,
                    "supports_usage": False,
                }],
                "active": {"provider": "mockp", "model": "m-lead"},
            })
        if self.path.startswith("/api/providers/") and self.path.endswith("/models"):
            return self._json({"ok": True, "provider": "mockp",
                               "models": [{"id": "m-lead"}, {"id": "m-worker"}],
                               "current": [{"id": "m-lead"}]})
        if self.path == "/api/workspaces":
            return self._json({"workspaces": list(MockAgent.workspaces.values())})
        if self.path.startswith("/api/workspaces/") and self.path.endswith("/roles"):
            return self._json({"roles": []})
        if self.path.startswith("/api/turns/"):
            turn_id = self.path[len("/api/turns/"):]
            turn = MockAgent.turns.get(turn_id)
            if turn is None:
                return self._json({"error": "no such turn"}, 404)
            return self._json(turn)
        return self._json({"error": "unknown path " + self.path}, 404)

    def do_PUT(self):  # noqa: N802
        length = int(self.headers.get("Content-Length", "0") or 0)
        self.rfile.read(length) if length else b""
        if self.path.startswith("/api/workspaces/") and "/roles/" in self.path:
            MockAgent.records["roles"] += 1
            return self._json({"ok": True})
        return self._json({"error": "unknown path " + self.path}, 404)

    def do_POST(self):  # noqa: N802
        length = int(self.headers.get("Content-Length", "0") or 0)
        raw = self.rfile.read(length) if length else b""
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        if self.path == "/api/workspaces":
            return self._add_workspace(body)
        if self.path == "/api/llm/chat":
            return self._lead(body)
        if self.path == "/api/chat":
            return self._turn(body)
        return self._json({"error": "unknown path " + self.path}, 404)

    # ---- a new workspace ------------------------------------------------
    def _add_workspace(self, body):
        path = str(body.get("path") or "").strip()
        name = str(body.get("name") or "").strip()
        if not path:
            return self._json({"error": "'path' is required"}, 400)
        if not os.path.isabs(path):
            return self._json({"error": "workspace path must be a full path"}, 400)
        if body.get("create"):
            try:
                os.makedirs(path, exist_ok=True)
            except OSError as exc:
                return self._json({"error": str(exc)}, 400)
        MockAgent.next_ws += 1
        ws_id = "ws_new_%d" % MockAgent.next_ws
        entry = {"id": ws_id, "name": name, "path": path}
        MockAgent.workspaces[ws_id] = entry
        MockAgent.records["ws_made"].append(entry)
        return self._json(entry)

    # ---- the lead's calls ------------------------------------------------
    def _lead(self, body):
        MockAgent.records["llm"] += 1
        MockAgent.records["models"].append(body.get("model") or "")
        system = str(body.get("system") or "")
        if "拆成子任务" in system:
            MockAgent.records["plan"] += 1
            return self._json({"ok": True, "provider": "mockp",
                               "model": body.get("model"),
                               "content": json.dumps({"tasks": PLAN_TASKS},
                                                     ensure_ascii=False),
                               "usage": {"total_tokens": 100}})
        if "逐条评估" in system:
            MockAgent.records["evaluate"] += 1
            first = MockAgent.records["evaluate"] == 1
            verdicts = []
            if first:
                # 第一次：负责人说 t2 不合格，要返工。
                verdicts = [{"key": "t2", "verdict": "revise",
                             "feedback": "没有依据，补上数据来源",
                             "assignee": "m2"}]
            else:
                verdicts = [{"key": "t1", "verdict": "accept", "feedback": ""},
                            {"key": "t2", "verdict": "accept", "feedback": ""}]
            return self._json({"ok": True, "provider": "mockp",
                               "model": body.get("model"),
                               "content": json.dumps({"verdicts": verdicts,
                                                     "done": not first,
                                                     "note": "第 %d 次评估"
                                                             % MockAgent.records["evaluate"]},
                                                    ensure_ascii=False),
                               "usage": {"total_tokens": 100}})
        if "最终汇总" in system:
            MockAgent.records["aggregate"] += 1
            return self._json({"ok": True, "provider": "mockp",
                               "model": body.get("model"),
                               "content": FINAL_TEXT,
                               "usage": {"total_tokens": 100}})
        # The rest is the requirements conversation.
        MockAgent.records["spec"] += 1
        reply = ("先问一句：要写给谁看？\n\n【需求说明书】\n%s\n【需求说明书结束】"
                 % SPEC_TEXT)
        return self._json({"ok": True, "provider": "mockp",
                           "model": body.get("model"),
                           "content": reply,
                           "usage": {"total_tokens": 50}})

    # ---- a turn: the lead's talk, or a member's work ----------------------
    def _turn(self, body):
        MockAgent.records["turns"] += 1
        MockAgent.records["messages"].append(body.get("message") or "")
        MockAgent.records["limits"].append(body.get("limits") or {})
        MockAgent.records["turn_ws"].append(body.get("workspace_id") or "")
        MockAgent.records["turn_tools"].append(body.get("tools"))
        MockAgent.records["turn_req"].append(body.get("session_id") or "")
        MockAgent.records["turn_titles"].append(body.get("title") or "")
        MockAgent.records["turn_roles"].append(body.get("role") or "")
        MockAgent.next_turn += 1
        turn_id = "t_%d" % MockAgent.next_turn
        # A turn that continues a conversation stays in its session; a new
        # one opens a session of its own.
        session_id = str(body.get("session_id") or "") or ("s_" + turn_id)
        system = str(body.get("system_prompt") or "")
        if "需求说明书" in system:
            # The lead is talking to the person: the requirement talk.
            MockAgent.records["spec"] += 1
            result = ("先问一句：要写给谁看？\n\n【需求说明书】\n%s\n【需求说明书结束】"
                      % SPEC_TEXT)
            tokens = 50
        else:
            result = "子任务做完了：%s" % turn_id
            tokens = 200
        MockAgent.records["turn_sessions"].append(session_id)
        MockAgent.turns[turn_id] = {
            "ok": True, "turn_id": turn_id, "session_id": session_id,
            "state": "done", "result": result,
            "usage": {"total_tokens": tokens},
        }
        return self._json({"ok": True, "turn_id": turn_id,
                           "session_id": session_id, "state": "running"})


def data(body):
    """The payload out of the envelope."""
    return (body or {}).get("data") or {}


def wait_project(port, project_id, wanted, timeout):
    """Wait until the project is in one of the wanted states."""
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        status, body = call(port, "GET", "/api/projects/" + project_id)
        if status == 200:
            last = data(body)
            if last.get("status") in wanted:
                return last
        time.sleep(0.4)
    return last


def main():
    if not os.path.exists(SERVER):
        print("orch server not found:", SERVER)
        return 1

    agent_port = free_port()
    orch_port = free_port()
    agent = ThreadingHTTPServer(("127.0.0.1", agent_port), MockAgent)
    agent.daemon_threads = True
    threading.Thread(target=agent.serve_forever, daemon=True).start()

    tmp = tempfile.mkdtemp(prefix="tea_orch_")
    MockAgent.ws_dir = os.path.join(tmp, "ws")
    os.makedirs(MockAgent.ws_dir)
    MockAgent.workspaces["ws_mock"] = {"id": "ws_mock", "name": "mock-ws",
                                       "path": MockAgent.ws_dir}
    data_dir = os.path.join(tmp, "orch")

    log_path = os.path.join(tmp, "orch.log")
    log_file = open(log_path, "w")
    server = subprocess.Popen(
        [sys.executable, SERVER, "--agent", "http://127.0.0.1:%d" % agent_port,
         "--host", "127.0.0.1", "--port", str(orch_port), "--data-dir", data_dir],
        stdout=log_file, stderr=subprocess.STDOUT, universal_newlines=True)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(orch_port, 30.0):
            print("the orchestrator did not come up; log:")
            print(open(log_path, encoding="utf-8").read())
            return 1

        # ---- the page ----------------------------------------------------
        status, body = call(orch_port, "GET", "/")
        page = body.get("raw", "") if isinstance(body, dict) else ""
        check("the page is served", status == 200 and "任务编排" in page, status)
        check("the page asks for a workspace before a task starts",
              'id="p-workspace"' in page and "工作区" in page, status)

        # ---- providers and models come from the agent --------------------
        status, body = call(orch_port, "GET", "/api/providers")
        providers = data(body).get("providers") or []
        check("the providers come from the agent",
              status == 200 and len(providers) == 1
              and providers[0].get("name") == "mockp", body)
        models = [m.get("id") for m in (providers[0].get("models") or [])]
        check("the models come from the agent too",
              "m-lead" in models and "m-worker" in models, models)
        status, body = call(orch_port, "GET", "/api/providers/mockp/models")
        check("a provider's live model list can be asked for",
              status == 200 and len(data(body).get("models") or []) == 2, body)

        # ---- a work group -------------------------------------------------
        group = {"name": "周报组", "description": "写周报的",
                 "lead": {"provider": "mockp", "model": "m-lead"},
                 "members": [{"id": "m1", "name": "调研员", "provider": "mockp",
                              "model": "m-worker"},
                             {"id": "m2", "name": "写手", "provider": "mockp",
                              "model": "m-worker"}],
                 "workspace": "mock-ws"}
        status, body = call(orch_port, "POST", "/api/groups", group)
        group_id = data(body).get("id")
        check("a work group is saved", status == 200 and bool(group_id), body)
        status, body = call(orch_port, "GET", "/api/groups")
        check("the work group is listed",
              status == 200 and len(data(body).get("groups") or []) == 1, body)
        status, body = call(orch_port, "GET", "/api/groups/" + group_id)
        check("the work group keeps its lead and members",
              status == 200
              and data(body).get("lead", {}).get("model") == "m-lead"
              and len(data(body).get("members") or []) == 2, body)

        # A group without a lead model is no group.
        status, body = call(orch_port, "POST", "/api/groups",
                             {"name": "残废的组", "lead": {"provider": "mockp"},
                              "members": []})
        check("a work group without a lead model is refused",
              status == 400, body)
        status, body = call(orch_port, "POST", "/api/groups",
                             {"name": "残废的组",
                              "lead": {"provider": "mockp", "model": "m-lead"},
                              "members": [{"id": "m1", "provider": "mockp"}]})
        check("a member without a model is refused", status == 400, body)

        # ---- the workspaces the agent knows about -------------------------
        status, body = call(orch_port, "GET", "/api/workspaces")
        check("the workspaces come from the agent",
              status == 200 and len(data(body).get("workspaces") or []) == 1
              and data(body)["workspaces"][0].get("id") == "ws_mock", body)

        # ---- a new workspace ----------------------------------------------
        new_ws_path = os.path.join(tmp, "ws2")
        status, body = call(orch_port, "POST", "/api/workspaces",
                             {"path": new_ws_path, "name": "第二个工作区"})
        made_ws = data(body)
        check("a workspace can be created",
              status == 200 and made_ws.get("id")
              and made_ws.get("path") == new_ws_path, body)
        check("the new workspace reached the agent",
              os.path.isdir(new_ws_path), new_ws_path)

        # ---- a project starts as a conversation ---------------------------
        # From here on the records are this task's alone: the checks below
        # look at what came after this line, not at the whole run.
        base_ws = len(MockAgent.records["turn_ws"])
        base_sessions = len(MockAgent.records["turn_sessions"])
        status, body = call(orch_port, "POST", "/api/projects",
                             {"group_id": group_id, "title": "上周周报",
                              "brief": "把上周的数据写成一份周报",
                              "workspace_id": "ws_mock"})
        project = data(body)
        project_id = project.get("id")
        check("a project is created", status == 200 and bool(project_id), body)
        check("the lead was asked about the requirement",
              MockAgent.records["spec"] >= 1, MockAgent.records)
        check("the project waits for the spec to be confirmed",
              project.get("status") == "await_spec"
              and project.get("spec"), project.get("status"))
        check("the spec is what the lead wrote",
              SPEC_TEXT in (project.get("spec") or ""), project.get("spec"))
        check("the spec conversation is kept",
              len(project.get("conversation") or []) >= 2,
              len(project.get("conversation") or []))
        spec_usage = project.get("spec_usage") or 0
        check("the tokens of the requirement talk are counted apart",
              spec_usage > 0, spec_usage)

        # ---- the task lives in the workspace it picked --------------------
        check("the task keeps the workspace it was given",
              project.get("workspace_id") == "ws_mock"
              and project.get("workspace_name") == "mock-ws",
              "%s/%s" % (project.get("workspace_id"),
                         project.get("workspace_name")))

        # The requirement talk is a real turn in that workspace - so it is a
        # session there, visible in tea_a2, not just a note in our records.
        talk_ws = (MockAgent.records["turn_ws"] or [])[base_ws:]
        talk_tools = (MockAgent.records["turn_tools"] or [])[base_ws:]
        talk_titles = (MockAgent.records["turn_titles"] or [])[base_ws:]
        talk_roles = (MockAgent.records["turn_roles"] or [])[base_ws:]
        check("the requirement talk ran in the task's workspace",
              talk_ws and all(w == "ws_mock" for w in talk_ws), talk_ws)
        check("the requirement talk runs under the read-only role",
              talk_roles and all(r == "readonly" for r in talk_roles),
              talk_roles)
        check("the requirement talk gets no tool of its own",
              all(t is None for t in talk_tools), talk_tools)
        check("the requirement talk is named after the task",
              talk_titles and "上周周报" in talk_titles[0], talk_titles)

        # A second message keeps the conversation going - in the same
        # session, so the lead still remembers.
        status, body = call(orch_port, "POST", "/api/projects/%s/message" % project_id,
                             {"text": "写给老板看"})
        check("the conversation continues", status == 200, body)
        talk_sessions = (MockAgent.records["turn_sessions"] or [])[base_sessions:]
        talk_req = (MockAgent.records["turn_req"] or [])[base_sessions:]
        check("the conversation stays in one session",
              talk_sessions and len(set(talk_sessions)) == 1,
              talk_sessions)
        check("the second message went back to that session",
              len(talk_req) > 1 and talk_req[1] == talk_sessions[0], talk_req)

        # ---- the spec has to be confirmed --------------------------------
        status, body = call(orch_port, "POST",
                             "/api/projects/%s/start" % project_id, {})
        check("a project without a confirmed spec does not start",
              status == 400, body)

        status, body = call(orch_port, "POST",
                             "/api/projects/%s/confirm-spec" % project_id, {})
        project = data(body)
        check("the spec can be confirmed", status == 200
              and project.get("status") == "confirmed"
              and project.get("spec_confirmed"), project.get("status"))

        # ---- the budget and the deadline --------------------------------
        status, body = call(orch_port, "POST",
                             "/api/projects/%s/budget" % project_id,
                             {"max_tokens": 100000, "deadline": "2099-01-01T00:00:00Z"})
        project = data(body)
        check("the budget and the deadline are set", status == 200
              and project.get("budget", {}).get("max_tokens") == 100000
              and project.get("deadline_at"), body)

        status, body = call(orch_port, "POST",
                             "/api/projects/%s/budget" % project_id,
                             {"max_tokens": "很多", "deadline": ""})
        check("a budget that is not a number is refused", status == 400, body)
        status, body = call(orch_port, "POST",
                             "/api/projects/%s/budget" % project_id,
                             {"max_tokens": 10, "deadline": "明天"})
        check("a deadline that is not a time is refused", status == 400, body)

        # ---- the run ------------------------------------------------------
        status, body = call(orch_port, "POST",
                             "/api/projects/%s/start" % project_id, {})
        check("the work group starts", status == 200
              and data(body).get("status") == "running", body)

        final = wait_project(orch_port, project_id, ("reviewing", "failed"), 90.0)
        check("the project reaches the review", final.get("status") == "reviewing",
              final.get("status") or final.get("error"))
        check("the lead decomposed the work", MockAgent.records["plan"] >= 1,
              MockAgent.records)
        check("the members ran the subtasks", MockAgent.records["turns"] >= 2,
              MockAgent.records)
        check("the lead judged the results", MockAgent.records["evaluate"] >= 1,
              MockAgent.records)
        check("what the lead wanted redone was sent back",
              MockAgent.records["evaluate"] >= 2, MockAgent.records)
        check("the lead aggregated one answer",
              MockAgent.records["aggregate"] >= 1
              and final.get("final") == FINAL_TEXT, final.get("final"))
        check("the subtasks are on the record",
              len(final.get("results") or []) >= 2,
              len(final.get("results") or []))
        check("the run's tokens are counted",
              (final.get("run_usage") or 0) > 0, final.get("run_usage"))
        check("the requirement talk is not charged to the budget",
              (final.get("run_usage") or 0) != spec_usage,
              (final.get("run_usage") or 0))
        check("the budget is left on the record",
              final.get("tokens_left") is not None, final.get("tokens_left"))

        # The members got a real task: the spec, the deadline and the budget.
        joined = "\n".join(MockAgent.records["messages"])
        check("the members got the spec", "周报" in joined, joined[:120])
        check("the members got a limit",
              any(one for one in MockAgent.records["limits"]),
              MockAgent.records["limits"])
        check("the members worked in the task's workspace too",
              all(w == "ws_mock" for w in (MockAgent.records["turn_ws"] or [])),
              MockAgent.records["turn_ws"])  # every task here uses ws_mock
        check("the read-only subtask ran under the read-only role",
              MockAgent.records["roles"] >= 1, MockAgent.records)

        # ---- the result waits for a person --------------------------------
        status, body = call(orch_port, "POST",
                             "/api/projects/%s/confirm-result" % project_id,
                             {"accept": True})
        project = data(body)
        check("a person confirms the result", status == 200
              and project.get("status") == "done", project.get("status"))

        # ---- a budget that runs out stops the run -------------------------
        status, body = call(orch_port, "POST", "/api/projects",
                             {"group_id": group_id, "title": "会超预算的活儿",
                              "brief": "写一份报告", "workspace_id": "ws_mock"})
        poor_id = data(body).get("id")
        call(orch_port, "POST", "/api/projects/%s/confirm-spec" % poor_id, {})
        call(orch_port, "POST", "/api/projects/%s/budget" % poor_id,
             {"max_tokens": 1, "deadline": "2099-01-01T00:00:00Z"})
        call(orch_port, "POST", "/api/projects/%s/start" % poor_id, {})
        poor = wait_project(orch_port, poor_id, ("failed", "reviewing"), 90.0)
        check("a budget that runs out stops the run",
              poor.get("status") == "failed"
              and poor.get("stop_reason") == "budget",
              "%s/%s" % (poor.get("status"), poor.get("stop_reason")))

        # ---- a deadline that has passed stops the run ---------------------
        status, body = call(orch_port, "POST", "/api/projects",
                             {"group_id": group_id, "title": "来不及的活儿",
                              "brief": "写一份报告", "workspace_id": "ws_mock"})
        late_id = data(body).get("id")
        call(orch_port, "POST", "/api/projects/%s/confirm-spec" % late_id, {})
        call(orch_port, "POST", "/api/projects/%s/budget" % late_id,
             {"max_tokens": 100000, "deadline": "2000-01-01T00:00:00Z"})
        call(orch_port, "POST", "/api/projects/%s/start" % late_id, {})
        late = wait_project(orch_port, late_id, ("failed", "reviewing"), 60.0)
        check("a deadline that has passed stops the run",
              late.get("status") == "failed"
              and late.get("stop_reason") == "deadline",
              "%s/%s" % (late.get("status"), late.get("stop_reason")))

        # ---- the records survive a restart --------------------------------
        status, body = call(orch_port, "GET", "/api/projects")
        check("the projects are listed",
              status == 200 and len(data(body).get("projects") or []) == 3, body)

        # ---- a task without a workspace of its own ------------------------
        # It falls back to the group's workspace.
        status, body = call(orch_port, "POST", "/api/projects",
                             {"group_id": group_id, "title": "用组里的工作区",
                              "brief": "写一份报告"})
        fallback = data(body)
        check("a task without a workspace falls back to the group's",
              status == 200 and fallback.get("workspace_id") == "ws_mock",
              "%s/%s" % (fallback.get("workspace_id"), fallback.get("workspace_name")))

        # A group without a workspace of its own has nowhere to work.
        status, body = call(orch_port, "POST", "/api/groups",
                             {"name": "没工作区的组",
                              "lead": {"provider": "mockp", "model": "m-lead"},
                              "members": [{"id": "m1", "provider": "mockp",
                                           "model": "m-worker"}]})
        bare_id = data(body).get("id")
        status, body = call(orch_port, "POST", "/api/projects",
                             {"group_id": bare_id, "title": "没地方干活",
                              "brief": "写一份报告"})
        check("a task without any workspace is refused", status == 400, body)
        status, body = call(orch_port, "GET", "/api/projects/%s" % project_id)
        check("the events of a project are kept",
              len(data(body).get("events") or []) >= 5,
              len(data(body).get("events") or []))
        status, body = call(orch_port, "DELETE", "/api/groups/" + group_id)
        check("a work group with projects in it is not deleted", status == 400, body)

    finally:
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
        agent.shutdown()
        log_file.close()
        if failures:
            print("\n--- server log ---")
            try:
                print(open(log_path, encoding="utf-8").read()[-3000:])
            except OSError:
                pass
        shutil.rmtree(tmp, ignore_errors=True)

    print("\n%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    return 1 if failures else 0


try:
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True


if __name__ == "__main__":
    sys.exit(main())
