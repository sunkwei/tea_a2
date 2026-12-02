#!/usr/bin/env python3
"""A slow provider must not look like a broken one.

1.10.4 cut every wait into short slices so a turn's stop flag is seen while a
provider is quiet. Two places got the slice semantics wrong, and together they
made every provider that takes more than a second to answer fail:

  * http_winhttp.cpp - an expired receive slice comes back as 12002
    (ERROR_WINHTTP_TIMEOUT) on some systems and as 12017
    (ERROR_WINHTTP_OPERATION_CANCELLED) on others; only 12002 was treated as
    "wait again", so 12017 killed the request one second in;
  * tls.cpp - bio_recv turned a socket timeout into MBEDTLS_ERR_SSL_TIMEOUT,
    which the read loop reports as a hard "TLS read timed out", so the bundled
    TLS fallback died 200 ms in as well.

With both, a healthy provider that thinks for a few seconds produced
"request failed (HTTP 0)" - the status line never arrived, so there was no HTTP
status to report.

This test is a TLS endpoint that waits before it answers. It must be served,
and no retry notice may carry http_status 0.

Usage: python3 tests/smoke_slow_provider.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import random
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

requests_seen = []
lock = threading.Lock()

# How long the endpoint stays quiet before its first byte. Longer than the
# one-second receive slice, so a slice has to expire at least once.
DELAY = 4.0


class SlowProvider(object):
    """A TLS provider that waits DELAY seconds, then answers normally."""

    def __init__(self, certfile, keyfile):
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(certfile, keyfile)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.stop = False

    def serve(self):
        while not self.stop:
            try:
                raw, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(raw,), daemon=True).start()

    def handle(self, raw):
        conn = None
        try:
            conn = self.ctx.wrap_socket(raw, server_side=True)
            buf = b""
            while b"\r\n\r\n" not in buf:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                buf += chunk
            head, _, rest = buf.partition(b"\r\n\r\n")
            length = 0
            for line in head.split(b"\r\n"):
                if line.lower().startswith(b"content-length:"):
                    try:
                        length = int(line.split(b":", 1)[1].strip())
                    except ValueError:
                        length = 0
            while len(rest) < length:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                rest += chunk
            try:
                body = json.loads(rest.decode("utf-8", "replace") or "{}")
            except ValueError:
                body = {}
            prompt = ""
            for m in body.get("messages") or []:
                if isinstance(m, dict) and m.get("role") == "user":
                    c = m.get("content")
                    if isinstance(c, str):
                        prompt = c
            with lock:
                requests_seen.append(prompt)

            # The whole point: say nothing at all for a while, then answer.
            time.sleep(DELAY)

            payload = (
                b'data: {"id":"c1","object":"chat.completion.chunk","choices":'
                b'[{"index":0,"delta":{"content":"SLOW BUT FINE."},"finish_reason":null}]}\n\n'
                b'data: {"id":"c1","object":"chat.completion.chunk","choices":'
                b'[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\n'
                b"data: [DONE]\n\n"
            )
            conn.sendall(
                b"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                b"Content-Length: " + str(len(payload)).encode() + b"\r\n"
                b"Connection: close\r\n\r\n" + payload
            )
        except (OSError, ssl.SSLError):
            pass
        finally:
            if conn is not None:
                try:
                    conn.close()
                except OSError:
                    pass
            else:
                try:
                    raw.close()
                except OSError:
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


def call(port, method, path, body=None, timeout=60):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        conn.request(method, path, body=json.dumps(body) if body is not None else None,
                     headers={"Content-Type": "application/json"} if body is not None else {})
        resp = conn.getresponse()
        raw = resp.read()
        try:
            return resp.status, json.loads(raw or b"null")
        except ValueError:
            return resp.status, {"raw": raw.decode("utf-8", "replace")}
    finally:
        conn.close()


def health(port):
    try:
        status, _ = call(port, "GET", "/api/health", timeout=3)
        return status == 200
    except (OSError, http.client.HTTPException):
        return False


def turn(port, wid, sid, message, events, timeout=180):
    def worker():
        try:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
            conn.request("POST", "/api/chat",
                         body=json.dumps({"workspace_id": wid, "session_id": sid,
                                          "provider": "mock", "message": message}),
                         headers={"Content-Type": "application/json"})
            resp = conn.getresponse()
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
                    ev = json.loads(payload)
                except ValueError:
                    continue
                if isinstance(ev, dict):
                    events.append(ev)
        except (OSError, http.client.HTTPException):
            pass

    threading.Thread(target=worker, daemon=True).start()


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        REPO_ROOT, "build-mingw", "bin", "tea_agent.exe")
    if not os.path.isfile(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_slow_")
    certfile = os.path.join(tmp, "cert.pem")
    keyfile = os.path.join(tmp, "key.pem")
    gen = subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", keyfile, "-out", certfile, "-days", "1", "-subj", "/CN=127.0.0.1"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if gen.returncode != 0 or not os.path.isfile(certfile):
        print("cannot generate a test certificate (openssl)")
        shutil.rmtree(tmp, ignore_errors=True)
        return 2

    provider = SlowProvider(certfile, keyfile)
    threading.Thread(target=provider.serve, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    os.makedirs(run_dir)
    # A generous read timeout: the provider is slow, not dead. The nightly
    # round is switched off so it cannot add a model call of its own.
    with open(os.path.join(run_dir, "settings.yaml"), "w", encoding="utf-8") as f:
        f.write("settings:\n"
                "  journal_nightly_hour: -1\n"
                "  http_read_timeout_ms: 60000\n"
                "  http_connect_timeout_ms: 15000\n")

    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: https://127.0.0.1:%d
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""" % provider.port)

    port = free_port()
    log_file = os.path.join(tmp, "tea_agent.log")
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(port), "--no-console",
        "--log-file", log_file, "--workspace", ws_dir,
    ])

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name +
              (("  [" + str(detail) + "]") if not ok else ""))
        if not ok:
            failures.append(name)

    def wait_until(fn, timeout=30.0, step=0.1):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if fn():
                return True
            time.sleep(step)
        return fn()

    try:
        if not wait_until(lambda: health(port), 30):
            print("the agent did not come up")
            return 2
        wid = call(port, "GET", "/api/workspaces")[1]["workspaces"][0]["id"]

        answered = 0
        zero_status = []
        for attempt in range(3):
            sid = call(port, "POST", "/api/workspaces/%s/sessions" % wid,
                       {"title": "slow-%d" % attempt})[1]["id"]
            events = []
            started = time.time()
            turn(port, wid, sid, "say something slowly", events)
            done = wait_until(lambda: any(e.get("type") in ("done", "error") for e in events),
                              DELAY * 4 + 60)
            text = "".join(e.get("text") or "" for e in events
                           if e.get("type") == "content_delta")
            elapsed = time.time() - started
            if done and "SLOW BUT FINE." in text:
                answered += 1
            for e in events:
                if e.get("type") == "retry" and not e.get("http_status"):
                    zero_status.append(e)
            print("   turn %d: %0.1fs, %s" % (
                attempt + 1, elapsed,
                "answered" if "SLOW BUT FINE." in text else
                str([e.get("type") for e in events][-4:])))

        check("a slow provider is answered, every time", answered == 3,
              "%d of 3" % answered)
        check("no retry is reported as HTTP 0", not zero_status,
              "http_status=0 retry notices: %d" % len(zero_status))

        # The requests really were in flight (the handshake and the send
        # worked); the provider was merely quiet.
        with lock:
            check("the slow requests really arrived", len(requests_seen) >= 3,
                  list(requests_seen))

        # What the log says about the engines, for a human reading the run.
        try:
            with open(log_file, encoding="utf-8", errors="replace") as f:
                log = f.read()
        except OSError:
            log = ""
        bad = [line for line in log.splitlines() if "12017" in line]
        check("no WinHTTP 12017 (operation cancelled) in the log", not bad, bad[:2])
        fell_back = "using the bundled TLS backend from now on" in log
        print("   engine: %s" % ("bundled TLS (WinHTTP gave up)" if fell_back
                                 else "WinHTTP served it"))
    finally:
        provider.stop = True
        try:
            provider.sock.close()
        except OSError:
            pass
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except Exception:
            proc.kill()
        shutil.rmtree(tmp, ignore_errors=True)

    print()
    print("%d checks, %d failed" % (len(checks), len(failures)))
    if failures:
        print("FAILED: " + ", ".join(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
