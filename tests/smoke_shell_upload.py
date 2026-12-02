#!/usr/bin/env python3
"""Uploading a big file through the web terminal's upload route.

The route is the one behind the terminal's 上传 button. What this pins:

  * a 100 MB file really goes through - and the server does not keep it in
    memory while doing so (the body is streamed straight to disk);
  * the file appears with the bytes that were sent, under the name the caller
    asked for (written to a temporary name first, renamed at the end);
  * a file over the limit is refused with a JSON 413 *before* its body is
    sent - the browser knows the size, so a useless 100 MB transfer is not
    what a too-big file should cost;
  * `TEA_AGENT_UPLOAD_MB` changes the limit for the whole process (the tunnel
    terminal enforces the same number, from the same helper);
  * GET /api/shell tells the UI the limit, in bytes and in words.

Usage: python3 tests/smoke_shell_upload.py [path-to-tea_agent-binary]
"""

import hashlib
import http.client
import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

CONFIG = """version: 1
providers:
  mock:
    api_url: http://127.0.0.1:1/v1
    api_key: sk-test
    models:
      m: {max_context_tokens: 32768, max_output_tokens: 256}
settings: {}
"""

MB = 1024 * 1024
DEFAULT_LIMIT = 100 * MB

# One deterministic megabyte, reused for every chunk so the test does not hold
# the whole file in memory either (the server side is what is being measured).
CHUNK = bytes(range(256)) * 4096


def free_port():
    while True:
        port = random.randint(20000, 60000)
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue


def wait_up(port, proc, seconds=30.0):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        try:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            conn.request("GET", "/api/health")
            resp = conn.getresponse()
            resp.read()
            conn.close()
            if resp.status == 200:
                return True
        except OSError:
            pass
        time.sleep(0.2)
    return False


def call(port, method, path, body=None, timeout=30):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        headers = {}
        data = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        conn.request(method, path, body=data, headers=headers)
        resp = conn.getresponse()
        raw = resp.read()
        try:
            return resp.status, json.loads(raw or b"null")
        except ValueError:
            return resp.status, {"raw": raw.decode("utf-8", "replace")}
    finally:
        conn.close()


def upload_stream(port, path, total, timeout=300):
    """POST `total` bytes without buffering them in this process."""
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        conn.putrequest("POST", path)
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(total))
        conn.endheaders()
        digest = hashlib.sha256()
        sent = 0
        while sent < total:
            n = min(len(CHUNK), total - sent)
            piece = CHUNK[:n]
            conn.send(piece)
            digest.update(piece)
            sent += n
        resp = conn.getresponse()
        raw = resp.read()
        try:
            body = json.loads(raw or b"null")
        except ValueError:
            body = {"raw": raw.decode("utf-8", "replace")}
        return resp.status, body, digest.hexdigest()
    finally:
        conn.close()


def upload_declared_too_big(port, path, declared, timeout=30):
    """Announce a body bigger than the limit and never send it.

    The answer must come from the declared Content-Length alone: a server that
    read the body first would hang here (and, in the real world, make the
    browser upload 100 MB only to be refused).
    """
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        started = time.time()
        conn.putrequest("POST", path)
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(declared))
        conn.endheaders()
        resp = conn.getresponse()
        raw = resp.read()
        elapsed = time.time() - started
        try:
            body = json.loads(raw or b"null")
        except ValueError:
            body = {"raw": raw.decode("utf-8", "replace")}
        return resp.status, body, resp.getheader("Connection", ""), elapsed
    finally:
        conn.close()


def vmsize(pid):
    """VmHWM in KB on Linux (peak RSS); None elsewhere."""
    if not os.path.exists("/proc/%d/status" % pid):
        return None
    try:
        with open("/proc/%d/status" % pid, "r") as handle:
            for line in handle:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1])
    except OSError:
        return None
    return None


def file_size(path):
    try:
        return os.path.getsize(path)
    except OSError:
        return -1


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            block = handle.read(1024 * 1024)
            if not block:
                break
            digest.update(block)
    return digest.hexdigest()


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1
    # The agent is started from a temporary working directory, so the path has
    # to be absolute (the suite hands over $EXE, which may be relative).
    binary = os.path.abspath(binary)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name +
              ((("  [" + str(detail) + "]")) if not ok else ""))
        if not ok:
            failures.append(name)

    tmp = tempfile.mkdtemp(prefix="tea_shell_upload_")
    cfg = os.path.join(tmp, "provider.yaml")
    with open(cfg, "w", encoding="utf-8") as handle:
        handle.write(CONFIG)
    home = os.path.join(tmp, "home")
    os.makedirs(home, exist_ok=True)
    ws = os.path.join(tmp, "ws")
    os.makedirs(ws, exist_ok=True)
    port = free_port()
    proc = subprocess.Popen(
        [binary, "--config", cfg, "--tea-home", home, "--host", "127.0.0.1",
         "--port", str(port), "--no-console", "--quiet", "--workspace", ws,
         "--log-file", os.path.join(tmp, "agent.log")],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, cwd=tmp)

    proc2 = None
    try:
        check("the server serves", wait_up(port, proc))
        if proc.poll() is not None:
            print(proc.stdout.read() if proc.stdout else "")
            return 1

        status, cap = call(port, "GET", "/api/shell")
        check("GET /api/shell answers", status == 200, status)
        check("it tells the UI the upload limit in bytes",
              cap.get("upload_max_bytes") == DEFAULT_LIMIT, cap)
        check("it tells the UI the upload limit in words",
              cap.get("upload_max_text") == "100 MB", cap)

        # A *shell* session (not a chat session): POST /api/shell/session.
        sid = call(port, "POST", "/api/shell/session",
                   {"cols": 100, "rows": 30})[1].get("id")
        check("a shell session exists", bool(sid), sid)
        if not sid:
            return 1

        # ---- 1. 100 MB goes through, streamed ---------------------------
        rss_before = vmsize(proc.pid)
        name = "big-100mb.bin"
        path = "/api/shell/session/%s/upload?name=%s&dir=%s" % (sid, name, ws)
        status, body, digest = upload_stream(port, path, DEFAULT_LIMIT)
        rss_after = vmsize(proc.pid)
        check("a 100 MB upload succeeds", status == 200 and body.get("ok"),
              (status, body))
        target = body.get("path", "") if isinstance(body, dict) else ""
        check("it reports the whole size", body.get("bytes") == DEFAULT_LIMIT, body)
        check("the file is on disk with the whole size",
              file_size(target) == DEFAULT_LIMIT, (target, file_size(target)))
        check("the bytes on disk are the bytes that were sent",
              sha256_of(target) == digest, (target, digest))
        if rss_before is not None and rss_after is not None:
            grew_mb = (rss_after - rss_before) / 1024.0
            check("the server did not keep the file in memory", grew_mb < 64.0,
                  "peak RSS grew %.1f MB" % grew_mb)

        # ---- 2. over the limit is refused from the header ----------------
        status, body, connection, elapsed = upload_declared_too_big(
            port, "/api/shell/session/%s/upload?name=too-big.bin" % sid,
            DEFAULT_LIMIT + 1)
        check("a file over the limit is refused", status == 413, (status, body))
        check("the refusal says why",
              "100 MB" in (((body.get("error") or {}).get("message")) or ""),
              body)
        check("the refusal arrives without the body being sent", elapsed < 5.0,
              "%.1fs" % elapsed)
        check("the refusal closes the connection", connection.lower() == "close",
              connection)
        check("no half file was left behind",
              file_size(os.path.join(ws, "too-big.bin")) == -1, ws)

        # ---- 3. TEA_AGENT_UPLOAD_MB changes the limit ---------------------
        home2 = os.path.join(tmp, "home2")
        os.makedirs(home2, exist_ok=True)
        port2 = free_port()
        env = dict(os.environ)
        env["TEA_AGENT_UPLOAD_MB"] = "5"
        proc2 = subprocess.Popen(
            [binary, "--config", cfg, "--tea-home", home2, "--host", "127.0.0.1",
             "--port", str(port2), "--no-console", "--quiet", "--workspace", ws,
             "--log-file", os.path.join(tmp, "agent2.log")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, cwd=tmp, env=env)
        check("the second server serves", wait_up(port2, proc2))
        status, cap2 = call(port2, "GET", "/api/shell")
        check("the environment variable lowers the limit",
              cap2.get("upload_max_bytes") == 5 * MB, cap2)
        sid2 = call(port2, "POST", "/api/shell/session",
                    {"cols": 100, "rows": 30})[1].get("id")
        if sid2:
            status, body, _connection, elapsed = upload_declared_too_big(
                port2, "/api/shell/session/%s/upload?name=six.bin" % sid2, 6 * MB)
            check("six megabytes are refused when the limit is five",
                  status == 413, (status, body))
            status, body, _digest = upload_stream(
                port2, "/api/shell/session/%s/upload?name=five.bin" % sid2, 5 * MB)
            check("five megabytes still fit", status == 200 and body.get("bytes") == 5 * MB,
                  (status, body))
        else:
            check("the second server has a shell session", False, "no workspace/session")

        return 0 if not failures else 1
    finally:
        for process in (proc, proc2):
            if process is None:
                continue
            try:
                process.terminate()
                process.wait(timeout=10)
            except Exception:
                try:
                    process.kill()
                except Exception:
                    pass
        print()
        print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
        if failures:
            print("FAILED:", ", ".join(failures))


if __name__ == "__main__":
    sys.exit(main())
