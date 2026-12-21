#!/usr/bin/env python3
"""Smoke test for the tool contract: the schema is checked before the call.

Every tool declares what its arguments look like (a JSON Schema, the same
shape the task contract uses - see docs/task-contract.schema.json). The
model is shown that schema, so the call is checked against it *before* the
tool runs: a call that does not fit it never runs, and the answer says what
was wrong with it - in the shape a caller can act on (a code, what happened,
what to send instead).

What is pinned here:

  * a legal call is not disturbed by the check (no regression);
  * a missing argument, a wrong type and an argument the tool does not have
    are each refused, with the field named;
  * the refusal carries a code and a hint - and the hint says what to do;
  * the refusal reaches the program too: the tool_result event carries the
    same code, and GET /api/tool-errors lists the whole catalog;
  * the exec fence answers in the same shape.

Usage: python3 tests/smoke_tool_schema.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler
from harness import free_port, wait_health

try:
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Provider(BaseHTTPRequestHandler):
    """A mock model that calls the tool the user asked for."""

    def log_message(self, *args):
        pass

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
        # The user's message is found by role, not by position.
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
        if not [m for m in messages if m.get("role") == "tool"]:
            self._call_from(text)
            return
        # The tool answered: repeat what it said.
        result = ""
        for m in messages:
            if m.get("role") == "tool":
                result = str(m.get("content") or "")
        self._text("the tool said: " + result[:200])
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

    def _call_from(self, text):
        """The call the user asked for. The message is JSON: {"tool":..,"args":{..}}."""
        try:
            spec = json.loads(text)
        except ValueError:
            spec = {"tool": "toolkit_file", "args": {"op": "stat", "path": "nothing.txt"}}
        self._tool_call(spec.get("tool") or "toolkit_file",
                        spec.get("args") or {}, "call_1")


def request(port, method, path, body=None, timeout=60):
    head = {"Content-Type": "application/json"} if body is not None else {}
    payload = json.dumps(body).encode() if body is not None else None
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request(method, path, body=payload, headers=head)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        parsed = json.loads(raw or b"null")
    except ValueError:
        parsed = None
    return resp.status, parsed


def run_turn(port, ws_id, message, policy=None):
    """One turn; returns (status, frames)."""
    body = {"workspace_id": ws_id, "message": message, "provider": "mock", "model": "m"}
    if policy is not None:
        body["policy"] = policy
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    conn.request("POST", "/api/chat", body=json.dumps(body),
                 headers={"Content-Type": "application/json"})
    resp = conn.getresponse()
    frames = []
    try:
        while True:
            line = resp.readline()
            if not line:
                break
            line = line.strip()
            if not line.startswith(b"data: "):
                continue
            if line[6:] == b"[DONE]":
                break
            try:
                frames.append(json.loads(line[6:]))
            except ValueError:
                continue
    except OSError:
        pass
    finally:
        conn.close()
    return resp.status, frames


def tool_result_of(frames):
    for event in frames:
        if event.get("type") == "tool_result":
            return event
    return {}


def main():
    binary = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.join(REPO_ROOT, "build", "bin", "tea_agent")
    )
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    provider = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    provider.daemon_threads = True
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    provider_port = provider.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_schema_")
    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)
    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d/v1
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""" % (provider_port,))

    agent_port = free_port()
    agent = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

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
        _, listing = request(agent_port, "GET", "/api/workspaces")
        ws_id = listing["workspaces"][0]["id"]

        # ---- 1) a legal call is not disturbed ---------------------------
        status, frames = run_turn(agent_port, ws_id, json.dumps({
            "tool": "toolkit_file",
            "args": {"op": "write", "path": "hello.txt", "content": "hello"}}))
        event = tool_result_of(frames)
        check("the legal call ran", event.get("ok") is True, event.get("output"))
        check("the file was written", os.path.exists(os.path.join(ws_dir, "hello.txt")))
        check("a legal call carries no diagnostic", not event.get("error"), event.get("error"))

        # ---- 2) a missing argument is refused ---------------------------
        status, frames = run_turn(agent_port, ws_id, json.dumps({
            "tool": "toolkit_file", "args": {"op": "write", "content": "x"}}))
        event = tool_result_of(frames)
        output = str(event.get("output") or "")
        check("the call without 'path' did not run", event.get("ok") is False, output[:200])
        check("it says which argument is missing", "'path' is required" in output, output[:200])
        check("it carries the code of the complaint",
              (event.get("error") or {}).get("code") == "missing_argument", event.get("error"))
        check("it says what to do", "hint:" in output, output[:200])

        # ---- 3) a wrong type is refused ---------------------------------
        status, frames = run_turn(agent_port, ws_id, json.dumps({
            "tool": "toolkit_file",
            "args": {"op": "write", "path": "x.txt", "content": "x", "recursive": "yes"}}))
        event = tool_result_of(frames)
        output = str(event.get("output") or "")
        check("the call with a boolean as a string is refused",
              event.get("ok") is False, output[:200])
        check("it names the argument and the type it wanted",
              "'recursive'" in output and "boolean" in output, output[:200])
        check("it carries the type code",
              (event.get("error") or {}).get("code") == "bad_type", event.get("error"))

        # ---- 4) an argument the tool does not have ----------------------
        status, frames = run_turn(agent_port, ws_id, json.dumps({
            "tool": "toolkit_file",
            "args": {"op": "write", "path": "x.txt", "content": "x", "contnet": "typo"}}))
        event = tool_result_of(frames)
        output = str(event.get("output") or "")
        check("the call with an argument the tool does not have is refused",
              event.get("ok") is False, output[:200])
        check("it names the argument", "contnet" in output, output[:200])
        check("it lists the arguments the tool does take",
              "content" in output and "path" in output, output[:250])
        check("it carries the unknown-argument code",
              (event.get("error") or {}).get("code") == "unknown_argument", event.get("error"))

        # ---- 5) a value the tool does not accept ------------------------
        status, frames = run_turn(agent_port, ws_id, json.dumps({
            "tool": "toolkit_file", "args": {"op": "frobnicate", "path": "x.txt"}}))
        event = tool_result_of(frames)
        output = str(event.get("output") or "")
        check("the call with an unknown op is refused", event.get("ok") is False, output[:200])
        check("it lists the ops there are", "read" in output and "write" in output, output[:250])
        check("it carries the enum code",
              (event.get("error") or {}).get("code") == "bad_enum", event.get("error"))

        # ---- 6) the alias the tool reads is declared --------------------
        status, frames = run_turn(agent_port, ws_id, json.dumps({
            "tool": "toolkit_todo",
            "args": {"op": "set", "todos": [{"text": "step one", "status": "pending"}]}}))
        event = tool_result_of(frames)
        check("the 'todos' alias is a legal argument",
              event.get("ok") is True, str(event.get("output"))[:200])

        # ---- 7) the fence answers in the same shape --------------------
        status, frames = run_turn(
            agent_port, ws_id, json.dumps({
                "tool": "toolkit_exec", "args": {"command": "rm -rf /tmp/tea_schema_x"}}),
            policy={"exec": {"deny": ["rm -rf *"]}})
        event = tool_result_of(frames)
        output = str(event.get("output") or "")
        check("the fenced command is refused", event.get("ok") is False, output[:200])
        check("it carries the fence code",
              (event.get("error") or {}).get("code") in ("exec_fenced", "exec_not_allowed"),
              event.get("error"))
        check("the refusal says what to do instead", "hint:" in output, output[:200])

        # ---- 8) the catalog is readable by a program --------------------
        status, catalog = request(agent_port, "GET", "/api/tool-errors")
        check("GET /api/tool-errors answers", status == 200, status)
        entries = (catalog or {}).get("errors") or []
        check("the catalog has entries", len(entries) > 0, len(entries))
        codes = set(e.get("code") for e in entries)
        check("it knows the codes the tools answer with",
              {"missing_argument", "bad_type", "bad_enum", "unknown_argument",
               "exec_fenced"} <= codes, sorted(codes))
        check("every entry says what to do",
              all(isinstance(e.get("hint"), str) for e in entries))
        check("every entry says whether trying again makes sense",
              all(isinstance(e.get("retryable"), bool) for e in entries))
    finally:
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
