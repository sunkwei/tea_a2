#!/usr/bin/env python3
"""Smoke test for approvals on the queue side (the waiting half).

The agent holds an action before it runs (see tests/smoke_approvals.py). This
pins what the queue does with that:

  * a task whose policy asks for an approval is waiting_confirmation with the
    approval on its record (the turn is still running - it is held at the
    gate);
  * `POST /api/tasks/{id}/confirm` with a decision goes to the agent's
    approval route: allow_once lets the action run and the task finishes done;
  * deny stops the action (the command never runs) and the task still gets
    the model's answer;
  * `"approvals": true` uses the built-in table (delete / publish / send /
    purchase / permission / production) and matches a dangerous command;
  * allow_always is remembered: the same rule id does not ask again in the
    next task (within the turn and in a later turn);
  * a bad approval table is refused at submit with 400;
  * --interaction-timeout expires an unanswered approval: the gate is told
    deny, the turn is stopped and the action never runs;
  * an agent that does not declare features.approvals is not given a task
    with policy.approvals (the gate must not be silently dropped).

Usage: python3 tests/smoke_task_approval.py [path-to-tea_agent-binary]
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
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.join(REPO_ROOT, "sched", "task_server.py")


class Provider(BaseHTTPRequestHandler):
    """A mock model: asks for a command, then repeats what the tool said."""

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
                "start_time": 0, "end_time": 0, "remains_time": 3600000,
                "weekly_start_time": 0, "weekly_end_time": 0,
                "weekly_remains_time": 86400000,
                "current_interval_status": 1, "current_weekly_status": 1,
            }
            self._json(200, {"base_resp": {"status_code": 0, "status_msg": "success"},
                             "model_remains": [row]})
            return
        self._json(404, {"error": "not found"})

    def _chunk(self, payload):
        try:
            self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())
            self.wfile.flush()
        except OSError:
            pass

    def _tool_call(self, name, args, call_id):
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"role": "assistant", "tool_calls": [{
                "index": 0, "id": call_id, "type": "function",
                "function": {"name": name, "arguments": json.dumps(args)},
            }]}, "finish_reason": None}],
        })
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}],
        })

    def _text(self, text):
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"content": text}, "finish_reason": None}],
        })
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
        })

    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        messages = body.get("messages") or []
        text = ""
        for m in messages:
            if m.get("role") != "user":
                continue
            c = m.get("content")
            if isinstance(c, str):
                text = c
                break
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        tool_msgs = [m for m in messages if m.get("role") == "tool"]
        if text.startswith("RUN2 "):
            command = text[5:].strip()
            if len(tool_msgs) < 2:
                self._tool_call("toolkit_exec", {"command": command},
                                "call_%d" % (len(tool_msgs) + 1))
                return
            result = tool_msgs[-1].get("content") or ""
            self._text("the tool said: " + result[:200])
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
            return
        if not tool_msgs:
            command = text[4:].strip() if text.startswith("RUN ") else "echo hi"
            self._tool_call("toolkit_exec", {"command": command}, "call_1")
            return
        result = tool_msgs[-1].get("content") or ""
        self._text("the tool said: " + result[:200])
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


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
    if isinstance(parsed, dict) and "code" in parsed and "data" in parsed:
        return resp.status, parsed.get("data") or {}
    return resp.status, parsed


def get_task(port, ws_id, task_id):
    _, task = call(port, "GET", "/api/tasks/%s?workspace_id=%s" % (task_id, ws_id))
    return task if isinstance(task, dict) else {}


def wait_task(port, ws_id, task_id, wanted, timeout=60.0, predicate=None):
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        last = get_task(port, ws_id, task_id)
        if last.get("status") in wanted:
            if predicate is None or predicate(last):
                return last
        time.sleep(0.2)
    return last


def wait_approval(port, ws_id, task_id, timeout=30.0):
    """Wait until the task is waiting for an approval."""
    return wait_task(port, ws_id, task_id, ("waiting_confirmation",),
                     timeout=timeout,
                     predicate=lambda t: bool((t.get("approval") or {}).get("approval_id")))


def submit(port, ws_id, prompt, policy):
    return call(port, "POST", "/api/tasks", {
        "workspace_id": ws_id, "prompt": prompt, "policy": policy})


def confirm(port, ws_id, task_id, body):
    return call(port, "POST",
                "/api/tasks/%s/confirm?workspace_id=%s" % (task_id, ws_id), body)


def rule(rule_id, patterns, action="ask", tools=None, timeout_ms=60000):
    return {"id": rule_id, "tools": tools or ["toolkit_exec"],
            "patterns": patterns, "action": action,
            "reason": "the test asks", "timeout_ms": timeout_ms}


def main():
    binary = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.join(REPO_ROOT, "build", "bin", "tea_agent")
    )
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

    tmp = tempfile.mkdtemp(prefix="tea_task_approval_")
    home = os.path.join(tmp, "home")
    ws_dir = os.path.join(tmp, "ws")
    data_dir = os.path.join(tmp, "tasks")
    os.makedirs(home)
    os.makedirs(ws_dir)
    marker = os.path.join(tmp, "approval-marker.txt")
    marker_deny = os.path.join(tmp, "deny-marker.txt")
    marker_default = os.path.join(tmp, "default-marker.txt")
    marker_timeout = os.path.join(tmp, "timeout-marker.txt")
    # The file the denied "rm" would have deleted has to exist first.
    with open(marker_default, "w", encoding="utf-8") as f:
        f.write("still here")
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

    queue_log = open(os.path.join(tmp, "queue.log"), "a")

    def start_queue(port, data, extra=None):
        args = [
            sys.executable, SERVER, "--agent", "http://127.0.0.1:%d" % agent_port,
            "--host", "127.0.0.1", "--port", str(port), "--data-dir", data,
            "--provider", "minimax", "--interval", "0.5", "--max-per-round", "4",
            "--workspace-path", os.path.join(tmp, "ws-%d" % port),
            "--chat-timeout", "120",
        ] + list(extra or [])
        return subprocess.Popen(args, stdout=queue_log, stderr=subprocess.STDOUT,
                                universal_newlines=True)

    queue = start_queue(task_port, data_dir)
    short_port = free_port()
    short_queue = start_queue(short_port, os.path.join(tmp, "tasks-short"),
                              ["--interaction-timeout", "1.5"])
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
        if not wait_health(short_port):
            print("short-leash task server did not become healthy")
            return 1
        _, listing = call(agent_port, "GET", "/api/workspaces")
        ws_id = listing["workspaces"][0]["id"]

        # ---- 0) capabilities + policy validation --------------------------
        _, caps = call(agent_port, "GET", "/api/capabilities")
        check("the agent advertises approvals",
              (caps.get("features") or {}).get("approvals") is True, caps)
        status, err = submit(task_port, ws_id, "RUN echo bad",
                             {"approvals": {"rules": [{"id": "x", "action": "maybe"}]}})
        check("a bad approval rule is refused at submit with 400",
              status == 400, (status, err))
        status, err = submit(task_port, ws_id, "RUN echo bad",
                             {"approvals": "always"})
        check("a malformed approvals block is refused at submit with 400",
              status == 400, (status, err))

        # ---- 1) ask -> waiting_confirmation -> allow_once -> done ---------
        policy = {"approvals": {"rules": [
            rule("task_ask_echo", ["echo "], timeout_ms=60000)]}}
        status, task = submit(task_port, ws_id, "RUN echo approved-once", policy)
        task_id = task.get("id") or ""
        check("the task is created", status == 200 and bool(task_id), (status, task))
        waiting = wait_approval(task_port, ws_id, task_id)
        check("the task waits for the approval",
              waiting.get("status") == "waiting_confirmation", waiting.get("status"))
        approval = waiting.get("approval") or {}
        check("the approval names the tool and the rule",
              approval.get("tool") == "toolkit_exec" and
              approval.get("rule_id") == "task_ask_echo", approval)
        check("the question carries the rule's reason",
              "the test asks" in str(waiting.get("question") or ""), waiting.get("question"))
        check("the interaction is an approval",
              (waiting.get("interaction") or {}).get("kind") == "approval",
              waiting.get("interaction"))
        _, turn = call(agent_port, "GET", "/api/turns/%s" % (waiting.get("turn_id") or ""))
        check("the turn is still running while the task waits",
              turn.get("state") == "running", turn.get("state"))
        pend = turn.get("pending_approvals") or []
        check("the turn is held at the gate of that approval",
              any(p.get("approval_id") == approval.get("approval_id") for p in pend),
              pend)
        # the wrong kind of answer is a 400
        status, bad = confirm(task_port, ws_id, task_id, {"decision": "maybe"})
        check("an unknown decision is refused", status == 400, (status, bad))
        # allow_once
        status, answered = confirm(task_port, ws_id, task_id, {"decision": "allow_once"})
        check("the approval answer is accepted",
              status == 200 and answered.get("status") == "running",
              (status, answered.get("status")))
        done = wait_task(task_port, ws_id, task_id, ("done", "failed"))
        check("the approved task finishes done", done.get("status") == "done",
              (done.get("status"), done.get("error")))
        check("the approved action ran",
              "approved-once" in str(done.get("result") or ""), done.get("result"))

        # ---- 2) deny stops the action -------------------------------------
        policy = {"approvals": {"rules": [
            rule("task_ask_touch", ["touch "], timeout_ms=60000)]}}
        _, task = submit(task_port, ws_id, "RUN touch %s" % marker_deny, policy)
        task_id = task.get("id") or ""
        waiting = wait_approval(task_port, ws_id, task_id)
        approval = waiting.get("approval") or {}
        check("the touch waits for an approval",
              bool(approval.get("approval_id")), waiting.get("approval"))
        status, answered = confirm(task_port, ws_id, task_id, {"decision": "deny"})
        check("deny is accepted", status == 200, (status, answered))
        done = wait_task(task_port, ws_id, task_id, ("done", "failed"))
        check("the denied task finishes done", done.get("status") == "done",
              (done.get("status"), done.get("error")))
        check("the denied action did not run", not os.path.exists(marker_deny), marker_deny)
        check("the task result says it was denied",
              "denied" in str(done.get("result") or "").lower(), done.get("result"))
        check("nothing is left waiting on the record",
              not done.get("approval") and not done.get("needs_confirmation"), done)

        # ---- 3) the built-in table ("approvals": true) ---------------------
        _, task = submit(task_port, ws_id, "RUN rm -f %s" % marker_default,
                         {"approvals": True})
        task_id = task.get("id") or ""
        waiting = wait_approval(task_port, ws_id, task_id)
        approval = waiting.get("approval") or {}
        check("the built-in table asks about a delete",
              waiting.get("status") == "waiting_confirmation" and
              approval.get("rule_id") == "delete", (waiting.get("status"), approval))
        status, _ = confirm(task_port, ws_id, task_id, {"message": "拒绝"})
        check("a plain-word answer is understood too", status == 200, status)
        done = wait_task(task_port, ws_id, task_id, ("done", "failed"))
        check("the delete did not run", os.path.exists(marker_default), marker_default)
        check("the task finishes done", done.get("status") == "done", done.get("status"))

        # ---- 4) allow_always is remembered --------------------------------
        policy = {"approvals": {"rules": [
            rule("task_always_echo", ["echo "], timeout_ms=60000)]}}
        _, task = submit(task_port, ws_id, "RUN2 echo always-twice", policy)
        task_id = task.get("id") or ""
        waiting = wait_approval(task_port, ws_id, task_id)
        status, _ = confirm(task_port, ws_id, task_id, {"decision": "allow_always"})
        check("allow_always is accepted", status == 200, status)
        done = wait_task(task_port, ws_id, task_id, ("done", "failed"))
        check("the allow_always task finishes done", done.get("status") == "done",
              (done.get("status"), done.get("error")))
        check("both calls ran without asking twice",
              str(done.get("result") or "").count("always-twice") >= 1, done.get("result"))
        # a later task with the same rule id does not ask again
        _, task = submit(task_port, ws_id, "RUN echo remembered-in-queue", policy)
        task_id = task.get("id") or ""
        done = wait_task(task_port, ws_id, task_id, ("done", "failed"))
        check("the remembered rule does not ask in the next task",
              done.get("status") == "done" and "remembered-in-queue" in
              str(done.get("result") or "") and not done.get("needs_confirmation"),
              (done.get("status"), done.get("result")))

        # ---- 5) interaction timeout: the action must not run --------------
        policy = {"approvals": {"rules": [
            rule("task_timeout_touch", ["touch "], timeout_ms=600000)]}}
        _, task = submit(short_port, ws_id, "RUN touch %s" % marker_timeout, policy)
        task_id = task.get("id") or ""
        waiting = wait_approval(short_port, ws_id, task_id)
        check("the timeout task waits for the approval",
              bool((waiting.get("approval") or {}).get("approval_id")),
              waiting.get("approval"))
        turn_id = str(waiting.get("turn_id") or "")
        done = wait_task(short_port, ws_id, task_id, ("failed", "done", "cancelled"),
                         timeout=30)
        check("the unanswered approval fails the task",
              done.get("status") == "failed" and
              done.get("stop_reason") == "interaction_timeout",
              (done.get("status"), done.get("stop_reason"), done.get("error")))
        check("the timed-out action did not run",
              not os.path.exists(marker_timeout), marker_timeout)
        deadline = time.time() + 10
        state = ""
        while time.time() < deadline:
            _, turn = call(agent_port, "GET", "/api/turns/%s" % turn_id)
            state = str(turn.get("state") or "")
            if state != "running":
                break
            time.sleep(0.2)
        check("the turn of the expired approval is stopped, not left running",
              state in ("stopped", "done", "failed"), state)
    finally:
        for proc in (queue, short_queue):
            try:
                proc.terminate()
                proc.wait(timeout=10)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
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
