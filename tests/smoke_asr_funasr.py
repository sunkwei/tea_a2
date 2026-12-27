#!/usr/bin/env python3
"""Smoke test for live voice input through a FunASR 2pass websocket server.

The FunASR side is faked with a minimal RFC 6455 server (stdlib only), so the
contract between tea_agent and `funasr-wss-server-2pass` is pinned without the
real model:

  * `asr: funasr_ws: ws://...` is understood; a bad scheme is a warning and a
    non-configured service (same as a bad url:);
  * /api/asr/status and /api/providers probe `funasr_ws`: `streaming` is true
    only while the server actually accepts a websocket, and a dead one carries
    `streaming_error`;
  * /api/asr/stream/start opens a websocket and sends the 2pass opening
    message (mode=2pass, 16 kHz, chunk_size [5,10,5], is_speaking=true);
  * /api/asr/stream/chunk forwards the raw PCM as binary frames;
  * /api/asr/stream/finish sends is_speaking=false;
  * /api/asr/stream/events returns the online pieces accumulated and the final
    corrected sentence once is_final=true arrives (and done=true then);
  * /api/asr/stream/cancel closes the session; unknown sessions are 404;
  * /api/asr/transcribe still works with only `funasr_ws` configured: it
    streams the WAV's PCM through the websocket and returns the final text.

Usage:  python3 tests/smoke_asr_funasr.py [path-to-tea_agent-binary]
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
import wave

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
    conn.close()
    try:
        return resp.status, json.loads(raw or b"null"), raw
    except ValueError:
        return resp.status, {"raw": raw.decode("utf-8", "replace")}, raw


def make_wav(seconds=0.2, rate=16000, channels=1):
    n = int(seconds * rate)
    data = struct.pack("<" + "h" * (n * channels), *([0] * (n * channels)))
    header = b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE"
    header += b"fmt " + struct.pack("<IHHIIHH", 16, 1, channels, rate, rate * channels * 2,
                                    channels * 2, 16)
    header += b"data" + struct.pack("<I", len(data))
    return header + data


class FakeFunasr:
    """A tiny FunASR 2pass websocket server that records what it was sent."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.connections = []
        self.lock = threading.Lock()
        self.alive = True
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def _accept_loop(self):
        while self.alive:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            rec = {"text_messages": [], "binary": b"", "opened": False,
                   "closed": False, "start": None, "finished": False}
            with self.lock:
                self.connections.append(rec)
            threading.Thread(target=self._serve, args=(conn, rec), daemon=True).start()

    @staticmethod
    def _recv_exact(conn, n):
        buf = b""
        while len(buf) < n:
            part = conn.recv(n - len(buf))
            if not part:
                raise ConnectionError("closed")
            buf += part
        return buf

    @staticmethod
    def _send_text(conn, obj):
        payload = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        head = bytearray([0x81])
        if len(payload) < 126:
            head.append(len(payload))
        elif len(payload) < 65536:
            head.append(126)
            head += struct.pack(">H", len(payload))
        else:
            head.append(127)
            head += struct.pack(">Q", len(payload))
        conn.sendall(bytes(head) + payload)

    def _serve(self, conn, rec):
        try:
            request = b""
            while b"\r\n\r\n" not in request:
                part = conn.recv(4096)
                if not part:
                    return
                request += part
            head, rest = request.split(b"\r\n\r\n", 1)
            key = b""
            for line in head.decode("latin1").split("\r\n"):
                if line.lower().startswith("sec-websocket-key:"):
                    key = line.split(":", 1)[1].strip().encode()
            accept = base64.b64encode(hashlib.sha1(key + WS_GUID.encode()).digest()).decode()
            conn.sendall(
                b"HTTP/1.1 101 Switching Protocols\r\n"
                b"Upgrade: websocket\r\nConnection: Upgrade\r\n"
                b"Sec-WebSocket-Accept: " + accept.encode() + b"\r\n\r\n")
            rec["opened"] = True
            buf = rest
            while True:
                def need(n):
                    nonlocal buf
                    while len(buf) < n:
                        part = conn.recv(4096)
                        if not part:
                            raise ConnectionError("closed")
                        buf += part
                    out = buf[:n]
                    buf = buf[n:]
                    return out
                b0, b1 = need(2)
                opcode = b0 & 0x0F
                masked = (b1 & 0x80) != 0
                ln = b1 & 0x7F
                if ln == 126:
                    ln = struct.unpack(">H", need(2))[0]
                elif ln == 127:
                    ln = struct.unpack(">Q", need(8))[0]
                mask = need(4) if masked else None
                payload = need(ln)
                if mask:
                    payload = bytes(payload[i] ^ mask[i % 4] for i in range(len(payload)))
                if opcode == 0x8:
                    rec["closed"] = True
                    return
                if opcode == 0x9:
                    continue
                if opcode == 0x1:
                    msg = json.loads(payload.decode("utf-8"))
                    rec["text_messages"].append(msg)
                    if msg.get("is_speaking") is True:
                        rec["start"] = msg
                    if msg.get("is_speaking") is False:
                        rec["finished"] = True
                        wav = (rec.get("start") or {}).get("wav_name") or ""
                        if wav == "multi":
                            # Two sentences, the way the real FunASR 2pass server
                            # talks: the mid-stream 2pass-offline message carries
                            # the WHOLE corrected first sentence with
                            # is_final=false (not a delta), and the final message
                            # only carries the last sentence (with the previous
                            # sentence's punctuation glued at its front).
                            self._send_text(conn, {"mode": "2pass-online", "is_final": False,
                                                   "text": "你好", "wav_name": wav})
                            self._send_text(conn, {"mode": "2pass-online", "is_final": False,
                                                   "text": "世界", "wav_name": wav})
                            self._send_text(conn, {"mode": "2pass-offline", "is_final": False,
                                                   "text": "你好，世界", "wav_name": wav})
                            self._send_text(conn, {"mode": "2pass-online", "is_final": False,
                                                   "text": "再见", "wav_name": wav})
                            self._send_text(conn, {"mode": "2pass-offline", "is_final": True,
                                                   "text": "。再见。", "wav_name": wav})
                        else:
                            # Online pieces (incremental) then the final sentence.
                            self._send_text(conn, {"mode": "2pass-online", "is_final": False,
                                                   "text": "你好", "wav_name": "t"})
                            self._send_text(conn, {"mode": "2pass-online", "is_final": False,
                                                   "text": "世界", "wav_name": "t"})
                            self._send_text(conn, {"mode": "2pass-offline", "is_final": True,
                                                   "text": "你好，世界。", "wav_name": "t"})
                elif opcode == 0x2:
                    rec["binary"] += payload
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


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_asr_funasr_")
    home = os.path.join(tmp, "home")
    workspace = os.path.join(tmp, "ws")
    os.makedirs(home)
    os.makedirs(workspace)

    fake = FakeFunasr()
    checks = []
    failures = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    def write_config(extra):
        path = os.path.join(home, "provider.yaml")
        with open(path, "w", encoding="utf-8") as f:
            f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-test
    default_model: see
    models:
      see: {}
asr:
%s
""" % extra)
        return path

    write_config("  funasr_ws: ws://127.0.0.1:%d" % fake.port)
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

        status, body, _ = call(port, "GET", "/api/asr/status")
        check("funasr_ws-only config is configured",
              status == 200 and body.get("configured") is True, (status, body))
        check("status reports the websocket url", body.get("funasr_ws", "").endswith(str(fake.port)), body)
        check("a reachable FunASR server makes streaming true", body.get("streaming") is True, body)

        status, body, _ = call(port, "GET", "/api/providers")
        asr = body.get("asr") or {}
        check("providers.asr says configured + streaming",
              asr.get("configured") is True and asr.get("streaming") is True, asr)

        # ---- the live stream ------------------------------------------------
        status, body, _ = call(port, "POST", "/api/asr/stream/start", {"wav_name": "smoke"})
        check("stream start answers a session",
              status == 200 and isinstance(body.get("session"), str) and body.get("sample_rate") == 16000,
              (status, body))
        sid = body.get("session")
        # Probes (/api/asr/status, /api/providers) open and close their own
        # connections first; the stream is the connection that sent the
        # opening message.
        def stream_conns():
            with fake.lock:
                return [c for c in fake.connections if c.get("start")]
        conns = []
        for _ in range(50):
            conns = stream_conns()
            if conns:
                break
            time.sleep(0.05)
        with fake.lock:
            start = (conns[0].get("start") or {}) if conns else {}
        check("the opening message speaks 2pass 16 kHz",
              start.get("mode") == "2pass" and start.get("wav_format") == "pcm" and
              start.get("audio_fs") == 16000 and start.get("chunk_size") == [5, 10, 5] and
              start.get("is_speaking") is True, start)

        pcm1 = bytes(range(256)) * 12        # 3072 bytes
        pcm2 = bytes(range(128)) * 10        # 1280 bytes
        status, body, _ = call(port, "POST", "/api/asr/stream/chunk?session=" + sid,
                               pcm1, content_type="application/octet-stream")
        check("a PCM chunk is accepted", status == 200 and body.get("bytes") == len(pcm1), (status, body))
        call(port, "POST", "/api/asr/stream/chunk?session=" + sid,
             pcm2, content_type="application/octet-stream")

        # mid-stream poll: no final yet, no text yet
        status, body, _ = call(port, "GET", "/api/asr/stream/events?session=" + sid)
        check("mid-stream events say not done", status == 200 and body.get("done") is False, (status, body))

        status, body, _ = call(port, "POST", "/api/asr/stream/finish?session=" + sid)
        check("finish is accepted", status == 200 and body.get("ok") is True, (status, body))

        deadline = time.time() + 10
        body = {}
        while time.time() < deadline:
            status, body, _ = call(port, "GET", "/api/asr/stream/events?session=%s&since=0" % sid)
            if body.get("done"):
                break
            time.sleep(0.05)
        check("the stream reaches done", body.get("done") is True, body)
        check("the online pieces are accumulated into partial",
              body.get("partial") == "你好世界", body.get("partial"))
        check("the corrected sentence is the final text",
              body.get("final") == "你好，世界。", body.get("final"))
        modes = [e.get("mode") for e in (body.get("events") or [])]
        check("the events list carries all three answers",
              modes == ["2pass-online", "2pass-online", "2pass-offline"], modes)
        check("the last event is marked is_final",
              bool(body.get("events")) and body["events"][-1].get("is_final") is True, body.get("events"))
        status, body2, _ = call(port, "GET", "/api/asr/stream/events?session=%s&since=2" % sid)
        check("since= keeps only the newer events",
              len(body2.get("events") or []) == 1 and body2["events"][0].get("is_final") is True,
              body2.get("events"))

        with fake.lock:
            conn = conns[0] if conns else {}
            got = conn.get("binary", b"")
            sent_end = [m for m in conn.get("text_messages", []) if m.get("is_speaking") is False]
        check("the server received the PCM as binary frames", got == pcm1 + pcm2, len(got))
        check("the server was told the audio ended",
              bool(sent_end) and sent_end[-1].get("wav_name") == "smoke", sent_end)

        status, body, _ = call(port, "POST", "/api/asr/stream/cancel?session=" + sid)
        check("cancel is accepted", status == 200 and body.get("ok") is True, (status, body))
        status, body, _ = call(port, "GET", "/api/asr/stream/events?session=" + sid)
        check("a cancelled session is gone", status == 404 and
              (body.get("error") or {}).get("code") == "not_found", (status, body))

        status, body, _ = call(port, "GET", "/api/asr/stream/events?session=nope")
        check("an unknown session is 404 not_found",
              status == 404 and (body.get("error") or {}).get("code") == "not_found", (status, body))
        status, body, _ = call(port, "POST", "/api/asr/stream/chunk", pcm1,
                               content_type="application/octet-stream")
        check("a chunk without a session id is a 400",
              status == 400 and (body.get("error") or {}).get("code") == "bad_request", (status, body))

        # ---- two sentences: mid-stream 2pass-offline replaces, never appends --
        status, body, _ = call(port, "POST", "/api/asr/stream/start", {"wav_name": "multi"})
        sid2 = body.get("session")
        multi_conns = []
        for _ in range(50):
            with fake.lock:
                multi_conns = [c for c in fake.connections
                               if (c.get("start") or {}).get("wav_name") == "multi"]
            if multi_conns:
                break
            time.sleep(0.05)
        call(port, "POST", "/api/asr/stream/chunk?session=" + sid2, pcm1[:1600],
             content_type="application/octet-stream")
        call(port, "POST", "/api/asr/stream/finish?session=" + sid2)
        body2 = {}
        deadline = time.time() + 10
        while time.time() < deadline:
            status, body2, _ = call(port, "GET", "/api/asr/stream/events?session=%s&since=0" % sid2)
            if body2.get("done"):
                break
            time.sleep(0.05)
        check("multi-sentence stream reaches done", body2.get("done") is True, body2)
        check("a mid-stream 2pass-offline sentence replaces the online pieces (no overlap)",
              body2.get("final") == "你好，世界。再见。", body2.get("final"))
        check("partial is confirmed sentences + the current online pieces",
              body2.get("partial") == "你好，世界再见", body2.get("partial"))
        modes2 = [(e.get("mode"), e.get("is_final")) for e in (body2.get("events") or [])]
        check("all five 2pass messages are in the events list",
              modes2 == [("2pass-online", False), ("2pass-online", False),
                         ("2pass-offline", False), ("2pass-online", False),
                         ("2pass-offline", True)], modes2)
        call(port, "POST", "/api/asr/stream/cancel?session=" + sid2)

        # ---- /api/asr/transcribe with only funasr_ws ------------------------
        wav = make_wav()
        header_len = 44
        pcm = wav[header_len:]
        status, body, _ = call(port, "POST", "/api/asr/transcribe", wav,
                               content_type="audio/wav", timeout=30)
        check("transcribe works with only funasr_ws configured",
              status == 200 and body.get("ok") is True, (status, body))
        check("transcribe returns the final sentence", body.get("text") == "你好，世界。", body)
        with fake.lock:
            last_conn = fake.connections[-1]
            last_binary = last_conn["binary"]
        check("the WAV's PCM was streamed over the websocket", last_binary == pcm,
              (len(last_binary), len(pcm)))

        # ---- when the FunASR server is gone --------------------------------
        fake.close()
        # The reachability probe is cached for two seconds (one page load asks
        # several times): wait it out so the dead server is really re-probed.
        time.sleep(2.3)
        status, body, _ = call(port, "GET", "/api/asr/status")
        check("with the server down streaming is false", body.get("streaming") is False, body)
        check("the probe error is reported", bool(body.get("streaming_error")), body)
        status, body, _ = call(port, "GET", "/api/providers")
        check("providers says configured but not streaming",
              body.get("asr", {}).get("configured") is True and
              body.get("asr", {}).get("streaming") is False, body.get("asr"))
        status, body, _ = call(port, "POST", "/api/asr/stream/start", {}, timeout=20)
        check("starting a stream against a dead server is 502 asr_failed",
              status == 502 and (body.get("error") or {}).get("code") == "asr_failed", (status, body))
        check("it says what could not be reached",
              "FunASR" in ((body.get("error") or {}).get("message") or ""), body)

        # ---- a broken funasr_ws is a warning, not a crash -------------------
        write_config("  funasr_ws: ftp://127.0.0.1:%d" % fake.port)
        status, body, _ = call(port, "POST", "/api/config/reload")
        check("a bad funasr_ws scheme still reloads", status == 200, (status, body))
        status, body, _ = call(port, "GET", "/api/asr/status")
        check("a bad funasr_ws is not configured", body.get("configured") is False, body)
        check("the reason names funasr_ws", "funasr_ws" in (body.get("error") or ""), body.get("error"))
        status, body, _ = call(port, "POST", "/api/asr/stream/start", {})
        check("stream start without a usable asr is 400 asr_not_configured",
              status == 400 and (body.get("error") or {}).get("code") == "asr_not_configured",
              (status, body))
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
