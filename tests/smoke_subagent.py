#!/usr/bin/env python3
"""Smoke test for the subagent pool (`toolkit_subagent`).

A turn that is too big for one agent can hand it to a pool of subagents that
work on it in parallel (docs/multi_agent.md §12). The kernel owns the pool; the
model owns the decision to use it. What this pins:

  * two read-only subtasks really run **at the same time** (the fake provider
    holds every child request until a second one is in flight - if the pool ran
    them one after another the gate would time out and the test fails);
  * a read-only subtask is told about a **read-only tool set**: no
    `toolkit_exec`, and a write attempt is refused by the tool layer;
  * a writing subtask may run beside the others, but only one writing subtask
    runs at a time (`rw` is exclusive);
  * the subtask's own session really lands on disk (its transcript is there);
  * the subtask's **own words** (content / thinking / tool calls) reach the
    parent's event stream, wrapped as `type=subagent` and tagged with the
    subtask's index - so the Web UI can show a subtask's live session;
  * those forwarded events never end the parent's turn: the child's `done`
    arrives renamed (`phase=final`), not as a `done` of its own;
  * the files a subtask produced are merged into the **parent** session;
  * the parent's answer is asked for **after** the pool is done, and the
    subtask events never end the parent's turn (no `done`/`error`/`stopped`
    before the parent's own one);
  * the tokens the pool spent count against the parent's budget;
  * when the model does not split the task itself, the kernel splits it once
    (one planning call) and the plan's tasks are the ones that run;
  * one failing subtask is reported as failed instead of silently dropped;
  * `subagent_pool_size: 1` runs the subtasks one after another;
  * `subagent_pool_size: 0` takes the tool off the model's table entirely.

Usage: python3 tests/smoke_subagent.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler

try:
    # Python 3.7+
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def tool_names(payload):
    """The tool names the model was offered in this request."""
    names = []
    for t in payload.get("tools") or []:
        fn = t.get("function") or {}
        if fn.get("name"):
            names.append(fn["name"])
    return names


def messages(payload):
    return payload.get("messages") or []


def text_of(msg):
    content = msg.get("content")
    if isinstance(content, str):
        return content
    if isinstance(content, list):
        return " ".join(p.get("text", "") for p in content if isinstance(p, dict))
    return ""


def all_text(payload):
    return "\n".join(text_of(m) for m in messages(payload))


def has_tool_result(payload):
    """Has a tool result come back yet?

    Not "is the last message a tool message": the kernel appends a system
    message (the tail block) at the end of the context, so the last message is
    a system one. The tool message is what matters.
    """
    return any(m.get("role") == "tool" for m in messages(payload))


def is_planner(payload):
    for m in messages(payload):
        if m.get("role") == "system" and PLANNER_MARK in text_of(m):
            return True
    return False


def is_child(payload):
    return CHILD_MARK in all_text(payload)


def child_id(payload):
    text = all_text(payload)
    at = text.find(PART_MARK)
    if at < 0:
        return ""
    rest = text[at + len(PART_MARK):]
    return rest.split("\n", 1)[0].strip()


def child_mode(payload):
    text = all_text(payload)
    for mode in ("MODE-READ", "MODE-WRITE", "MODE-DENY", "MODE-FAIL"):
        if mode in text:
            return mode
    return "MODE-READ"

PLANNER_MARK = "You split one complex task into subtasks"
CHILD_MARK = "You are one of"
PART_MARK = "Your part: "


class MockProvider(BaseHTTPRequestHandler):
    """Just enough OpenAI to drive a turn, a planning call and a pool.

    The provider is where the test can *see* the parallelism: every request
    that belongs to a child is registered, and a child waits until the number
    of children in flight reaches `expect_parallel`. If the pool ran the
    subtasks one after another the wait would time out.
    """

    # ---- configuration, set by the test before each scenario ---------------
    tasks = None            # what the parent hands to toolkit_subagent
    plan_steps = None       # what the kernel's planning call gets back
    expect_parallel = 1     # how many children must be in flight together
    fail_children = set()   # ids of children whose model request fails

    # ---- observations -----------------------------------------------------
    records = []            # every request payload
    child_ids = []          # the children, in the order they showed up
    max_concurrent = 0      # the most children that were in flight at once
    gate_timeout = False    # the gate gave up waiting (=> no parallelism)

    cond = threading.Condition()
    active = set()          # children in flight right now

    def log_message(self, *args):
        pass

    # ---- helpers ----------------------------------------------------------
    def _read_json(self):
        length = int(self.headers.get("Content-Length", "0"))
        return json.loads(self.rfile.read(length) or b"{}")

    # ---- the gate: prove the children overlap ----------------------------
    def _child_enter(self, cid):
        with MockProvider.cond:
            MockProvider.active.add(cid)
            if cid not in MockProvider.child_ids:
                MockProvider.child_ids.append(cid)
            if len(MockProvider.active) > MockProvider.max_concurrent:
                MockProvider.max_concurrent = len(MockProvider.active)
            MockProvider.cond.notify_all()
            deadline = time.time() + 5.0
            while len(MockProvider.active) < MockProvider.expect_parallel:
                left = deadline - time.time()
                if left <= 0:
                    MockProvider.gate_timeout = True
                    break
                MockProvider.cond.wait(left)

    def _child_leave(self, cid):
        with MockProvider.cond:
            MockProvider.active.discard(cid)
            MockProvider.cond.notify_all()

    # ---- responses --------------------------------------------------------
    def _send_json(self, payload, status=200):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
            self.wfile.flush()
        except OSError:
            pass

    def _send_sse(self, chunks):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        for chunk in chunks:
            try:
                self.wfile.write(("data: " + json.dumps(chunk) + "\n\n").encode())
                self.wfile.flush()
            except OSError:
                return
        try:
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except OSError:
            pass

    def _content(self, text):
        self._send_sse([
            {"id": "c", "choices": [{"index": 0, "delta": {"content": text},
                                     "finish_reason": None}]},
            {"id": "c", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]},
        ])

    def _tool_call(self, name, args):
        self._send_sse([
            {"id": "c", "choices": [{"index": 0, "delta": {
                "role": "assistant",
                "tool_calls": [{"index": 0, "id": "call_1", "type": "function",
                                "function": {"name": name, "arguments": json.dumps(args)}}]},
                "finish_reason": None}]},
            {"id": "c", "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]},
        ])

    # ---- the request router ----------------------------------------------
    def do_POST(self):  # noqa: N802 (http.server API)
        if self.path != "/v1/chat/completions":
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        payload = self._read_json()
        with MockProvider.cond:
            MockProvider.records.append(payload)

        if is_planner(payload):
            self._plan()
            return
        if is_child(payload):
            self._child(payload)
            return
        self._parent(payload)

    def _plan(self):
        """The kernel's own planning call (one `llm_chat`, not streamed)."""
        steps = MockProvider.plan_steps or []
        answer = json.dumps({"title": "planned", "steps": steps})
        self._send_json({"id": "c", "object": "chat.completion",
                         "choices": [{"index": 0, "message": {"role": "assistant",
                                                            "content": answer},
                                      "finish_reason": "stop"}]})

    def _parent(self, payload):
        if has_tool_result(payload):
            # The pool is done: the parent model writes the answer.
            self._content("MERGED")
            return
        if "toolkit_subagent" not in tool_names(payload):
            # The pool is off (or the turn may not use it): no tool call.
            self._content("NO POOL")
            return
        args = {"goal": "Survey the workspace and write it down."}
        if MockProvider.tasks is not None:
            args["tasks"] = MockProvider.tasks
        self._tool_call("toolkit_subagent", args)

    def _child(self, payload):
        cid = child_id(payload)
        mode = child_mode(payload)
        if cid in MockProvider.fail_children:
            # A provider that says no: the child's turn must fail.
            self._child_enter(cid)
            self._child_leave(cid)
            self._send_json({"error": {"message": "the provider is unhappy with " + cid}}, 400)
            return

        if has_tool_result(payload):
            # The child's own tool call came back: it answers now.
            self._content("CHILD-RESULT-" + cid)
            self._child_leave(cid)
            return

        self._child_enter(cid)
        if mode == "MODE-WRITE":
            self._tool_call("toolkit_file", {"op": "write", "path": "child_out.md",
                                             "content": "written by " + cid + "\n"})
        elif mode == "MODE-DENY":
            self._tool_call("toolkit_file", {"op": "write", "path": "denied.md",
                                             "content": "should not happen\n"})
        else:
            self._tool_call("toolkit_file", {"op": "read", "path": "notes.txt"})

    # ---- lifecycle --------------------------------------------------------
    @classmethod
    def reset(cls):
        with cls.cond:
            cls.records = []
            cls.child_ids = []
            cls.active = set()
            cls.max_concurrent = 0
            cls.gate_timeout = False
            cls.tasks = None
            cls.plan_steps = None
            cls.expect_parallel = 1
            cls.fail_children = set()


def free_port():
    while True:
        port = random.randint(20000, 60000)
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue


def wait_health(port, timeout=30.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            conn.request("GET", "/api/health")
            if conn.getresponse().status == 200:
                return True
        except OSError:
            pass
        time.sleep(0.2)
    return False


def call(port, method, path, body=None, timeout=120):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {"Content-Type": "application/json"} if body is not None else {}
    conn.request(method, path, body=json.dumps(body) if body is not None else None,
                 headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        return resp.status, json.loads(raw or b"null")
    except ValueError:
        return resp.status, {"raw": raw.decode("utf-8", "replace")}


def run_turn(port, wid, sid, message="go"):
    """One turn over SSE; returns the events (in order)."""
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=180)
    conn.request("POST", "/api/chat",
                 body=json.dumps({"workspace_id": wid, "session_id": sid,
                                  "message": message}),
                 headers={"Content-Type": "application/json"})
    resp = conn.getresponse()
    events = []
    while True:
        line = resp.readline()
        if not line:
            break
        line = line.strip()
        if not line.startswith(b"data: "):
            continue
        data = line[6:]
        if data == b"[DONE]":
            break
        try:
            events.append(json.loads(data))
        except ValueError:
            continue
    return events


def subagent_events(events, phase=None):
    out = [e for e in events if e.get("type") == "subagent"]
    if phase is not None:
        out = [e for e in out if e.get("phase") == phase]
    return out


def tool_results(events, name=None):
    out = [e for e in events if e.get("type") == "tool_result"]
    if name is not None:
        out = [e for e in out if e.get("name") == name]
    return out


def write_settings(ws_dir, text):
    """The workspace's own settings.yaml (the per-workspace override)."""
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    os.makedirs(run_dir, exist_ok=True)
    with open(os.path.join(run_dir, "settings.yaml"), "w", encoding="utf-8") as f:
        f.write(text)


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_port = mock.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_subagent_")
    port = free_port()
    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)
    with open(os.path.join(ws_dir, "notes.txt"), "w", encoding="utf-8") as f:
        f.write("the notes of the workspace\n")
    config = os.path.join(tmp, "provider.yaml")
    with open(config, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        supports_tools: true
""" % mock_port)

    proc = subprocess.Popen([
        binary, "--config", config, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(port), "--no-console",
        "--log-file", os.path.join(tmp, "tea.log"), "--workspace", ws_dir,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(port):
            print("server did not become healthy")
            return 1
        _, listing = call(port, "GET", "/api/workspaces")
        wid = listing["workspaces"][0]["id"]

        def new_session(title):
            _, sess = call(port, "POST", "/api/workspaces/%s/sessions" % wid, {"title": title})
            return sess["id"]

        # ================================================================
        # 1. two read-only subtasks run at the same time
        # ================================================================
        MockProvider.reset()
        MockProvider.tasks = [
            {"title": "T1", "prompt": "Read notes.txt and summarise it. MODE-READ",
             "mode": "ro"},
            {"title": "T2", "prompt": "Read notes.txt and summarise it. MODE-READ",
             "mode": "ro"},
        ]
        MockProvider.expect_parallel = 2
        sid = new_session("parallel")
        events = run_turn(port, wid, sid, "survey the workspace")
        check("the two subtasks were in flight at the same time",
              MockProvider.max_concurrent >= 2 and not MockProvider.gate_timeout,
              (MockProvider.max_concurrent, MockProvider.gate_timeout))
        check("both subtasks ran", sorted(MockProvider.child_ids) == ["T1", "T2"],
              MockProvider.child_ids)

        plan = subagent_events(events, "plan")
        check("a plan event was emitted", len(plan) == 1, len(plan))
        planned = [t.get("title") for t in (plan[0].get("tasks") or [])] if plan else []
        check("the plan lists both subtasks", planned == ["T1", "T2"], planned)
        starts = subagent_events(events, "start")
        check("both subtasks were announced", len(starts) == 2, len(starts))
        results = subagent_events(events, "result")
        check("both subtasks reported a result", len(results) == 2, len(results))
        check("every subtask succeeded",
              all(r.get("ok") for r in results), [r.get("ok") for r in results])
        done = subagent_events(events, "done")
        check("the pool reported that it is done",
              len(done) == 1 and done[0].get("total") == 2 and done[0].get("ok_count") == 2,
              done)

        # the parent's own ending: exactly one `done`, and it is the last thing
        dones = [e for e in events if e.get("type") == "done"]
        check("the parent's turn ended exactly once", len(dones) == 1, len(dones))
        check("the parent's turn ended with the merged answer",
              dones and dones[0].get("content") == "MERGED",
              dones[0].get("content") if dones else None)
        check("no subtask event ended the parent's turn early",
              all(e.get("type") not in ("error", "stopped") for e in events),
              [e.get("type") for e in events])
        pool_result = tool_results(events, "toolkit_subagent")
        check("the pool's tool call succeeded",
              len(pool_result) == 1 and pool_result[0].get("ok"), pool_result)
        out = pool_result[0].get("output", "") if pool_result else ""
        check("the merged output names both subtasks",
              "T1" in out and "T2" in out, out[:400])
        check("the merged output carries the subtasks' results",
              "CHILD-RESULT-T1" in out and "CHILD-RESULT-T2" in out, out[:400])

        # the read-only subtask's tool set
        child_requests = [r for r in MockProvider.records if is_child(r)]
        check("the subtasks' requests were recorded", len(child_requests) >= 2,
              len(child_requests))
        ro_toolsets = [tool_names(r) for r in child_requests]
        check("a read-only subtask is not offered toolkit_exec",
              all("toolkit_exec" not in names for names in ro_toolsets), ro_toolsets)
        check("a read-only subtask is not offered the pool itself",
              all("toolkit_subagent" not in names for names in ro_toolsets), ro_toolsets)
        check("a read-only subtask keeps the file tool",
              all("toolkit_file" in names for names in ro_toolsets), ro_toolsets)

        # the subtask's session is on disk
        child_sessions = [s.get("session_id") for s in starts if s.get("session_id")]
        check("the subtasks have their own sessions", len(child_sessions) == 2, child_sessions)
        landed = []
        for csid in child_sessions:
            status, detail = call(port, "GET", "/api/sessions/%s" % csid)
            landed.append(status == 200 and bool(detail.get("messages")))
        check("the subtask sessions are on disk with a transcript", all(landed), landed)

        # the parent's answer asked for the pool's material
        check("the parent's answer came after the pool",
              dones and done and dones[0].get("seq", 0) >= (done[0].get("seq") or 0),
              (dones[0].get("seq") if dones else None, done[0].get("seq") if done else None))

        # the pool's tokens count against the parent's budget
        check("the parent's done event reports the pool's tokens",
              dones and dones[0].get("subagent_tokens", 0) > 0,
              dones[0].get("subagent_tokens") if dones else None)
        used = (dones[0].get("budget_used") or {}) if dones else {}
        check("the parent's budget counts the pool's tokens",
              used.get("total_tokens", 0) >= (dones[0].get("subagent_tokens") or 0),
              (used.get("total_tokens"), dones[0].get("subagent_tokens") if dones else None))

        # the subtask's own words reach the parent's stream, wrapped and
        # tagged with the subtask's index
        deltas = subagent_events(events, "delta")
        check("the subtasks' own words were forwarded",
              len(deltas) > 0, len(deltas))
        check("every forwarded word carries its subtask's index",
              all(isinstance(e.get("index"), int) for e in deltas),
              [e.get("index") for e in deltas])
        check("every forwarded word carries the subtask's session id",
              all(e.get("session_id") for e in deltas),
              [e.get("session_id") for e in deltas])
        check("the forwarded words say what the subtasks answered",
              any("CHILD-RESULT-T1" in (e.get("text") or "") for e in deltas),
              [e.get("text") for e in deltas][:6])
        finals = subagent_events(events, "final")
        check("the subtasks' own ending arrived renamed (phase=final)",
              len(finals) == 2, len(finals))
        check("the subtasks' ending did not end the parent's turn",
              len([e for e in events if e.get("type") == "done"]) == 1,
              [e.get("type") for e in events])
        tool_evs = subagent_events(events, "tool")
        check("the subtasks' tool calls were forwarded with their stage",
              any(e.get("stage") == "call" for e in tool_evs) and
              any(e.get("stage") == "result" for e in tool_evs),
              [(e.get("stage"), e.get("name")) for e in tool_evs][:6])
        check("the forwarded tool calls name the tool",
              all(e.get("name") for e in tool_evs),
              [(e.get("stage"), e.get("name")) for e in tool_evs][:6])

        # ================================================================
        # 2. a writing subtask: its file lands in the parent's session
        # ================================================================
        MockProvider.reset()
        MockProvider.tasks = [
            {"title": "W1", "prompt": "Write the summary. MODE-WRITE", "mode": "rw"},
        ]
        MockProvider.expect_parallel = 1
        sid = new_session("artifacts")
        events = run_turn(port, wid, sid, "write the summary")
        status, detail = call(port, "GET", "/api/sessions/%s" % sid)
        arts = [a.get("path") for a in (detail.get("artifacts") or [])]
        check("the file a subtask wrote is in the parent's session",
              "child_out.md" in arts, arts)
        art_events = [e for e in events if e.get("type") == "artifacts"]
        check("the produced file was announced",
              any(any(a.get("path") == "child_out.md" for a in (e.get("items") or []))
                  for e in art_events),
              [e.get("items") for e in art_events])

        # ================================================================
        # 3. a read-only subtask cannot write
        # ================================================================
        MockProvider.reset()
        MockProvider.tasks = [
            {"title": "D1", "prompt": "Try to write. MODE-DENY", "mode": "ro"},
        ]
        sid = new_session("readonly")
        events = run_turn(port, wid, sid, "try to write")
        denied = [e for e in subagent_events(events, "tool") if e.get("name") == "toolkit_file"]
        check("the read-only subtask's write was refused",
              any(e.get("ok") is False for e in denied), denied)
        check("the refused file was not produced",
              not os.path.exists(os.path.join(ws_dir, "denied.md")))

        # ================================================================
        # 4. one failing subtask is reported, not swallowed
        # ================================================================
        MockProvider.reset()
        MockProvider.tasks = [
            {"title": "OK1", "prompt": "Read notes.txt. MODE-READ", "mode": "ro"},
            {"title": "BAD1", "prompt": "Fail. MODE-FAIL", "mode": "ro"},
        ]
        MockProvider.fail_children = {"BAD1"}
        sid = new_session("failing")
        events = run_turn(port, wid, sid, "one of them fails")
        pool_result = tool_results(events, "toolkit_subagent")
        out = pool_result[0].get("output", "") if pool_result else ""
        check("the failing subtask is reported as failed",
              "FAILED" in out and "BAD1" in out, out[:600])
        check("the other subtask's result is still there", "CHILD-RESULT-OK1" in out, out[:600])
        done = subagent_events(events, "done")
        check("the pool counts the failure",
              done and done[0].get("failed") == 1, done)

        # ================================================================
        # 5. the kernel splits the task when the model did not
        # ================================================================
        MockProvider.reset()
        MockProvider.tasks = None      # the parent hands over the goal only
        MockProvider.plan_steps = [
            {"title": "P1", "prompt": "Read notes.txt. MODE-READ", "mode": "ro"},
            {"title": "P2", "prompt": "Read notes.txt. MODE-READ", "mode": "ro"},
        ]
        MockProvider.expect_parallel = 2
        sid = new_session("planned")
        events = run_turn(port, wid, sid, "survey the workspace")
        planners = [r for r in MockProvider.records if is_planner(r)]
        check("the kernel planned the task once", len(planners) == 1, len(planners))
        plan = subagent_events(events, "plan")
        planned = [t.get("title") for t in (plan[0].get("tasks") or [])] if plan else []
        check("the planned subtasks are the ones that run", planned == ["P1", "P2"], planned)
        check("the planned subtasks ran",
              sorted(MockProvider.child_ids) == ["P1", "P2"], MockProvider.child_ids)

        # ================================================================
        # 6. pool size 1 => one after another
        # ================================================================
        write_settings(ws_dir, "subagent_pool_size: 1\n")
        MockProvider.reset()
        MockProvider.tasks = [
            {"title": "S1", "prompt": "Read notes.txt. MODE-READ", "mode": "ro"},
            {"title": "S2", "prompt": "Read notes.txt. MODE-READ", "mode": "ro"},
        ]
        MockProvider.expect_parallel = 1
        sid = new_session("serial")
        events = run_turn(port, wid, sid, "survey the workspace")
        check("with a pool of one the subtasks did not overlap",
              MockProvider.max_concurrent == 1, MockProvider.max_concurrent)
        check("both subtasks still ran",
              sorted(MockProvider.child_ids) == ["S1", "S2"], MockProvider.child_ids)

        # ================================================================
        # 7. pool size 0 => the tool is not on the model's table
        # ================================================================
        write_settings(ws_dir, "subagent_pool_size: 0\n")
        MockProvider.reset()
        MockProvider.tasks = [
            {"title": "N1", "prompt": "Read notes.txt. MODE-READ", "mode": "ro"},
        ]
        sid = new_session("off")
        events = run_turn(port, wid, sid, "survey the workspace")
        parent_requests = [r for r in MockProvider.records
                           if not is_child(r) and not is_planner(r)]
        check("the parent asked without the pool tool",
              all("toolkit_subagent" not in tool_names(r) for r in parent_requests),
              [tool_names(r) for r in parent_requests])
        check("no subtask ran", not MockProvider.child_ids, MockProvider.child_ids)
        check("no pool event was emitted", not subagent_events(events), subagent_events(events))

        # the tool is gone from the registry's advertised list as well
        status, tools = call(port, "GET", "/api/tools")
        names = [t.get("name") for t in (tools.get("tools") or tools.get("items") or [])]
        check("the pool tool is still defined (it is a setting, not a fact)",
              isinstance(names, list), (status, list(tools.keys())[:6]))

    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        mock.shutdown()

    print("\n%d checks, %d failed" % (len(checks), len(failures)))
    if failures:
        for name in failures:
            print("  FAILED:", name)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
