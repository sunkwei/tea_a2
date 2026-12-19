#!/usr/bin/env python3
"""Smoke test for the workspace experience log (`.tea_agent_run/agent.md`).

The file is the counterpart of "memory" for *how this project is worked on*:
pitfalls hit, non-obvious commands, scripts a session wrote under
`.tea_agent_run/scripts/`. It is NOT injected into the prompt any more (the
2026-12-19 cache decision: the durable memory notes are the memory that
rides in the tail block); the agent maintains it through `toolkit_agent_doc`
and reads it on demand with op=read.

What this pins:

  * `agent.md` is seeded (with its section template) when a workspace is opened,
    and `.tea_agent_run/scripts/` exists next to it;
  * the model request does NOT carry the document (neither the head nor the
    tail block), so the prefix cache is not touched by an append;
  * `toolkit_agent_doc` op=append writes a dated entry on disk at once (no
    restart needed, and it is not injected into the prompt);
  * op=read returns the document, op=replace rewrites it, op=scripts lists what
    is in the scripts directory;
  * an append that would push the file past its 32 KB cap fails with a message
    telling the model to compact it, instead of silently growing the prompt;
  * GET/PUT /api/workspaces/{id}/agent-doc let a human read and rewrite it.

Usage: python3 tests/smoke_agent_doc.py [path-to-tea_agent-binary]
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
from harness import call, free_port, run_turn, system_prompt, wait_health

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


class MockProvider(BaseHTTPRequestHandler):
    records = []

    def log_message(self, *args):
        pass

    def _read_json(self):
        length = int(self.headers.get("Content-Length", "0"))
        return json.loads(self.rfile.read(length) or b"{}")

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

    def _tool_call(self, name, args, call_id):
        self._chunk({
            "id": "c1",
            "object": "chat.completion.chunk",
            "choices": [{
                "index": 0,
                "delta": {
                    "role": "assistant",
                    "tool_calls": [{
                        "index": 0, "id": call_id, "type": "function",
                        "function": {"name": name, "arguments": json.dumps(args)},
                    }],
                },
                "finish_reason": None,
            }],
        })
        self._chunk({"id": "c1", "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
        self._done()

    def _content(self, text):
        self._chunk({"id": "c1", "choices": [{"index": 0, "delta": {"content": text}, "finish_reason": None}]})
        self._chunk({"id": "c1", "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self._done()

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        payload = self._read_json()
        MockProvider.records.append(payload)
        tool_msgs = [m for m in (payload.get("messages") or []) if m.get("role") == "tool"]

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        # The first request of each turn asks for one tool; the follow-up (which
        # sees the tool result) answers with text. `scenario` comes from the
        # user message so one mock can drive every case.
        if tool_msgs:
            self._content("done")
            return
        last_user = ""
        for m in reversed(payload.get("messages") or []):
            if m.get("role") == "user":
                last_user = m.get("content") or ""
                break
        if "SCENARIO=append" in last_user:
            self._tool_call("toolkit_agent_doc",
                            {"op": "append",
                             "text": "pytest needs `python3 -m pytest -q` here; plain `pytest` "
                                     "picks up the wrong interpreter."},
                            "call_append")
        elif "SCENARIO=read" in last_user:
            self._tool_call("toolkit_agent_doc", {"op": "read"}, "call_read")
        elif "SCENARIO=replace" in last_user:
            self._tool_call("toolkit_agent_doc",
                            {"op": "replace",
                             "content": "# agent.md - workspace experience\n\n## Pitfalls\n"
                                        "- rewritten by the test\n"},
                            "call_replace")
        elif "SCENARIO=scripts" in last_user:
            self._tool_call("toolkit_agent_doc", {"op": "scripts"}, "call_scripts")
        elif "SCENARIO=bigdoc" in last_user:
            # Long enough that the injected copy has to be cut. The three
            # markers tell us which part of the file survived.
            self._tool_call("toolkit_agent_doc",
                            {"op": "append",
                             "text": "HEAD_FILLER " * 400 + " MIDDLE_ONLY_MARKER " +
                                     "TAIL_FILLER " * 200 + " TAIL_ONLY_MARKER"},
                            "call_bigdoc")
        elif "SCENARIO=overflow" in last_user:
            self._tool_call("toolkit_agent_doc",
                            {"op": "append", "text": "X" * (40 * 1024)},
                            "call_overflow")
        else:
            self._content("plain answer")


def tool_results(events):
    return {e.get("name"): e for e in events if e.get("type") == "tool_result"}


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    MockProvider.records = []
    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_port = mock.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_agentdoc_")
    agent_port = free_port()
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
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""" % mock_port)

    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ])
    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    doc_path = os.path.join(run_dir, "agent.md")
    scripts_dir = os.path.join(run_dir, "scripts")

    try:
        if not wait_health(agent_port):
            print("server did not become healthy")
            return 1
        _, listing = call(agent_port, "GET", "/api/workspaces")
        wid = listing["workspaces"][0]["id"]

        # ---- seeded on open ------------------------------------------------
        check("agent.md is created with the workspace", os.path.isfile(doc_path), doc_path)
        seeded = open(doc_path, encoding="utf-8").read() if os.path.isfile(doc_path) else ""
        check("the seed carries the section template",
              "## Pitfalls" in seeded and "## Commands & scripts worth reusing" in seeded,
              seeded[:120])
        check("the reusable-script directory exists", os.path.isdir(scripts_dir), scripts_dir)

        # ---- no longer injected into every request -------------------------
        before = len(MockProvider.records)
        events = run_turn(agent_port, wid, "plain")
        check("plain turn finished", any(e.get("type") == "done" for e in events), events[-2:])
        first_prompt = system_prompt(MockProvider.records[before])
        check("the system prompt does not carry agent.md",
              "Workspace experience" not in first_prompt and "## Pitfalls" not in first_prompt,
              first_prompt[-200:])
        first_tools = [t.get("function", {}).get("name")
                       for t in (MockProvider.records[before].get("tools") or [])]
        check("toolkit_agent_doc is still offered", "toolkit_agent_doc" in first_tools,
              first_tools)

        # ---- append happens mid-turn and is visible next turn --------------
        events = run_turn(agent_port, wid, "append")
        r = tool_results(events).get("toolkit_agent_doc")
        check("op=append succeeds", r is not None and r.get("ok"), r)
        text = open(doc_path, encoding="utf-8").read()
        check("the entry is on disk with a date",
              "pytest needs `python3 -m pytest -q` here" in text and "- 20" in text, text[-240:])
        # It is NOT injected into the prompt any more: it is read on demand.
        follow_up_prompt = system_prompt(MockProvider.records[-1])
        check("the new entry is not injected into the prompt",
              "pytest needs `python3 -m pytest -q` here" not in follow_up_prompt,
              follow_up_prompt[-300:])

        # ---- read / replace / scripts --------------------------------------
        events = run_turn(agent_port, wid, "read")
        r = tool_results(events).get("toolkit_agent_doc")
        check("op=read returns the document",
              r is not None and r.get("ok") and "pytest needs" in r.get("output", ""), r)

        script = os.path.join(scripts_dir, "build_fast.sh")
        with open(script, "w", encoding="utf-8") as f:
            f.write("#!/bin/sh\necho fast build\n")
        os.chmod(script, 0o755)
        events = run_turn(agent_port, wid, "scripts")
        r = tool_results(events).get("toolkit_agent_doc")
        check("op=scripts lists reusable scripts",
              r is not None and r.get("ok") and "build_fast.sh" in r.get("output", ""), r)

        events = run_turn(agent_port, wid, "replace")
        r = tool_results(events).get("toolkit_agent_doc")
        check("op=replace rewrites the document", r is not None and r.get("ok"), r)
        text = open(doc_path, encoding="utf-8").read()
        check("the rewritten document is what was written",
              "rewritten by the test" in text and "pytest needs" not in text, text)

        # ---- a big file never leaks into the prompt -------------------------
        # agent.md is not injected (2026-12-19 decision); a file past the old
        # 6 KB injection budget must stay out of the prompt, and op=read still
        # returns the whole of it.
        events = run_turn(agent_port, wid, "bigdoc")
        r = tool_results(events).get("toolkit_agent_doc")
        check("the big append succeeds", r is not None and r.get("ok"), r)
        size = os.path.getsize(doc_path)
        check("the file is over the old prompt budget", size > 6000, size)
        cut_prompt = system_prompt(MockProvider.records[-1])
        check("a big agent.md stays out of the prompt",
              "HEAD_FILLER" not in cut_prompt and "MIDDLE_ONLY_MARKER" not in cut_prompt
              and "TAIL_ONLY_MARKER" not in cut_prompt, cut_prompt[:200])
        events = run_turn(agent_port, wid, "read")
        r = tool_results(events).get("toolkit_agent_doc")
        check("op=read returns the whole big document",
              r is not None and r.get("ok")
              and "HEAD_FILLER" in r.get("output", "")
              and "TAIL_ONLY_MARKER" in r.get("output", ""),
              (r or {}).get("output", "")[:200])

        # ---- the size cap is enforced, not silently ignored -----------------
        events = run_turn(agent_port, wid, "overflow")
        r = tool_results(events).get("toolkit_agent_doc")
        check("an oversized append fails with a compaction hint",
              r is not None and not r.get("ok") and "limit" in r.get("output", ""),
              r and r.get("output", "")[:200])
        check("the oversized append did not touch the file",
              os.path.getsize(doc_path) < 32768, os.path.getsize(doc_path))

        # ---- the human-facing API -----------------------------------------
        status, doc = call(agent_port, "GET", "/api/workspaces/%s/agent-doc" % wid)
        check("GET agent-doc returns the document",
              status == 200 and "rewritten by the test" in doc.get("content", ""), doc)
        check("GET agent-doc reports the paths",
              doc.get("relative_path", "").endswith(".tea_agent_run/agent.md")
              and doc.get("scripts_dir", "").endswith(".tea_agent_run/scripts"),
              doc.get("relative_path"))
        check("GET agent-doc lists the scripts",
              [s.get("name") for s in doc.get("scripts", [])] == ["build_fast.sh"],
              doc.get("scripts"))

        status, saved = call(agent_port, "PUT", "/api/workspaces/%s/agent-doc" % wid,
                             {"content": "# hand edited\n\n- keep it short\n"})
        check("PUT agent-doc saves", status == 200 and saved.get("ok"), saved)
        text = open(doc_path, encoding="utf-8").read()
        check("the hand-edited content is on disk", text == "# hand edited\n\n- keep it short\n", text)
        before = len(MockProvider.records)
        run_turn(agent_port, wid, "plain")
        check("the hand edit is not injected into the prompt",
              "keep it short" not in system_prompt(MockProvider.records[before]))

        status, err = call(agent_port, "PUT", "/api/workspaces/%s/agent-doc" % wid,
                           {"content": "Y" * (33 * 1024)})
        check("PUT refuses a document past the cap",
              status == 400 and "limit" in ((err.get("error") or {}).get("message") or ""),
              (status, err))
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
