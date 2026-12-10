#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Smoke test for the guard against a model going in circles.

A turn is a loop: the model asks for a tool, the tool answers, the model looks
at the answer and asks for the next tool. The loop ends when the model answers
with text - that text is the turn's **final answer**.

One thing can cut the loop short, and it has to leave a final message behind
(otherwise the conversation looks like the agent went mute and the user has to
send another message to find out what happened):

  * the model makes the **same call with the same result** too many times in a
    row (same tool, same arguments, same answer - `settings.max_identical_outputs`,
    default 3, 0 = off).

The guard is **two-staged**, because the kernel cannot tell two things apart:
the model going in circles, and the model *waiting* for something that has not
changed yet (a build that is still compiling, a port that is not up yet - the
same command, and for a few rounds the very same bytes back). Those look
identical from here. The **model** knows which one it is, so the first time the
streak reaches the threshold the agent tells the model what it sees and asks it
to make the wait visible (put a timestamp or a counter into the command, or
watch a different signal). Only a model that repeats the identical call with the
identical result *after being told* is really going in circles, and only then
does the turn stop.

What must **not** be stopped: the same call whose answer keeps changing. Polling
a build log, waiting for a port to come up, retrying a flaky service - same
tool, same arguments, a different answer every time. That is waiting, not
spinning, and it runs to the model's own answer.

What is pinned here:

  * the model is **warned first** (the notice reaches its next request) and the
    turn goes on;
  * a model that waits and then changes its approach - makes the wait visible -
    finishes the turn with its own answer: **not** stopped;
  * a model that repeats the identical call with the identical result after the
    warning stops the turn - one round later than before;
  * the conversation ends with an assistant message that says the model was
    repeating itself, and that message is in the session file;
  * the `done` event carries `repeated_output` and `stop_reason:
    "repeated_output"`, and the trajectory records both;
  * the same call with a changing result is not stopped - the turn ends with the
    model's own answer;
  * the threshold is a setting: 2 stops after two rounds, 0 turns the guard off
    (the budget is still there);
  * a long turn of *different* calls (61 iterations) ends with a normal answer.

Usage: python3 tests/smoke_repeat_guard.py [path-to-tea-agent-binary]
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

    class ThreadingHTTPServer(HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# How many iterations the "varying" mock does before it finally answers.
VARY_ITERATIONS = 61
# `repeat_n` / `poll`: tool results before the model answers.
REPEAT_N = 5
POLL_ITERATIONS = 6


class MockProvider(BaseHTTPRequestHandler):
    """The model, in four moods.

    `repeat`    always the same tool call, and the same result - it is stuck;
    `repeat_n`  the same call `REPEAT_N` times, then the answer (used with the
                guard turned off);
    `poll`      the same call every time, but the tool's answer changes: the
                mock rewrites the file the model reads before each request;
    `wait`      the same call with the same answer, over and over - the model
                is waiting for something that has not changed yet. It reads the
                warning the agent sent and then makes the wait visible (a
                different command, so the answer differs) - the turn must go on;
    `vary`      a different call every time (a long, healthy turn).
    """

    mode = "repeat"
    ws_dir = ""
    poll_path = "counter.txt"
    # Did the agent's warning reach the model? (mode `wait`)
    warned = False

    def log_message(self, *args):
        pass

    def _read_json(self):
        length = int(self.headers.get("Content-Length", "0"))
        return json.loads(self.rfile.read(length) or b"{}")

    def _chunk(self, payload):
        try:
            self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())
            self.wfile.flush()
        except OSError:
            pass

    def _content(self, text):
        self._chunk({"id": "c", "choices": [{"index": 0, "delta": {"content": text},
                                             "finish_reason": None}]})
        self._chunk({"id": "c", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})

    def _tool_call(self, cid, name, arguments):
        self._chunk({
            "id": "c",
            "choices": [{
                "index": 0,
                "delta": {
                    "role": "assistant",
                    "tool_calls": [{
                        "index": 0, "id": cid, "type": "function",
                        "function": {"name": name, "arguments": json.dumps(arguments)},
                    }],
                },
                "finish_reason": None,
            }],
        })
        self._chunk({"id": "c", "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})

    def do_POST(self):
        if not self.path.endswith("/chat/completions"):
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        payload = self._read_json()
        msgs = payload.get("messages") or []
        # How many tools have already answered in this turn: that is the
        # iteration number (the first request has none).
        done_tools = len([m for m in msgs if m.get("role") == "tool"])
        # The agent's notice about a repetition travels in the trailing context
        # block, so it is visible in the request the model is answering.
        if any("repeat notice" in str(m.get("content") or "") for m in msgs):
            MockProvider.warned = True

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if MockProvider.mode == "vary":
            if done_tools >= VARY_ITERATIONS:
                self._content("做完了。")
                return
            self._tool_call("c%d" % done_tools, "toolkit_exec", {"command": "echo %d" % done_tools})
            return
        if MockProvider.mode == "poll":
            if done_tools >= POLL_ITERATIONS:
                self._content("等到了，做完了。")
                return
            # The same call every time; the file says something new every time.
            with open(os.path.join(MockProvider.ws_dir, MockProvider.poll_path),
                      "w", encoding="utf-8") as fh:
                fh.write("tick %d\n" % done_tools)
            self._tool_call("poll%d" % done_tools, "toolkit_file",
                            {"op": "read", "path": MockProvider.poll_path})
            return
        if MockProvider.mode == "wait":
            if MockProvider.warned:
                # It was told: make the wait visible, so the answer differs and
                # the streak is broken. Then it finishes the work.
                if done_tools >= 5:
                    self._content("等到了，做完了。")
                    return
                self._tool_call("wait%d" % done_tools, "toolkit_exec",
                                {"command": "echo tick %d" % done_tools})
                return
            # Before the warning: the same call, and the same answer, again and
            # again - it is waiting for something that has not changed yet.
            self._tool_call("same", "toolkit_exec", {"command": "echo tick"})
            return
        if MockProvider.mode == "repeat_n":
            if done_tools >= REPEAT_N:
                self._content("做完了。")
                return
            self._tool_call("same", "toolkit_exec", {"command": "echo tick"})
            return
        # repeat: the same call, and the same result, over and over
        self._tool_call("same", "toolkit_exec", {"command": "echo tick"})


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


def call(port, method, path, body=None, timeout=60):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    payload = None
    headers = {}
    if body is not None:
        payload = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    conn.request(method, path, body=payload, headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        return resp.status, json.loads(raw or b"null")
    except ValueError:
        return resp.status, {"raw": raw.decode("utf-8", "replace")}


def run_turn(port, workspace_id, session_id, message="go", timeout=300):
    body = {"workspace_id": workspace_id, "session_id": session_id, "message": message}
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request("POST", "/api/chat", body=json.dumps(body),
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


def write_settings(ws_dir, guard):
    """The workspace's own settings.yaml - how many identical rounds are too many."""
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    os.makedirs(run_dir, exist_ok=True)
    path = os.path.join(run_dir, "settings.yaml")
    if guard is None:
        if os.path.exists(path):
            os.remove(path)
        return
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("settings:\n  max_identical_outputs: %d\n" % guard)


def new_session(port, wid, title):
    _, sess = call(port, "POST", "/api/workspaces/%s/sessions" % wid, {"title": title})
    return sess["id"]


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_repeat_guard_")
    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)
    MockProvider.ws_dir = ws_dir

    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_port = mock.server_address[1]

    port = free_port()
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

        # ---- the guard's knob is reported, with the default ----------------
        _, providers = call(port, "GET", "/api/providers")
        settings = providers.get("settings") or {}
        check("the settings say how many identical rounds are too many",
              settings.get("max_identical_outputs") == 3, settings)

        # ---- the same call with the same result stops the turn -------------
        MockProvider.mode = "repeat"
        sid = new_session(port, wid, "repeat")
        events = run_turn(port, wid, sid, "go")
        done = [e for e in events if e.get("type") == "done"]
        check("the turn ends", bool(done), [e.get("type") for e in events][-6:])
        check("the turn stopped on the very round it always stopped on",
              done and done[0].get("iterations") == 3,
              done[0].get("iterations") if done else None)
        warned = [e for e in events if e.get("type") == "repeat_warning"]
        check("it was warned one round before it was stopped",
              bool(warned), warned[:1])
        check("the done event says the model repeated itself",
              done and done[0].get("repeated_output") is True, done[0] if done else None)
        check("the done event gives the reason",
              done and done[0].get("stop_reason") == "repeated_output",
              done[0].get("stop_reason") if done else None)
        check("the done event says what repeated",
              done and "toolkit_exec" in str(done[0].get("repeated_detail") or ""),
              done[0].get("repeated_detail") if done else None)
        repeated = [e for e in events if e.get("type") == "repeated_output"]
        check("the client is told about the repetition", bool(repeated), repeated[:1])

        _, detail = call(port, "GET", "/api/sessions/%s" % sid)
        messages = detail.get("messages") or []
        last = messages[-1] if messages else {}
        check("the conversation ends with an assistant message",
              last.get("role") == "assistant", last.get("role"))
        note = str(last.get("content") or "")
        check("the message says the model was repeating itself",
              "相同的结果" in note or "原地打转" in note, note[:200])
        check("the message says the turn stopped there", "到此为止" in note, note[:200])
        check("the message says it had been told before",
              "提醒" in note, note[:200])

        _, turns = call(port, "GET", "/api/sessions/%s/trajectory" % sid)
        rows = turns if isinstance(turns, list) else []
        check("the trajectory records the repetition",
              rows and rows[0].get("repeated_output") is True, rows[0] if rows else rows)
        check("the trajectory records the reason",
              rows and rows[0].get("stop_reason") == "repeated_output",
              rows[0].get("stop_reason") if rows else rows)

        # ---- the same call, the same answer: waiting, not spinning -------
        MockProvider.mode = "wait"
        MockProvider.warned = False
        sid = new_session(port, wid, "wait")
        events = run_turn(port, wid, sid, "wait for it")
        done = [e for e in events if e.get("type") == "done"]
        check("a waiting turn ends", bool(done), [e.get("type") for e in events][-4:])
        check("the model was warned about the repetition",
              MockProvider.warned, "the notice never reached the model")
        warned = [e for e in events if e.get("type") == "repeat_warning"]
        check("the client is told about the warning", bool(warned), warned[:1])
        check("waiting was not mistaken for going in circles",
              done and not done[0].get("repeated_output"),
              done[0].get("repeated_output") if done else None)
        check("and the turn did not stop for it",
              done and done[0].get("stop_reason") != "repeated_output",
              done[0].get("stop_reason") if done else None)
        _, detail = call(port, "GET", "/api/sessions/%s" % sid)
        last = (detail.get("messages") or [{}])[-1]
        check("it ends with the model's own answer",
              last.get("role") == "assistant" and "做完了" in str(last.get("content") or ""),
              str(last)[:160])
        _, turns = call(port, "GET", "/api/sessions/%s/trajectory" % sid)
        rows = turns if isinstance(turns, list) else []
        check("the trajectory does not record a repetition",
              rows and not rows[0].get("repeated_output"), rows[0] if rows else rows)

        # ---- the same call, a changing result: that is polling, not spinning
        MockProvider.mode = "poll"
        sid = new_session(port, wid, "poll")
        events = run_turn(port, wid, sid, "wait for it")
        done = [e for e in events if e.get("type") == "done"]
        check("a polling turn ends", bool(done), [e.get("type") for e in events][-4:])
        check("polling was not mistaken for going in circles",
              done and not done[0].get("repeated_output"),
              done[0].get("repeated_output") if done else None)
        check("it polled as many times as it wanted",
              done and done[0].get("iterations") == POLL_ITERATIONS + 1,
              done[0].get("iterations") if done else None)
        _, detail = call(port, "GET", "/api/sessions/%s" % sid)
        last = (detail.get("messages") or [{}])[-1]
        check("it ends with the model's own answer",
              last.get("role") == "assistant" and "做完了" in str(last.get("content") or ""),
              str(last)[:160])

        # ---- the threshold is a setting: 2 is enough -----------------------
        write_settings(ws_dir, 2)
        MockProvider.mode = "repeat"
        sid = new_session(port, wid, "two")
        events = run_turn(port, wid, sid, "go")
        done = [e for e in events if e.get("type") == "done"]
        check("a lower threshold stops the turn sooner",
              done and done[0].get("iterations") == 2,
              done[0].get("iterations") if done else None)
        check("and the reason is the same",
              done and done[0].get("stop_reason") == "repeated_output",
              done[0].get("stop_reason") if done else None)
        _, detail = call(port, "GET", "/api/sessions/%s" % sid)
        note = str(((detail.get("messages") or [{}])[-1]).get("content") or "")
        check("the message names the threshold in force", "连续 2 次" in note, note[:200])

        # ---- 0 turns the guard off: the budget is all that is left ---------
        write_settings(ws_dir, 0)
        MockProvider.mode = "repeat_n"
        sid = new_session(port, wid, "off")
        events = run_turn(port, wid, sid, "go")
        done = [e for e in events if e.get("type") == "done"]
        check("with the guard off the turn is not stopped",
              done and not done[0].get("repeated_output"),
              done[0].get("repeated_output") if done else None)
        check("it ran the whole way to the model's answer",
              done and done[0].get("iterations") == REPEAT_N + 1,
              done[0].get("iterations") if done else None)
        _, detail = call(port, "GET", "/api/sessions/%s" % sid)
        last = (detail.get("messages") or [{}])[-1]
        check("it ends with the model's own answer",
              last.get("role") == "assistant" and "做完了" in str(last.get("content") or ""),
              str(last)[:160])
        write_settings(ws_dir, None)

        # ---- a long turn of different calls still ends normally ------------
        MockProvider.mode = "vary"
        sid = new_session(port, wid, "long")
        events = run_turn(port, wid, sid, "keep going")
        done = [e for e in events if e.get("type") == "done"]
        check("a long turn ends", bool(done), [e.get("type") for e in events][-4:])
        # VARY_ITERATIONS tool calls, then one more request that answers with
        # text: the turn counts every model request.
        check("it ran past the old 50-iteration cap",
              done and done[0].get("iterations") == VARY_ITERATIONS + 1,
              done[0].get("iterations") if done else None)
        check("it was not cut short by the repetition guard",
              done and not done[0].get("repeated_output"), done[0] if done else None)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        mock.shutdown()

    print("")
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
