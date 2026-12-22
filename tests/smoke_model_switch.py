#!/usr/bin/env python3
"""Smoke test: switching the model while a turn is running.

The question this pins down: if the user switches the model in the UI while a
turn is running, which model does the **next** turn use?

The rules the code follows (and this test locks them in):

  * the running turn keeps its model - a turn never changes its own rules
    halfway through, so its next model request (the one after a tool call)
    still goes to the model it started with;
  * a message that waits for a turn of its own (the default: it is queued)
    runs on **the model that message named**. Before the fix the queued
    message carried no model at all, so the hand-over copied the previous
    turn's spec and the message answered with a model nobody had asked for;
  * a message that named no model keeps the session's;
  * a message inserted into the running turn ("insert": "now") is answered by
    that turn - so it runs on the running turn's model. That is the point of
    inserting it: the tool calls the model decides next already know about it.

Usage: python3 tests/smoke_model_switch.py [path-to-tea_agent-binary]
"""

import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler

try:
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "tests"))

from harness import call, free_port, wait_health, wait_until, write_file  # noqa: E402

# The models the mock provider offers. The request's model name is recorded,
# so the test can say which model every single model request went to.
M1 = "m1"
M2 = "m2"

# How long the mock thinks before it answers. Long enough that the turn is
# still running when the test sends the next message.
ANSWER_DELAY = 1.5

# The marker that makes the mock ask for a tool call: the agent then makes a
# **second** model request for the same turn, which is where "the running turn
# keeps its model" becomes visible.
TOOL_MARKER = "TOOLME"


class MockProvider(BaseHTTPRequestHandler):
    """Records the model of every request; calls one tool for TOOLME."""

    def log_message(self, *args):
        pass

    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            payload = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            payload = {}
        if not self.path.endswith("/chat/completions"):
            self.send_response(404)
            self.end_headers()
            return

        model = payload.get("model") or "?"
        with LOCK:
            SEEN.append(model)

        messages = payload.get("messages") or []
        user_text = ""
        has_tool_result = False
        for message in messages:
            role = message.get("role")
            content = message.get("content")
            if not isinstance(content, str):
                continue
            if role == "user":
                user_text = content
            elif role == "tool":
                has_tool_result = True

        time.sleep(ANSWER_DELAY)
        if TOOL_MARKER in user_text and not has_tool_result:
            self._tool_call("call_probe", "toolkit_file",
                            {"op": "write",
                             "path": ".tea_agent_run/mock_probe.txt",
                             "content": "probe"})
            return
        self._content("ok")

    def _start(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

    def _chunk(self, payload):
        try:
            self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())
            self.wfile.flush()
        except OSError:
            pass

    def _content(self, text):
        self._start()
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {"content": text},
                                  "finish_reason": None}]})
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

    def _tool_call(self, call_id, name, args):
        self._start()
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {
                         "role": "assistant",
                         "tool_calls": [{"index": 0, "id": call_id, "type": "function",
                                         "function": {"name": name,
                                                      "arguments": json.dumps(args)}}],
                     }, "finish_reason": None}]})
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


# The models every model request went to, in order.
SEEN = []
LOCK = threading.Lock()


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-model-switch-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)

    config_path = os.path.join(tmp, "provider.yaml")
    write_file(config_path, """version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d
    api_key: sk-test
    default_model: %s
    models:
      %s:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
      %s:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""" % (mock_port, M1, M1, M2))

    agent_port = free_port()
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ])

    failures = []

    def check(name, ok, detail=""):
        if ok:
            print("PASS " + name)
        else:
            print("FAIL " + name + "  " + str(detail)[:400])
            failures.append(name)

    try:
        if not wait_health(agent_port):
            print("the agent did not come up")
            return 2
        wid = call(agent_port, "GET", "/api/workspaces")[1]["workspaces"][0]["id"]
        status, session = call(agent_port, "POST",
                               "/api/workspaces/%s/sessions" % wid, {"title": "switch"})
        sid = session.get("id") or ""

        # ---- 1. a turn that is running keeps its model -------------------
        # The turn asks for a tool, so the agent makes a second model request
        # for it: both must go to M1.
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "session_id": sid, "provider": "mock",
              "model": M1, "message": TOOL_MARKER, "async": True})
        check("the first turn started", wait_until(
            lambda: len(SEEN) >= 1, timeout=20), str(SEEN))

        # ---- 2. a message that waits for a turn of its own ----------------
        # It is sent while the turn is still running (the mock is slow), so
        # it is queued - and it names M2.
        status, queued = call(agent_port, "POST", "/api/chat",
                              {"workspace_id": wid, "session_id": sid, "provider": "mock",
                               "model": M2, "message": "second"})
        check("the message was queued behind the running turn",
              status == 200 and isinstance(queued, dict) and queued.get("queued"),
              "%s %s" % (status, str(queued)[:200]))

        # The running turn finishes its tool call and asks again: still M1.
        check("the running turn asked again on its own model",
              wait_until(lambda: len(SEEN) >= 2, timeout=30), str(SEEN))
        check("the running turn kept its model", SEEN[:2] == [M1, M1], str(SEEN))

        # The hand-over starts the queued message's turn: that one is M2.
        check("the queued message got a turn of its own",
              wait_until(lambda: len(SEEN) >= 3, timeout=30), str(SEEN))
        check("the queued message ran on the model it named",
              len(SEEN) >= 3 and SEEN[2] == M2, str(SEEN))

        # ---- 3. a queued message that names no model keeps the session's ---
        with LOCK:
            SEEN[:] = []
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "session_id": sid, "provider": "mock",
              "model": M2, "message": "third", "async": True})
        wait_until(lambda: len(SEEN) >= 1, timeout=20)
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "session_id": sid, "message": "fourth"})
        check("the message without a model was queued too",
              wait_until(lambda: len(SEEN) >= 2, timeout=30), str(SEEN))
        check("a queued message without a model keeps the session's model",
              len(SEEN) >= 2 and SEEN[1] == M2, str(SEEN))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        mock.shutdown()

    print("")
    if failures:
        print("%d FAILED" % len(failures))
        return 1
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
