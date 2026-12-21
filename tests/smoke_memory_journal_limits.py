#!/usr/bin/env python3
"""The journal pages have a size, and a cut is said out loud.

docs/memory-design.md 2.2: the day's page is what the agent reads back
later, so a page that grew without a bound is a page that eats the window.

This pins the four things that keep it in hand:

  * a day's page is capped at 64 KB - on the API path AND on the file-tool
    path (the agent writes the page with toolkit_file, so a ceiling only the
    API knows about is a ceiling the agent walks around);
  * one read of a journal page hands back at most 8000 bytes, and the rest
    is paged: the second read continues where the first stopped;
  * a page bigger than the read cap is reported as truncated, never passed
    off as a whole page;
  * the day pages that are old leave the working set - archived, not
    deleted - and are still findable.

Usage: python tests/smoke_memory_journal_limits.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import shutil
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

from harness import call, free_port, wait_for, wait_health, write_file

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# The markers the mock provider reacts to.
BIGWRITE = "BIGWRITE"           # write a huge page with the file tool
READBIG = "READBIG"             # read one journal page
READAGAIN = "READAGAIN"         # read the same page again, further along
FINDARCHIVED = "FINDARCHIVED"   # look for a word in an archived day

PAGE_MAX = 64 * 1024
READ_MAX = 8000

# The day the test pretends to be working on.
TODAY = time.strftime("%Y-%m-%d", time.localtime())


def day_offset(days):
    return time.strftime("%Y-%m-%d", time.localtime(time.time() - days * 86400))


class MockProvider(BaseHTTPRequestHandler):
    """Calls one tool per marker, then hands the result back."""

    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            payload = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            payload = {}
        messages = payload.get("messages") or []

        user_text = ""
        tool_output = ""
        for message in messages:
            role = message.get("role")
            content = message.get("content")
            if not isinstance(content, str):
                continue
            if role == "user":
                user_text = content
            elif role == "tool" and content.strip():
                tool_output = content

        tool_count = sum(1 for m in messages if m.get("role") == "tool")
        if tool_count == 0:
            if BIGWRITE in user_text:
                self._tool_call("call_big", "toolkit_file",
                                {"op": "write",
                                 "path": ".tea_agent_run/journal/%s.md" % TODAY,
                                 "content": "X" * (PAGE_MAX + 4096)})
                return
            if READAGAIN in user_text:
                self._tool_call("call_again", "toolkit_memory_read",
                                {"ref": "journal:%s.md" % TODAY, "limit": 16000,
                                 "offset": READ_MAX})
                return
            if READBIG in user_text:
                self._tool_call("call_read", "toolkit_memory_read",
                                {"ref": "journal:%s.md" % TODAY, "limit": 16000})
                return
            if FINDARCHIVED in user_text:
                word = user_text.split(FINDARCHIVED, 1)[1].strip()
                self._tool_call("call_find", "toolkit_memory_find",
                                {"query": word, "kinds": ["journal"]})
                return
        if tool_output:
            # The tool answered: hand the result back as the answer, so the
            # test can read it.
            self._content(tool_output)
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
        self._done()

    def log_message(self, *args):  # keep the test output clean
        pass


def chat_tool_output(port, workspace_id, message, session_id):
    """One turn; returns the output of the tool it called."""
    status, payload = call(port, "POST", "/api/chat",
                           {"workspace_id": workspace_id, "message": message,
                            "session_id": session_id})
    raw = payload.get("raw", "") if isinstance(payload, dict) else ""
    for frame in raw.split("\n\n"):
        frame = frame.strip()
        if not frame.startswith("data:"):
            continue
        body = frame[5:].strip()
        if not body or body == "[DONE]":
            continue
        try:
            event = json.loads(body)
        except ValueError:
            continue
        if event.get("type") == "tool_result":
            return event.get("output") or ""
    return ""


def as_json(output):
    """The tool answers with JSON; the mock may have wrapped it in words."""
    text = output.strip()
    start = text.find("{")
    end = text.rfind("}")
    if start < 0 or end <= start:
        return None
    try:
        return json.loads(text[start:end + 1])
    except ValueError:
        return None


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-journal-limits-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    journal_dir = os.path.join(run_dir, "journal")
    os.makedirs(journal_dir)

    # A page with more than one read's worth of text: the read has to hand
    # back a piece and say where the next one starts.
    lines = "".join("line-%05d-of-the-day\n" % i for i in range(2000))
    write_file(os.path.join(journal_dir, TODAY + ".md"), "# " + TODAY + "\n" + lines)
    # A page nobody can read in one piece: bigger than the read cap (4 MB).
    # It is put there directly - the write paths refuse to make one.
    huge = os.path.join(journal_dir, day_offset(1) + ".md")
    with open(huge, "w", encoding="utf-8") as f:
        f.write("# huge\n")
        f.write("HUGEWORD " * 700000)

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
            print("FAIL " + name + "  " + str(detail)[:400])
            failures.append(name)

    try:
        if not wait_health(agent_port):
            print("the agent did not come up")
            return 2
        wid = call(agent_port, "GET", "/api/workspaces")[1]["workspaces"][0]["id"]

        # ---- 1. the API refuses a page over the ceiling -------------------
        status, payload = call(agent_port, "PUT",
                               "/api/workspaces/%s/journal/%s" % (wid, TODAY),
                               {"content": "Y" * (PAGE_MAX + 1024)})
        check("the API refuses a page over 64 KB",
              status == 400 and "too big" in json.dumps(payload),
              "%s %s" % (status, str(payload)[:200]))
        status, payload = call(agent_port, "PUT",
                               "/api/workspaces/%s/journal/%s" % (wid, TODAY),
                               {"content": "a short day"})
        check("the API accepts a page that fits", status == 200,
              "%s %s" % (status, str(payload)[:200]))
        status, payload = call(agent_port, "GET",
                               "/api/workspaces/%s/journal/%s" % (wid, TODAY))
        check("the page that fits reads back",
              status == 200 and payload.get("content") == "a short day",
              str(payload)[:200])
        check("a page that fits is not reported as truncated",
              status == 200 and payload.get("truncated") is False,
              str(payload)[:200])
        # Put the long page back for the read tests.
        write_file(os.path.join(journal_dir, TODAY + ".md"), "# " + TODAY + "\n" + lines)

        # ---- 2. the file tool holds the page to the same ceiling ----------
        on_disk = os.path.join(journal_dir, TODAY + ".md")
        size_before = os.path.getsize(on_disk)
        out = chat_tool_output(agent_port, wid, BIGWRITE, "s_bigwrite")
        check("the file tool refuses a page over 64 KB",
              "ceiling" in out and "65536" in out, out[:300])
        check("the refused page was not written",
              os.path.getsize(on_disk) == size_before,
              "%d -> %d" % (size_before, os.path.getsize(on_disk)))

        # ---- 3. one read hands back a piece, and the rest is paged -------
        out = chat_tool_output(agent_port, wid, READBIG, "s_readbig")
        payload = as_json(out)
        check("the read of a journal page answers with JSON", payload is not None,
              out[:200])
        first = ""
        if payload:
            first = payload.get("content") or ""
            check("one read of a journal page hands back at most 8000 bytes",
                  len(first) <= READ_MAX, len(first))
            check("the read says there is more",
                  bool(payload.get("nextOffset")),
                  str(payload.get("nextOffset")))
            check("the page itself is bigger than one read",
                  (payload.get("totalChars") or 0) > READ_MAX,
                  payload.get("totalChars"))
        out = chat_tool_output(agent_port, wid, READAGAIN, "s_readagain")
        payload = as_json(out)
        second = (payload or {}).get("content") or ""
        check("the second read continues where the first stopped",
              len(second) > 0 and second != first,
              "%r vs %r" % (second[:60], first[:60]))

        # ---- 4. a page over the read cap is reported as truncated --------
        huge_day = day_offset(1)
        status, payload = call(agent_port, "GET",
                               "/api/workspaces/%s/journal/%s" % (wid, huge_day))
        check("a page over the read cap is reported as truncated",
              status == 200 and payload.get("truncated") is True,
              str(payload)[:200])
        check("the truncated page is only its head",
              status == 200 and 0 < payload.get("bytes", 0) <= 4 * 1024 * 1024,
              str(payload.get("bytes")))

        # ---- 5. the old days leave the working set, and stay findable ----
        old_days = []
        for i in range(40):
            day = day_offset(200 + i)
            old_days.append(day)
            write_file(os.path.join(journal_dir, day + ".md"),
                       "# " + day + "\n\nARCHIVEMARKER%d happened.\n" % (200 + i))
        status, payload = call(agent_port, "POST", "/api/workspaces/%s/gc" % wid, {})
        check("the cleaner runs", status == 200, "%s %s" % (status, str(payload)[:200]))
        archive_dir = os.path.join(run_dir, "journal_archive")
        archived = sorted(os.listdir(archive_dir)) if os.path.isdir(archive_dir) else []
        check("the old day pages are archived", len(archived) >= 10, len(archived))
        still_there = [d for d in old_days[:10]
                       if os.path.exists(os.path.join(journal_dir, d + ".md"))]
        check("the newest day pages stay in the working set",
              len(still_there) == 10,
              "%d of 10: %s" % (len(still_there), str(still_there)))
        status, payload = call(agent_port, "GET", "/api/workspaces/%s/journal" % wid)
        listed = [d.get("date") for d in payload.get("days", [])]
        check("the archived days left the pointer list",
              not any(d in listed for d in old_days[35:]), str(listed)[:200])
        # The oldest archived page is still findable: archiving is not
        # amnesia.
        word = "ARCHIVEMARKER239"
        out = chat_tool_output(agent_port, wid, FINDARCHIVED + " " + word, "s_findarch")
        check("an archived day is still findable", word in out, out[:300])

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
