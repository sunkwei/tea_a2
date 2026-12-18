#!/usr/bin/env python3
"""分块上传：服务端确认的进度（`/api/shell/session/{id}/upload/chunk`）。

网页的进度条画的是**服务端真正落盘的字节数**，不是浏览器写给本地
socket 的字节（那个在隧道里会瞬间到 100%，而远端还在慢慢收）。这个
路由就是那套协议的另一半：

  * 每块带 `upload_id` / `offset` / `total`，服务端按偏移写进暂存文件；
  * 每块答案里的 `bytes` 是远端**真正存下来的字节数**——进度条只画它；
  * 块必须按顺序到：中间留洞（offset 比已存的还大）时回 409，
    并且答案里仍带着远端的字节数，客户端从那里续传；
  * 同一块重传是幂等的（答案丢了、客户端再发一次，落点还是同一处）；
  * 收齐 `total` 才把暂存文件改名到目标名：读者永远看不到半个文件；
  * 放弃上传（cancel）删掉暂存文件，目标文件不动；
  * 一块超过上限（`upload_chunk_bytes`，默认 1 MB）按 413 拒掉。

Usage: python3 tests/smoke_shell_chunk.py [path-to-tea_agent-binary]
"""

import json
import os
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from urllib.parse import quote

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import call, free_port  # noqa: E402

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


class Client:
    def __init__(self, port):
        self.base = "http://127.0.0.1:%d" % port

    def _request(self, method, path, payload=None):
        data = None
        headers = {}
        if payload is not None:
            data = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(self.base + path, data=data, headers=headers,
                                     method=method)
        try:
            with urllib.request.urlopen(req, timeout=40) as r:
                body = r.read().decode("utf-8")
                return r.status, (json.loads(body) if body else None)
        except urllib.error.HTTPError as e:
            body = e.read().decode("utf-8", "replace")
            try:
                return e.code, json.loads(body)
            except ValueError:
                return e.code, {"raw": body}

    def get(self, path):
        return self._request("GET", path)

    def post(self, path, payload=None):
        return self._request("POST", path, payload if payload is not None else {})

    def post_bytes(self, path, payload):
        """POST raw bytes (one piece of a file)."""
        req = urllib.request.Request(self.base + path, data=payload,
                                     headers={"Content-Type": "application/octet-stream"},
                                     method="POST")
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                body = r.read().decode("utf-8")
                return r.status, (json.loads(body) if body else None)
        except urllib.error.HTTPError as e:
            body = e.read().decode("utf-8", "replace")
            try:
                return e.code, json.loads(body)
            except ValueError:
                return e.code, {"raw": body}


def chunk_path(sid, name, upload_id, offset, total, directory=None):
    """The chunk route's URL. `offset=None` leaves the parameter out."""
    path = ("/api/shell/session/%s/upload/chunk?name=%s&upload_id=%s&total=%d"
            % (sid, quote(name), quote(upload_id), total))
    if offset is not None:
        path += "&offset=%d" % offset
    if directory:
        path += "&dir=%s" % quote(directory)
    return path


def cancel_path(sid, name, upload_id, directory=None):
    path = ("/api/shell/session/%s/upload/cancel?name=%s&upload_id=%s"
            % (sid, quote(name), quote(upload_id)))
    if directory:
        path += "&dir=%s" % quote(directory)
    return path


def part_path(directory, name, upload_id):
    """Where the server keeps the pieces of an upload that is not done yet."""
    return os.path.join(directory, ".%s.%s.part" % (name, upload_id))


def file_size(path):
    try:
        return os.path.getsize(path)
    except OSError:
        return -1


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1
    binary = os.path.abspath(binary)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name +
              ((("  [" + str(detail) + "]")) if not ok else ""))
        if not ok:
            failures.append(name)

    tmp = tempfile.mkdtemp(prefix="tea_shell_chunk_")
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

    try:
        up = False
        deadline = time.time() + 30
        while time.time() < deadline and proc.poll() is None:
            try:
                if call(port, "GET", "/api/health")[0] == 200:
                    up = True
                    break
            except OSError:
                time.sleep(0.2)
        check("the server serves", up)
        if not up:
            return 1

        client = Client(port)
        status, cap = client.get("/api/shell")
        check("GET /api/shell answers", status == 200, status)
        chunk_bytes = cap.get("upload_chunk_bytes") or 0
        check("it tells the UI how big one piece may be", chunk_bytes > 0, cap)

        status, body = client.post("/api/shell/session", {"cols": 100, "rows": 30})
        sid = body.get("id") if isinstance(body, dict) else ""
        check("a shell session exists", bool(sid), body)
        if not sid:
            return 1

        # ---- 1. three pieces, one file ------------------------------------
        payload = b"tea-chunk-upload" * 1000          # 15 000 bytes
        first, second = payload[:7000], payload[7000:]
        upload_id = "up-abc123"
        name = "chunked.bin"

        status, body = client.post_bytes(
            chunk_path(sid, name, upload_id, 0, len(payload), ws), first)
        check("the first piece is accepted", status == 200, (status, body))
        check("the answer says how many bytes are really stored",
              body.get("bytes") == len(first), body)
        check("it is not committed yet", body.get("committed") is False, body)
        check("the file is not under its final name yet",
              file_size(os.path.join(ws, name)) == -1, ws)
        check("the pieces wait in a staging file",
              file_size(part_path(ws, name, upload_id)) == len(first),
              part_path(ws, name, upload_id))

        # The same piece again (its answer got lost on the way): it must land
        # in the same place, not double the file.
        status, body = client.post_bytes(
            chunk_path(sid, name, upload_id, 0, len(payload), ws), first)
        check("the same piece again is accepted", status == 200, (status, body))
        check("it does not make the file longer",
              body.get("bytes") == len(first) and
              file_size(part_path(ws, name, upload_id)) == len(first), body)

        # A hole: offset beyond what is stored (but still inside the file)
        # must be refused, and the answer must still say how far the far end
        # got - that is what lets the client resync and send the missing part.
        hole = payload[8000:]
        status, body = client.post_bytes(
            chunk_path(sid, name, upload_id, 8000, len(payload), ws), hole)
        check("a piece with a hole in front is refused", status == 409, (status, body))
        check("the refusal names the code",
              (body.get("error") or {}).get("code") == "upload_conflict", body)
        check("the refusal still carries the far end's count",
              body.get("bytes") == len(first), body)

        # The last piece: now the whole file is here.
        status, body = client.post_bytes(
            chunk_path(sid, name, upload_id, len(first), len(payload), ws), second)
        check("the last piece is accepted", status == 200, (status, body))
        check("the answer says the whole size", body.get("bytes") == len(payload), body)
        check("it is committed", body.get("committed") is True, body)
        target = os.path.join(ws, name)
        check("the file is under its final name now", file_size(target) == len(payload),
              (target, file_size(target)))
        with open(target, "rb") as handle:
            check("the bytes on disk are the bytes that were sent",
                  handle.read() == payload, target)
        check("the staging file is gone", file_size(part_path(ws, name, upload_id)) == -1,
              part_path(ws, name, upload_id))

        # ---- 2. the last piece again (its answer got lost) ----------------
        status, body = client.post_bytes(
            chunk_path(sid, name, upload_id, len(first), len(payload), ws), second)
        check("the last piece again is accepted", status == 200, (status, body))
        check("it says the file is complete", body.get("committed") is True, body)
        check("the file is still the right size", file_size(target) == len(payload),
              (target, file_size(target)))

        # ---- 3. cancel throws the pieces away ----------------------------
        name2 = "cancelled.bin"
        upload_id2 = "up-cancel"
        status, body = client.post_bytes(
            chunk_path(sid, name2, upload_id2, 0, len(payload), ws), first)
        check("a piece of a second upload is accepted", status == 200, (status, body))
        check("its staging file is there",
              file_size(part_path(ws, name2, upload_id2)) == len(first),
              part_path(ws, name2, upload_id2))
        status, body = client.post(cancel_path(sid, name2, upload_id2, ws))
        check("cancel is accepted", status == 200, (status, body))
        check("the staging file is gone", file_size(part_path(ws, name2, upload_id2)) == -1,
              part_path(ws, name2, upload_id2))
        check("the target file was never created",
              file_size(os.path.join(ws, name2)) == -1, ws)

        # ---- 4. a piece that is too big -----------------------------------
        big = b"x" * (chunk_bytes + 1)
        status, body = client.post_bytes(
            chunk_path(sid, "toobig.bin", "up-big", 0, len(big), ws), big)
        check("a piece over the limit is refused", status == 413, (status, body))
        check("no half file was left behind",
              file_size(os.path.join(ws, "toobig.bin")) == -1, ws)

        # ---- 5. nonsense requests are refused -----------------------------
        status, body = client.post_bytes(
            chunk_path(sid, "bad.bin", "up-bad", None, 10, ws) + "&offset=abc", b"x")
        check("an offset that is not a number is refused", status == 400, (status, body))
        status, body = client.post_bytes(
            "/api/shell/session/%s/upload/chunk?name=bad.bin" % sid, b"x")
        check("a request without offset/total is refused", status == 400, (status, body))

        return 0 if not failures else 1
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
        print()
        print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
        if failures:
            print("FAILED:", ", ".join(failures))


if __name__ == "__main__":
    sys.exit(main())
