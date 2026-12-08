#!/usr/bin/env python3
"""思考强度这条链的优先级：谁说了算，以及什么时候真的不发这个字段。

`reasoning_effort` 是所有旋钮里**唯一模型级优先**的一个（其余都是全局设置优先、
模型配置兜底），而且 `auto` 在**模型级**和在**请求级**是两回事：

  * 模型级 `auto`（或留空）=「跟随全局设置」，全局那层也是 `auto` 才真的不上线；
  * 请求级 `auto`（或 null）= 无条件「不发这个字段」，压过模型级和全局级；
  * 模型没声明 `supports_reasoning: true` 时，模型级配的值也不会发出去
    （请求级除外——调用方知道自己的网关）。

这三件事写在哪、怎么生效，容易记岔，所以这里逐条钉住。

用法：python3 tests/smoke_effort_chain.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SEEN = []


class MockProvider(BaseHTTPRequestHandler):
    """假网关：记住每次真正发过去的请求体。"""

    def log_message(self, *args):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length)
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        SEEN.append(body)
        if body.get("stream"):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for chunk in (
                {"id": "c", "object": "chat.completion.chunk",
                 "choices": [{"index": 0, "delta": {"content": "好。"},
                              "finish_reason": None}]},
                {"id": "c", "object": "chat.completion.chunk",
                 "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]},
            ):
                try:
                    self.wfile.write(("data: " + json.dumps(chunk) + "\n\n").encode())
                    self.wfile.flush()
                except OSError:
                    return
            try:
                self.wfile.write(b"data: [DONE]\n\n")
                self.wfile.flush()
            except OSError:
                pass
            return
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        out = {"id": "c", "object": "chat.completion",
               "choices": [{"index": 0, "message": {"role": "assistant", "content": "ok"},
                            "finish_reason": "stop"}],
               "usage": {"prompt_tokens": 3, "completion_tokens": 2, "total_tokens": 5}}
        self.wfile.write(json.dumps(out).encode())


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


def call(port, method, path, body=None, timeout=60):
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


PROVIDER_YAML = """version: 1
providers:
  mock:
    api_url: http://127.0.0.1:%d
    api_key: sk-test
    default_model: auto_model
    models:
      auto_model:
        max_context_tokens: 32768
        supports_tools: true
        supports_reasoning: true
        reasoning_effort: %s
      low_model:
        max_context_tokens: 32768
        supports_tools: true
        supports_reasoning: true
        reasoning_effort: %s
      noreason_model:
        max_context_tokens: 32768
        supports_tools: true
        supports_reasoning: false
        reasoning_effort: %s
      ultra_model:
        max_context_tokens: 32768
        supports_tools: true
        supports_reasoning: true
        reasoning_effort: %s
"""


def start_server(binary, tmp, mock_port, tag, machine_effort, workspace_effort):
    """起一个实例：机器级 effort 走 tea_agent.yaml，工作区级走工作区 settings.yaml。"""
    home = os.path.join(tmp, "home_" + tag)
    os.makedirs(home, exist_ok=True)
    # auto_model 用机器级/工作区级的值；low_model 与 noreason_model 各钉一个值，
    # 用来分辨「模型级优先」和「supports_reasoning 闸」。
    with open(os.path.join(home, "provider.yaml"), "w", encoding="utf-8") as f:
        f.write(PROVIDER_YAML % (mock_port, "auto", "low", "high", "ultra"))
    if machine_effort:
        with open(os.path.join(home, "tea_agent.yaml"), "w", encoding="utf-8") as f:
            f.write("settings:\n  reasoning_effort: %s\n" % machine_effort)

    ws = os.path.join(tmp, "ws_" + tag)
    run_dir = os.path.join(ws, ".tea_agent_run")
    os.makedirs(run_dir, exist_ok=True)
    if workspace_effort:
        with open(os.path.join(run_dir, "settings.yaml"), "w", encoding="utf-8") as f:
            f.write("settings:\n  reasoning_effort: %s\n" % workspace_effort)

    port = free_port()
    proc = subprocess.Popen([
        binary, "--config", os.path.join(home, "provider.yaml"),
        "--tea-home", home, "--host", "127.0.0.1", "--port", str(port),
        "--no-console", "--log-file", os.path.join(tmp, "log_%s.txt" % tag),
        "--workspace", ws,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not wait_health(port):
        proc.terminate()
        return None, None, None
    return proc, port, ws


def stop(proc):
    if not proc:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()


def ask_llm(port, body):
    """问一次 /api/llm/chat，回读线上真正发过去的字段。"""
    del SEEN[:]
    status, resp = call(port, "POST", "/api/llm/chat", body)
    sent = SEEN[0] if SEEN else {}
    knobs = (resp or {}).get("knobs") or {}
    return {"status": status,
            "wire": sent.get("reasoning_effort", "<absent>"),
            "reported": knobs.get("reasoning_effort"),
            "sent_flag": knobs.get("reasoning_effort_sent")}


def ask_agent(port, ws, marker):
    """走一次真正的 agent 轮次（子 agent 走的就是这条路）。"""
    del SEEN[:]
    _, listing = call(port, "GET", "/api/workspaces")
    wid = listing["workspaces"][0]["id"]
    _, sess = call(port, "POST", "/api/workspaces/%s/sessions" % wid, {"title": "t"})
    call(port, "POST", "/api/chat",
         {"workspace_id": wid, "session_id": sess["id"], "message": marker})
    deadline = time.time() + 30.0
    while time.time() < deadline:
        for body in SEEN:
            if marker in json.dumps(body, ensure_ascii=False):
                return body.get("reasoning_effort", "<absent>")
        time.sleep(0.1)
    return "<no request seen>"


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    mock = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_port = mock.server_address[1]

    tmp = tempfile.mkdtemp(prefix="tea_effort_")
    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name
              + (("  [" + str(detail) + "]") if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        # ---- 1) 全局没设：模型级 auto 就不上线 -------------------------
        proc, port, ws = start_server(binary, tmp, mock_port, "a", None, None)
        r = ask_llm(port, {"model": "auto_model", "prompt": "hi"})
        check("model-level auto with no global setting keeps the field out",
              r["wire"] == "<absent>", r)
        check("...and is reported as auto", r["reported"] == "auto", r)
        check("...and the sent flag says no", r["sent_flag"] is False, r)

        # 模型级配了 low 而全局没设 → low 上线（模型级自己说了算）
        r = ask_llm(port, {"model": "low_model", "prompt": "hi"})
        check("the model's own level is used",
              r["wire"] == "low", r)

        # 模型没声明 supports_reasoning → 配的值也不发
        r = ask_llm(port, {"model": "noreason_model", "prompt": "hi"})
        check("a model without supports_reasoning is not asked to think",
              r["wire"] == "<absent>", r)

        # 网关自己的档位（DeepSeek 的 ultra）原样上线——它不在 OpenAI 那套里，
        # 但网关认，所以不能当「拼错了」丢掉（2026-12-08 实测）。
        r = ask_llm(port, {"model": "ultra_model", "prompt": "hi"})
        check("a gateway-specific level goes on the wire unchanged",
              r["wire"] == "ultra", r)

        # 设置页的候选值里有 ultra（前端照这份列表画下拉）
        _, prov = call(port, "GET", "/api/providers")
        offered = (prov or {}).get("reasoning_efforts") or []
        check("the settings page is offered ultra",
              "ultra" in offered, offered)
        stop(proc)

        # ---- 2) 全局设了 high：模型级 auto 跟到 high ------------------
        proc, port, ws = start_server(binary, tmp, mock_port, "b", "high", None)
        r = ask_llm(port, {"model": "auto_model", "prompt": "hi"})
        check("model-level auto follows the global setting",
              r["wire"] == "high", r)
        check("...and is reported as high", r["reported"] == "high", r)

        # effort 是唯一的模型级优先旋钮：全局 high，模型 low → low 上线
        r = ask_llm(port, {"model": "low_model", "prompt": "hi"})
        check("the model's own level wins over the global setting",
              r["wire"] == "low", r)

        # 请求级 auto 压过全局级 high → 不上线
        r = ask_llm(port, {"model": "auto_model", "prompt": "hi",
                           "reasoning_effort": "auto"})
        check("request-level auto overrides the global setting",
              r["wire"] == "<absent>", r)
        check("...and is reported as auto", r["reported"] == "auto", r)

        # 请求级 null 也是「不发这个字段」
        r = ask_llm(port, {"model": "auto_model", "prompt": "hi",
                           "reasoning_effort": None})
        check("request-level null keeps the field out",
              r["wire"] == "<absent>", r)
        stop(proc)

        # ---- 3) 请求级压过模型级 --------------------------------------
        proc, port, ws = start_server(binary, tmp, mock_port, "c", None, None)
        r = ask_llm(port, {"model": "low_model", "prompt": "hi",
                           "reasoning_effort": "off"})
        check("request-level wins over the model's own level",
              r["wire"] == "off", r)
        # 请求级不管 supports_reasoning：调用方知道自己的网关
        r = ask_llm(port, {"model": "noreason_model", "prompt": "hi",
                           "reasoning_effort": "off"})
        check("request-level is sent even without supports_reasoning",
              r["wire"] == "off", r)
        stop(proc)

        # ---- 4) 工作区级设置也参与这条链（agent 轮次那条路）----------
        proc, port, ws = start_server(binary, tmp, mock_port, "d", None, "high")
        wire = ask_agent(port, ws, "effort-probe-marker")
        check("workspace-level auto falls back to the workspace setting",
              wire == "high", wire)
        stop(proc)
    except Exception as e:  # noqa: BLE001 - a harness error is a failure too
        print("harness error:", e)
        failures.append("harness")
    finally:
        mock.shutdown()

    print("\n%d checks, %d failed" % (len(checks), len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
