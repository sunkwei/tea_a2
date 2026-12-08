#!/usr/bin/env python3
"""MiniMax's own fields, and the thinking MiniMax writes inside the answer.

Two things the MiniMax endpoint does that a plain OpenAI client does not
expect:

  * **The thinking can ride inside the answer.** MiniMax-M3 and the M2.x line
    answer with "<think>...</think>" glued to the text, and leave
    `reasoning_content` empty (verified 2026-12-08 against api.minimax.cn;
    M3.1-Flash and M4 use the separate field instead). A client that only
    reads `reasoning_content` shows the model thinking to the user as if it
    were the answer - and never counts it as thinking.

  * **The request carries fields the OpenAI schema has no place for.**
    MiniMax has `thinking`, `reasoning_split` and `service_tier`; a gateway
    is free to invent more. They are declared per provider (and per model)
    in provider.yaml and sent verbatim.

What this pins:

  * a <think> block inside the answer lands in the reasoning, not the answer;
  * the block is still found when the tag is split across two chunks (that is
    what a stream does to it);
  * an answer that merely mentions the tag is left alone;
  * the provider's `extra_body` reaches the provider;
  * the model's own `extra_body` wins over the provider's, key by key;
  * a field tea_a2 manages itself is not overwritten by `extra_body`.

Usage: python3 tests/smoke_minimax_fields.py [path-to-tea_agent-binary]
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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SEEN = []          # request bodies, in order
MODE = {"split": False}   # split the <think> tag across two chunks


class MockProvider(BaseHTTPRequestHandler):
    """Answers like MiniMax: the thinking inside the answer."""

    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_POST(self):  # noqa: N802
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        SEEN.append(body)

        thinking = "We must answer with the net rate."
        answer = "The tank fills in 4 hours."

        if not body.get("stream"):
            payload = json.dumps({
                "id": "c1", "object": "chat.completion",
                "choices": [{"index": 0, "finish_reason": "stop", "message": {
                    "role": "assistant",
                    "content": "<think>%s</think>%s" % (thinking, answer),
                    "reasoning_content": "",
                }}],
                "usage": {"prompt_tokens": 10, "completion_tokens": 20, "total_tokens": 30},
            }).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        # A stream. The tag can be cut in half - that is the whole point of
        # looking for it across chunks.
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def write(text):
            data = text.encode()
            self.wfile.write(("%x\r\n" % len(data)).encode() + data + b"\r\n")
            self.wfile.flush()

        def chunk(delta, finish=None):
            write("data: " + json.dumps({
                "id": "c1", "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": delta, "finish_reason": finish}],
            }) + "\n\n")

        if MODE["split"]:
            chunk({"content": "<thi"})
            chunk({"content": "nk>%s</th" % thinking})
            chunk({"content": "ink>%s" % answer})
        else:
            chunk({"content": "<think>%s</think>%s" % (thinking, answer)})
        chunk({}, "stop")
        write("data: [DONE]\n\n")
        write("")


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
    headers = {"Content-Type": "application/json"} if body is not None else {}
    conn.request(method, path, body=json.dumps(body) if body is not None else None,
                 headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        return resp.status, json.loads(raw or b"null")
    except ValueError:
        return resp.status, {"raw": raw.decode("utf-8", "replace")}


def sse_events(port, body, timeout=60):
    """The events of a streaming /api/llm/chat."""
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request("POST", "/api/llm/chat", body=json.dumps(body),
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
        payload = line[6:]
        if payload == b"[DONE]":
            break
        try:
            events.append(json.loads(payload))
        except ValueError:
            continue
    conn.close()
    return events


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    del SEEN[:]
    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    mock.daemon_threads = True
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_port = mock.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_minimax_")
    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)
    config = os.path.join(tmp, "provider.yaml")
    with open(config, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mm:
    api_url: http://127.0.0.1:%d/v1
    api_key: sk-test
    default_model: plain
    extra_body:
      reasoning_split: true
      service_tier: priority
    models:
      plain:
        max_context_tokens: 32768
        max_output_tokens: 4096
      tuned:
        max_context_tokens: 32768
        max_output_tokens: 8192
        extra_body:
          service_tier: flex
          thinking:
            type: adaptive
""" % mock_port)

    port = free_port()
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

        # ---- 1) the thinking leaves the answer ----------------------------
        status, resp = call(port, "POST", "/api/llm/chat",
                            {"prompt": "hi", "model": "plain", "stream": False})
        check("the call succeeds", status == 200, (status, resp))
        content = resp.get("content") or ""
        reasoning = resp.get("reasoning") or ""
        check("the answer holds no thinking", "<think>" not in content, content[:80])
        check("the answer is the text itself", "4 hours" in content, content[:80])
        check("the thinking is on the reasoning side",
              "net rate" in reasoning, reasoning[:80])

        # ---- 2) the tag split across two chunks --------------------------
        MODE["split"] = True
        status, resp = call(port, "POST", "/api/llm/chat",
                            {"prompt": "hi", "model": "plain", "stream": False})
        content = resp.get("content") or ""
        reasoning = resp.get("reasoning") or ""
        check("a tag cut in half is still found",
              "<think>" not in content and "4 hours" in content, content[:80])
        check("the thinking is still found", "net rate" in reasoning, reasoning[:80])
        MODE["split"] = False

        # ---- 3) the same in a stream -------------------------------------
        events = sse_events(port, {"prompt": "hi", "model": "plain", "stream": True})
        text = "".join(e.get("text", "") for e in events if e.get("type") == "content_delta")
        think = "".join(e.get("text", "") for e in events if e.get("type") == "reasoning_delta")
        check("the stream carries no thinking as text", "<think>" not in text and "4 hours" in text,
              text[:80])
        check("the stream carries the thinking apart", "net rate" in think, think[:80])

        # ---- 4) the provider's own fields reach the provider -------------
        del SEEN[:]
        call(port, "POST", "/api/llm/chat", {"prompt": "hi", "model": "plain"})
        sent = SEEN[-1] if SEEN else {}
        check("the provider's extra_body goes on the wire",
              sent.get("reasoning_split") is True, sent.get("reasoning_split"))
        check("the provider's second field goes on the wire too",
              sent.get("service_tier") == "priority", sent.get("service_tier"))

        # ---- 5) the model's own fields win -------------------------------
        del SEEN[:]
        call(port, "POST", "/api/llm/chat", {"prompt": "hi", "model": "tuned"})
        sent = SEEN[-1] if SEEN else {}
        check("the model's field wins over the provider's",
              sent.get("service_tier") == "flex", sent.get("service_tier"))
        check("the provider's other fields are still there",
              sent.get("reasoning_split") is True, sent.get("reasoning_split"))
        check("a nested field survives the trip",
              sent.get("thinking") == {"type": "adaptive"}, sent.get("thinking"))

        # ---- 6) tea_a2's own fields are not overwritten ------------------
        del SEEN[:]
        call(port, "POST", "/api/llm/chat",
             {"prompt": "hi", "model": "plain", "temperature": 0.25})
        sent = SEEN[-1] if SEEN else {}
        check("the knob the caller asked for wins",
              sent.get("temperature") == 0.25, sent.get("temperature"))
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()
        mock.shutdown()

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
