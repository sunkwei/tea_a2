#!/usr/bin/env python3
"""Smoke test for the approval gate (an action waits for a person first).

The rules travel with the turn:

    "policy": {"approvals": {
        "rules": [{"id": "delete", "tools": ["toolkit_exec"],
                   "patterns": ["rm "], "action": "ask",
                   "reason": "deleting needs a human", "timeout_ms": 600000}],
        "default_action": "allow", "timeout_ms": 600000}}

What is pinned here:

  * an "allow" rule lets the tool run with no approval_required at all;
  * an "ask" rule holds the action **before** it runs: approval_required is
    emitted, the tool has not run yet, and the turn is still running;
  * allow_once lets the action run and the turn finishes;
  * deny / timeout stop the action without running it, and say why;
  * allow_always lets the action run and the next call the same rule covers
    does not ask again (within the turn, and the rule id is remembered on the
    machine for later turns);
  * a "deny" rule refuses the action without asking anybody;
  * a malformed rule table is refused with 400 invalid_policy;
  * the capability flags advertise approvals.

Usage: python3 tests/smoke_approvals.py [path-to-tea_agent-binary]

Needs the mock provider from the test itself (free, no network).
"""

import http.client
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler

from harness import free_port, wait_health

try:
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Provider(BaseHTTPRequestHandler):
    """A mock model: asks for a command, then answers with what it said.

    "RUN <cmd>"   one tool call, then a final answer.
    "RUN2 <cmd>"  two calls of the same command (the second one after the
                  first result came back), then a final answer.
    """

    def log_message(self, *args):
        pass

    def _chunk(self, payload):
        try:
            self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())
            self.wfile.flush()
        except OSError:
            pass

    def _tool_call(self, name, args, call_id):
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"role": "assistant", "tool_calls": [{
                "index": 0, "id": call_id, "type": "function",
                "function": {"name": name, "arguments": json.dumps(args)},
            }]}, "finish_reason": None}],
        })
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}],
        })

    def _text(self, text):
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {"content": text}, "finish_reason": None}],
        })
        self._chunk({
            "id": "c1", "object": "chat.completion.chunk",
            "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
        })

    def do_POST(self):  # noqa: N802 (http.server API)
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        messages = body.get("messages") or []
        text = ""
        for m in messages:
            if m.get("role") != "user":
                continue
            c = m.get("content")
            if isinstance(c, str):
                text = c
                break
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        tool_msgs = [m for m in messages if m.get("role") == "tool"]
        if text.startswith("RUN2 "):
            command = text[5:].strip()
            if len(tool_msgs) < 2:
                self._tool_call("toolkit_exec", {"command": command},
                                "call_%d" % (len(tool_msgs) + 1))
                return
            result = tool_msgs[-1].get("content") or ""
            self._text("the tool said: " + result[:200])
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
            return
        if not tool_msgs:
            command = text[4:].strip() if text.startswith("RUN ") else "echo hi"
            self._tool_call("toolkit_exec", {"command": command}, "call_1")
            return
        result = tool_msgs[-1].get("content") or ""
        self._text("the tool said: " + result[:200])
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


def request(port, method, path, body=None, timeout=60):
    head = {"Content-Type": "application/json"} if body is not None else {}
    payload = json.dumps(body).encode() if body is not None else None
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request(method, path, body=payload, headers=head)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        parsed = json.loads(raw or b"null")
    except ValueError:
        parsed = None
    return resp.status, parsed


def read_events(port, turn_id, since=0, timeout=1.5):
    """Read the frames of a turn for a while, then close the stream."""
    frames = []
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        conn.request("GET", "/api/turns/%s/events?since=%d" % (turn_id, since))
        resp = conn.getresponse()
        while True:
            line = resp.readline()
            if not line:
                break
            line = line.strip()
            if not line.startswith(b"data: "):
                continue
            payload = line[6:]
            try:
                event = json.loads(payload)
            except ValueError:
                continue
            frames.append(event)
            if event.get("type") in ("done", "error", "stopped"):
                break
    except (OSError, http.client.HTTPException):
        pass
    finally:
        conn.close()
    return frames


def wait_for(port, turn_id, predicate, timeout=15.0):
    """Poll the status handle (and the frames) until predicate is true."""
    deadline = time.time() + timeout
    status = {}
    frames = []
    since = 0
    while time.time() < deadline:
        _, status = request(port, "GET", "/api/turns/%s" % turn_id)
        if status and status.get("last_seq", 0) > since:
            got = read_events(port, turn_id, since=since, timeout=0.4)
            frames.extend(got)
            for one in got:
                seq = int(one.get("seq") or 0)
                if seq > since:
                    since = seq
        if predicate(status, frames):
            return status, frames
        if status and not status.get("running") and status.get("state") != "running":
            if status.get("last_seq", 0) > since:
                frames.extend(read_events(port, turn_id, since=since, timeout=0.4))
            return status, frames
        time.sleep(0.05)
    return status, frames


def frames_of(frames, kind):
    return [f for f in frames if f.get("type") == kind]


def tool_results(frames):
    return [f for f in frames if f.get("type") == "tool_result"]


def submit(port, ws_id, message, policy):
    body = {"workspace_id": ws_id, "message": message, "provider": "mock",
            "model": "m", "async": True, "policy": policy}
    status, resp = request(port, "POST", "/api/chat", body)
    if status not in (200, 202) or not isinstance(resp, dict):
        return status, None
    return status, resp.get("turn_id")


def decide(port, turn_id, approval_id, decision):
    return request(port, "POST", "/api/turns/%s/approvals/%s" % (turn_id, approval_id),
                   {"decision": decision})


def main():
    binary = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.join(REPO_ROOT, "build", "bin", "tea_agent")
    )
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    provider = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    provider.daemon_threads = True
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    provider_port = provider.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_approval_")
    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(ws_dir)
    tea_home = os.path.join(tmp, "home")
    os.makedirs(tea_home)
    marker = os.path.join(tmp, "should-not-exist.txt")
    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d/v1
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""" % (provider_port,))

    agent_port = free_port()
    agent = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", tea_home,
        "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(agent_port):
            print("agent did not become healthy")
            return 1
        _, listing = request(agent_port, "GET", "/api/workspaces")
        ws_id = listing["workspaces"][0]["id"]

        # ---- 0) capabilities advertise approvals --------------------------
        _, features = request(agent_port, "GET", "/api/capabilities")
        check("the capability flags advertise approvals",
              isinstance(features, dict) and features.get("features", {}).get("approvals") is True,
              features)

        # ---- 1) an "allow" rule runs the tool without asking --------------
        status, turn_id = submit(agent_port, ws_id, "RUN echo allow-rule", {
            "approvals": {"rules": [
                {"id": "allow_echo", "tools": ["toolkit_exec"],
                 "patterns": ["echo "], "action": "allow"}]}})
        check("the allow-rule turn submitted", status in (200, 202), status)
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))
        check("the allow-rule turn finished", status_json.get("state") == "done", status_json)
        check("no approval was asked", not frames_of(frames, "approval_required"), frames)
        results = tool_results(frames)
        check("the allowed tool ran", bool(results) and "allow-rule" in str(results[0].get("output")),
              results[:1])

        # ---- 2) an "ask" rule holds the action before it runs -------------
        status, turn_id = submit(agent_port, ws_id, "RUN echo held-action", {
            "approvals": {"rules": [
                {"id": "ask_echo", "tools": ["toolkit_exec"],
                 "patterns": ["echo "], "action": "ask",
                 "reason": "echoing needs a human", "timeout_ms": 30000}]}})
        check("the ask-rule turn submitted", status in (200, 202), status)
        status_json, frames = wait_for(
            agent_port, turn_id, lambda s, f: bool(frames_of(f, "approval_required")))
        asks = frames_of(frames, "approval_required")
        check("approval_required was emitted", bool(asks), frames)
        ask = asks[0] if asks else {}
        check("the request names the tool and the rule",
              ask.get("tool") == "toolkit_exec" and ask.get("rule_id") == "ask_echo", ask)
        check("the request says why", ask.get("reason") == "echoing needs a human", ask)
        check("the action has not run yet", not tool_results(frames), frames)
        check("the turn is still running while it waits",
              status_json.get("running") is True and status_json.get("state") == "running",
              status_json)
        _, fresh = request(agent_port, "GET", "/api/turns/%s" % turn_id)
        pend = (fresh or {}).get("pending_approvals") or []
        check("the handle lists the pending approval",
              any(p.get("approval_id") == ask.get("approval_id") for p in pend), pend)

        # judge with a wrong decision -> 400; unknown id -> 404
        st, _ = request(agent_port, "POST",
                        "/api/turns/%s/approvals/%s" % (turn_id, ask.get("approval_id")),
                        {"decision": "maybe"})
        check("an unknown decision is refused", st == 400, st)
        st, _ = request(agent_port, "POST",
                        "/api/turns/%s/approvals/ap_nope" % turn_id, {"decision": "deny"})
        check("an unknown approval id is 404", st == 404, st)

        # allow_once -> the action runs and the turn finishes
        st, resp = decide(agent_port, turn_id, ask.get("approval_id"), "allow_once")
        check("allow_once was accepted", st == 200 and resp.get("ok") is True, (st, resp))
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))
        check("the approved turn finished", status_json.get("state") == "done", status_json)
        results = tool_results(frames)
        check("the approved action ran and its output came back",
              bool(results) and "held-action" in str(results[0].get("output")), results[:1])
        resolved = frames_of(frames, "approval_resolved")
        check("approval_resolved carries the decision",
              bool(resolved) and resolved[0].get("outcome") == "allow_once", resolved)
        st, _ = decide(agent_port, turn_id, ask.get("approval_id"), "allow_once")
        check("a decision after the fact is refused", st == 404, st)

        # ---- 3) deny stops the action without running it ------------------
        status, turn_id = submit(agent_port, ws_id, "RUN touch %s" % marker, {
            "approvals": {"rules": [
                {"id": "ask_touch", "tools": ["toolkit_exec"], "patterns": ["touch "],
                 "action": "ask", "reason": "creating files needs a human"}]}})
        status_json, frames = wait_for(
            agent_port, turn_id, lambda s, f: bool(frames_of(f, "approval_required")))
        ask = (frames_of(frames, "approval_required") or [{}])[0]
        st, _ = decide(agent_port, turn_id, ask.get("approval_id"), "deny")
        check("deny was accepted", st == 200, st)
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))
        check("the denied turn finishes normally", status_json.get("state") == "done", status_json)
        results = tool_results(frames)
        check("the denied action did not run", not os.path.exists(marker), marker)
        check("the tool result says it was denied",
              bool(results) and results[0].get("ok") is False and
              "denied by the person" in str(results[0].get("output")), results[:1])

        # ---- 4) a timeout stops the action too ----------------------------
        status, turn_id = submit(agent_port, ws_id, "RUN touch %s" % marker, {
            "approvals": {"rules": [
                {"id": "ask_timeout", "tools": ["toolkit_exec"], "patterns": ["touch "],
                 "action": "ask", "reason": "nobody will answer", "timeout_ms": 300}]}})
        status_json, frames = wait_for(
            agent_port, turn_id, lambda s, f: bool(frames_of(f, "approval_required")))
        ask = (frames_of(frames, "approval_required") or [{}])[0]
        check("the timeout request went out", bool(ask), frames)
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"),
                                       timeout=20.0)
        check("the timed-out turn finishes", status_json.get("state") == "done", status_json)
        resolved = frames_of(frames, "approval_resolved")
        check("the timeout was reported as the outcome",
              bool(resolved) and resolved[0].get("outcome") == "timeout", resolved)
        results = tool_results(frames)
        check("the timed-out action did not run", not os.path.exists(marker), marker)
        check("the tool result says it timed out",
              bool(results) and "in time" in str(results[0].get("output")), results[:1])

        # ---- 5) allow_always: the next call of the rule does not ask ------
        status, turn_id = submit(agent_port, ws_id, "RUN2 echo always-twice", {
            "approvals": {"rules": [
                {"id": "ask_always_twice", "tools": ["toolkit_exec"],
                 "patterns": ["echo "], "action": "ask",
                 "reason": "ask once, then remember", "timeout_ms": 30000}]}})
        status_json, frames = wait_for(
            agent_port, turn_id, lambda s, f: bool(frames_of(f, "approval_required")))
        asks = frames_of(frames, "approval_required")
        ask = asks[0] if asks else {}
        st, _ = decide(agent_port, turn_id, ask.get("approval_id"), "allow_always")
        check("allow_always was accepted", st == 200, st)
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))
        check("the allow_always turn finished", status_json.get("state") == "done", status_json)
        asks = frames_of(frames, "approval_required")
        check("the second call did not ask again", len(asks) == 1, len(asks))
        results = tool_results(frames)
        check("both calls ran", len(results) == 2 and
              all("always-twice" in str(r.get("output")) for r in results), results)
        # remembered on the machine: the next turn with the same rule id
        # runs without asking
        status, turn_id = submit(agent_port, ws_id, "RUN echo remembered", {
            "approvals": {"rules": [
                {"id": "ask_always_twice", "tools": ["toolkit_exec"],
                 "patterns": ["echo "], "action": "ask", "timeout_ms": 30000}]}})
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))
        check("a remembered rule does not ask again in a later turn",
              not frames_of(frames, "approval_required") and
              any("remembered" in str(r.get("output")) for r in tool_results(frames)),
              frames)

        # ---- 6) a "deny" rule refuses without asking ----------------------
        status, turn_id = submit(agent_port, ws_id, "RUN touch %s" % marker, {
            "approvals": {"rules": [
                {"id": "deny_touch", "tools": ["toolkit_exec"], "patterns": ["touch "],
                 "action": "deny", "reason": "never touch"}]}})
        status_json, frames = wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))
        check("the deny-rule turn finished", status_json.get("state") == "done", status_json)
        check("a deny rule asks nobody", not frames_of(frames, "approval_required"), frames)
        check("a deny rule stops the action", not os.path.exists(marker), marker)
        results = tool_results(frames)
        check("the policy denial says why",
              bool(results) and "never touch" in str(results[0].get("output")), results[:1])

        # ---- 7) default_action: ask with no rules at all ------------------
        status, turn_id = submit(agent_port, ws_id, "RUN echo default-ask", {
            "approvals": {"rules": [], "default_action": "ask",
                          "timeout_ms": 30000}})
        status_json, frames = wait_for(
            agent_port, turn_id, lambda s, f: bool(frames_of(f, "approval_required")))
        asks = frames_of(frames, "approval_required")
        check("default_action ask asks with no rule", bool(asks), frames)
        ask = asks[0] if asks else {}
        check("the request names the tool", ask.get("tool") == "toolkit_exec", ask)
        st, _ = decide(agent_port, turn_id, ask.get("approval_id"), "deny")
        check("the default-ask decision was accepted", st == 200, st)
        wait_for(agent_port, turn_id, lambda s, f: not s.get("running"))

        # ---- 8) a malformed rule table is refused -------------------------
        status, resp = request(agent_port, "POST", "/api/chat", {
            "workspace_id": ws_id, "message": "RUN echo bad", "provider": "mock",
            "model": "m", "policy": {"approvals": {"rules": [{"id": "x", "action": "maybe"}]}}})
        check("a malformed approval rule is refused with 400",
              status == 400 and isinstance(resp, dict) and
              (resp.get("error") or {}).get("code") == "invalid_policy",
              (status, resp))
        status, resp = request(agent_port, "POST", "/api/chat", {
            "workspace_id": ws_id, "message": "RUN echo bad", "provider": "mock",
            "model": "m", "policy": {"approvals": {"nope": 1}}})
        check("an unknown approval key is refused with 400",
              status == 400 and isinstance(resp, dict) and
              (resp.get("error") or {}).get("code") == "invalid_policy",
              (status, resp))
    finally:
        try:
            agent.terminate()
            agent.wait(timeout=10)
        except Exception:
            agent.kill()
        provider.shutdown()

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
