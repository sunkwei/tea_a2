#!/usr/bin/env python3
"""The tail block: what is volatile must not sit in the head.

docs/memory-design.md §4.2 sets three rules for the prompt shape:

  1. the head carries only the stable parts (persona, role, environment);
  2. everything that changes during a session (the notes, the catalog of the
     knowledge pages, the task list, agent.md) travels in ONE trailing
     message, so changing it invalidates the tail of the cache and not the
     whole conversation;
  3. a gateway that refuses a system message after the history gets the
     block folded back into the head, and the turn still finishes.

This pins those three rules. It is the guard that was missing: when the
tail block landed, eight test files that used to be green went red, because
they all assumed the last message was the user's, or that the first system
message carried agent.md. Nothing checked the shape itself.

Usage: python tests/smoke_memory_tail_block.py [path-to-tea_agent-binary]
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

try:
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Every request the mock provider saw, in order.
records = []
# Set by the test: when true, the mock refuses any request that carries a
# system message AFTER the history - the gateway that forces rule 3.
refuse_trailing = False


class MockProvider(BaseHTTPRequestHandler):
    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            payload = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            payload = {}
        records.append(payload)

        messages = payload.get("messages") or []
        if refuse_trailing:
            # A system message after a user/assistant message: this gateway
            # does not take it.
            seen_user = False
            for m in messages:
                role = m.get("role")
                if role in ("user", "assistant"):
                    seen_user = True
                elif role == "system" and seen_user:
                    self._reject()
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
            return True
        except OSError:
            return False

    def _done(self):
        try:
            self.wfile.write(b"data: [DONE]\n\n")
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
        self._done()

    def _reject(self):
        body = json.dumps({"error": {"message": "a system message may not follow "
                                                      "the history",
                                      "type": "invalid_request_error"}}).encode()
        self.send_response(400)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):  # keep the test output clean
        pass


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


def user_text(messages):
    """The text of the user's message - found by role, NOT by position.

    Finding it by position is what broke when the tail block landed: the
    last message is the tail block now, not the user.
    """
    for m in messages:
        if m.get("role") == "user":
            c = m.get("content")
            if isinstance(c, str):
                return c
    return ""


def first_system(messages):
    for m in messages:
        if m.get("role") == "system":
            c = m.get("content")
            if isinstance(c, str):
                return c
            return ""
    return ""


def trailing_system(messages):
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
    return out


def head_prefix(messages):
    """The stable head: everything up to the first user message."""
    out = []
    for m in messages:
        if m.get("role") == "user":
            break
        c = m.get("content")
        out.append(c if isinstance(c, str) else json.dumps(c, sort_keys=True))
    return "\n".join(out)


def write_file(path, text):
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def write_note(path, text):
    """One note in memory.json - the shape the program itself writes.

    A note whose source is not "agent" is a person's note: it is always in
    force, so it lands in the prompt without any relevance threshold.
    """
    payload = {
        "notes": [{
            "id": "n_tail_1",
            "text": text,
            "source": "user",
            "weight_base": 1.0,
            "created_at": "2026-01-01T00:00:00Z",
            "decay_anchor": "2026-01-01T00:00:00Z",
        }],
        "updated_at": "2026-01-01T00:00:00Z",
    }
    write_file(path, json.dumps(payload, ensure_ascii=False, indent=2))


def main():
    global refuse_trailing
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-tail-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    write_file(os.path.join(run_dir, "agent.md"),
               "# agent.md\n\n## Pitfalls\n\n- the mock provider lives on a random port\n")
    write_file(os.path.join(run_dir, "knowledge", "index.md"),
               "# index\n\n- MQTT Broker: what the broker does\n")
    write_file(os.path.join(run_dir, "knowledge", "mqtt-broker.md"),
               "# MQTT Broker\n\nThe broker talks to the devices.\n")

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
        notes_path = os.path.join(run_dir, "memory", "memory.json")

        # ---- 1. the shape of the request ---------------------------------
        del records[:]
        status, _ = call(agent_port, "POST", "/api/chat",
                         {"workspace_id": wid, "message": "what do you know?",
                          "session_id": "s_tail"})
        check("the turn ran", status == 200 and records, status)
        if not records:
            return 2
        messages = records[0].get("messages") or []

        head = first_system(messages)
        tail = "\n".join(trailing_system(messages))
        check("there is a trailing block", bool(tail),
              [m.get("role") for m in messages])
        check("the trailing block carries agent.md",
              "Workspace experience" in tail and "Pitfalls" in tail, tail[:200])
        check("the trailing block carries the catalog of the pages",
              "Knowledge pages" in tail and "MQTT Broker" in tail, tail[:300])
        check("the trailing block carries the journal rule",
              "journal/YYYY-MM-DD.md" in tail, tail[:300])
        check("the head no longer carries agent.md",
              "Workspace experience" not in head and "Pitfalls" not in head,
              head[-300:])
        check("the head no longer carries the catalog of the pages",
              "Knowledge pages" not in head, head[-300:])
        check("the last message is the trailing block, not the user",
              messages and messages[-1].get("role") == "system",
              messages[-1].get("role") if messages else None)
        check("the user's message is still there",
              "what do you know?" in user_text(messages), user_text(messages)[:80])

        # ---- 2. the head is stable when a note changes --------------------
        # This is the point of the whole exercise: the head must hash the
        # same before and after, or the whole conversation is re-billed.
        before_hash = hashlib.sha256(head_prefix(messages).encode("utf-8")).hexdigest()
        write_note(notes_path, "the broker is the one that talks to the devices")
        del records[:]
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "message": "and the zones?", "session_id": "s_tail"})
        messages2 = (records[0].get("messages") or []) if records else []
        after_hash = hashlib.sha256(
            head_prefix(messages2).encode("utf-8")).hexdigest()
        check("the head did not change when a note was added",
              before_hash == after_hash,
              "before=%s after=%s" % (before_hash[:12], after_hash[:12]))
        tail2 = "\n".join(trailing_system(messages2))
        check("the new note is in the trailing block",
              "the broker is the one" in tail2, tail2[:400])

        # ---- 3. a gateway that refuses a trailing system message ---------
        # The turn must still finish: the block is folded into the head and
        # the request is made again.
        refuse_trailing = True
        del records[:]
        status, payload = call(agent_port, "POST", "/api/chat",
                               {"workspace_id": wid, "message": "will this work?",
                                "session_id": "s_fold"})
        refuse_trailing = False
        check("the turn survived a gateway that refuses the trailing block",
              status == 200, str(payload)[:200])
        check("the block was folded into the head and the request was made again",
              len(records) >= 2, len(records))
        if records:
            folded = records[-1].get("messages") or []
            check("the folded request has no system message after the history",
                  not trailing_system(folded),
                  [m.get("role") for m in folded])
            check("the folded request still carries agent.md",
                  "Workspace experience" in first_system(folded),
                  first_system(folded)[-200:])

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
