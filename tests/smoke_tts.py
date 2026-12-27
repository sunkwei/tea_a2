#!/usr/bin/env python3
"""Smoke test for text-to-speech (the `tts:` section and the TTS endpoints).

The TTS server (`sched/tts_server.py` in real life) is faked with a minimal
RFC 6455 server, so the contract between tea_agent and the websocket speaker
is pinned without the voice model:

  * `tts: ws: ws://...` is understood; a bad scheme is a warning and a
    non-configured service (like a bad asr: url);
  * /api/tts/status and /api/providers probe the tts websocket: `available`
    is true only while the server accepts a websocket, and a dead one carries
    `probe_error`;
  * POST /api/tts/synthesize sends {"text", "speed"} over the websocket,
    collects audio_start -> binary PCM frames -> audio_end and answers a WAV
    (16-bit mono, at the sample_rate the server named);
  * a raw text body works too (curl --data-binary);
  * empty / too-long text is refused before the server is bothered;
  * a dead server is 502 tts_failed; an unconfigured one is 400
    tts_not_configured.

Usage:  python3 tests/smoke_tts.py [path-to-tea_agent-binary]
"""
import base64
import hashlib
import http.client
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

from harness import free_port, wait_health

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def call(port, method, path, body=None, content_type=None, timeout=30):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {}
    if content_type:
        headers["Content-Type"] = content_type
    if body is not None:
        headers.setdefault("Content-Type", "application/json")
        if isinstance(body, (dict, list)):
            body = json.dumps(body)
        if isinstance(body, str):
            body = body.encode("utf-8")
    conn.request(method, path, body=body, headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    hdrs = dict((k, v) for k, v in resp.getheaders())
    conn.close()
    return resp.status, hdrs, raw


def jbody(raw):
    try:
        return json.loads(raw or b"null")
    except ValueError:
        return {"raw": raw.decode("utf-8", "replace")}


class FakeTts:
    """A tiny TTS websocket server speaking the tea_a2 protocol."""

    SAMPLE_RATE = 22050
    PCM = bytes((i * 37) & 0xFF for i in range(6400))  # 3200 samples

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.requests = []
        self.connections = 0
        self.alive = True
        self.lock = threading.Lock()
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def _accept_loop(self):
        while self.alive:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            with self.lock:
                self.connections += 1
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    @staticmethod
    def _recv_exact(conn, n):
        buf = b""
        while len(buf) < n:
            part = conn.recv(65536)
            if not part:
                raise ConnectionError("closed")
            buf += part
        return buf

    @staticmethod
    def _send(conn, opcode, payload=b""):
        head = bytearray([0x80 | opcode])
        n = len(payload)
        if n < 126:
            head.append(n)
        elif n < 65536:
            head.append(126)
            head += struct.pack(">H", n)
        else:
            head.append(127)
            head += struct.pack(">Q", n)
        conn.sendall(bytes(head) + payload)

    def _send_json(self, conn, obj):
        self._send(conn, 0x1, json.dumps(obj, ensure_ascii=False).encode("utf-8"))

    def _serve(self, conn):
        try:
            req = b""
            while b"\r\n\r\n" not in req:
                part = conn.recv(4096)
                if not part:
                    return
                req += part
            head, rest = req.split(b"\r\n\r\n", 1)
            key = b""
            for line in head.decode("latin1").split("\r\n"):
                if line.lower().startswith("sec-websocket-key:"):
                    key = line.split(":", 1)[1].strip().encode()
            if not key:
                return
            accept = base64.b64encode(hashlib.sha1(key + WS_GUID.encode()).digest()).decode()
            conn.sendall((
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n" % accept).encode())
            buf = rest
            while True:
                while len(buf) < 2:
                    part = conn.recv(65536)
                    if not part:
                        return
                    buf += part
                b0, b1 = buf[0], buf[1]
                opcode = b0 & 0x0F
                masked = (b1 & 0x80) != 0
                ln = b1 & 0x7F
                off = 2
                if ln == 126:
                    while len(buf) < 4:
                        buf += conn.recv(65536)
                    ln = struct.unpack(">H", buf[2:4])[0]
                    off = 4
                elif ln == 127:
                    while len(buf) < 10:
                        buf += conn.recv(65536)
                    ln = struct.unpack(">Q", buf[2:10])[0]
                    off = 10
                if masked:
                    while len(buf) < off + 4:
                        buf += conn.recv(65536)
                    mask = buf[off:off + 4]
                    off += 4
                else:
                    mask = None
                while len(buf) < off + ln:
                    part = conn.recv(65536)
                    if not part:
                        return
                    buf += part
                payload = buf[off:off + ln]
                buf = buf[off + ln:]
                if mask:
                    payload = bytes(payload[i] ^ mask[i % 4] for i in range(len(payload)))
                if opcode == 0x8:
                    return
                if opcode == 0x9:
                    self._send(conn, 0xA, payload)
                    continue
                if opcode != 0x1:
                    continue
                req = json.loads(payload.decode("utf-8"))
                if req.get("type") == "ping":
                    self._send_json(conn, {"type": "pong"})
                    continue
                with self.lock:
                    self.requests.append(req)
                text = str(req.get("text") or "")
                if not text.strip():
                    self._send_json(conn, {"type": "error", "message": "text is required"})
                    continue
                pcm = self.PCM if len(text) < 100 else self.PCM + self.PCM
                self._send_json(conn, {
                    "type": "audio_start", "id": len(self.requests), "sample_rate": self.SAMPLE_RATE,
                    "channels": 1, "format": "pcm_s16le", "samples": len(pcm) // 2})
                for i in range(0, len(pcm), 2048):
                    self._send(conn, 0x2, pcm[i:i + 2048])
                self._send_json(conn, {"type": "audio_end", "id": len(self.requests),
                                       "elapsed_ms": 1, "bytes": len(pcm)})
        except Exception:
            pass
        finally:
            try:
                conn.close()
            except Exception:
                pass

    def close(self):
        self.alive = False
        # `shutdown()` first: while a thread is still blocked in
        # `accept()`, closing the listening fd alone does NOT take the
        # port down on Linux - the socket stays alive and keeps
        # accepting.  The probe would then still reach "the closed"
        # server.
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


def parse_wav(wav):
    if len(wav) < 44 or wav[:4] != b"RIFF" or wav[8:12] != b"WAVE":
        return None
    channels = struct.unpack("<H", wav[22:24])[0]
    rate = struct.unpack("<I", wav[24:28])[0]
    bits = struct.unpack("<H", wav[34:36])[0]
    data = wav[44:]
    return {"channels": channels, "rate": rate, "bits": bits, "data": data,
            "data_size": struct.unpack("<I", wav[40:44])[0]}


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_tts_")
    home = os.path.join(tmp, "home")
    workspace = os.path.join(tmp, "ws")
    os.makedirs(home)
    os.makedirs(workspace)

    fake = FakeTts()
    checks = []
    failures = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    base_provider = """version: 1
providers:
  mock:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-test
    default_model: see
    models:
      see: {}
"""

    def write_config(extra):
        with open(os.path.join(home, "provider.yaml"), "w", encoding="utf-8") as f:
            f.write(base_provider + extra)

    # ---- without a tts: section ------------------------------------------
    write_config("")
    port = free_port()
    proc = subprocess.Popen([
        binary, "--tea-home", home, "--host", "127.0.0.1", "--port", str(port),
        "--no-console", "--log-file", os.path.join(home, "logs", "tea_agent.log"),
        "--workspace", workspace,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        if not wait_health(port):
            print("server did not become healthy")
            return 1

        st, _h, b = call(port, "GET", "/api/tts/status")
        j = jbody(b)
        check("without a tts: section status says not configured",
              st == 200 and j.get("configured") is False and j.get("available") is False, (st, j))
        st, _h, b = call(port, "GET", "/api/providers")
        t = jbody(b).get("tts") or {}
        check("providers carries a tts block that is not available",
              t.get("configured") is False and t.get("available") is False, t)
        st, _h, b = call(port, "POST", "/api/tts/synthesize", {"text": "你好"})
        j = jbody(b)
        check("synthesize without a service is 400 tts_not_configured",
              st == 400 and (j.get("error") or {}).get("code") == "tts_not_configured", (st, j))

        # ---- a tts: section pointing at the fake server ----------------------
        write_config("tts:\n  ws: ws://127.0.0.1:%d\n  speed: 1.2\n" % fake.port)
        st, _h, b = call(port, "POST", "/api/config/reload")
        check("config reloads with a tts: section", st == 200, (st, jbody(b)))

        st, _h, b = call(port, "GET", "/api/tts/status")
        j = jbody(b)
        check("tts status is configured and available",
              j.get("configured") is True and j.get("available") is True, j)
        check("the ws url and speed are reported",
              j.get("ws") == "ws://127.0.0.1:%d" % fake.port and abs(j.get("speed", 0) - 1.2) < 1e-6, j)
        st, _h, b = call(port, "GET", "/api/providers")
        t = jbody(b).get("tts") or {}
        check("providers.tts says available", t.get("available") is True, t)

        # ---- synthesize -> WAV ---------------------------------------------
        before = len(fake.requests)
        st, hdr, wav = call(port, "POST", "/api/tts/synthesize", {"text": "你好，我是测试。"})
        check("synthesize answers 200", st == 200, (st, wav[:200]))
        check("the answer is audio/wav", (hdr.get("Content-Type") or "").startswith("audio/wav"), hdr)
        check("the request reached the TTS server", len(fake.requests) == before + 1,
              len(fake.requests) - before)
        sent = fake.requests[-1] if fake.requests else {}
        check("the text was sent", sent.get("text") == "你好，我是测试。", sent)
        check("the configured speed was sent", abs(float(sent.get("speed", 0)) - 1.2) < 1e-6, sent)
        w = parse_wav(wav)
        check("the answer is a WAV file", w is not None, wav[:16])
        if w:
            check("the WAV carries the server's sample rate", w["rate"] == FakeTts.SAMPLE_RATE, w["rate"])
            check("the WAV is mono 16-bit", w["channels"] == 1 and w["bits"] == 16,
                  (w["channels"], w["bits"]))
            check("the WAV data is the PCM the server sent", w["data"] == FakeTts.PCM,
                  (len(w["data"]), len(FakeTts.PCM)))
        check("an elapsed header is reported", "X-Tts-Elapsed-Ms" in hdr, hdr)

        # a raw text body (curl --data-binary) works too
        st, hdr, wav = call(port, "POST", "/api/tts/synthesize", "纯文本请求。",
                            content_type="text/plain")
        check("a raw text body is accepted", st == 200 and parse_wav(wav) is not None, (st, wav[:40]))
        check("the raw text reached the server",
              bool(fake.requests) and fake.requests[-1].get("text") == "纯文本请求。",
              fake.requests[-1] if fake.requests else None)

        # ---- bad input does not reach the server -----------------------------
        n = len(fake.requests)
        st, _h, b = call(port, "POST", "/api/tts/synthesize", {"text": "   "})
        j = jbody(b)
        check("whitespace-only text is 400 bad_request",
              st == 400 and (j.get("error") or {}).get("code") == "bad_request", (st, j))
        st, _h, b = call(port, "POST", "/api/tts/synthesize", {"text": "x" * 9000})
        j = jbody(b)
        check("over-long text is 400 bad_request",
              st == 400 and (j.get("error") or {}).get("code") == "bad_request", (st, j))
        check("refused text never reached the server", len(fake.requests) == n,
              len(fake.requests) - n)

        # ---- the TTS server goes away ---------------------------------------
        fake.close()
        time.sleep(2.3)  # the reachability probe is cached for two seconds
        st, _h, b = call(port, "GET", "/api/tts/status")
        j = jbody(b)
        check("with the server down available is false", j.get("available") is False, j)
        check("the probe error is reported", bool(j.get("probe_error")), j)
        st, _h, b = call(port, "GET", "/api/providers")
        t = jbody(b).get("tts") or {}
        check("providers says configured but not available",
              t.get("configured") is True and t.get("available") is False, t)
        st, _h, b = call(port, "POST", "/api/tts/synthesize", {"text": "你好"}, timeout=20)
        j = jbody(b)
        check("synthesize against a dead server is 502 tts_failed",
              st == 502 and (j.get("error") or {}).get("code") == "tts_failed", (st, j))

        # ---- a bad tts: section is a warning, not a crash --------------------
        write_config("tts:\n  ws: http://127.0.0.1:%d\n" % fake.port)
        st, _h, b = call(port, "POST", "/api/config/reload")
        check("a bad tts ws scheme still reloads", st == 200, (st, jbody(b)))
        st, _h, b = call(port, "GET", "/api/tts/status")
        j = jbody(b)
        check("a bad tts ws scheme is not configured", j.get("configured") is False, j)
        check("the reason names the ws url", "ws" in (j.get("error") or ""), j.get("error"))
        st, _h, b = call(port, "POST", "/api/tts/synthesize", {"text": "你好"})
        j = jbody(b)
        check("synthesize with a bad section is 400 tts_not_configured",
              st == 400 and (j.get("error") or {}).get("code") == "tts_not_configured", (st, j))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        fake.close()

    print("\n%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
