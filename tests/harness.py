# -*- coding: utf-8 -*-
"""Shared plumbing for the smoke tests.

These helpers used to be copied into almost every tests/smoke_*.py file: the
port picker, the health poll, the HTTP call, the polling helpers. They live
here once, so a test file is its scenario only.

    from harness import call, free_port, wait_health

The semantics are the same as the copies they replace (the same probes,
retries and timeouts); only the definitions moved.
"""
import base64
import http.client
import json
import os
import random
import re
import socket
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def free_port(low=0, high=0, host="127.0.0.1"):
    """A TCP port that is free right now: probed by binding, then closed.

    With `low`/`high`: a random port inside that range (the broker binds
    0.0.0.0 with SO_REUSEADDR, so the probe binds the same way). Without:
    a random port in 20000-60000, probed on `host`.
    """
    if high:
        for _ in range(200):
            port = random.randint(low, high)
            with socket.socket() as s:
                try:
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    s.bind(("0.0.0.0", port))
                    return port
                except OSError:
                    continue
        raise RuntimeError("no free port in %d-%d" % (low, high))
    while True:
        port = random.randint(20000, 60000)
        with socket.socket() as s:
            try:
                s.bind((host, port))
                return port
            except OSError:
                continue


def wait_health(port, timeout=30.0):
    """Wait until GET /api/health answers 200 (True), or the timeout passes."""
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
    """One HTTP request to the agent: (status, parsed JSON or {"raw": text})."""
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        headers = {"Content-Type": "application/json"} if body is not None else {}
        conn.request(method, path, body=json.dumps(body) if body is not None else None,
                     headers=headers)
        resp = conn.getresponse()
        raw = resp.read()
        try:
            return resp.status, json.loads(raw or b"null")
        except ValueError:
            return resp.status, {"raw": raw.decode("utf-8", "replace")}
    finally:
        conn.close()


def write_file(path, text):
    """Write `text` to `path`, creating the parent directory when needed."""
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def wait_for_port(port, seconds=10.0):
    """Wait until something accepts a TCP connection on 127.0.0.1:port."""
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def find_binary(build, name):
    """The binary in the build dir (bin/, tunnel/bin/ or the root), with or without .exe."""
    for folder in (os.path.join(build, "bin"), os.path.join(build, "tunnel", "bin"), build):
        for candidate in (name, name + ".exe"):
            path = os.path.join(folder, candidate)
            if os.path.isfile(path):
                return path
    return ""


def find_tunnel_command(build):
    """The argv prefix that runs the tunnel sidecar: [tea_a2, "tunnel"]."""
    for name in ("tea_agent", "tea_a2"):
        binary = find_binary(build, name)
        if binary:
            return [binary, "tunnel"]
    return []


def find_build(argument):
    """The build directory the runner pointed at.

    TEA_TUNNEL_BUILD wins; a directory is taken as it is; the runner hands
    over the *binary* (build/bin/tea_agent), so the bin/ parent is read back
    to the build directory it sits in.
    """
    env = os.environ.get("TEA_TUNNEL_BUILD", "")
    if env:
        return env
    if argument:
        if os.path.isdir(argument):
            return os.path.abspath(argument)
        parent = os.path.dirname(os.path.abspath(argument))
        if os.path.basename(parent) == "bin":
            return os.path.dirname(parent)
    return os.path.join(REPO_ROOT, "build")


def wait_for_log(path, pattern, seconds=15.0):
    """Wait until the log file matches the regex; returns the text ("" on timeout)."""
    deadline = time.time() + seconds
    rx = re.compile(pattern)
    while time.time() < deadline:
        try:
            with open(path, encoding="utf-8", errors="replace") as handle:
                text = handle.read()
            if rx.search(text):
                return text
        except OSError:
            pass
        time.sleep(0.2)
    return ""


def wait_for(predicate, timeout=60.0, step=0.3):
    """The first truthy value the predicate returns (None when the time is up)."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(step)
    return None


def wait_until(predicate, timeout=40.0, interval=0.4):
    """True once the predicate holds; a predicate that raises counts as not yet."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if predicate():
                return True
        except Exception:  # noqa: BLE001 - a polling helper must not explode
            pass
        time.sleep(interval)
    return False


def system_prompt(request):
    """Every system message of the request, joined.

    The prompt is in two pieces since the tail block landed: the stable head
    and the trailing block (agent.md, the notes, the task list). A test that
    asks "does the prompt carry X" has to look at both - the piece that
    carries X depends on what X is.
    """
    out = []
    for m in request.get("messages") or []:
        if m.get("role") != "system":
            continue
        c = m.get("content")
        if isinstance(c, list):
            out.append("".join(p.get("text", "") for p in c if isinstance(p, dict)))
        else:
            out.append(c or "")
    return "\n".join(out)


def image_parts(request):
    """Every image_url part in the request, as (mime, payload bytes)."""
    out = []
    for m in request.get("messages") or []:
        c = m.get("content")
        if not isinstance(c, list):
            continue
        for p in c:
            if not isinstance(p, dict) or p.get("type") != "image_url":
                continue
            url = (p.get("image_url") or {}).get("url", "")
            if not url.startswith("data:"):
                continue
            head, _, payload = url.partition(";base64,")
            try:
                out.append((head[5:], base64.b64decode(payload)))
            except Exception:  # noqa: BLE001
                out.append((head[5:], b""))
    return out


def run_turn(port, workspace_id, scenario):
    """One full SSE turn; returns the events."""
    body = {"workspace_id": workspace_id, "message": "SCENARIO=" + scenario}
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=120)
    conn.request("POST", "/api/chat", body=json.dumps(body),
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
        data = line[6:]
        if data == b"[DONE]":
            break
        try:
            events.append(json.loads(data))
        except ValueError:
            continue
    return events
