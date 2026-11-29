#!/usr/bin/env python3
"""Probe: what does the request look like on the wire, before vs after the tail block?

Runs one plain turn against a mock provider and dumps the role + a short
prefix of every message in the request, for EVERY request the turn made.
Run it against two binaries and diff the output: the tail block changes the
SHAPE of the request, and the mocks in several tests read "the last
message" or "the first system message" to find out what the user asked.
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
records = []


class MockProvider(BaseHTTPRequestHandler):
    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            payload = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            payload = {}
        records.append(payload)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(b'data: {"choices":[{"index":0,"delta":{"content":"ok"}}]}\n\n')
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

    def log_message(self, *a):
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
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            c.request("GET", "/api/health")
            if c.getresponse().status == 200:
                return True
        except OSError:
            pass
        time.sleep(0.2)
    return False


def call(port, method, path, body=None, timeout=120):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {"Content-Type": "application/json"} if body is not None else {}
    c.request(method, path, body=json.dumps(body) if body is not None else None,
              headers=headers)
    r = c.getresponse()
    raw = r.read()
    try:
        return r.status, json.loads(raw or b"null")
    except ValueError:
        return r.status, {"raw": raw.decode("utf-8", "replace")}


def main():
    binary = sys.argv[1]
    label = sys.argv[2] if len(sys.argv) > 2 else binary
    if not os.path.isfile(binary):
        print("binary not found: " + binary)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea-shape-")
    mock_port = free_port()
    mock = ThreadingHTTPServer(("127.0.0.1", mock_port), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    os.makedirs(os.path.join(ws_dir, ".tea_agent_run"), exist_ok=True)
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
    try:
        if not wait_health(agent_port):
            print("agent did not come up")
            return 2
        listing = call(agent_port, "GET", "/api/workspaces")[1]
        wss = (listing or {}).get("workspaces") or []
        if not wss:
            print("no workspace registered")
            return 2
        wid = wss[0]["id"]
        call(agent_port, "POST", "/api/chat",
             {"workspace_id": wid, "message": "RUN echo hello", "session_id": "s_shape"})
        if not records:
            print("no request seen")
            return 2
        print("#### %s ####" % label)
        for n, rec in enumerate(records):
            msgs = rec.get("messages") or []
            print("  --- request #%d: %d messages ---" % (n, len(msgs)))
            for i, m in enumerate(msgs):
                c = m.get("content")
                if isinstance(c, str):
                    head = c.replace("\n", " / ")[:90]
                else:
                    head = str(c)[:90]
                print("    [%d] role=%-9s %s" % (i, m.get("role"), head))
            print("    messages[-1].role = %r" % (msgs[-1].get("role") if msgs else None))
            first_system = None
            for m in msgs:
                if m.get("role") == "system":
                    first_system = m.get("content")
                    break
            fs = first_system if isinstance(first_system, str) else ""
            print("    first system msg has 'Workspace experience': %s"
                  % ("Workspace experience" in fs))
            print("    any system msg has 'Workspace experience': %s"
                  % (any(isinstance(m.get("content"), str)
                         and "Workspace experience" in m["content"] for m in msgs)))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except Exception:
            proc.kill()
        mock.shutdown()
        shutil.rmtree(tmp, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
