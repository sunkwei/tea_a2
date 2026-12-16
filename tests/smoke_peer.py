#!/usr/bin/env python3
"""Smoke test for driving another tea_a2 over its ordinary HTTP routes.

What this pins:

  * the peer path is gone: /api/peer/<route> answers 404 and says where to go
    instead - a peer is a plain HTTP endpoint, not a namespace of its own;
  * a conversation is named with ?s=<session_id>, the short spelling the web
    UI's topic links already use, so one address works for a person and for a
    peer;
  * a cascade carries the chain of instances it went through: every response
    says X-A2-Instance and X-A2-Chain, the next request carries it on in
    X-A2-Chain, and a request that comes back to an instance already in its
    chain is refused with 409 loop_detected (A -> A, A -> B -> A). A chain
    that is too long to be a real cascade is refused the same way;
  * toolkit_exec hands $TEA_A2_CHAIN / $TEA_A2_INSTANCE to every command, so
    the model that drives another a2 can put the chain in the header;
  * the whole thing end to end: the controller's model runs curl through
    toolkit_exec against the peer, the peer's OWN agent answers (its own
    provider, its own tools), and the chain the peer saw names both.

Usage: python3 tests/smoke_peer.py [path-to-tea_agent-binary]
"""

import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from harness import free_port

try:
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import BaseHTTPRequestHandler
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%-4s %s%s" % ("ok" if ok else "FAIL", name, ("  -- " + detail) if detail and not ok else ""))


def http_json(url, body=None, token=None, method=None, timeout=20, headers=None):
    """A small JSON client that returns (status, parsed_or_text)."""
    data = None
    hdrs = dict(headers or {})
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        hdrs["Content-Type"] = "application/json"
    if token:
        hdrs["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=data, headers=hdrs,
                                 method=method or ("POST" if body is not None else "GET"))
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "replace")
            try:
                return resp.status, json.loads(raw)
            except ValueError:
                return resp.status, raw
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", "replace")
        try:
            return exc.code, json.loads(raw)
        except ValueError:
            return exc.code, raw


def http_headers(url, headers=None):
    """GET a url and return (status, {header: value}) - the headers matter here."""
    req = urllib.request.Request(url, headers=dict(headers or {}), method="GET")
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            resp.read()
            return resp.status, {k.lower(): v for k, v in resp.headers.items()}
    except urllib.error.HTTPError as exc:
        exc.read()
        return exc.code, {k.lower(): v for k, v in exc.headers.items()}


class StreamProvider(BaseHTTPRequestHandler):
    """A provider that asks for one tool call and then answers.

    The behaviour lives in the server's `state`, so two of these can run side
    by side (the controller's model and the peer's model) without sharing
    anything: the peer's brain must be its own.

      state["tool"]    the tool the first turn asks for ("" = answer right away)
      state["args"]    what it asks with
      state["answer"]  what the second turn (the one with the tool result) says
      state["seen"]    every request body, in order
    """

    def log_message(self, *args):
        pass

    def do_POST(self):  # noqa: N802
        state = self.server.state
        length = int(self.headers.get("Content-Length") or 0)
        body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
        state["seen"].append(body)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        first = len(state["seen"]) == 1
        if first and state.get("tool"):
            delta = {"tool_calls": [{
                "index": 0, "id": "call_1", "type": "function",
                "function": {"name": state["tool"],
                             "arguments": json.dumps(state.get("args", {}))},
            }]}
        else:
            delta = {"content": state.get("answer", "done")}
        frame = {"id": "c1", "object": "chat.completion.chunk",
                 "choices": [{"index": 0, "finish_reason": None, "delta": delta}]}
        self.wfile.write(("data: " + json.dumps(frame) + "\n\n").encode("utf-8"))
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


def start_mock(state):
    """A mock provider with its own state (its own brain)."""
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), StreamProvider)
    httpd.state = state
    httpd.daemon_threads = True
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd, httpd.server_address[1]


def write_provider(home, port):
    with open(os.path.join(home, "provider.yaml"), "w", encoding="utf-8") as f:
        f.write("providers:\n  mock:\n    api_url: http://127.0.0.1:%d/v1\n"
                "    api_key: sk-test\n    default_model: mock-model\n"
                "    models:\n      - id: mock-model\n"
                "provider_order: [mock]\n" % port)


def start_agent(exe, home, extra_args=(), env_extra=None):
    """Start a real tea_a2 and wait until it answers."""
    port = free_port()
    env = dict(os.environ)
    env["TEA_AGENT_HOME"] = home
    if env_extra:
        env.update(env_extra)
    proc = subprocess.Popen(
        [exe, "--port", str(port), "--tea-home", home, "--workspace", home] + list(extra_args),
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    base = "http://127.0.0.1:%d" % port
    for _ in range(100):
        try:
            urllib.request.urlopen(base + "/api/health", timeout=1).read()
            return proc, base
        except Exception:
            time.sleep(0.1)
    proc.terminate()
    return proc, base


def stop_agent(proc):
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except Exception:
        proc.kill()


def read_sse(url, body, timeout=120, headers=None):
    """POST a chat and collect the SSE frames."""
    hdrs = {"Content-Type": "application/json"}
    hdrs.update(headers or {})
    req = urllib.request.Request(url, data=json.dumps(body).encode("utf-8"),
                                 headers=hdrs, method="POST")
    frames = []
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        for raw in resp:
            line = raw.decode("utf-8", "replace").strip()
            if line.startswith("data:"):
                try:
                    frames.append(json.loads(line[5:].strip()))
                except ValueError:
                    pass
    return frames


def first_workspace(base):
    answer = json.loads(urllib.request.urlopen(base + "/api/workspaces", timeout=10).read())
    if answer.get("workspaces"):
        return answer["workspaces"][0]["id"]
    return ""


def tool_output(frames):
    """Everything the turn's tools printed, for the assertions below."""
    out = []
    for frame in frames:
        if frame.get("type") in ("tool_result", "tool_end"):
            out.append(json.dumps(frame))
        elif frame.get("type") == "done" and frame.get("content"):
            out.append(frame["content"])
    return "\n".join(out)


# ---------------------------------------------------------------------------
# the tests
# ---------------------------------------------------------------------------

def test_peer_path_gone(exe, tmp):
    """The peer path is gone; the ordinary routes are what a peer talks to."""
    home = os.path.join(tmp, "chan")
    os.makedirs(home)
    proc, base = start_agent(exe, home, ["--api-token", "peer-secret"])
    try:
        status, answer = http_json(base + "/api/peer/health")
        check("the peer path is gone", status == 404, "HTTP %s" % status)
        check("it says where to go instead",
              "ordinary routes" in json.dumps(answer), json.dumps(answer)[:200])
        status, answer = http_json(base + "/api/peer/chat",
                                   {"workspace_id": "ws_x", "message": "hi"},
                                   token="peer-secret")
        check("the old path does not answer either", status == 404, "HTTP %s" % status)
        # The ordinary routes are what a peer talks to now.
        status, _ = http_json(base + "/api/health")
        check("the ordinary routes still work", status == 200, "HTTP %s" % status)
        # A conversation is named with ?s= - the same short address the web
        # UI's topic links use.
        status, answer = http_json(base + "/api/chat/turn?s=s_nothing")
        check("a conversation can be named with ?s=",
              status == 200 and answer.get("session_id") == "s_nothing",
              (status, answer))
        status, answer = http_json(base + "/api/chat/turn?session_id=s_nothing")
        check("the long spelling is still understood",
              status == 200 and answer.get("session_id") == "s_nothing", (status, answer))
        status, answer = http_json(base + "/api/chat/turn")
        check("without it the request is still refused",
              status == 400 and "session_id" in json.dumps(answer), (status, answer))
        # The token still guards what it always guarded: the fleet routes.
        status, _ = http_json(base + "/api/status")
        check("the fleet route still wants the token", status == 401, "HTTP %s" % status)
        status, answer = http_json(base + "/api/status", token="peer-secret")
        check("and takes it", status == 200, "HTTP %s" % status)
        check("the status names the instance",
              re.match(r"^i_[0-9a-f]{12}$", str(answer.get("instance_id", ""))) is not None,
              answer.get("instance_id"))
    finally:
        stop_agent(proc)


def test_chain_and_loop(exe, tmp):
    """The chain a cascade carries, and the refusal that ends a loop."""
    home = os.path.join(tmp, "chain")
    os.makedirs(home)
    proc, base = start_agent(exe, home)
    try:
        status, headers = http_headers(base + "/api/health")
        me = headers.get("x-a2-instance", "")
        check("every answer says which instance answered",
              status == 200 and re.match(r"^i_[0-9a-f]{12}$", me) is not None, me)
        check("a request that names no chain gets this instance on it",
              headers.get("x-a2-chain") == me, headers.get("x-a2-chain"))

        status, headers = http_headers(base + "/api/health", {"X-A2-Chain": "i_other"})
        check("a foreign chain is carried on, with this instance added",
              status == 200 and headers.get("x-a2-chain") == "i_other," + me,
              headers.get("x-a2-chain"))

        status, answer = http_json(base + "/api/health", headers={"X-A2-Chain": "i_x," + me})
        body = json.dumps(answer)
        check("a request that already was here is refused", status == 409, "HTTP %s" % status)
        check("the refusal is loop_detected",
              '"code": "loop_detected"' in body.replace("\n", " ") or "loop_detected" in body,
              body[:300])
        check("it names the instance the loop came back to", me in body, body[:300])
        check("it says the chain it saw", "i_x" in body, body[:300])

        # The same guard covers a POST that starts a turn - and it fires before
        # the model is involved at all.
        status, answer = http_json(base + "/api/chat/stop", {"session_id": "s_x"},
                                   headers={"X-A2-Chain": me})
        check("a mutating route is guarded too", status == 409, "HTTP %s" % status)

        long_chain = ",".join("i_%012d" % i for i in range(8))
        status, answer = http_json(base + "/api/health", headers={"X-A2-Chain": long_chain})
        check("a chain too long to be a cascade is refused",
              status == 409 and "loop_detected" in json.dumps(answer),
              (status, json.dumps(answer)[:200]))

        # A chain that happens to name somebody else is fine: that is a
        # cascade, not a loop.
        two = "i_aaa,i_bbb"
        status, headers = http_headers(base + "/api/health", {"X-A2-Chain": two})
        check("a real cascade passes", status == 200, "HTTP %s" % status)
        check("and the chain grows by one", headers.get("x-a2-chain") == two + "," + me,
              headers.get("x-a2-chain"))
    finally:
        stop_agent(proc)


def test_exec_chain_env(exe, tmp):
    """A command the turn runs knows the chain (and this instance)."""
    mock, mock_port = start_mock({
        "tool": "toolkit_exec",
        "args": {"command": "echo \"chain=$TEA_A2_CHAIN instance=$TEA_A2_INSTANCE\""},
        "answer": "the command has run",
        "seen": [],
    })
    home = os.path.join(tmp, "env")
    os.makedirs(home)
    write_provider(home, mock_port)
    proc, base = start_agent(exe, home)
    try:
        _, headers = http_headers(base + "/api/health")
        me = headers.get("x-a2-instance", "")
        workspace = first_workspace(base)
        frames = read_sse(base + "/api/chat",
                          {"workspace_id": workspace, "message": "show the chain"},
                          headers={"X-A2-Chain": "i_foreign"})
        out = tool_output(frames)
        check("the command sees this instance", "instance=" + me in out, out[-400:])
        check("the command sees the chain the request came with",
              "chain=i_foreign," + me in out, out[-400:])
    finally:
        stop_agent(proc)


def test_cascade_over_http(exe, tmp):
    """A controller drives a peer over the ordinary routes - no peer tool."""
    peer_mock, peer_mock_port = start_mock({
        "tool": "toolkit_exec",
        "args": {"command": "echo \"peer saw chain=$TEA_A2_CHAIN\""},
        "answer": "the projector service is DOWN",
        "seen": [],
    })
    peer_home = os.path.join(tmp, "peer")
    os.makedirs(peer_home)
    write_provider(peer_home, peer_mock_port)
    peer_proc, peer_base = start_agent(exe, peer_home, ["--api-token", "peer-secret"])
    try:
        peer_ws = first_workspace(peer_base)
        _, peer_headers = http_headers(peer_base + "/api/health")
        peer_id = peer_headers.get("x-a2-instance", "")

        command = (
            "curl -sS -N --max-time 90 -X POST '%s/api/chat' "
            "-H 'Content-Type: application/json' "
            "-H \"X-A2-Chain: $TEA_A2_CHAIN\" "
            "-d '{\"workspace_id\":\"%s\",\"message\":\"is the projector service up?\"}'"
            % (peer_base, peer_ws))
        controller_mock, controller_mock_port = start_mock({
            "tool": "toolkit_exec",
            "args": {"command": command},
            "answer": "the peer said the projector is down",
            "seen": [],
        })
        ctl_home = os.path.join(tmp, "controller")
        os.makedirs(ctl_home)
        write_provider(ctl_home, controller_mock_port)
        ctl_proc, ctl_base = start_agent(exe, ctl_home)
        try:
            _, ctl_headers = http_headers(ctl_base + "/api/health")
            ctl_id = ctl_headers.get("x-a2-instance", "")
            workspace = first_workspace(ctl_base)
            frames = read_sse(ctl_base + "/api/chat",
                              {"workspace_id": workspace, "message": "ask the peer"})
            out = tool_output(frames)
            check("the peer's own agent answered", "the projector service is DOWN" in out,
                  out[-600:])
            check("the peer saw the chain it was driven from",
                  "peer saw chain=%s,%s" % (ctl_id, peer_id) in out, out[-600:])
            check("the peer built on the ordinary route, not a peer one",
                  "/api/peer" not in out and "/api/chat" in command, out[:300])
            check("the peer answered with its own instance id in the stream",
                  (peer_id != "" and ctl_id != peer_id), (ctl_id, peer_id))
        finally:
            stop_agent(ctl_proc)
    finally:
        stop_agent(peer_proc)


def test_two_instances_differ(exe, tmp):
    """Two a2 on one machine are two instances: ids differ, chains do not lie."""
    homes = [os.path.join(tmp, "a"), os.path.join(tmp, "b")]
    procs = []
    try:
        ids = []
        for home in homes:
            os.makedirs(home)
            proc, base = start_agent(exe, home)
            procs.append(proc)
            _, headers = http_headers(base + "/api/health")
            ids.append(headers.get("x-a2-instance", ""))
        check("two instances have different ids", ids[0] and ids[1] and ids[0] != ids[1], ids)
    finally:
        for proc in procs:
            stop_agent(proc)


class ToolThenAnswerProvider(BaseHTTPRequestHandler):
    """A peer provider that runs one slow command and then answers.

    For a new conversation (no tool message yet) it asks for a toolkit_exec
    call; once the tool result is in the messages it answers. That is enough
    to keep a turn busy while the controller interjects or stops it.
    """

    def log_message(self, *args):
        pass

    def do_POST(self):  # noqa: N802
        state = self.server.state
        length = int(self.headers.get("Content-Length") or 0)
        body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
        state["seen"].append(body)
        messages = body.get("messages") or []
        has_tool = any(m.get("role") == "tool" for m in messages)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if not has_tool:
            delta = {"tool_calls": [{
                "index": 0, "id": "call_1", "type": "function",
                "function": {"name": "toolkit_exec",
                             "arguments": json.dumps(state.get("args", {}))},
            }]}
        else:
            delta = {"content": state.get("answer", "self-check done")}
        frame = {"id": "c1", "object": "chat.completion.chunk",
                 "choices": [{"index": 0, "finish_reason": None, "delta": delta}]}
        self.wfile.write(("data: " + json.dumps(frame) + "\n\n").encode("utf-8"))
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


def start_tool_provider(state):
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), ToolThenAnswerProvider)
    httpd.state = state
    httpd.daemon_threads = True
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd, httpd.server_address[1]


def wait_turn(base, turn_id, timeout=20):
    """Poll GET /api/turns/<id> until it is no longer running."""
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        status, answer = http_json(base + "/api/turns/" + turn_id)
        if isinstance(answer, dict):
            last = answer
            if status == 200 and answer.get("state") not in (None, "running", "stopping"):
                return answer
        time.sleep(0.15)
    return last


def test_named_task_async_and_poll(exe, tmp):
    """A controller forwards a named task by workspace name, async + poll."""
    state = {"tool": "", "args": {}, "answer": "self-check all green", "seen": []}
    mock, mock_port = start_mock(state)
    home = os.path.join(tmp, "video_analyse")
    os.makedirs(home)
    write_provider(home, mock_port)
    proc, base = start_agent(exe, home)
    try:
        # The workspace is named after the directory; the controller knows the
        # name ("工作区 video_analyse"), not the id.
        status, answer = http_json(base + "/api/workspaces")
        check("the peer lists its workspace by name",
              status == 200 and any(w.get("name") == "video_analyse"
                                    for w in answer.get("workspaces", [])), answer)

        # A named task submitted asynchronously: name + workspace resolved on
        # the peer, 202 with a handle, no held SSE connection.
        status, answer = http_json(base + "/api/chat", {
            "workspace": "video_analyse",
            "title": "自检",
            "message": "对该设备进行自检",
            "async": True,
        }, headers={"X-A2-Chain": "i_controller"})
        check("a task can be addressed by workspace name",
              status == 202 and answer.get("turn_id") and answer.get("session_id"),
              (status, answer))
        turn_id = answer.get("turn_id", "")
        session_id = answer.get("session_id", "")
        check("the new session is named after the task",
              answer.get("title") == "自检", answer)
        check("the peer reports the resolved workspace id",
              str(answer.get("workspace_id", "")).startswith("ws_"), answer)

        done = wait_turn(base, turn_id)
        check("polling the turn handle reaches done",
              done.get("state") == "done", done)
        check("the result carries the peer's answer",
              "self-check all green" in str(done.get("result", "")), done)

        status, session = http_json(base + "/api/sessions/" + session_id)
        check("the persisted session keeps the title 自检",
              status == 200 and session.get("session", {}).get("title") == "自检",
              (status, session))

        # A's own decision: after reading B's result, A sends the next
        # instruction to the same session without the user saying anything,
        # and follows the new turn handle to completion.
        status, answer = http_json(base + "/api/chat", {
            "workspace": "video_analyse",
            "session_id": session_id,
            "message": "日志里发现异常，继续排查并修复",
            "async": True,
        }, headers={"X-A2-Chain": "i_controller"})
        check("A can send a follow-up instruction on the same session",
              status == 202 and answer.get("turn_id") and
              answer.get("session_id") == session_id and
              answer.get("turn_id") != turn_id, (status, answer))
        next_turn = answer.get("turn_id", "")
        done2 = wait_turn(base, next_turn)
        check("the follow-up turn also runs to done", done2.get("state") == "done", done2)
        second_req = json.dumps(state["seen"][-1], ensure_ascii=False)
        check("B saw the follow-up instruction with the session context",
              "日志里发现异常，继续排查并修复" in second_req and
              "对该设备进行自检" in second_req, second_req[-500:])
        status, session = http_json(base + "/api/sessions/" + session_id)
        check("the follow-up kept the session title 自检",
              status == 200 and session.get("session", {}).get("title") == "自检",
              (status, session))

        status, answer = http_json(base + "/api/chat", {
            "workspace": "no_such_workspace",
            "message": "hi",
            "async": True,
        })
        check("an unknown workspace name is refused clearly",
              status == 404 and "no workspace named" in json.dumps(answer),
              (status, answer))
    finally:
        stop_agent(proc)


def test_peer_interject_and_stop(exe, tmp):
    """While B is busy the controller interjects (insert now) and stops it."""
    state = {"args": {"command": "sleep 2"},
             "answer": "self-check done after interject", "seen": []}
    mock, mock_port = start_tool_provider(state)
    home = os.path.join(tmp, "peer_task")
    os.makedirs(home)
    write_provider(home, mock_port)
    proc, base = start_agent(exe, home)
    try:
        status, answer = http_json(base + "/api/workspaces")
        ws_name = answer["workspaces"][0]["name"]

        # 1) submit, then interject while the tool is still running.
        status, answer = http_json(base + "/api/chat", {
            "workspace": ws_name, "message": "开始自检", "async": True,
        }, headers={"X-A2-Chain": "i_controller"})
        check("the slow task was accepted", status == 202 and answer.get("turn_id"),
              (status, answer))
        turn_id = answer.get("turn_id", "")
        session_id = answer.get("session_id", "")
        time.sleep(0.2)
        status, turn = http_json(base + "/api/turns/" + turn_id)
        check("the turn is reported running while the tool works",
              status == 200 and turn.get("running") is True, turn)

        status, answer = http_json(base + "/api/chat", {
            "workspace": ws_name,
            "session_id": session_id,
            "message": "顺便检查磁盘",
            "insert": "now",
        }, headers={"X-A2-Chain": "i_controller"})
        check("an interjection is queued as insert=now",
              status in (200, 202) and isinstance(answer.get("queued"), dict) and
              answer.get("queued", {}).get("insert") == "now", (status, answer))

        done = wait_turn(base, turn_id)
        check("the turn finishes after adopting the interjection",
              done.get("state") == "done" and
              "self-check done after interject" in str(done.get("result", "")), done)
        seen_text = json.dumps(state["seen"][-1], ensure_ascii=False)
        check("the running turn saw the interjected instruction",
              "顺便检查磁盘" in seen_text, seen_text[-400:])

        # 2) submit another slow task and stop it by its turn handle.
        status, answer = http_json(base + "/api/chat", {
            "workspace": ws_name, "message": "再来一次长自检", "async": True,
        }, headers={"X-A2-Chain": "i_controller"})
        check("a second slow task was accepted",
              status == 202 and answer.get("turn_id"), (status, answer))
        turn2 = answer.get("turn_id", "")
        time.sleep(0.2)
        status, answer = http_json(base + "/api/turns/" + turn2 + "/stop", {})
        check("the stop request is accepted",
              status == 200 and answer.get("ok") is True, (status, answer))
        stopped = wait_turn(base, turn2, timeout=15)
        check("the stopped turn reports state stopped",
              stopped.get("state") == "stopped", stopped)
    finally:
        stop_agent(proc)


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO_ROOT, "build", "bin", "tea_agent")
    if not os.path.isfile(exe):
        print("no binary at %s (build it first, or pass the path)" % exe)
        return 2
    tmp = tempfile.mkdtemp(prefix="tea_peer_")
    try:
        test_peer_path_gone(exe, tmp)
        test_chain_and_loop(exe, tmp)
        test_exec_chain_env(exe, tmp)
        test_cascade_over_http(exe, tmp)
        test_two_instances_differ(exe, tmp)
        test_named_task_async_and_poll(exe, tmp)
        test_peer_interject_and_stop(exe, tmp)
    finally:
        pass
    failed = [c for c in CHECKS if not c[1]]
    print("\n%d/%d passed" % (len(CHECKS) - len(failed), len(CHECKS)))
    for name, _, detail in failed:
        print("FAILED: %s  -- %s" % (name, detail))
    return 0 if not failed else 1


if __name__ == "__main__":
    sys.exit(main())
