#!/usr/bin/env python3
"""Local text-to-speech: sherpa-onnx VITS behind a small websocket server.

  this file  -- the speaker: a websocket that turns text into PCM
  tea_agent  -- the channel: /api/tts/synthesize (proxies here), and the UI
                speaks the assistant's final message when this server answers

Unlike the ASR side (an OpenAI-compatible HTTP endpoint that sherpa-onnx does
not ship as a server), there is no standard TTS websocket protocol, so this
one is ours and small:

  client -> text frame   {"text": "你好", "speed": 1.0, "sid": 0}
                          (speed / sid optional; "ping" -> "pong",
                           "status" -> the sample rate and speaker count)
  server -> text frame   {"type":"audio_start","sample_rate":16000,
                          "channels":1,"format":"pcm_s16le","samples":N,"id":1}
  server -> binary frames  raw s16le mono PCM at that sample rate
  server -> text frame   {"type":"audio_end","id":1,"elapsed_ms":123}
  on failure            {"type":"error","message":"...","id":1}

One synthesis runs at a time (sherpa-onnx OfflineTts is not driven from two
threads at once); connections wait for the lock.

The model the README documents is vits-zh-hf-fanchen-C (a Chinese female voice,
~116 MB ONNX, 187 speakers, 16 kHz): CPU only, comfortably real time on an
ordinary laptop. Any sherpa-onnx VITS / Matcha / Kokoro model works if the
directory has the files its config needs:

  python3 sched/tts_server.py --model-dir C:/.../vits-zh-hf-fanchen-C
  # websocket on ws://127.0.0.1:10096

Dependency: `pip install sherpa-onnx numpy` (Python 3.8+; the rest is stdlib).
"""
import argparse
import base64
import hashlib
import json
import os
import socket
import struct
import sys
import threading
import time

DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 10096
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_TEXT_CHARS = 1000


def log(msg):
    sys.stderr.write("[tts] " + msg + "\n")
    sys.stderr.flush()


# ---------------------------------------------------------------------------
# sherpa-onnx model loading
# ---------------------------------------------------------------------------
def _find_first(directory, suffix):
    if not directory or not os.path.isdir(directory):
        return ""
    for name in sorted(os.listdir(directory)):
        if name.lower().endswith(suffix):
            return os.path.join(directory, name)
    return ""


def build_tts(model_dir, model_file="", threads=4, sid=0, speed=1.0):
    import sherpa_onnx

    model_dir = os.path.abspath(model_dir)
    if model_file:
        onnx = model_file if os.path.isabs(model_file) else os.path.join(model_dir, model_file)
    else:
        onnx = _find_first(model_dir, ".onnx")
    if not onnx or not os.path.isfile(onnx):
        raise SystemExit("tts_server: no .onnx model in " + model_dir)

    tokens = os.path.join(model_dir, "tokens.txt")
    lexicon = os.path.join(model_dir, "lexicon.txt")
    dict_dir = os.path.join(model_dir, "dict")
    fsts = [os.path.join(model_dir, n) for n in
            ("date.fst", "number.fst", "phone.fst", "new_heteronym.fst")
            if os.path.isfile(os.path.join(model_dir, n))]
    name = os.path.basename(onnx).lower()

    if "kokoro" in name:
        model_cfg = sherpa_onnx.OfflineTtsModelConfig(
            kokoro=sherpa_onnx.OfflineTtsKokoroModelConfig(
                model=onnx,
                tokens=tokens,
                voices=_find_first(model_dir, ".bin"),
                lexicon=lexicon if os.path.isfile(lexicon) else "",
                dict_dir=dict_dir if os.path.isdir(dict_dir) else "",
                data_dir=os.path.join(model_dir, "espeak-ng-data"),
            ),
            num_threads=threads, provider="cpu", debug=False)
    elif "matcha" in name:
        model_cfg = sherpa_onnx.OfflineTtsModelConfig(
            matcha=sherpa_onnx.OfflineTtsMatchaModelConfig(
                acoustic_model=onnx,
                vocoder=_find_first(model_dir, ".onnx"),
                tokens=tokens,
                lexicon=lexicon if os.path.isfile(lexicon) else "",
                dict_dir=dict_dir if os.path.isdir(dict_dir) else "",
                data_dir=os.path.join(model_dir, "espeak-ng-data"),
            ),
            num_threads=threads, provider="cpu", debug=False)
    else:
        model_cfg = sherpa_onnx.OfflineTtsModelConfig(
            vits=sherpa_onnx.OfflineTtsVitsModelConfig(
                model=onnx,
                lexicon=lexicon if os.path.isfile(lexicon) else "",
                tokens=tokens,
                dict_dir=dict_dir if os.path.isdir(dict_dir) else "",
                data_dir=os.path.join(model_dir, "espeak-ng-data"),
            ),
            num_threads=threads, provider="cpu", debug=False)

    cfg = sherpa_onnx.OfflineTtsConfig(
        model=model_cfg,
        rule_fsts=",".join(fsts) if fsts else "",
        max_num_sentences=1,
    )
    tts = sherpa_onnx.OfflineTts(cfg)
    return tts, sid, speed


# ---------------------------------------------------------------------------
# websocket plumbing (RFC 6455, server side, stdlib only)
# ---------------------------------------------------------------------------
def ws_send(conn, opcode, payload=b""):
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


def ws_send_text(conn, obj):
    ws_send(conn, 0x1, json.dumps(obj, ensure_ascii=False).encode("utf-8"))


def recv_exact(conn, n, buf):
    while len(buf) < n:
        part = conn.recv(65536)
        if not part:
            raise ConnectionError("closed")
        buf += part
    out = bytes(buf[:n])
    del buf[:n]
    return out


def ws_read_message(conn, buf):
    """Read one complete text/binary message. Returns (opcode, payload)."""
    fragments = b""
    frag_op = None
    while True:
        b0, b1 = recv_exact(conn, 2, buf)
        fin = (b0 & 0x80) != 0
        opcode = b0 & 0x0F
        masked = (b1 & 0x80) != 0
        length = b1 & 0x7F
        if length == 126:
            length = struct.unpack(">H", recv_exact(conn, 2, buf))[0]
        elif length == 127:
            length = struct.unpack(">Q", recv_exact(conn, 8, buf))[0]
        mask = recv_exact(conn, 4, buf) if masked else None
        payload = recv_exact(conn, length, buf) if length else b""
        if mask:
            payload = bytes(payload[i] ^ mask[i % 4] for i in range(len(payload)))
        if opcode == 0x8:
            return 0x8, b""
        if opcode == 0x9:
            ws_send(conn, 0xA, payload)  # ping -> pong
            continue
        if opcode == 0xA:
            continue
        if opcode in (0x1, 0x2):
            fragments = payload
            frag_op = opcode
            if fin:
                return frag_op, fragments
        elif opcode == 0x0:
            fragments += payload
            if fin:
                return frag_op, fragments


class TtsServer:
    def __init__(self, tts, default_sid, default_speed, max_chars, host, port):
        self.tts = tts
        self.default_sid = default_sid
        self.default_speed = default_speed
        self.max_chars = max_chars
        self.host = host
        self.port = port
        self.lock = threading.Lock()   # one synthesis at a time
        self.next_id = 0
        self.sock = None

    def serve(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((self.host, self.port))
        s.listen(16)
        self.sock = s
        log("listening on ws://%s:%d  (sample_rate=%d, speakers=%d)" % (
            self.host, self.port, self.tts.sample_rate, self.tts.num_speakers))
        while True:
            try:
                conn, addr = s.accept()
            except OSError:
                return
            threading.Thread(target=self._client, args=(conn,), daemon=True).start()

    def _handshake(self, conn, buf):
        data = b""
        while b"\r\n\r\n" not in data:
            part = conn.recv(4096)
            if not part:
                return False
            data += part
        head, rest = data.split(b"\r\n\r\n", 1)
        buf.extend(rest)
        key = ""
        for line in head.decode("latin1").split("\r\n"):
            if line.lower().startswith("sec-websocket-key:"):
                key = line.split(":", 1)[1].strip()
        if not key:
            conn.sendall(b"HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n")
            return False
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        conn.sendall((
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n\r\n" % accept).encode())
        return True

    def _client(self, conn):
        buf = bytearray()
        try:
            conn.settimeout(300)
            if not self._handshake(conn, buf):
                conn.close()
                return
            while True:
                opcode, payload = ws_read_message(conn, buf)
                if opcode == 0x8:
                    try:
                        ws_send(conn, 0x8, b"")
                    except OSError:
                        pass
                    break
                if opcode != 0x1:
                    continue
                try:
                    req = json.loads(payload.decode("utf-8"))
                except Exception:
                    ws_send_text(conn, {"type": "error", "message": "request must be a JSON object"})
                    continue
                kind = req.get("type")
                if kind == "ping":
                    ws_send_text(conn, {"type": "pong"})
                    continue
                if kind == "status":
                    ws_send_text(conn, {"type": "status", "ready": True,
                                        "sample_rate": self.tts.sample_rate,
                                        "num_speakers": self.tts.num_speakers})
                    continue
                text = str(req.get("text") or "").strip()
                if not text:
                    ws_send_text(conn, {"type": "error", "message": "text is required"})
                    continue
                if len(text) > self.max_chars:
                    text = text[:self.max_chars]
                try:
                    speed = float(req.get("speed", self.default_speed))
                except (TypeError, ValueError):
                    speed = self.default_speed
                if not (0.25 <= speed <= 4.0):
                    speed = self.default_speed
                try:
                    sid = int(req.get("sid", self.default_sid))
                except (TypeError, ValueError):
                    sid = self.default_sid
                if self.tts.num_speakers > 0:
                    sid = sid % self.tts.num_speakers
                else:
                    sid = 0
                self._synth(conn, text, sid, speed)
        except (ConnectionError, OSError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def _synth(self, conn, text, sid, speed):
        import numpy as np
        self.next_id += 1
        rid = self.next_id
        t0 = time.time()
        try:
            with self.lock:
                audio = self.tts.generate(text, sid=sid, speed=speed)
            sr = int(audio.sample_rate) or int(self.tts.sample_rate)
            samples = np.clip(np.asarray(audio.samples, dtype=np.float32), -1.0, 1.0)
            pcm = (samples * 32767.0).astype("<i2").tobytes()
        except Exception as exc:  # keep the connection alive on one bad request
            log("synthesis failed: %s" % exc)
            ws_send_text(conn, {"type": "error", "id": rid, "message": "synthesis failed: %s" % exc})
            return
        ws_send_text(conn, {"type": "audio_start", "id": rid, "sample_rate": sr,
                            "channels": 1, "format": "pcm_s16le",
                            "samples": len(pcm) // 2})
        step = 8192
        for off in range(0, len(pcm), step):
            ws_send(conn, 0x2, pcm[off:off + step])
        elapsed = int((time.time() - t0) * 1000)
        ws_send_text(conn, {"type": "audio_end", "id": rid, "elapsed_ms": elapsed,
                            "bytes": len(pcm)})
        log("synth #%d: %d chars -> %.1fs audio in %d ms" % (
            rid, len(text), (len(pcm) / 2.0) / max(1, sr), elapsed))


def main():
    ap = argparse.ArgumentParser(description="sherpa-onnx TTS websocket server")
    ap.add_argument("--model-dir", required=True, help="directory with the ONNX model, tokens.txt, ...")
    ap.add_argument("--model", default="", help="the .onnx file inside --model-dir (default: first)")
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--sid", type=int, default=0, help="speaker id (0..num_speakers-1)")
    ap.add_argument("--speed", type=float, default=1.0)
    ap.add_argument("--max-chars", type=int, default=MAX_TEXT_CHARS)
    args = ap.parse_args()

    if not os.path.isdir(args.model_dir):
        raise SystemExit("tts_server: model dir not found: " + args.model_dir)
    t0 = time.time()
    tts, sid, speed = build_tts(args.model_dir, args.model, args.threads, args.sid, args.speed)
    log("model loaded in %.2fs from %s" % (time.time() - t0, args.model_dir))
    TtsServer(tts, sid, speed, args.max_chars, args.host, args.port).serve()


if __name__ == "__main__":
    main()
