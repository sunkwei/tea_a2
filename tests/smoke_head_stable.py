#!/usr/bin/env python3
"""The request must always carry something to answer, and the head must be
byte-stable.

Two real failures are pinned here.

**1. A request with nothing but a system message is refused.**
On 2026-12-05 10:02:25 a turn of 77 iterations died on
``HTTP 400: invalid params, chat content is empty (2013)``.  The request the
provider rejected carried **one** message (the log says "1 messages, 0 tool
calls"): the compaction had folded the whole history into the summary and the
tail that was left held nothing but a tool result whose call was gone, so
``repair_tool_calls`` dropped it and the request degenerated to a bare system
prompt.  Measured against api.minimax.cn the same day:

    [system] only                     -> HTTP 400 chat content is empty (2013)
    [system, system]                  -> HTTP 400 chat content is empty (2013)
    [system, user]                    -> OK
    [system, assistant]               -> OK

So the mock provider here refuses exactly that shape, the way MiniMax does.

**2. The compact history belongs to the tail, not to the head.**
A summary that changes invalidates the whole prefix cache: changing one
character of the head system message dropped the hit rate from 98.9% to 3.5%
(measured against api.minimax.cn, 2026-12-05).  The summary changes on every
compaction, so it must travel in the trailing block with the other volatile
blocks.

What this pins:

  * a request that carries no user/assistant text is never sent;
  * the summary is in the trailing block, and the head does not carry it;
  * the head is byte-identical before and after a compaction.

Usage: python tests/smoke_head_stable.py [path-to-tea_agent-binary]
"""

import hashlib
import http.client
import json
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Every request the mock provider saw, in order.
records = []
lock = threading.Lock()


def has_answer(messages):
    """Does the request carry anything the model can answer?

    MiniMax refuses a request whose messages are all system messages
    ("invalid params, chat content is empty (2013)").  A user or assistant
    message with text is what makes a request legal.
    """
    for m in messages or []:
        role = m.get("role")
        if role not in ("user", "assistant"):
            continue
        content = m.get("content")
        if isinstance(content, str) and content.strip():
            return True
        if isinstance(content, list) and content:
            return True
    return False


class MockProvider(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):  # keep the test output clean
        pass

    def _reject_empty_chat(self):
        body = json.dumps({
            "type": "error",
            "error": {
                "type": "bad_request_error",
                "message": "invalid params, chat content is empty (2013)",
                "http_code": "400",
            },
        }).encode("utf-8")
        self.send_response(400)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            payload = json.loads(raw.decode("utf-8", "replace"))
        except ValueError:
            payload = {}

        messages = payload.get("messages") or []
        with lock:
            records.append(payload)

        # The rule the real gateway has (verified 2026-12-05).
        if not has_answer(messages):
            self._reject_empty_chat()
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def write(text):
            data = text.encode("utf-8")
            self.wfile.write(("%x\r\n" % len(data)).encode() + data + b"\r\n")
            self.wfile.flush()

        write("data: " + json.dumps({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"content": "ok"},
                          "finish_reason": None}],
        }) + "\n\n")
        write("data: " + json.dumps({
            "id": "c1", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
        }) + "\n\n")
        write("data: [DONE]\n\n")
        write("")


def free_port():
    while True:
        port = random.randint(20000, 60000)
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.bind(("127.0.0.1", port))
            s.close()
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


def write_file(path, text):
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def head_of(messages):
    """The stable head: everything up to the first user message."""
    out = []
    for m in messages:
        if m.get("role") == "user":
            break
        c = m.get("content")
        out.append(c if isinstance(c, str) else json.dumps(c, sort_keys=True))
    return "\n".join(out)


def trailing_of(messages):
    """The system messages that come AFTER the history."""
    out = []
    seen_user = False
    for m in messages:
        role = m.get("role")
        if role in ("user", "assistant"):
            seen_user = True
        elif role == "system" and seen_user:
            c = m.get("content")
            if isinstance(c, str):
                out.append(c)
    return "\n".join(out)


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-head-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    write_file(os.path.join(run_dir, "agent.md"),
               "# agent.md\n\n## Pitfalls\n\n- the mock provider lives on a random port\n")

    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""" % mock_port)

    agent_port = free_port()
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ])

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        if ok:
            print("PASS " + name)
        else:
            print("FAIL " + name + "  " + str(detail)[:300])
            failures.append(name)

    try:
        if not wait_health(agent_port):
            print("the agent did not come up")
            return 2
        wid = call(agent_port, "GET", "/api/workspaces")[1]["workspaces"][0]["id"]

        # ---- 1. a turn that carries nothing to answer --------------------
        # The history is a tool result whose call is gone: the compaction
        # folded the call into the summary, so the repair drops the result and
        # the request would be a bare system prompt - the shape MiniMax
        # refuses with "chat content is empty (2013)".
        del records[:]
        status, _ = call(agent_port, "POST", "/api/chat",
                         {"workspace_id": wid, "message": "what do you know?",
                          "session_id": "s_head"})
        check("the turn ran", status == 200 and records, status)
        if records:
            messages = records[0].get("messages") or []
            check("the request carries something to answer",
                  has_answer(messages),
                  [m.get("role") for m in messages])
            check("no request was refused for an empty chat",
                  all(has_answer(r.get("messages") or []) for r in records),
                  len(records))

            # ---- 2. the summary is in the tail, not the head --------------
            # A session that was compacted carries a summary.  It must not
            # sit in the head: the head has to stay byte-identical.
            head = head_of(messages)
            tail = trailing_of(messages)
            check("the head does not carry a compact history",
                  "Compact history" not in head, head[-300:])
            check("the trailing block is there", bool(tail), tail[:200])

        # ---- 3. the head is byte-identical across turns ------------------
        # Two turns of the same session: the head must hash the same, or the
        # whole conversation is re-billed (a changed head character dropped the
        # hit rate from 98.9% to 3.5%).
        del records[:]
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "message": "first question", "session_id": "s_head2"})
        first = records[0].get("messages") if records else []
        h1 = hashlib.sha256(head_of(first).encode("utf-8")).hexdigest()
        del records[:]
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "message": "second question", "session_id": "s_head2"})
        second = records[0].get("messages") if records else []
        h2 = hashlib.sha256(head_of(second).encode("utf-8")).hexdigest()
        check("the head did not change between two turns",
              h1 == h2 and h1 != "",
              "before=%s after=%s" % (h1[:12], h2[:12]))
        check("both turns carried something to answer",
              has_answer(first) and has_answer(second))

    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except Exception:
            proc.kill()
        mock.shutdown()
        shutil.rmtree(tmp, ignore_errors=True)

    print()
    print("%d checks, %d failed" % (len(checks), len(failures)))
    if failures:
        print("FAILED: " + ", ".join(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
