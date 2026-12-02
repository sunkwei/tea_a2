#!/usr/bin/env python3
"""A provider reached over HTTPS: a silent one times out, and 中断 reaches it.

The TLS layer used to spin on mbedTLS's "I want more bytes" answer: a provider
that accepted the connection and then said nothing kept the reading thread
inside `mbedtls_ssl_read` forever. Two consequences, both pinned here:

  * the read timeout was never reached - a stalled endpoint held the turn for
    as long as the process lived (the spin was unbounded);
  * the stop flag was never looked at - 中断 did nothing while the request was
    waiting for bytes that never came.

The stream now waits on the socket in short slices, so both are visible where
they have to be: the deadline of the caller, and the turn's stop flag.

Usage: python3 tests/smoke_tls_timeout.py [path-to-tea_agent-binary]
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

# The prompts the TLS endpoint was asked, so the test can wait for a request
# to be in flight before pressing stop.
requests_seen = []
lock = threading.Lock()


class TlsMockProvider:
    """A TLS endpoint that answers one request and ignores the next.

    The certificate is a throwaway self-signed one: a2 does not verify peer
    certificates (since 1.10.1 the session is encrypted, the peer is not
    authenticated), so any certificate works.
    """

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

            if prompt.startswith("silent"):
                # Handshake done, request read, then nothing at all: the client
                # is in the read that has to respect its deadline and the stop
                # flag.
                time.sleep(300)
                return

            payload = (
                b'data: {"id":"c1","object":"chat.completion.chunk","choices":'
                b'[{"index":0,"delta":{"content":"TLS works."},"finish_reason":null}]}\n\n'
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


def call(port, method, path, body=None, timeout=30):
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


def turn(port, wid, sid, message, events, timeout=180):
    """One turn in the background; the SSE frames land in `events`."""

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
                    events.append(json.loads(payload))
                except ValueError:
                    continue
            conn.close()
        except Exception as exc:  # noqa: BLE001
            events.append({"type": "__exception__", "error": repr(exc)})

    thread = threading.Thread(target=worker, daemon=True)
    thread.start()
    return thread


def health(port):
    try:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
        conn.request("GET", "/api/health")
        ok = conn.getresponse().status == 200
        conn.close()
        return ok
    except OSError:
        return False


def count_silent():
    with lock:
        return len([p for p in requests_seen if p.startswith("silent")])


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_tls_")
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

    provider = TlsMockProvider(certfile, keyfile)
    threading.Thread(target=provider.serve, daemon=True).start()

    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    os.makedirs(run_dir)
    # A short read timeout: the point is that it is reached at all. The nightly
    # round is switched off so it cannot add a model call of its own.
    with open(os.path.join(run_dir, "settings.yaml"), "w", encoding="utf-8") as f:
        f.write("settings:\n"
                "  journal_nightly_hour: -1\n"
                "  http_read_timeout_ms: 3000\n"
                "  http_connect_timeout_ms: 3000\n")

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
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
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

        # ---- 1. a normal HTTPS round trip works at all ---------------------
        sid = call(port, "POST", "/api/workspaces/%s/sessions" % wid, {"title": "tls"})[1]["id"]
        events = []
        turn(port, wid, sid, "hello over https", events)
        done = wait_until(lambda: any(e.get("type") == "done" for e in events), 60)
        text = "".join(e.get("text") or "" for e in events
                       if e.get("type") == "content_delta")
        check("a TLS provider answers", done and "TLS works." in text,
              [e.get("type") for e in events][-5:])

        # ---- 2. a silent TLS provider hits the read timeout ----------------
        # The old code spun inside mbedtls_ssl_read: the caller's deadline was
        # unreachable, so this turn never ended.
        sid2 = call(port, "POST", "/api/workspaces/%s/sessions" % wid,
                    {"title": "tls-silent"})[1]["id"]
        events2 = []
        started = time.time()
        turn(port, wid, sid2, "silent over https", events2)
        ended = wait_until(lambda: any(e.get("type") in ("error", "done", "stopped")
                                       for e in events2), 60)
        elapsed = time.time() - started
        check("a silent TLS provider does not hold the turn", ended and elapsed < 40,
              "%0.1fs %s" % (elapsed, [e.get("type") for e in events2][-5:]))
        errors = [e for e in events2 if e.get("type") == "error"]
        check("it fails with a timeout", bool(errors) and "timed out" in str(errors[0]),
              errors[0] if errors else [e.get("type") for e in events2][-5:])
        # The provider was reached (the handshake worked) even though it never
        # answered: this is the timeout, not a connection failure.
        with lock:
            check("the TLS request really arrived",
                  any(p.startswith("silent") for p in requests_seen), list(requests_seen))

        # ---- 3. 中断 ends a stalled TLS read -------------------------------
        sid3 = call(port, "POST", "/api/workspaces/%s/sessions" % wid,
                    {"title": "tls-stop"})[1]["id"]
        events3 = []
        before = count_silent()
        turn(port, wid, sid3, "silent stop over https", events3)
        arrived = wait_until(lambda: count_silent() > before, 30)
        check("the stalled TLS request is in flight", arrived, list(requests_seen))
        time.sleep(0.5)
        stopped_at = time.time()
        call(port, "POST", "/api/chat/stop", {"session_id": sid3})
        ended3 = wait_until(lambda: any(e.get("type") == "stopped" for e in events3), 20)
        elapsed3 = time.time() - stopped_at
        check("stop ends a stalled TLS read", ended3 and elapsed3 < 10,
              "%0.1fs %s" % (elapsed3, [e.get("type") for e in events3][-5:]))
        check("it ends as stopped, not as a timeout",
              ended3 and not any(e.get("type") == "error" for e in events3),
              [e.get("type") for e in events3][-5:])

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
