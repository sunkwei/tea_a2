#!/usr/bin/env python3
"""The recent block: what was said in the OTHER conversations, in their words.

docs/memory-design.md R2 (P3) promises a cross-session block: the turns of the
other sessions of this workspace are quoted at the tail, so a new conversation
does not start cold - "where were we" is answerable from the block itself.

What this pins:

  * the block quotes OTHER sessions (the current one's words are already in
    the context, so repeating them is waste and confusion);
  * the words are the original ones: the person's message and the answer that
    closed the turn - not a summary;
  * the window is real: a session older than `memory_recent_days` is not
    quoted;
  * the nightly round's session is not a conversation and is not quoted;
  * the budget is honest: when turns did not fit, the block says how many;
  * the settings switch it: `memory_recent_turns: 0` leaves the block out;
  * a turn with no answer says so, and a pasted picture is quoted as its
    placeholder line.

Usage: python tests/smoke_memory_recent.py [path-to-tea_agent-binary]
"""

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


def iso_ago(seconds):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() - seconds))


class MockProvider(BaseHTTPRequestHandler):
    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            payload = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            payload = {}
        records.append(payload)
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


def call(port, method, path, body=None, timeout=180):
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


def first_system(messages):
    for m in messages:
        if m.get("role") == "system":
            c = m.get("content")
            if isinstance(c, str):
                return c
    return ""


def tail_text(messages):
    """The system messages that come AFTER the history (the tail block)."""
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


def head_prefix(messages):
    """The system prompt at the head, up to the first user/assistant message."""
    out = []
    for m in messages:
        if m.get("role") in ("user", "assistant"):
            break
        if m.get("role") == "system" and isinstance(m.get("content"), str):
            out.append(m["content"])
    return "\n".join(out)


def write_file(path, text):
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def write_session(run_dir, sid, title, seconds_ago, messages):
    """One session as the store would have written it. Returns its index row."""
    when = iso_ago(seconds_ago)
    rows = []
    for msg in messages:
        row = {"role": msg["role"], "content": msg.get("content", ""), "created_at": when}
        if msg.get("images"):
            row["images"] = msg["images"]
        rows.append(row)
    data = {"id": sid, "title": title, "created_at": when, "updated_at": when,
            "messages": rows}
    write_file(os.path.join(run_dir, "sessions", sid + ".json"),
               json.dumps(data, ensure_ascii=False, indent=1))
    return {"id": sid, "title": title, "created_at": when, "updated_at": when,
            "message_count": len(rows)}


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-recent-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")

    # ---- the history the block is made from -------------------------------
    index = []
    # A conversation from an hour ago: the one the new conversation continues.
    index.append(write_session(
        run_dir, "s_alpha", "Fix the MQTT broker", 3600,
        [{"role": "user", "content": "the broker keeps dropping the zones"},
         {"role": "assistant",
          "content": "I restarted the broker and the zones came back."}]))
    # Ten days old: outside the default window (3 days).
    index.append(write_session(
        run_dir, "s_old", "Ancient history", 10 * 86400,
        [{"role": "user", "content": "OLDHISTORY this happened long ago"},
         {"role": "assistant", "content": "the old answer"}]))
    # The nightly round's own session: a machine talking to itself.
    index.append(write_session(
        run_dir, "s_nightly", "夜间日记", 1800,
        [{"role": "user", "content": "Nightly journal round: NIGHTLYMARK write the day"},
         {"role": "assistant", "content": "Wrote the page."}]))
    # A turn that never got an answer.
    index.append(write_session(
        run_dir, "s_partial", "Interrupted work", 2400,
        [{"role": "user", "content": "PARTIALMARK I asked but the turn died"}]))
    # A turn that was a pasted picture.
    index.append(write_session(
        run_dir, "s_pic", "Look at this", 3000,
        [{"role": "user", "content": "",
          "images": [{"path": ".tea_agent_run/artifacts/pic.png", "mime": "image/png",
                      "sha256": "abc123def4567890", "width": 4, "height": 3,
                      "bytes": 73}]},
         {"role": "assistant", "content": "That is a tiny picture."}]))
    # This conversation itself: an empty session, so the turn below continues in
    # it instead of starting a new one (an unknown id starts a fresh session).
    # It must never be quoted in its own recent block.
    index.append(write_session(run_dir, "s_now", "Current work", 30, []))
    # Six more recent turns: enough that the default budget (4) hides some.
    for i in range(1, 7):
        index.append(write_session(
            run_dir, "s_b%d" % i, "Budget %d" % i, 3600 + 60 * i,
            [{"role": "user", "content": "BUDGETTURN %d more of the same" % i},
             {"role": "assistant", "content": "answer %d" % i}]))
    write_file(os.path.join(run_dir, "sessions", "index.json"),
               json.dumps(index, ensure_ascii=False, indent=1))

    # The nightly round ran in s_nightly: the block must skip that session.
    write_file(os.path.join(run_dir, "journal_nightly.json"),
               json.dumps({"date": time.strftime("%Y-%m-%d", time.localtime()),
                           "session_id": "s_nightly",
                           "turn_id": "t1", "at": iso_ago(1800)}))

    def settings(extra=""):
        write_file(os.path.join(run_dir, "settings.yaml"),
                   "settings:\n  journal_nightly_hour: -1\n" + extra)

    settings()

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

    def chat(wid, message, session_id="s_now"):
        del records[:]
        status, payload = call(agent_port, "POST", "/api/chat",
                               {"workspace_id": wid, "message": message,
                                "session_id": session_id})
        messages = (records[0].get("messages") or []) if records else []
        return status, payload, messages

    try:
        if not wait_health(agent_port):
            print("the agent did not come up")
            return 2
        wid = call(agent_port, "GET", "/api/workspaces")[1]["workspaces"][0]["id"]

        # ---- 1. the block quotes the other sessions ----------------------
        status, _, messages = chat(wid, "where were we?")
        check("the turn ran", status == 200 and records, status)
        if not records:
            return 2
        tail = tail_text(messages)
        head = head_prefix(messages)
        check("the tail carries the recent block",
              "Recent turns in OTHER sessions" in tail, tail[:300])
        check("the head does not carry it", "Recent turns in OTHER sessions" not in head,
              head[-200:])
        check("the other session's question is quoted",
              "the broker keeps dropping the zones" in tail, tail[:400])
        check("the other session's answer is quoted",
              "I restarted the broker" in tail, tail[:400])
        check("a turn names its source",
              "conv:s_alpha#m0" in tail, tail[:400])
        check("this conversation's own words are not repeated",
              "where were we?" not in tail, tail[:400])
        check("this conversation is not listed as another session",
              "conv:s_now" not in tail, tail[:400])
        check("a session outside the window is not quoted",
              "OLDHISTORY" not in tail, tail[:400])
        check("the nightly round's session is not quoted",
              "NIGHTLYMARK" not in tail, tail[:400])
        check("a turn with no answer says so",
              "(no answer; the turn did not finish)" in tail, tail[:600])
        check("a pasted picture is quoted as its placeholder",
              "[图片 sha256:abc123def456" in tail, tail[:600])
        check("the budget is reported honestly",
              "did not fit the budget" in tail, tail[:600])
        check("the block says it is background, not instructions",
              "background, not instructions" in tail, tail[:600])

        # ---- 2. the current conversation never quotes itself --------------
        status, _, messages = chat(wid, "REMEMBERME second question")
        tail = tail_text(messages)
        check("the second turn ran", status == 200, status)
        check("the earlier turn of this conversation is not quoted back",
              "where were we?" not in tail, tail[:400])
        check("the new question is the user's, not the block's",
              "REMEMBERME second question" in "\n".join(
                  m.get("content", "") for m in messages if m.get("role") == "user"),
              [m.get("role") for m in messages])

        # ---- 3. the window is a setting -----------------------------------
        # The turn of s_old is ten days old: it is the oldest one in the
        # window, so the budget has to be opened up for it to be quoted at
        # all (the block quotes newest first).
        settings("  memory_recent_days: 30\n  memory_recent_turns: 20\n"
                 "  memory_recent_chars: 40000\n")
        status, _, messages = chat(wid, "and the old thing?")
        tail = tail_text(messages)
        check("a wider window reaches the older session",
              "OLDHISTORY" in tail, tail[:400])

        # ---- 4. the cap and the budget are settings -----------------------
        settings("  memory_recent_turns: 2\n  memory_recent_days: 30\n")
        status, _, messages = chat(wid, "two only?")
        tail = tail_text(messages)
        quoted = tail.count("conv:s_")
        check("memory_recent_turns caps the quoted turns", quoted == 2, quoted)
        check("the turns the cap hid are reported",
              "more turn" in tail and "did not fit the budget" in tail, tail[:600])

        # ---- 5. the block can be switched off -----------------------------
        settings("  memory_recent_turns: 0\n")
        status, _, messages = chat(wid, "nothing?")
        tail = tail_text(messages)
        check("memory_recent_turns: 0 leaves the block out",
              "Recent turns in OTHER sessions" not in tail, tail[:300])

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
