#!/usr/bin/env python3
"""Smoke test for the workspace token totals (GET /api/workspaces/{id}/tokens).

The web UI shows three numbers per workspace - input, cached input, output -
and refreshes them after every turn. They come from the trajectories:

  * the sum is over `steps[kind="model"].tokens` of every session file,
    including `.jsonl.gz` (a cold session the cleaner packed);
  * a turn that never finished keeps its turn-level `usage` at all zeros, but
    its model steps already carry the counts - so steps are the source;
  * `cached_tokens` is a subset of `prompt_tokens`;
  * the per-file cache is validated by size + mtime: a file that grows (the
    session that just finished) is re-read, an unchanged one is not;
  * a file that disappears (GC / delete) stops being counted;
  * the numbers move when a real turn runs against a provider that reports
    usage (`stream_options.include_usage`).

Usage: python3 tests/smoke_workspace_tokens.py [path-to-tea_agent-binary]
"""

import gzip
import http.client
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler
from harness import call, free_port, wait_health

try:
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

PROMPT = 512
CACHED = 42
COMPLETION = 2

USAGE_REQUESTS = []


class MockProvider(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_POST(self):  # noqa: N802
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            USAGE_REQUESTS.append(json.loads(raw or b"{}"))
        except ValueError:
            pass
        body = "".join("data: " + json.dumps(x) + "\n\n" for x in [
            {"id": "c", "object": "chat.completion.chunk",
             "choices": [{"index": 0, "delta": {"content": "ok"}, "finish_reason": None}]},
            {"id": "c", "object": "chat.completion.chunk",
             "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]},
            {"id": "c", "object": "chat.completion.chunk", "choices": [],
             "usage": {"total_tokens": PROMPT + COMPLETION, "prompt_tokens": PROMPT,
                       "completion_tokens": COMPLETION,
                       "prompt_tokens_details": {"cached_tokens": CACHED}}},
        ]) + "data: [DONE]\n\n"
        data = body.encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def trajectory_line(turn_id, session_id, workspace_id, steps, usage=None, partial=False):
    """One trajectory record: steps = [(prompt, cached, completion)] model steps."""
    rec = {
        "version": 1,
        "turn_id": turn_id,
        "session_id": session_id,
        "workspace_id": workspace_id,
        "provider": "mock",
        "model": "m",
        "started_at": "2026-12-17T00:00:00.000Z",
        "elapsed_ms": 10,
        "ok": not partial,
        "iterations": len(steps),
        "usage": usage or {"prompt_tokens": 0, "completion_tokens": 0,
                           "total_tokens": 0, "cached_tokens": 0,
                           "estimated": True},
        "steps": [{"index": i, "kind": "model", "tokens": {"prompt": p, "cached": c,
                                                          "completion": o},
                   "usage_estimated": False} for i, (p, c, o) in enumerate(steps)]
                 + [{"index": len(steps), "kind": "tool", "name": "toolkit_exec",
                     "output": "x" * 100}],
        "files_changed": [],
    }
    if partial:
        rec["partial"] = True
    else:
        rec["finished_at"] = "2026-12-17T00:00:01.000Z"
    return json.dumps(rec)


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    mock.daemon_threads = True
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_port = mock.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_ws_tokens_")
    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)
    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d
    api_key: sk-test
    default_model: m
    models:
      m: {max_context_tokens: 32768, max_output_tokens: 256, supports_tools: true}
""" % mock_port)

    port = free_port()
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ])

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  [" + str(detail) + "]"))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(port):
            print("the agent did not come up")
            return 1
        status, payload = call(port, "GET", "/api/workspaces")
        wid = (payload.get("workspaces") or [{}])[0].get("id")
        check("the workspace is registered", bool(wid), str(payload))
        tok_path = "/api/workspaces/%s/tokens" % wid

        # ---- no trajectories yet: zeros, not an error ---------------------
        status, d = call(port, "GET", tok_path)
        check("an empty workspace answers 200", status == 200, str(d))
        check("an empty workspace is all zeros",
              d.get("prompt_tokens") == 0 and d.get("cached_tokens") == 0 and
              d.get("completion_tokens") == 0 and d.get("turns") == 0 and
              d.get("sessions") == 0, str(d))
        check("the response names the workspace", d.get("workspace_id") == wid, str(d))

        # ---- seed trajectory files (plain + gzipped) ----------------------
        traj_dir = os.path.join(ws_dir, ".tea_agent_run", "trajectories")
        os.makedirs(traj_dir, exist_ok=True)

        # s_a: one finished turn with two model steps, one partial turn whose
        # turn-level usage is all zeros (the steps still count).
        a_lines = [
            trajectory_line("t_a1", "s_a", wid, [(100, 60, 10), (200, 150, 20)],
                            usage={"prompt_tokens": 300, "cached_tokens": 210,
                                   "completion_tokens": 30, "total_tokens": 330,
                                   "estimated": False}),
            trajectory_line("t_a2", "s_a", wid, [(50, 0, 5)], partial=True),
        ]
        with open(os.path.join(traj_dir, "s_a.jsonl"), "w", encoding="utf-8") as f:
            f.write("\n".join(a_lines) + "\n")
        # s_b: gzipped cold session (one turn).
        b_line = trajectory_line("t_b1", "s_b", wid, [(1000, 900, 100)],
                                 usage={"prompt_tokens": 1000, "cached_tokens": 900,
                                        "completion_tokens": 100, "total_tokens": 1100,
                                        "estimated": False})
        with gzip.open(os.path.join(traj_dir, "s_b.jsonl.gz"), "wt", encoding="utf-8") as f:
            f.write(b_line + "\n")

        status, d = call(port, "GET", tok_path)
        check("the seeded trajectories answer 200", status == 200, str(d))
        check("prompt sums the model steps across plain + gzipped files",
              d.get("prompt_tokens") == 100 + 200 + 50 + 1000, str(d))
        check("cached sums the cache hits", d.get("cached_tokens") == 60 + 150 + 0 + 900, str(d))
        check("completion sums the output", d.get("completion_tokens") == 10 + 20 + 5 + 100, str(d))
        check("uncached = prompt - cached", d.get("uncached_tokens") == 240, str(d))
        check("total = prompt + completion", d.get("total_tokens") == 1350 + 135, str(d))
        check("the partial turn is counted", d.get("turns") == 3, str(d))
        check("both session files are counted", d.get("sessions") == 2, str(d))
        check("the estimated turn is reported", d.get("estimated_turns") == 1, str(d))

        # ---- a growing file is re-read, an unchanged one is cached --------
        with open(os.path.join(traj_dir, "s_a.jsonl"), "a", encoding="utf-8") as f:
            f.write(json.dumps(json.loads(trajectory_line(
                "t_a3", "s_a", wid, [(400, 300, 40)]))) + "\n")
        status, d2 = call(port, "GET", tok_path)
        check("a file that grew is re-read",
              d2.get("prompt_tokens") == 1350 + 400 and d2.get("cached_tokens") == 1110 + 300
              and d2.get("completion_tokens") == 135 + 40, str(d2))
        check("repeat calls are stable", call(port, "GET", tok_path)[1] == d2)

        # ---- a real turn adds its usage when it finishes ------------------
        before = d2
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        conn.request("POST", "/api/chat",
                     body=json.dumps({"workspace_id": wid, "message": "hello"}),
                     headers={"Content-Type": "application/json"})
        resp = conn.getresponse()
        done = None
        while True:
            line = resp.readline()
            if not line:
                break
            line = line.strip()
            if not line.startswith(b"data: "):
                continue
            payload_b = line[6:]
            if payload_b == b"[DONE]":
                break
            try:
                ev = json.loads(payload_b)
            except ValueError:
                continue
            if ev.get("type") == "done":
                done = ev
        conn.close()
        check("the chat turn finished", bool(done), str(done))
        check("the provider was asked for usage",
              bool(USAGE_REQUESTS) and USAGE_REQUESTS[0].get("stream_options", {}).get(
                  "include_usage") is True, USAGE_REQUESTS[:1])
        status, d3 = call(port, "GET", tok_path)
        check("the finished turn is added to the workspace totals",
              d3.get("prompt_tokens") == before["prompt_tokens"] + PROMPT and
              d3.get("cached_tokens") == before["cached_tokens"] + CACHED and
              d3.get("completion_tokens") == before["completion_tokens"] + COMPLETION, str(d3))
        check("the new session file is counted", d3.get("sessions") == 3, str(d3))

        # ---- a deleted trajectory stops counting --------------------------
        os.remove(os.path.join(traj_dir, "s_b.jsonl.gz"))
        status, d4 = call(port, "GET", tok_path)
        check("a removed file is dropped from the totals",
              d4.get("prompt_tokens") == d3["prompt_tokens"] - 1000 and
              d4.get("cached_tokens") == d3["cached_tokens"] - 900 and
              d4.get("completion_tokens") == d3["completion_tokens"] - 100, str(d4))
        check("and the session count follows", d4.get("sessions") == 2, str(d4))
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
