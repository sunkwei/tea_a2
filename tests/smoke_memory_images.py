#!/usr/bin/env python3
"""The pictures in the memory layers (docs/memory-design.md R3, R4).

A picture is a file, not text. The memory layers therefore show one line per
picture - "[图片 sha256:… image/png 800x600 12345 字节]" - and a new tool,
toolkit_memory_image, hands the picture itself back so the model can look at
it again. The catalog of the knowledge pages, meanwhile, says which links
point at pages nobody has written yet (R4): a broken link that is only visible
when the model follows it is a broken link nobody fixes.

What this pins:

  * a message that carried a picture is found by the memory search, and the
    hit says which picture it was (the fingerprint, the type, the pixel size
    and the byte count);
  * the picture itself can be fetched back by that fingerprint, and the bytes
    that come back are the bytes that were pasted;
  * a picture that is not in this workspace is refused with an honest reason;
  * a model that cannot see pictures is not offered the picture tools;
  * the catalog of the pages names the links that point at pages that do not
    exist yet.

Usage: python3 tests/smoke_memory_images.py [path-to-tea_agent-binary]
"""

import base64
import hashlib
import http.client
import json
import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler

try:
    # Python 3.7+
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""
        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

FIND = "FIND:"
IMG = "IMG:"
SAID = "LOOKPIC"


def make_png(width=4, height=3, rgb=(200, 30, 30)):
    """A tiny valid PNG, built by hand so the test needs no image library."""
    raw = b"".join(b"\x00" + bytes(rgb) * width for _ in range(height))

    def chunk(tag, data):
        body = tag + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )


def make_gif(width=6, height=5):
    """A GIF header: the logical screen descriptor holds the size."""
    return (b"GIF89a" + struct.pack("<HH", width, height) + b"\x00\x00\x00"
            + b"\x00\x00\x00\x00\x00\x00\x00")


def make_jpeg(width=7, height=6):
    """A JPEG header: the frame segment (SOF0) holds the size."""
    return (b"\xff\xd8\xff\xc0\x00\x11\x08" + struct.pack(">HH", height, width)
            + b"\x03\x01\x22\x00\x02\x11\x01\x03\x11\x01")


def make_webp(width=9, height=8):
    """A WebP header (VP8X): the canvas size, minus one, as 24 bits each."""
    return (b"RIFF" + struct.pack("<I", 30) + b"WEBPVP8X" + struct.pack("<I", 10)
            + b"\x00\x00\x00\x00"
            + (width - 1).to_bytes(3, "little") + (height - 1).to_bytes(3, "little"))


PNG = make_png()
PNG_SHA = hashlib.sha256(PNG).hexdigest()
PNG_DATA_URL = "data:image/png;base64," + base64.b64encode(PNG).decode()


class MockProvider(BaseHTTPRequestHandler):
    """Calls the memory tools when the user message carries a marker."""

    records = []
    # The fingerprint the IMG: marker hands to toolkit_memory_image.
    image_sha = ""

    def log_message(self, *args):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        payload = json.loads(self.rfile.read(length) or b"{}")
        MockProvider.records.append(payload)
        messages = payload.get("messages") or []

        user_text = ""
        tool_output = ""
        for message in messages:
            role = message.get("role")
            content = message.get("content")
            if not isinstance(content, str):
                continue
            if role == "user":
                user_text = content
            elif role == "tool" and content.strip():
                tool_output = content

        # The tool results of THIS turn are the ones after the last user
        # message: the ones of the earlier turns are still in the history, and
        # counting them would make the marker fire only once per session.
        last_user = -1
        for i, m in enumerate(messages):
            if m.get("role") == "user" and isinstance(m.get("content"), str):
                last_user = i
        tool_count = sum(1 for i, m in enumerate(messages)
                         if m.get("role") == "tool" and i > last_user)
        if tool_count == 0:
            if FIND in user_text:
                query = user_text.split(FIND, 1)[1].strip()
                self._tool_call("call_find", "toolkit_memory_find", {"query": query})
                return
            if IMG in user_text:
                self._tool_call("call_img", "toolkit_memory_image",
                                {"sha256": MockProvider.image_sha})
                return
        if tool_output:
            self._content(tool_output)
            return
        self._content("ok")

    def _start(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

    def _chunk(self, payload):
        try:
            self.wfile.write(("data: " + json.dumps(payload) + "\n\n").encode())
            self.wfile.flush()
            return True
        except OSError:
            return False

    def _done(self):
        try:
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except OSError:
            pass

    def _content(self, text):
        self._start()
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {"content": text},
                                  "finish_reason": None}]})
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self._done()

    def _tool_call(self, call_id, name, args):
        self._start()
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {
                         "role": "assistant",
                         "tool_calls": [{"index": 0, "id": call_id, "type": "function",
                                         "function": {"name": name,
                                                      "arguments": json.dumps(args)}}],
                     }, "finish_reason": None}]})
        self._chunk({"id": "c1", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
        self._done()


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
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            conn.request("GET", "/api/health")
            if conn.getresponse().status == 200:
                return True
        except OSError:
            pass
        time.sleep(0.2)
    return False


def call(port, method, path, body=None, timeout=120):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {"Content-Type": "application/json"} if body is not None else {}
    conn.request(method, path, body=json.dumps(body) if body is not None else None,
                 headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        return resp.status, json.loads(raw or b"null")
    except ValueError:
        return resp.status, {"raw": raw.decode("utf-8", "replace")}


def chat(port, workspace_id, message, session_id=None):
    """One turn; returns the tool results it produced (in order)."""
    body = {"workspace_id": workspace_id, "message": message}
    if session_id:
        body["session_id"] = session_id
    status, payload = call(port, "POST", "/api/chat", body)
    raw = payload.get("raw", "") if isinstance(payload, dict) else ""
    outputs = []
    for frame in raw.split("\n\n"):
        frame = frame.strip()
        if not frame.startswith("data:"):
            continue
        body = frame[5:].strip()
        if not body or body == "[DONE]":
            continue
        try:
            event = json.loads(body)
        except ValueError:
            continue
        if event.get("type") == "tool_result":
            outputs.append(event.get("output") or "")
    return status, outputs


def parse_json_output(output):
    """The tool answers with JSON; the mock may have wrapped it in words."""
    text = output.strip()
    start = text.find("{")
    end = text.rfind("}")
    if start < 0 or end <= start:
        return None
    try:
        return json.loads(text[start:end + 1])
    except ValueError:
        return None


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


def last_message_image_parts(request):
    """The image parts of the last message only.

    The history of the turn carries the picture that was pasted in the first
    message, so the whole request cannot be counted: only the message the
    agent appended at the end says what this turn added.
    """
    messages = request.get("messages") or []
    for m in reversed(messages):
        c = m.get("content")
        if not isinstance(c, list):
            continue
        return image_parts({"messages": [m]})
    return []


def image_parts_before(records, count):
    """The image parts of the last request before this turn started.

    The turn's own requests are only recorded once the provider answers, so
    the count comes from the request before them.
    """
    if count <= 0:
        return []
    return image_parts(records[count - 1])


def tool_names(request):
    return sorted(t["function"]["name"] for t in (request.get("tools") or []))


def system_text(request):
    out = []
    for m in request.get("messages") or []:
        if m.get("role") == "system":
            c = m.get("content")
            if isinstance(c, str):
                out.append(c)
    return "\n".join(out)


def write_file(path, text):
    parent = os.path.dirname(path)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    MockProvider.records = []
    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    mock_port = mock.server_address[1]
    threading.Thread(target=mock.serve_forever, daemon=True).start()

    tmp = tempfile.mkdtemp(prefix="tea_memimg_")
    ws_dir = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws_dir, ".tea_agent_run")
    os.makedirs(ws_dir)

    # L3: a page that links to a page nobody wrote (R4).
    write_file(os.path.join(run_dir, "knowledge", "mqtt-broker.md"),
               "# MQTT Broker\n\nThe broker is the one that talks to the devices.\n\n"
               "See also [[Zone]] and [[Nowhere]].\n")
    write_file(os.path.join(run_dir, "knowledge", "zone.md"),
               "# Zone\n\nA zone belongs to the device.\n\nBack to [[MQTT Broker]].\n")

    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d
    api_key: sk-test
    default_model: vision
    models:
      vision:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
        supports_vision: true
      textonly:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
        supports_vision: false
""" % mock_port)

    agent_port = free_port()
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", os.path.join(tmp, "home"),
        "--host", "127.0.0.1", "--port", str(agent_port), "--no-console",
        "--log-file", os.path.join(tmp, "tea_agent.log"), "--workspace", ws_dir,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name +
              ((("  [" + str(detail) + "]")) if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(agent_port):
            print("server did not become healthy")
            return 1
        _, listing = call(agent_port, "GET", "/api/workspaces")
        wid = listing["workspaces"][0]["id"]

        # ---- 1. a picture is stored and recorded in the session -----------
        # The session is made first: a session id that does not exist yet is
        # replaced by a fresh one with a generated id, and the turn would
        # then run in a session the test cannot name.
        _, made = call(agent_port, "POST", "/api/workspaces/%s/sessions" % wid,
                       {"title": "pictures"})
        sid = made.get("id") or ""
        check("the session was made", bool(sid), made)
        status, payload = call(agent_port, "POST", "/api/chat",
                               {"workspace_id": wid, "message": SAID,
                                "session_id": sid, "images": [PNG_DATA_URL]})
        check("the turn with the picture ran", status == 200, payload)
        _, sess = call(agent_port, "GET", "/api/sessions/%s" % sid)
        msgs = sess.get("messages") or []
        with_images = [m for m in msgs if m.get("images")]
        check("the session records the picture", len(with_images) == 1, msgs)
        att = (with_images[0]["images"][0] if with_images else {})
        check("the attachment keeps the fingerprint",
              att.get("sha256") == PNG_SHA, att)
        check("the attachment keeps the pixel size",
              att.get("width") == 4 and att.get("height") == 3, att)
        check("the attachment keeps the byte count",
              att.get("bytes") == len(PNG), att)
        check("the session does not embed the bytes",
              "base64" not in json.dumps(with_images), with_images)

        # ---- 2. the memory search finds the message and names the picture --
        status, outputs = chat(agent_port, wid, FIND + SAID, sid)
        found = parse_json_output(outputs[0]) if outputs else None
        check("the search answered", bool(found), outputs[:1])
        items = (found or {}).get("items") or []
        check("the message with the picture is found", bool(items), items)
        # The marker of this turn is in the history as well, so the hit that
        # carries the picture is the one that names it.
        hit = next((i for i in items if i.get("images")), {})
        pics = hit.get("images") or []
        check("the hit names the picture", len(pics) == 1, hit)
        line = pics[0] if pics else ""
        check("the line carries the fingerprint",
              PNG_SHA[:12] in line, line)
        check("the line carries the type", "image/png" in line, line)
        check("the line carries the pixel size", "4x3" in line, line)

        # The picture is findable by its own fingerprint, not only by the
        # words that went with it.
        status, outputs = chat(agent_port, wid, FIND + "sha256:", sid)
        by_sha = parse_json_output(outputs[0]) if outputs else None
        hits = (by_sha or {}).get("items") or []
        check("the picture is found by its fingerprint", bool(hits), hits)
        check("the fingerprint hit names the picture too",
              bool(hits) and any(i.get("images") for i in hits), hits[:1])

        # ---- 3. the picture comes back by its fingerprint ------------------
        MockProvider.image_sha = PNG_SHA[:12]
        before = len(MockProvider.records)
        before_parts = len(image_parts_before(MockProvider.records, before))
        status, outputs = chat(agent_port, wid, IMG + "please", sid)
        check("the picture tool ran", bool(outputs), outputs[:1])
        check("the picture tool succeeded",
              outputs and "is attached to the conversation" in outputs[0], outputs[:1])
        parts = last_message_image_parts(MockProvider.records[-1])
        check("the follow-up request carries the picture", len(parts) == 1, parts)
        check("the bytes are the bytes that were pasted",
              parts and parts[0][1] == PNG, parts and len(parts[0][1]))
        check("the turn added exactly one picture",
              len(image_parts(MockProvider.records[-1])) == before_parts + 1,
              (before_parts, len(image_parts(MockProvider.records[-1]))))

        # ---- 4. a picture that is not here is refused ----------------------
        MockProvider.image_sha = "0123456789abcdef"
        before = len(MockProvider.records)
        before_parts = len(image_parts_before(MockProvider.records, before))
        status, outputs = chat(agent_port, wid, IMG + "please", sid)
        check("an unknown fingerprint is refused",
              outputs and "no picture with that fingerprint" in outputs[0], outputs[:1])
        # The picture of the earlier turn is still in the history, so what is
        # counted is what this turn added: nothing.
        check("no picture was attached for it",
              len(image_parts(MockProvider.records[-1])) == before_parts,
              (before_parts, len(image_parts(MockProvider.records[-1]))))

        # ---- 5. a text-only model is not offered the picture tools ---------
        _, models = call(agent_port, "GET", "/api/providers")
        mock_name = None
        for p in (models.get("providers") or []):
            if p.get("name") == "mock":
                mock_name = p.get("name")
        check("the mock provider is there", bool(mock_name), models)
        status, payload = call(agent_port, "POST", "/api/chat",
                               {"workspace_id": wid, "message": "no tools please",
                                "model": "textonly"})
        names = tool_names(MockProvider.records[-1]) if MockProvider.records else []
        check("a text-only model does not get toolkit_memory_image",
              "toolkit_memory_image" not in names, names)
        check("a text-only model does not get toolkit_load_image",
              "toolkit_load_image" not in names, names)

        # ---- 5b. the size of every format is read from its own header ----
        # Each format keeps the size somewhere else: PNG in the IHDR chunk,
        # GIF in the logical screen descriptor, JPEG in the frame segment,
        # WebP in the canvas size of the VP8X chunk. A wrong offset shows a
        # wrong size - or none at all - in the memory layers.
        formats = [("image/gif", make_gif(), 6, 5),
                   ("image/jpeg", make_jpeg(), 7, 6),
                   ("image/webp", make_webp(), 9, 8)]
        for mime, data, width, height in formats:
            data_url = "data:%s;base64,%s" % (mime, base64.b64encode(data).decode())
            status, payload = call(agent_port, "POST", "/api/chat",
                                   {"workspace_id": wid, "message": "a picture",
                                    "session_id": sid, "images": [data_url]})
            check("the %s picture was accepted" % mime, status == 200, payload)
        _, sess = call(agent_port, "GET", "/api/sessions/%s" % sid)
        by_mime = {}
        for m in (sess.get("messages") or []):
            for att in (m.get("images") or []):
                by_mime.setdefault(att.get("mime"), att)
        for mime, data, width, height in formats:
            att = by_mime.get(mime) or {}
            check("the %s size is read from its header" % mime,
                  att.get("width") == width and att.get("height") == height, att)

        # ---- 6. the catalog names the broken links (R4) --------------------
        status, outputs = chat(agent_port, wid, "what do you know?", sid)
        catalog = system_text(MockProvider.records[-1]) if MockProvider.records else ""
        check("the catalog is in the prompt", "Knowledge pages" in catalog, catalog[-300:])
        check("the broken link is reported",
              "do not exist yet" in catalog and "Nowhere" in catalog, catalog[-600:])
        check("the link that exists is not reported as broken",
              "Zone" not in catalog.split("do not exist yet")[-1][:200] if "do not exist yet" in catalog else True,
              catalog[-600:])

    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except Exception:
            proc.kill()
        mock.shutdown()
        shutil.rmtree(tmp, ignore_errors=True)

    print()
    print("%d checks, %d failed" % (len(checks), len(failures)))
    if failures:
        for name in failures:
            print("  FAILED: " + name)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
