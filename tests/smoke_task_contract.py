"""Contract smoke: real payloads against docs/task-contract.schema.json.

The queue (sched/task_server.py) and the agent talk over HTTP. What crosses
the wire is written down in docs/task-contract.md, machine-readable in
docs/task-contract.schema.json. This test takes the **real** payloads each
side sends or produces and validates them against that schema, so the
document and the code cannot drift apart silently.

What is pinned here:

  * the agent's /api/capabilities answer, and the queue's agent_features;
  * a real turn: POST /api/chat {"async": true} -> 202 handle (turn_handle),
    idempotent replay, 409 conflict, GET /api/turns/{id} (turn_status), the
    replayed event frames (turn_event), toolkit_task arguments, artifacts;
  * the error envelope of a 404;
  * the body the real queue sends to an agent (captured by a mock agent),
    validated against chat_submit;
  * the degraded paths: without exec_fence a task with policy.exec is not
    run; without async_turns the old one-stream chat is used;
  * the flows through the real queue: submit -> report -> done, confirm,
    cancel, timeout and a queue restart taking a running turn over.

Usage: python tests/smoke_task_contract.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler
from harness import free_port, wait_health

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
SERVER = os.path.join(REPO_ROOT, "sched", "task_server.py")
SCHEMA_PATH = os.path.join(REPO_ROOT, "docs", "task-contract.schema.json")

with open(SCHEMA_PATH, "r", encoding="utf-8") as _fh:
    SCHEMA = json.load(_fh)

# The event kinds the queue reads (the rest of the stream is ignored by the
# contract: "#/$defs/turn_event lists the kinds the queue knows").
EVENT_TYPES = ("start", "content_delta", "tool_call", "tool_result", "artifacts",
               "budget", "done", "error", "stopped")


# ---- a small JSON Schema check for the subset the contract uses -------------
def _resolve_ref(ref):
    return SCHEMA["$defs"][ref.split("/")[-1]]


def _type_ok(value, name):
    if name == "object":
        return isinstance(value, dict)
    if name == "array":
        return isinstance(value, list)
    if name == "string":
        return isinstance(value, str)
    if name == "boolean":
        return isinstance(value, bool)
    if name == "integer":
        return isinstance(value, int) and not isinstance(value, bool)
    if name == "number":
        return isinstance(value, (int, float)) and not isinstance(value, bool)
    if name == "null":
        return value is None
    return True


def schema_errors(value, schema, path="$"):
    """Every way `value` fails `schema` (empty list = it matches)."""
    if "$ref" in schema:
        return schema_errors(value, _resolve_ref(schema["$ref"]), path)
    errors = []
    if "oneOf" in schema:
        hits = 0
        for sub in schema["oneOf"]:
            if not schema_errors(value, sub, path):
                hits += 1
        if hits != 1:
            errors.append("%s: oneOf matched %d branches (want 1)" % (path, hits))
        return errors
    if "type" in schema:
        names = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
        if not any(_type_ok(value, n) for n in names):
            return ["%s: expected %s, got %s" % (path, names, type(value).__name__)]
    if "const" in schema and value != schema["const"]:
        errors.append("%s: expected const %r, got %r" % (path, schema["const"], value))
    if "enum" in schema and value not in schema["enum"]:
        errors.append("%s: %r not in %r" % (path, value, schema["enum"]))
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        if "minimum" in schema and value < schema["minimum"]:
            errors.append("%s: %r < minimum %r" % (path, value, schema["minimum"]))
        if "maximum" in schema and value > schema["maximum"]:
            errors.append("%s: %r > maximum %r" % (path, value, schema["maximum"]))
    if isinstance(value, dict):
        for key in schema.get("required", []):
            if key not in value:
                errors.append("%s: missing required %r" % (path, key))
        props = schema.get("properties", {})
        extra = schema.get("additionalProperties", True)
        for key, val in value.items():
            if key in props:
                errors.extend(schema_errors(val, props[key], path + "." + key))
            elif extra is False:
                errors.append("%s: unexpected property %r" % (path, key))
            elif isinstance(extra, dict):
                errors.extend(schema_errors(val, extra, path + "." + key))
    if isinstance(value, list) and isinstance(schema.get("items"), dict):
        for i, item in enumerate(value):
            errors.extend(schema_errors(item, schema["items"], "%s[%d]" % (path, i)))
    return errors


def call(port, method, path, body=None, timeout=60):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    head = {"Content-Type": "application/json"} if body is not None else {}
    conn.request(method, path, body=json.dumps(body) if body is not None else None,
                 headers=head)
    resp = conn.getresponse()
    payload = resp.read()
    try:
        parsed = json.loads(payload or b"null")
    except ValueError:
        return resp.status, payload.decode("utf-8", "replace")
    return resp.status, parsed


def qcall(port, method, path, body=None, timeout=60):
    """A call to the queue: its answers are wrapped in the envelope."""
    status, parsed = call(port, method, path, body, timeout=timeout)
    if isinstance(parsed, dict) and "code" in parsed and "data" in parsed:
        return status, parsed.get("data") or {}
    return status, parsed


def read_stream(port, path, timeout=30.0):
    """Read an SSE stream until the server ends it; returns the parsed frames."""
    events = []
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request("GET", path)
    resp = conn.getresponse()
    try:
        while True:
            line = resp.readline()
            if not line:
                break
            line = line.strip()
            if not line.startswith(b"data: "):
                continue
            payload = line[len(b"data: "):]
            if payload == b"[DONE]":
                break
            try:
                events.append(json.loads(payload))
            except ValueError:
                continue
    except OSError:
        pass
    finally:
        conn.close()
    return events


def wait_turn(agent_port, turn_id, timeout=30.0):
    """Poll GET /api/turns/{id} until the turn is no longer running."""
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        status, last = call(agent_port, "GET", "/api/turns/" + turn_id)
        if status == 200 and isinstance(last, dict) and last.get("state") != "running":
            return last
        time.sleep(0.3)
    return last if isinstance(last, dict) else {}


def get_task(port, ws_id, task_id):
    _, task = qcall(port, "GET", "/api/tasks/%s?workspace_id=%s" % (task_id, ws_id))
    return task if isinstance(task, dict) else {}


def wait_task(port, ws_id, task_id, wanted, timeout=60.0):
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        last = get_task(port, ws_id, task_id)
        if last.get("status") in wanted:
            return last
        time.sleep(0.3)
    return last


def wait_turn_id(port, ws_id, task_id, timeout=30.0):
    """Wait until the task is running and its turn handle is on the record."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        task = get_task(port, ws_id, task_id)
        if task.get("turn_id"):
            return task
        time.sleep(0.2)
    return get_task(port, ws_id, task_id)


def toolkit_args(frames):
    """The arguments of every toolkit_task tool_call frame (JSON string parsed)."""
    out = []
    for frame in frames:
        if frame.get("type") != "tool_call" or frame.get("name") != "toolkit_task":
            continue
        raw = frame.get("arguments")
        if isinstance(raw, str):
            try:
                raw = json.loads(raw)
            except ValueError:
                continue
        if isinstance(raw, dict):
            out.append(raw)
    return out


class Provider(BaseHTTPRequestHandler):
    """A tiny OpenAI-compatible mock plus the MiniMax M Plan quota endpoint."""

    def log_message(self, *args):
        pass

    def _json(self, status, payload):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):  # noqa: N802 (http.server API)
        if self.path.startswith("/v1/token_plan/remains"):
            row = {
                "model_name": "general",
                "current_interval_remaining_percent": 100.0,
                "current_weekly_remaining_percent": 100.0,
                "start_time": 0,
                "end_time": 0,
                "remains_time": 3600000,
                "weekly_start_time": 0,
                "weekly_end_time": 0,
                "weekly_remains_time": 86400000,
                "current_interval_status": 1,
                "current_weekly_status": 1,
            }
            self._json(200, {"base_resp": {"status_code": 0, "status_msg": "success"},
                             "model_remains": [row]})
            return
        self._json(404, {"error": "not found"})

    def do_POST(self):  # noqa: N802
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        messages = body.get("messages") or []
        # The user's message is found by role, NOT by position.
        text = ""
        for m in messages:
            if m.get("role") != "user":
                continue
            c = m.get("content")
            if isinstance(c, str):
                text = c
                break

        # The tasks that take their time (cancel / timeout / takeover).
        if "SLOWME" in text or "STUCKME" in text:
            time.sleep(6.5)
            answer = "the slow answer" if "SLOWME" in text else "the stuck answer"
            try:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                self._sse_text(answer)
                self.wfile.write(b"data: [DONE]\n\n")
                self.wfile.flush()
            except OSError:
                pass  # the agent stopped waiting for this answer (cancel / timeout)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if any(m.get("role") == "tool" for m in messages):
            self._sse_text("understood, continuing")
        elif self._wants_file(messages):
            self._sse_tool_call("toolkit_file", {
                "op": "write", "path": "report.txt",
                "content": "hello from the task"})
        elif self._wants_confirmation(messages):
            self._sse_tool_call("toolkit_task", {
                "op": "update", "progress": 50, "note": "waiting for the user",
                "needs_confirmation": True,
                "question": "may I delete the old build output?"})
        else:
            self._sse_tool_call("toolkit_task", {
                "op": "update", "progress": 80, "note": "the work is done"})
            self._sse_text("done")
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

    @staticmethod
    def _wants_file(messages):
        for message in reversed(messages):
            if message.get("role") != "user":
                continue
            content = message.get("content")
            return isinstance(content, str) and "MAKEFILE" in content
        return False

    @staticmethod
    def _wants_confirmation(messages):
        for message in reversed(messages):
            if message.get("role") != "user":
                continue
            content = message.get("content")
            return isinstance(content, str) and "NEEDS_CONFIRMATION" in content
        return False

    def _sse_text(self, text):
        self.wfile.write(("data: " + json.dumps({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"content": text}, "finish_reason": None}],
        }) + "\n\n").encode())
        self.wfile.flush()

    def _sse_tool_call(self, name, arguments):
        self.wfile.write(("data: " + json.dumps({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"tool_calls": [{
                "index": 0, "id": "call_1", "type": "function",
                "function": {"name": name, "arguments": json.dumps(arguments)},
            }]}, "finish_reason": None}],
        }) + "\n\n").encode())
        self.wfile.flush()


def make_mock_agent(features, chats, ws_path):
    """A mock agent that speaks the new contract: capabilities, handles,
    events - and records every POST /api/chat body it is sent."""

    class MockAgent(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def _json(self, status, payload):
            body = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _sse(self, frames):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for frame in frames:
                self.wfile.write(("data: " + json.dumps(frame) + "\n\n").encode())
                self.wfile.flush()

        def do_GET(self):  # noqa: N802
            path = self.path.split("?")[0]
            if path == "/api/health":
                self._json(200, {"ok": True, "version": "1.13.0", "provider": "minimax",
                                 "model": "MiniMax-M3.1-Flash",
                                 "limits": {"max_iterations": 300, "max_wall_ms": 0,
                                            "max_tool_calls": 0, "max_total_tokens": 0}})
                return
            if path == "/api/capabilities":
                self._json(200, {"ok": True, "version": "1.13.0",
                                 "features": dict(features)})
                return
            if path.startswith("/api/providers/") and path.endswith("/usage"):
                self._json(200, {"ok": True, "provider": "minimax",
                                 "interval": {"remaining_percent": 100.0},
                                 "weekly": {"remaining_percent": 100.0}})
                return
            if path == "/api/workspaces":
                self._json(200, {"ok": True, "workspaces": [
                    {"id": "ws_mock", "name": "mock", "path": ws_path}]})
                return
            if path == "/api/turns/t_mock_1/events":
                self._sse([
                    {"seq": 1, "type": "start", "session_id": "s_mock_1",
                     "workspace_id": "ws_mock"},
                    {"seq": 2, "type": "tool_call", "id": "call_1",
                     "name": "toolkit_task",
                     "arguments": json.dumps({"op": "update", "progress": 50,
                                              "note": "mock progress"}),
                     "index": 0},
                    {"seq": 3, "type": "tool_result", "id": "call_1",
                     "name": "toolkit_task", "ok": True},
                    {"seq": 4, "type": "content_delta", "text": "mock answer"},
                    {"seq": 5, "type": "done", "content": "mock answer",
                     "iterations": 1, "elapsed_ms": 5, "trajectory_id": "trj_mock"},
                ])
                return
            if path.startswith("/api/turns/"):
                self._json(200, {"ok": True, "turn_id": path.rsplit("/", 1)[-1],
                                 "state": "done", "running": False,
                                 "session_id": "s_mock_1", "workspace_id": "ws_mock",
                                 "result": "mock answer", "iterations": 1,
                                 "elapsed_ms": 5, "trajectory_id": "trj_mock"})
                return
            self._json(404, {"error": {"code": "not_found", "message": path}})

        def do_POST(self):  # noqa: N802
            length = int(self.headers.get("Content-Length", "0") or 0)
            raw = self.rfile.read(length) if length else b""
            try:
                body = json.loads(raw or b"{}")
            except ValueError:
                body = {}
            path = self.path.split("?")[0]
            if path == "/api/workspaces":
                self._json(200, {"ok": True, "workspace": {"id": "ws_mock"}})
                return
            if path == "/api/chat":
                chats.append({"body": body, "headers": dict(self.headers)})
                if body.get("async") is True:
                    self._json(202, {
                        "ok": True, "turn_id": "t_mock_1", "session_id": "s_mock_1",
                        "workspace_id": "ws_mock", "state": "running",
                        "started_at": "2026-12-17T00:00:00Z",
                        "status_url": "/api/turns/t_mock_1",
                        "events_url": "/api/turns/t_mock_1/events"})
                else:
                    # The old way: the answer is the stream (no seq, no handle).
                    self._sse([
                        {"type": "start", "session_id": "s_mock_1",
                         "workspace_id": "ws_mock"},
                        {"type": "content_delta", "text": "mock answer"},
                        {"type": "done", "content": "mock answer",
                         "iterations": 1, "elapsed_ms": 5},
                    ])
                return
            if path.endswith("/stop"):
                self._json(200, {"ok": True, "cancelled": True})
                return
            self._json(404, {"error": {"code": "not_found", "message": path}})

    return MockAgent


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1
    if not os.path.exists(SERVER):
        print("task server not found:", SERVER)
        return 1

    provider = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    provider.daemon_threads = True
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    provider_port = provider.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_contract_")
    home = os.path.join(tmp, "home")
    ws_dir = os.path.join(tmp, "ws")
    data_dir = os.path.join(tmp, "tasks")
    os.makedirs(home)
    os.makedirs(ws_dir)
    config_path = os.path.join(home, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  minimax:
    api_url: http://127.0.0.1:%d/v1
    api_key: sk-cp-test
    supports_usage: true
    usage_type: minimax_token_plan
    usage_url: http://127.0.0.1:%d/v1/token_plan/remains
    models:
      MiniMax-M3.1-Flash:
        max_context_tokens: 1000000
        max_output_tokens: 128000
        supports_tools: true
""" % (provider_port, provider_port))

    agent_port = free_port()
    task_port = free_port()
    agent = subprocess.Popen([
        binary, "--tea-home", home, "--host", "127.0.0.1", "--port", str(agent_port),
        "--no-console", "--log-file", os.path.join(home, "logs", "tea_agent.log"),
        "--workspace", ws_dir,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def start_queue(port, data, agent_url, chat_timeout=3600.0):
        log_path = os.path.join(tmp, "server-%d.log" % port)
        handle = open(log_path, "a")
        proc = subprocess.Popen([
            sys.executable, SERVER, "--agent", agent_url,
            "--host", "127.0.0.1", "--port", str(port), "--data-dir", data,
            "--provider", "minimax", "--interval", "1", "--max-per-round", "4",
            "--workspace-path", os.path.join(tmp, "ws-%d" % port),
            "--stale-after", "1",
            "--chat-timeout", str(chat_timeout),
        ], stdout=handle, stderr=subprocess.STDOUT, universal_newlines=True)
        return proc

    def stop_proc(proc):
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass

    queue = start_queue(task_port, data_dir, "http://127.0.0.1:%d" % agent_port)
    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(agent_port):
            print("agent did not become healthy")
            return 1
        if not wait_health(task_port):
            print("task server did not become healthy")
            return 1
        _, listing = call(agent_port, "GET", "/api/workspaces")
        ws_id = listing["workspaces"][0]["id"]

        def check_events(label, frames):
            known = [f for f in frames if isinstance(f, dict)
                     and f.get("type") in EVENT_TYPES]
            check("%s: the stream has frames the queue reads" % label,
                  bool(known), [f.get("type") for f in frames][:8])
            bad = []
            for frame in known:
                errs = schema_errors(frame, {"$ref": "#/$defs/turn_event"})
                if errs:
                    bad.append(errs[:2])
            check("%s: every consumed frame matches turn_event" % label, not bad, bad[:3])
            check("%s: every frame carries a seq" % label,
                  all(isinstance(f.get("seq"), int) for f in frames),
                  [f.get("seq") for f in frames[:5]])

        # ---- 1) capabilities: both sides agree on the contract -------------
        status, caps = call(agent_port, "GET", "/api/capabilities")
        check("GET /api/capabilities answers",
              status == 200 and caps.get("ok") is True, (status, caps))
        errs = schema_errors(caps, {"$ref": "#/$defs/capabilities"})
        check("the capabilities answer matches the schema", not errs, errs[:3])
        features = caps.get("features") or {}
        check("the agent declares the features the queue reads",
              all(features.get(k) is True for k in (
                  "async_turns", "turn_handles", "limits", "policy", "idempotency",
                  "exec_fence", "task_context", "task_reports", "turn_artifacts",
                  "turn_checkpoint", "turn_recovery")), features)
        check("approvals stays false (the queue asks, not the agent)",
              features.get("approvals") is False, features)
        status, health = qcall(task_port, "GET", "/api/health")
        check("the queue health carries the agent_features it read",
              status == 200 and (health.get("agent_features") or {}) == features,
              (health.get("agent_features"), features))

        # ---- 2) a real turn, read the way a mock queue would ---------------
        submit = {"workspace_id": ws_id, "message": "hello", "provider": "minimax",
                  "model": "MiniMax-M3.1-Flash", "async": True,
                  "task_id": "t_contract_1", "task_context": "contract check",
                  "limits": {"max_iterations": 4},
                  "policy": {"exec": {"allow": ["echo *"]}},
                  "idempotency_key": "contract:1"}
        status, handle = call(agent_port, "POST", "/api/chat", submit)
        check("POST /api/chat async answers 202",
              status == 202 and isinstance(handle, dict), (status, handle))
        errs = schema_errors(handle, {"$ref": "#/$defs/turn_handle"})
        check("the 202 body matches turn_handle", not errs, errs[:3])
        turn_id = handle.get("turn_id") or ""
        status2, again = call(agent_port, "POST", "/api/chat", submit)
        check("the same idempotency key + body returns the same turn",
              status2 in (200, 202) and again.get("turn_id") == turn_id,
              (status2, again))
        conflict = dict(submit)
        conflict["message"] = "something else entirely"
        status3, err = call(agent_port, "POST", "/api/chat", conflict)
        check("the same key with another body is refused (409)", status3 == 409,
              (status3, err))
        errs = schema_errors(err, {"$ref": "#/$defs/error_envelope"})
        check("the 409 error body matches error_envelope", not errs, errs[:3])

        turn = wait_turn(agent_port, turn_id, timeout=30)
        errs = schema_errors(turn, {"$ref": "#/$defs/turn_status"})
        check("GET /api/turns/{id} matches turn_status", not errs, errs[:3])
        check("the turn finished done", turn.get("state") == "done",
              turn.get("state"))
        frames = read_stream(agent_port, "/api/turns/%s/events?since=0" % turn_id)
        check_events("direct turn", frames)
        kinds = [f.get("type") for f in frames]
        for want in ("start", "tool_call", "tool_result", "content_delta", "done"):
            check("the direct turn's frames include %s" % want, want in kinds, kinds)
        reports = toolkit_args(frames)
        check("the direct turn reported through toolkit_task", bool(reports), reports)
        for args in reports:
            errs = schema_errors(args, {"$ref": "#/$defs/toolkit_task_arguments"})
            check("toolkit_task arguments match the schema", not errs, errs[:2])

        status, missing = call(agent_port, "GET", "/api/turns/t_nope")
        errs = schema_errors(missing, {"$ref": "#/$defs/error_envelope"})
        check("a 404 unknown turn matches error_envelope",
              status == 404 and not errs, (status, errs[:3]))

        # ---- 3) the real queue: submit -> report -> done --------------------
        status, task = qcall(task_port, "POST", "/api/tasks", {
            "workspace_id": ws_id, "prompt": "do the thing", "title": "contract report",
            "limits": {"max_iterations": 5},
            "policy": {"tools": ["toolkit_task", "toolkit_file", "toolkit_exec"],
                       "exec": {"allow": ["echo *"], "deny": ["rm *"]}}})
        task_id = task.get("id") or ""
        check("the queue accepts a task with limits and a policy",
              status == 200 and bool(task_id), (status, task))
        done = wait_task(task_port, ws_id, task_id, ("done", "failed"), timeout=60)
        check("the report task finishes done", done.get("status") == "done",
              done.get("status"))
        check("the answer is on the record",
              "understood" in str(done.get("result") or ""), done.get("result"))
        check("the toolkit_task report became the note",
              "the work is done" in str(done.get("note") or ""), done.get("note"))
        check("a finished task is at 100%", done.get("progress") == 100,
              done.get("progress"))
        q_turn = done.get("turn_id") or ""
        check("the record carries the turn handle", bool(q_turn), done)
        status, turn = call(agent_port, "GET", "/api/turns/" + q_turn)
        check("the queue's turn is a real turn",
              status == 200 and turn.get("session_id") == done.get("session_id"),
              (status, turn.get("session_id"), done.get("session_id")))
        errs = schema_errors(turn, {"$ref": "#/$defs/turn_status"})
        check("the queue turn status matches the schema", not errs, errs[:3])
        frames = read_stream(agent_port, "/api/turns/%s/events?since=0" % q_turn)
        check_events("queue report turn", frames)
        for args in toolkit_args(frames):
            errs = schema_errors(args, {"$ref": "#/$defs/toolkit_task_arguments"})
            check("queue turn toolkit_task arguments match the schema",
                  not errs, errs[:2])

        # ---- artifacts: an item is what artifact_item says ------------------
        status, task = qcall(task_port, "POST", "/api/tasks", {
            "workspace_id": ws_id, "prompt": "MAKEFILE a report"})
        made_id = task.get("id") or ""
        made = wait_task(task_port, ws_id, made_id, ("done", "failed"), timeout=60)
        check("the file task finishes done", made.get("status") == "done",
              made.get("status"))
        arts = made.get("artifacts") or []
        check("the produced file is in the record",
              any(a.get("path") == "report.txt" for a in arts), arts)
        for item in arts:
            errs = schema_errors(item, {"$ref": "#/$defs/artifact_item"})
            check("an artifact item matches the schema", not errs, errs[:2])
        made_frames = read_stream(
            agent_port, "/api/turns/%s/events?since=0" % (made.get("turn_id") or ""))
        check_events("artifacts turn", made_frames)
        check("the stream carries an artifacts frame",
              any(f.get("type") == "artifacts" for f in made_frames),
              [f.get("type") for f in made_frames])

        # ---- confirm: waiting_confirmation -> confirm -> done ---------------
        status, task = qcall(task_port, "POST", "/api/tasks", {
            "workspace_id": ws_id, "prompt": "NEEDS_CONFIRMATION please"})
        wait_id = task.get("id") or ""
        waiting = wait_task(task_port, ws_id, wait_id,
                            ("waiting_confirmation", "done", "failed"), timeout=60)
        check("a task that asks the user waits",
              waiting.get("status") == "waiting_confirmation", waiting.get("status"))
        check("the question is in the task record",
              "delete the old build" in str(waiting.get("question") or ""),
              waiting.get("question"))
        status, answered = qcall(task_port, "POST",
                                 "/api/tasks/%s/confirm?workspace_id=%s" % (wait_id, ws_id),
                                 {"message": "yes, go ahead"})
        check("the user can answer a waiting task", status == 200, (status, answered))
        done2 = wait_task(task_port, ws_id, wait_id, ("done", "failed"), timeout=60)
        check("the confirmed task finishes done", done2.get("status") == "done",
              done2.get("status"))
        check("the answer reached the agent",
              "understood" in str(done2.get("result") or ""), done2.get("result"))

        # ---- cancel: POST /api/tasks/{id}/cancel ----------------------------
        status, task = qcall(task_port, "POST", "/api/tasks", {
            "workspace_id": ws_id, "prompt": "SLOWME please"})
        slow_id = task.get("id") or ""
        running = wait_turn_id(task_port, ws_id, slow_id)
        slow_turn = running.get("turn_id") or ""
        check("the slow task has a turn handle", bool(slow_turn), running)
        status, cancelled = qcall(task_port, "POST",
                                  "/api/tasks/%s/cancel?workspace_id=%s" % (slow_id, ws_id))
        check("the task can be cancelled",
              status == 200 and cancelled.get("status") == "cancelled",
              (status, cancelled))
        turn = wait_turn(agent_port, slow_turn, timeout=30)
        check("the cancelled turn is not left running",
              turn.get("state") in ("stopped", "done", "failed"), turn.get("state"))
        errs = schema_errors(turn, {"$ref": "#/$defs/turn_status"})
        check("the cancelled turn status matches the schema", not errs, errs[:3])

        # ---- timeout: a short-leash queue stops the turn ---------------------
        short_port = free_port()
        short = start_queue(short_port, os.path.join(tmp, "tasks-short"),
                            "http://127.0.0.1:%d" % agent_port, chat_timeout=2.0)
        try:
            if not wait_health(short_port):
                print("the short-leash task server did not become healthy")
                return 1
            status, task = qcall(short_port, "POST", "/api/tasks", {
                "workspace_id": ws_id, "prompt": "STUCKME please"})
            stuck_id = task.get("id") or ""
            running = wait_turn_id(short_port, ws_id, stuck_id)
            stuck_turn = running.get("turn_id") or ""
            check("the stuck task has a turn handle", bool(stuck_turn), running)
            stuck = wait_task(short_port, ws_id, stuck_id, ("done", "failed"),
                              timeout=40)
            check("the task fails when it runs out of time",
                  stuck.get("status") == "failed", stuck.get("status"))
            check("the reason says it was the clock",
                  "time" in str(stuck.get("error") or "").lower(), stuck.get("error"))
            turn = wait_turn(agent_port, stuck_turn, timeout=30)
            check("the timed-out turn was stopped",
                  turn.get("state") in ("stopped", "done", "failed"), turn.get("state"))
            errs = schema_errors(turn, {"$ref": "#/$defs/turn_status"})
            check("the timed-out turn status matches the schema", not errs, errs[:3])
        finally:
            stop_proc(short)

        # ---- a queue restart takes a running turn over -----------------------
        status, task = qcall(task_port, "POST", "/api/tasks", {
            "workspace_id": ws_id, "prompt": "SLOWME please"})
        take_id = task.get("id") or ""
        running = wait_turn_id(task_port, ws_id, take_id)
        take_turn = running.get("turn_id") or ""
        check("the takeover task has a turn handle", bool(take_turn), running)
        stop_proc(queue)
        check("the queue is gone", queue.poll() is not None, queue.poll())
        status, still = call(agent_port, "GET", "/api/turns/" + take_turn)
        check("the turn keeps running without the queue",
              status == 200 and still.get("state") == "running", (status, still))
        queue = start_queue(task_port, data_dir, "http://127.0.0.1:%d" % agent_port)
        if not wait_health(task_port):
            print("the restarted task server did not become healthy")
            return 1
        done3 = wait_task(task_port, ws_id, take_id, ("done", "failed"), timeout=60)
        check("the restarted queue takes the running turn over",
              done3.get("status") == "done", done3.get("status"))
        check("the slow answer still lands on the record",
              done3.get("result") == "the slow answer", done3.get("result"))
        check("the handle survived the restart",
              (done3.get("turn_id") or "") == take_turn, done3.get("turn_id"))
        turn = wait_turn(agent_port, take_turn, timeout=30)
        errs = schema_errors(turn, {"$ref": "#/$defs/turn_status"})
        check("the taken-over turn status matches the schema", not errs, errs[:3])

        # ---- 4) mock agent + real queue: the chat_submit body --------------
        mock_features = {
            "async_turns": True, "turn_handles": True, "limits": True,
            "policy": True, "approvals": False, "idempotency": True,
            "exec_fence": True, "task_context": True, "task_reports": True,
            "turn_artifacts": True, "turn_checkpoint": True, "turn_recovery": True,
            "mcp": True, "request_id": True, "error_catalog": True,
        }
        mock_ws = os.path.join(tmp, "ws_mock_a")
        os.makedirs(mock_ws, exist_ok=True)
        chats = []
        mock_server = ThreadingHTTPServer(("127.0.0.1", 0),
                                          make_mock_agent(mock_features, chats, mock_ws))
        mock_server.daemon_threads = True
        threading.Thread(target=mock_server.serve_forever, daemon=True).start()
        mock_port = mock_server.server_address[1]
        mock_queue_port = free_port()
        mock_queue = start_queue(mock_queue_port, os.path.join(tmp, "tasks-mock-a"),
                                 "http://127.0.0.1:%d" % mock_port)
        try:
            if not wait_health(mock_queue_port):
                print("the queue for the mock agent did not become healthy")
                return 1
            status, health = qcall(mock_queue_port, "GET", "/api/health")
            check("the queue health carries the mock agent's features",
                  (health.get("agent_features") or {}).get("async_turns") is True,
                  health.get("agent_features"))
            status, task = qcall(mock_queue_port, "POST", "/api/tasks", {
                "workspace_id": "ws_mock", "prompt": "mock task",
                "title": "contract mock",
                "limits": {"max_iterations": 5},
                "policy": {"tools": ["toolkit_task", "toolkit_file"],
                           "exec": {"allow": ["echo *"], "deny": ["rm *"]}},
                "allow_paths": [tmp],
                "model_params": {"temperature": 0.2},
            })
            mock_task_id = task.get("id") or ""
            check("the mock task is accepted",
                  status == 200 and bool(mock_task_id), (status, task))
            mock_done = wait_task(mock_queue_port, "ws_mock", mock_task_id,
                                  ("done", "failed"), timeout=30)
            check("the mock task finishes done", mock_done.get("status") == "done",
                  mock_done.get("status"))
            check("the mock answer is on the record",
                  mock_done.get("result") == "mock answer", mock_done.get("result"))
            check("the queue sent the turn", len(chats) == 1, len(chats))
            sent = chats[0]["body"] if chats else {}
            errs = schema_errors(sent, {"$ref": "#/$defs/chat_submit"})
            check("the queue's POST /api/chat body matches chat_submit",
                  not errs, errs[:4])
            check("the submit is async", sent.get("async") is True, sent.get("async"))
            check("the submit names the task and carries its context",
                  sent.get("task_id") == mock_task_id and bool(sent.get("task_context")),
                  (sent.get("task_id"), sent.get("task_context")))
            check("the submit carries the task's budget",
                  sent.get("limits") == {"max_iterations": 5}, sent.get("limits"))
            check("the submit carries the tool whitelist",
                  sorted(sent.get("tools") or []) == ["toolkit_file", "toolkit_task"],
                  sent.get("tools"))
            check("the submit carries the command fence",
                  (sent.get("policy") or {}).get("exec", {}).get("allow") == ["echo *"],
                  sent.get("policy"))
            check("the submit carries the extra paths",
                  sent.get("allow_paths") == [tmp], sent.get("allow_paths"))
            check("the submit carries the model knobs",
                  sent.get("temperature") == 0.2, sent.get("temperature"))
            check("the submit carries the idempotency key",
                  sent.get("idempotency_key") == "task:%s:1" % mock_task_id,
                  sent.get("idempotency_key"))
            check("the submit names the queue's provider",
                  sent.get("provider") == "minimax", sent.get("provider"))
        finally:
            stop_proc(mock_queue)
            mock_server.shutdown()

        # ---- 5) degradation: exec_fence false -> a fenced task is not run ---
        degraded = dict(mock_features)
        degraded["exec_fence"] = False
        chats2 = []
        s2 = ThreadingHTTPServer(("127.0.0.1", 0),
                                 make_mock_agent(degraded, chats2,
                                                 os.path.join(tmp, "ws_mock_b")))
        s2.daemon_threads = True
        threading.Thread(target=s2.serve_forever, daemon=True).start()
        q2_port = free_port()
        q2 = start_queue(q2_port, os.path.join(tmp, "tasks-mock-b"),
                         "http://127.0.0.1:%d" % s2.server_address[1])
        try:
            if not wait_health(q2_port):
                print("the degraded-feature queue did not become healthy")
                return 1
            status, task = qcall(q2_port, "POST", "/api/tasks", {
                "workspace_id": "ws_mock", "prompt": "fenced task",
                "policy": {"exec": {"allow": ["echo *"]}}})
            fenced_id = task.get("id") or ""
            check("the fenced task is accepted",
                  status == 200 and bool(fenced_id), (status, task))
            failed = wait_task(q2_port, "ws_mock", fenced_id, ("done", "failed"),
                               timeout=30)
            check("a task with policy.exec is not run without exec_fence",
                  failed.get("status") == "failed", failed.get("status"))
            check("it says why it was not run",
                  failed.get("stop_reason") == "exec_fence_unsupported",
                  failed.get("stop_reason"))
            check("no turn was submitted to the agent", chats2 == [], len(chats2))
        finally:
            stop_proc(q2)
            s2.shutdown()

        # ---- 6) degradation: async_turns false -> the old one-stream chat ---
        legacy = dict(mock_features)
        legacy["async_turns"] = False
        legacy["turn_handles"] = False
        chats3 = []
        s3 = ThreadingHTTPServer(("127.0.0.1", 0),
                                 make_mock_agent(legacy, chats3,
                                                 os.path.join(tmp, "ws_mock_c")))
        s3.daemon_threads = True
        threading.Thread(target=s3.serve_forever, daemon=True).start()
        q3_port = free_port()
        q3 = start_queue(q3_port, os.path.join(tmp, "tasks-mock-c"),
                         "http://127.0.0.1:%d" % s3.server_address[1])
        try:
            if not wait_health(q3_port):
                print("the legacy queue did not become healthy")
                return 1
            status, task = qcall(q3_port, "POST", "/api/tasks", {
                "workspace_id": "ws_mock", "prompt": "legacy task"})
            legacy_id = task.get("id") or ""
            legacy_done = wait_task(q3_port, "ws_mock", legacy_id,
                                    ("done", "failed"), timeout=30)
            check("an agent without async_turns still runs a task",
                  legacy_done.get("status") == "done", legacy_done.get("status"))
            sent3 = chats3[0]["body"] if chats3 else {}
            check("the legacy call is the old one-stream chat",
                  len(chats3) == 1 and "async" not in sent3,
                  sent3.get("async") if sent3 else None)
        finally:
            stop_proc(q3)
            s3.shutdown()
    finally:
        stop_proc(queue)
        try:
            agent.terminate()
            agent.wait(timeout=10)
        except Exception:
            agent.kill()
        provider.shutdown()

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
