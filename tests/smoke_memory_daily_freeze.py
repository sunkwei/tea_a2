#!/usr/bin/env python3
"""The memory block is frozen on the nightly journal - not on the calendar.

The block that carries the durable notes into the prompt used to be keyed by
the local day: it was rebuilt at midnight even with the nightly journal
switched off, and every note written during the day slipped into the prompt
without anybody deciding that it should.

The rule now (docs/memory-design.md 4.3):

  * the version of the block is the local day the nightly round last wrote a
    page - the journal is what moves the memory forward;
  * a journal that is off, or that has not run, leaves the block exactly as
    it was: the notes do not change and neither does the prompt;
  * the version only moves forward: a round that caught up an earlier day
    does not drag the memory back.

Usage: python tests/smoke_memory_daily_freeze.py [path-to-tea_agent-binary]
"""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from harness import call, free_port, wait_health, write_file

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


class MockProvider(BaseHTTPRequestHandler):
    """A provider that answers with two words and records what it was sent."""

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


def stable_region(messages):
    """The second system message: the memory of the day and the summary."""
    seen = 0
    for m in messages:
        if m.get("role") != "system":
            continue
        seen += 1
        if seen == 2:
            c = m.get("content")
            return c if isinstance(c, str) else ""
    return ""


def write_note(path, note_id, text):
    """One note in memory.json - the shape the program itself writes.

    A note whose source is not "agent" is a person's note: it is always in
    force, so it lands in the prompt without any relevance threshold.
    """
    notes = []
    if os.path.isfile(path):
        try:
            with open(path, encoding="utf-8") as f:
                notes = json.load(f).get("notes") or []
        except (IOError, ValueError):
            notes = []
    notes.append({
        "id": note_id,
        "text": text,
        "source": "user",
        "weight_base": 1.0,
        "created_at": "2026-01-01T00:00:00Z",
        "decay_anchor": "2026-01-01T00:00:00Z",
    })
    write_file(path, json.dumps({"notes": notes, "updated_at": "2026-01-01T00:00:00Z"},
                                ensure_ascii=False, indent=2))


def write_journal_state(path, date, outcome):
    """The record the nightly round leaves behind."""
    write_file(path, json.dumps({
        "date": date,
        "session_id": "s_nightly",
        "turn_id": "t_nightly",
        "at": "2026-01-01T00:00:00Z",
        "attempts": 1,
        "outcome": outcome,
        "stop_reason": "",
    }, ensure_ascii=False, indent=2))


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-freeze-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    notes_path = os.path.join(run_dir, "memory", "memory.json")
    state_path = os.path.join(run_dir, "journal_nightly.json")
    block_path = os.path.join(run_dir, "memory", "daily.md")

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
    # The workspace has to exist before the server starts: `--workspace`
    # registers a path that is already there. And the first note has to be
    # on disk before the first request - that request is the one that builds
    # the frozen block.
    if not os.path.isdir(ws_dir):
        os.makedirs(ws_dir)
    write_note(notes_path, "n_freeze_1", "the broker talks to the devices")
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

    def ask(session, text):
        """One turn; the stable region of the request it produced."""
        del records[:]
        status, _ = call(agent_port, "POST", "/api/chat",
                         {"workspace_id": wid, "message": text, "session_id": session})
        if not records:
            return status, ""
        return status, stable_region(records[0].get("messages") or [])

    try:
        if not wait_health(agent_port):
            print("the agent did not come up")
            return 2
        wid = call(agent_port, "GET", "/api/workspaces")[1]["workspaces"][0]["id"]

        # ---- 1. the block exists and names the journal version -----------
        status, region = ask("s_freeze", "what do you know?")
        check("the turn ran", status == 200 and region, status)
        check("the note is in the request", "the broker talks to the devices" in region,
              region[:200])
        check("the block is on disk", os.path.isfile(block_path), block_path)
        with open(block_path, encoding="utf-8") as f:
            header = f.readline()
        check("the block names the journal version, not the calendar day",
              header.startswith("# tea_agent memory snapshot (journal "), header[:120])
        frozen_hash = hashlib.sha256(region.encode("utf-8")).hexdigest()

        # ---- 2. a note written now does not change the request ----------
        write_note(notes_path, "n_freeze_2", "the zones are per operator")
        status, region2 = ask("s_freeze", "and the zones?")
        check("the request did not change when a note was written",
              hashlib.sha256(region2.encode("utf-8")).hexdigest() == frozen_hash,
              region2[:200])
        check("the new note is not in the request yet",
              "the zones are per operator" not in region2, region2[:300])

        # ---- 3. a round that wrote no page does not advance it ---------
        write_journal_state(state_path, "2026-01-02", "missing")
        status, region3 = ask("s_freeze", "anything new?")
        check("a round without a page does not move the memory",
              hashlib.sha256(region3.encode("utf-8")).hexdigest() == frozen_hash,
              region3[:200])

        # ---- 4. the journal writes a day: the memory moves forward ------
        write_journal_state(state_path, "2026-01-02", "written")
        status, region4 = ask("s_freeze", "what changed?")
        check("the journal advanced the memory",
              "the zones are per operator" in region4, region4[:300])
        with open(block_path, encoding="utf-8") as f:
            header4 = f.readline()
        check("the block names the day the journal wrote",
              "2026-01-02" in header4, header4[:120])
        moved_hash = hashlib.sha256(region4.encode("utf-8")).hexdigest()

        # ---- 5. the version does not go backwards ------------------------
        write_journal_state(state_path, "2026-01-01", "written")
        status, region5 = ask("s_freeze", "and before that?")
        check("a round that caught up an earlier day does not drag the memory back",
              hashlib.sha256(region5.encode("utf-8")).hexdigest() == moved_hash,
              region5[:200])

        # ---- 6. the frozen block survives a restart ----------------------
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except Exception:
            proc.kill()
        proc = subprocess.Popen([
            binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
            "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
            "--log-file", os.path.join(tmp, "tea_agent2.log"), "--workspace", ws_dir,
        ])
        if not wait_health(agent_port):
            print("the agent did not come back up")
            return 2
        status, region6 = ask("s_freeze", "still there?")
        check("the frozen block is still the same after a restart",
              hashlib.sha256(region6.encode("utf-8")).hexdigest() == moved_hash,
              region6[:200])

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
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
