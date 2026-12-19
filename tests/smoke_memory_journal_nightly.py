#!/usr/bin/env python3
"""The journal layer: the day gets pointers, and the day gets written down.

docs/memory-design.md §2.2 and §5 (P2) promise two things about the journal:

  * the catalog carries the **date pointers** - the days that have a page -
    so a session that crosses midnight still knows what yesterday was about
    ("跨天会话能在目录块里看到昨天的日记指针");
  * there is a **nightly round** (R1): at the configured hour the agent is
    asked to write the day down, and the page lands in
    `journal/YYYY-MM-DD.md`.

This pins both, plus the bookkeeping that keeps the round to one turn a day:

  * the tail block names the days that have a page - today and yesterday
    are marked as such, and the page is named by its ref;
  * the nightly round starts a turn that writes the page, and the page is
    really there afterwards;
  * the round does not run twice for the same day;
  * a day the workspace was not used on is not given a round (there is
    nothing to write down, and it would cost a model call);
  * the round can be started on demand for a day that was missed.

Usage: python tests/smoke_memory_journal_nightly.py [path-to-tea_agent-binary]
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
from harness import call, free_port, wait_for, wait_health, write_file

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

# The page the nightly round was asked to write (the mock pretends to be the
# agent and writes it with the file tool).
WROTE = []

# On: the model answers the nightly round with words and no page. The round
# then ends with nothing on disk - the case the accounting has to notice.
NO_PAGE = [False]


def today():
    return time.strftime("%Y-%m-%d", time.localtime())


def yesterday():
    return time.strftime("%Y-%m-%d", time.localtime(time.time() - 86400))


class MockProvider(BaseHTTPRequestHandler):
    """The nightly round: a tool call that writes the day's page."""

    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            payload = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            payload = {}
        records.append(payload)
        messages = payload.get("messages") or []

        user_text = ""
        tool_count = 0
        for m in messages:
            role = m.get("role")
            content = m.get("content")
            if role == "user" and isinstance(content, str):
                user_text = content
            elif role == "tool":
                tool_count += 1

        if tool_count == 0 and "Nightly journal round" in user_text:
            if NO_PAGE[0]:
                # The round says its piece and writes nothing.
                self._content("nothing to add")
                return
            # The nightly prompt: write the day's page.
            day = ""
            for token in user_text.split():
                if len(token) == 10 and token[4] == "-" and token[7] == "-":
                    day = token
                    break
            path = ".tea_agent_run/journal/%s.md" % day
            WROTE.append(path)
            self._tool_call("call_write", "toolkit_file",
                            {"op": "write", "path": path, "content": "NIGHTLY PAGE"})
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


def user_text(messages):
    """The user's message - found by role, NOT by position."""
    for m in messages:
        if m.get("role") == "user":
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


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-journal-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    # A page from yesterday: the pointer must name it, and mark it as
    # yesterday.
    write_file(os.path.join(run_dir, "journal", yesterday() + ".md"),
               "# " + yesterday() + "\n\nYesterday we fixed the broker.\n")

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

        # ---- 0. the nightly journal is off by default; curl can query/toggle
        status, info = call(agent_port, "GET",
                            "/api/workspaces/%s/journal/nightly" % wid)
        check("the nightly journal is off by default",
              status == 200 and info.get("enabled") is False, str(info)[:300])
        check("the nightly journal reports its hour", info.get("hour") == 23,
              str(info)[:300])
        # 开启：写进工作区 settings.yaml（journal_nightly_enabled: true）
        status, info = call(agent_port, "PUT",
                            "/api/workspaces/%s/journal/nightly" % wid,
                            {"enabled": True})
        check("the nightly journal can be switched on (PUT enabled=true)",
              status == 200 and info.get("ok") is True and info.get("enabled") is True,
              str(info)[:300])
        try:
            with open(os.path.join(run_dir, "settings.yaml"), encoding="utf-8") as f:
                saved = f.read()
        except IOError:
            saved = ""
        check("the switch is saved in settings.yaml",
              "journal_nightly_enabled: true" in saved, saved[:300])
        status, info = call(agent_port, "GET",
                            "/api/workspaces/%s/journal/nightly" % wid)
        check("a fresh query sees the nightly journal on", info.get("enabled") is True,
              str(info)[:300])
        status, info = call(agent_port, "PUT",
                            "/api/workspaces/%s/journal/nightly" % wid,
                            {"enabled": False})
        check("the nightly journal can be switched off again (PUT enabled=false)",
              status == 200 and info.get("enabled") is False, str(info)[:300])
        status, j = call(agent_port, "GET", "/api/workspaces/%s/journal" % wid)
        check("the journal reports the nightly switch",
              (j.get("nightly") or {}).get("enabled") is False,
              str(j.get("nightly"))[:200])
        status, bad = call(agent_port, "PUT",
                           "/api/workspaces/%s/journal/nightly" % wid, {})
        check("a PUT without a boolean 'enabled' is refused", status == 400,
              "%s %s" % (status, bad))

        # ---- 1. the pointer of yesterday is in the tail block -------------
        del records[:]
        status, _ = call(agent_port, "POST", "/api/chat",
                         {"workspace_id": wid, "message": "what did we do yesterday?",
                          "session_id": "s_journal"})
        check("the turn ran", status == 200 and records, status)
        if not records:
            return 2
        messages = records[0].get("messages") or []
        tail = tail_text(messages)
        check("the tail block names the journal days",
              "Journal days" in tail, tail[:300])
        check("the tail block names yesterday",
              yesterday() in tail and "yesterday" in tail, tail[:400])
        check("the tail block names today's page",
              today() in tail and "today" in tail, tail[:400])
        check("the pointer gives the ref of the page",
              "journal:%s.md" % yesterday() in tail, tail[:400])
        check("the pointer is not the page itself",
              "Yesterday we fixed the broker" not in tail, tail[:400])

        # ---- 2. the nightly round writes the day --------------------------
        del records[:]
        del WROTE[:]
        status, payload = call(agent_port, "POST",
                               "/api/workspaces/%s/journal/nightly" % wid, {})
        check("the nightly round started", status == 200 and payload.get("ok"),
              str(payload)[:300])
        check("the round is for today", payload.get("date") == today(),
              str(payload)[:200])
        check("the round has a turn", bool(payload.get("turn_id")),
              str(payload)[:200])
        page = os.path.join(run_dir, "journal", today() + ".md")
        # The round is a turn like any other: it reaches the model in the
        # background, so the page is what says it ran.
        check("the page is really there",
              wait_for(lambda: os.path.isfile(page)), page)
        check("the round asked the agent to write the day",
              wait_for(lambda: any("Nightly journal round" in user_text(r.get("messages") or [])
                                   for r in records)), len(records))
        # Before the model is called, the round's prompt must declare its
        # hard limit: 100 rounds.
        prompt_text = ""
        for r in records:
            for m in (r.get("messages") or []):
                if m.get("role") == "user" and isinstance(m.get("content"), str) \
                        and "Nightly journal round" in m.get("content"):
                    prompt_text = m.get("content")
        check("the prompt declares the 100-round limit",
              "within 100 rounds" in prompt_text, prompt_text[-300:])
        # The wall-clock ceiling is declared as well: a limit the model was
        # never told about is a limit it cannot respect on purpose.
        check("the prompt declares the 15-minute limit",
              "within 15 minutes" in prompt_text, prompt_text[-300:])
        if os.path.isfile(page):
            with open(page, encoding="utf-8") as f:
                check("the page has what the agent wrote",
                      "NIGHTLY PAGE" in f.read(), "")

        # ---- 3. the bookkeeping -------------------------------------------
        status, payload = call(agent_port, "GET", "/api/workspaces/%s/journal" % wid)
        days = payload.get("days") or []
        check("the journal lists the days",
              any(d.get("date") == today() for d in days), str(days)[:300])
        nightly = payload.get("nightly") or {}
        check("the journal reports the round", nightly.get("date") == today(),
              str(nightly)[:200])
        check("the journal reports the hour", nightly.get("hour") == 23,
              str(nightly)[:200])
        round_turn_id = nightly.get("turn_id")
        round_session = nightly.get("session_id") or ""

        # ---- 3b. the round accounts for itself when it ends --------------
        # The record is written when the round ENDS, not when it starts: a
        # round that was cut off by the budget is not a round that wrote the
        # day down, and the difference has to be on the record.
        state_file = os.path.join(run_dir, "journal_nightly.json")

        def recorded():
            try:
                with open(state_file, encoding="utf-8") as f:
                    return json.load(f)
            except (IOError, ValueError):
                return {}

        got = wait_for(lambda: recorded().get("outcome") == "written", 60)
        check("the round accounts for itself when it ends", got, str(recorded())[:200])
        rec = recorded()
        check("the record says the day was written down",
              rec.get("outcome") == "written", str(rec)[:200])
        check("the record counts the attempts", rec.get("attempts") == 1, str(rec)[:200])
        check("the record names the round", rec.get("turn_id") == round_turn_id,
              str(rec)[:200])
        # The turn's budget on disk says 100 iterations - the declaration and
        # the ceiling are the same number.
        traj_file = os.path.join(run_dir, "trajectories", (round_session or "") + ".jsonl")

        def round_budget():
            try:
                with open(traj_file, encoding="utf-8") as f:
                    for line in f:
                        line = line.strip()
                        if not line:
                            continue
                        t = json.loads(line)
                        if t.get("turn_id") == round_turn_id:
                            return t.get("budget") or {}
            except (IOError, ValueError):
                pass
            return {}

        got_budget = wait_for(lambda: round_budget(), 20)
        rb = round_budget()
        check("the round's budget is 100 iterations",
              got_budget and rb.get("max_iterations") == 100, str(rb)[:200])
        # And 15 minutes of wall clock - under the 20 minutes the operator
        # asked for. The turn's own deadline is what stops it, not a hope.
        check("the round's budget is 15 minutes of wall clock",
              got_budget and rb.get("max_wall_ms") == 15 * 60 * 1000, str(rb)[:200])
        check("the round's wall clock is under 20 minutes",
              got_budget and 0 < rb.get("max_wall_ms", 0) <= 20 * 60 * 1000,
              str(rb)[:200])
        status, payload = call(agent_port, "GET", "/api/workspaces/%s/journal" % wid)
        check("the journal reports the outcome",
              (payload.get("nightly") or {}).get("outcome") == "written",
              str(payload.get("nightly"))[:200])

        # ---- 4. the round does not run twice for the same day -------------
        del records[:]
        status, payload = call(agent_port, "POST",
                               "/api/workspaces/%s/journal/nightly" % wid, {})
        check("the round does not run twice", not payload.get("ok"), str(payload)[:200])
        check("the round says why it did not run",
              "already ran" in str(payload.get("skipped", "")), str(payload)[:200])
        check("the second round did not reach the model", not records, len(records))

        # ---- 5. a day the workspace was not used on is not given a round --
        del records[:]
        status, payload = call(agent_port, "POST",
                               "/api/workspaces/%s/journal/nightly" % wid,
                               {"date": "2020-01-02"})
        check("an unused day is not given a round", not payload.get("ok"),
              str(payload)[:200])
        check("the round says the day was unused",
              "not used" in str(payload.get("skipped", "")), str(payload)[:200])
        check("the unused day did not reach the model", not records, len(records))

        # ---- 5b. a round that wrote no page is a failed round, and the
        #              day may be tried again (once) ----------------------
        NO_PAGE[0] = True
        del records[:]
        # The day has no page at all: the round came back with words and
        # nothing on disk.
        try:
            os.remove(os.path.join(run_dir, "journal", today() + ".md"))
        except OSError:
            pass
        write_file(state_file,
                   json.dumps({"date": today(), "session_id": round_session,
                               "turn_id": "t_old", "at": "2020-01-01T00:00:00Z",
                               "attempts": 1, "outcome": "missing"},
                              ensure_ascii=False))
        status, payload = call(agent_port, "POST",
                               "/api/workspaces/%s/journal/nightly" % wid, {})
        check("a day without a page may be tried again",
              status == 200 and payload.get("ok"), str(payload)[:300])
        check("the retry is a round of its own", bool(payload.get("turn_id")),
              str(payload)[:200])
        # The account is written when the round ENDS: wait for the verdict,
        # not for the attempt counter (that one is written when it starts).
        got = wait_for(lambda: recorded().get("outcome") == "missing", 60)
        check("the failed round is accounted for", got, str(recorded())[:200])
        rec = recorded()
        check("a round without a page is recorded as missing",
              rec.get("outcome") == "missing", str(rec)[:200])
        check("the record counts the second attempt", rec.get("attempts") == 2,
              str(rec)[:200])
        check("the record says how the round stopped", "stop_reason" in rec,
              str(rec)[:200])

        # The third try is refused - and it does not reach the model.
        calls_before = len(records)
        status, payload = call(agent_port, "POST",
                               "/api/workspaces/%s/journal/nightly" % wid, {})
        check("the day is not tried for ever", not payload.get("ok"),
              str(payload)[:200])
        check("the day says why it stopped",
              "no page" in str(payload.get("skipped", "")), str(payload)[:200])
        check("the refused round did not reach the model", len(records) == calls_before,
              len(records))
        NO_PAGE[0] = False

        # ---- 6. tonight does not inherit last night's transcript -----------
        # The round keeps one session per workspace, and it used to carry the
        # whole transcript over: the second night opened with the first night's
        # tool calls in the prompt (a 187k-token first frame in this workspace),
        # and the model spent the round reading itself instead of the day.
        first_round = payload if isinstance(payload, dict) else {}
        round_session = ""
        status, j = call(agent_port, "GET", "/api/workspaces/%s/journal" % wid)
        if isinstance(j, dict):
            round_session = (j.get("nightly") or {}).get("session_id") or ""
        check("the first round left its session behind", bool(round_session), round_session)

        if round_session:
            # Pretend the last round was yesterday: the day is the only thing
            # that keeps a round to one a day, so moving it back re-opens today.
            write_file(os.path.join(run_dir, "journal_nightly.json"),
                       json.dumps({"date": yesterday(), "session_id": round_session,
                                   "turn_id": "t_old", "at": "2020-01-01T00:00:00Z"},
                                  ensure_ascii=False))
            del records[:]
            status, payload = call(agent_port, "POST",
                                   "/api/workspaces/%s/journal/nightly" % wid, {})
            check("the second night's round started",
                  status == 200 and payload.get("ok"), str(payload)[:300])
            check("the second night reuses the session",
                  payload.get("session_id") == round_session,
                  "%r vs %r" % (payload.get("session_id"), round_session))
            got_round = wait_for(
                lambda: any("Nightly journal round" in user_text(r.get("messages") or [])
                            for r in records), 60)
            check("the second night reached the model", got_round, len(records))
            if got_round:
                req = [r for r in records
                       if "Nightly journal round" in user_text(r.get("messages") or [])][0]
                msgs = [m for m in (req.get("messages") or [])
                        if isinstance(m, dict) and m.get("role") in ("user", "assistant", "tool")]
                check("the second night starts from an empty transcript", len(msgs) == 1,
                      str([m.get("role") for m in msgs])[:200])
                check("the second night did not carry last night's tool results",
                      not any(m.get("role") == "tool" for m in msgs),
                      str(msgs)[:300])
            page = os.path.join(run_dir, "journal", today() + ".md")
            check("the second night still writes the day",
                  wait_for(lambda: os.path.isfile(page), 60), page)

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
