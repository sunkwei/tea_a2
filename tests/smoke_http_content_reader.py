#!/usr/bin/env python3
"""One request must not take the agent down.

Two ways an *unauthenticated* request could kill the process (both found by
sending real requests at the running server):

  * POST /api/shell/session/{id}/upload (and tunnel terminal's twin) with
    Content-Type: multipart/form-data. The route uses a single-callback
    ContentReader, and the vendored cpp-httplib ran the multipart parser with
    a null callback for it: std::bad_function_call escaped the handler.

  * Anything that throws inside a handler. The library used to be compiled
    with CPPHTTPLIB_NO_EXCEPTIONS defined (to 0 - the macro is tested with
    #ifdef, so it was on), which compiles the try/catch around routing() out
    and turns the server's exception handler into dead code. An escaping
    exception then reached std::terminate.

What is pinned here:

  * a multipart body sent to the upload route is taken as it is (the single
    callback sees the raw bytes, envelope and all), the file has exactly
    those bytes, the connection keeps working and the process lives;
  * the same over chunked transfer-encoding;
  * a request refused before its body is read (unknown session -> 404, a
    declared Content-Length over the limit -> 413) answers, closes the
    connection and leaves the server alive for the next client;
  * a request that throws inside a handler (a non-boolean "stream" on
    /api/llm/chat) is answered 500 internal_error by the exception handler,
    and the process is still alive afterwards;
  * the plain (octet-stream) upload still stores the body byte for byte.

Usage: python3 tests/smoke_http_content_reader.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from harness import free_port, wait_health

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

BOUNDARY = "----teaA2contentReader7MA4YWxkTrZu0gW"


def multipart_body(payload):
    """A multipart/form-data body carrying `payload` in one file field."""
    return (
        b"--" + BOUNDARY.encode() + b"\r\n"
        b'Content-Disposition: form-data; name="file"; filename="m.bin"\r\n'
        b"Content-Type: application/octet-stream\r\n\r\n"
        + payload +
        b"\r\n--" + BOUNDARY.encode() + b"--\r\n"
    )


def split_response(raw):
    """(status, lower-cased headers, body) of one HTTP/1.1 response."""
    head, _, body = raw.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    status = 0
    if lines and len(lines[0].split()) >= 2:
        try:
            status = int(lines[0].split()[1])
        except ValueError:
            status = 0
    headers = {}
    for line in lines[1:]:
        key, _, value = line.partition(b":")
        headers[key.decode("latin1").strip().lower()] = value.decode("latin1").strip()
    return status, headers, body


def raw_exchange(port, request_bytes, timeout=15):
    """Send a hand-written request, read the answer until the server closes."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    try:
        sock.sendall(request_bytes)
        chunks = []
        while True:
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                break
            except ConnectionResetError:
                # The process died mid-answer (that is a failure of the
                # request under test, not of the helper): report what came.
                break
            if not chunk:
                break
            chunks.append(chunk)
        return b"".join(chunks)
    finally:
        sock.close()


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    binary = os.path.abspath(binary)
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_content_reader_")
    cfg = os.path.join(tmp, "provider.yaml")
    with open(cfg, "w", encoding="utf-8") as f:
        f.write(CONFIG)
    home = os.path.join(tmp, "home")
    os.makedirs(home, exist_ok=True)
    port = free_port()

    proc = subprocess.Popen(
        [binary, "--config", cfg, "--tea-home", home, "--host", "127.0.0.1",
         "--port", str(port), "--no-console", "--quiet",
         "--log-file", os.path.join(tmp, "agent.log")],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, cwd=tmp)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  [" + str(detail) + "]") if not ok else ""))
        if not ok:
            failures.append(name)

    def alive():
        """The server answers and the process is still the one we started."""
        if proc.poll() is not None:
            return False
        try:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/api/health")
            resp = conn.getresponse()
            resp.read()
            conn.close()
            return resp.status == 200
        except OSError:
            return False

    def post_json(path, payload):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        try:
            conn.request("POST", path, body=json.dumps(payload).encode("utf-8"),
                         headers={"Content-Type": "application/json"})
            resp = conn.getresponse()
            raw = resp.read()
            try:
                return resp.status, json.loads(raw or b"null")
            except ValueError:
                return resp.status, {"raw": raw.decode("utf-8", "replace")}
        except (OSError, http.client.HTTPException) as exc:
            # The server died on the request (the failure under test).
            return 0, {"error": repr(exc)}
        finally:
            conn.close()

    def post_bytes(path, payload, content_type):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        try:
            conn.request("POST", path, body=payload,
                         headers={"Content-Type": content_type})
            resp = conn.getresponse()
            raw = resp.read()
            try:
                return resp.status, json.loads(raw or b"null"), resp
            except ValueError:
                return resp.status, {"raw": raw.decode("utf-8", "replace")}, resp
        except (OSError, http.client.HTTPException) as exc:
            return 0, {"error": repr(exc)}, None
        finally:
            conn.close()

    try:
        up = wait_health(port, timeout=30)
        check("the server serves", up)
        if not up:
            return 1

        status, created = post_json("/api/shell/session", {"cols": 80, "rows": 24})
        sid = created.get("id") if isinstance(created, dict) else None
        check("a shell session can be created", status == 200 and bool(sid), (status, created))
        if not sid:
            return 1

        # ---- multipart/form-data on the content-reader route ---------------
        payload = b"tea multipart payload\x00\x01\xff\xfe binary bytes"
        body = multipart_body(payload)

        # One connection for both requests: the upload has to leave the
        # connection in a sane state (body fully consumed) - a left-over body
        # would be read as the start of the next request.
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        try:
            conn.request("POST", "/api/shell/session/%s/upload?name=multipart.bin" % sid,
                         body=body,
                         headers={"Content-Type": "multipart/form-data; boundary=" + BOUNDARY})
            resp = conn.getresponse()
            raw = resp.read()
            status = resp.status
            try:
                answer = json.loads(raw or b"null")
            except ValueError:
                answer = {"raw": raw.decode("utf-8", "replace")}
            check("a multipart upload is accepted", status == 200 and
                  isinstance(answer, dict) and answer.get("ok") is True, (status, answer))
            check("the single-callback reader took the body as it is",
                  isinstance(answer, dict) and answer.get("bytes") == len(body),
                  (answer.get("bytes") if isinstance(answer, dict) else None, len(body)))
            stored = answer.get("path", "") if isinstance(answer, dict) else ""
            on_disk = b""
            if stored and os.path.isfile(stored):
                with open(stored, "rb") as fh:
                    on_disk = fh.read()
            check("the file holds the raw multipart body, byte for byte",
                  on_disk == body, (len(on_disk), len(body), stored))

            # The connection is still usable: the request body was consumed.
            conn.request("GET", "/api/health")
            resp2 = conn.getresponse()
            resp2.read()
            check("the connection keeps working after a multipart upload",
                  resp2.status == 200, resp2.status)
        except (OSError, http.client.HTTPException) as exc:
            check("a multipart upload is accepted", False, repr(exc))
            check("the single-callback reader took the body as it is", False, repr(exc))
            check("the file holds the raw multipart body, byte for byte", False, repr(exc))
            check("the connection keeps working after a multipart upload", False, repr(exc))
        finally:
            conn.close()

        check("the process lives after a multipart upload", alive())

        # ---- the same over chunked transfer-encoding ------------------------
        payload2 = b"chunked multipart payload"
        body2 = multipart_body(payload2)
        chunked = (b"%x\r\n" % len(body2) + body2 + b"\r\n0\r\n\r\n")
        request = (
            b"POST /api/shell/session/" + sid.encode() +
            b"/upload?name=chunked-multipart.bin HTTP/1.1\r\n"
            b"Host: 127.0.0.1\r\n"
            b"Content-Type: multipart/form-data; boundary=" + BOUNDARY.encode() + b"\r\n"
            b"Transfer-Encoding: chunked\r\n"
            b"Connection: close\r\n\r\n" + chunked
        )
        raw = raw_exchange(port, request)
        status, _headers, rbody = split_response(raw)
        try:
            answer = json.loads(rbody or b"null")
        except ValueError:
            answer = {"raw": rbody.decode("utf-8", "replace")}
        check("a chunked multipart upload is accepted", status == 200, (status, answer))
        stored = answer.get("path", "") if isinstance(answer, dict) else ""
        on_disk = b""
        if stored and os.path.isfile(stored):
            with open(stored, "rb") as fh:
                on_disk = fh.read()
        check("the chunked multipart body is stored raw too", on_disk == body2,
              (len(on_disk), len(body2)))
        check("the process lives after a chunked multipart upload", alive())

        # ---- refused before the body is read: 404 ---------------------------
        body3 = multipart_body(b"refused early")
        request = (
            b"POST /api/shell/session/no-such-session/upload?name=x.bin HTTP/1.1\r\n"
            b"Host: 127.0.0.1\r\n"
            b"Content-Type: multipart/form-data; boundary=" + BOUNDARY.encode() + b"\r\n"
            b"Content-Length: " + str(len(body3)).encode() + b"\r\n"
            b"Connection: keep-alive\r\n\r\n" + body3
        )
        raw = raw_exchange(port, request)
        status, headers, rbody = split_response(raw)
        check("an unknown session is a 404 even with a multipart body",
              status == 404, (status, rbody[:200]))
        check("the refused connection is closed instead of kept alive",
              headers.get("connection", "").lower() == "close",
              (headers.get("connection"), status))
        check("the process lives after an early 404", alive())

        # ---- refused before the body is read: 413 ---------------------------
        # Only the headers are sent: the handler refuses on Content-Length
        # alone, so the answer must come back without waiting for a body.
        request = (
            b"POST /api/shell/session/" + sid.encode() + b"/upload?name=big.bin HTTP/1.1\r\n"
            b"Host: 127.0.0.1\r\n"
            b"Content-Type: application/octet-stream\r\n"
            b"Content-Length: 999999999999\r\n"
            b"Connection: keep-alive\r\n\r\n"
        )
        raw = raw_exchange(port, request, timeout=10)
        status, headers, rbody = split_response(raw)
        check("a body over the upload limit is refused before it is read",
              status == 413, (status, rbody[:200]))
        check("the 413 connection is closed", headers.get("connection", "").lower() == "close",
              (headers.get("connection"), status))
        check("the process lives after an early 413", alive())

        # ---- an exception inside a handler ----------------------------------
        # "stream" has to be a boolean; value("stream", false) on a string
        # throws nlohmann's type_error inside the handler. With exceptions
        # compiled in the server's exception handler answers 500 - with the
        # macro defined the throw took the whole process down.
        status, answer = post_json("/api/llm/chat", {"stream": "not-a-boolean"})
        err = answer.get("error") if isinstance(answer, dict) else None
        check("a handler that throws is answered 500", status == 500, (status, answer))
        check("the exception handler names it internal_error",
              isinstance(err, dict) and err.get("code") == "internal_error", answer)
        check("the process lives after a handler throw", alive())

        # ---- the plain upload still works ----------------------------------
        plain = b"tea-plain-upload\x00\x01\xff\xfe"
        status, answer, _resp = post_bytes(
            "/api/shell/session/%s/upload?name=plain.bin" % sid, plain,
            "application/octet-stream")
        check("a plain upload is still accepted", status == 200 and
              isinstance(answer, dict) and answer.get("ok") is True, (status, answer))
        stored = answer.get("path", "") if isinstance(answer, dict) else ""
        on_disk = b""
        if stored and os.path.isfile(stored):
            with open(stored, "rb") as fh:
                on_disk = fh.read()
        check("the plain upload stores the bytes untouched", on_disk == plain,
              (len(on_disk), len(plain)))
        check("the process still lives at the end", alive())
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
