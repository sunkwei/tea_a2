#!/usr/bin/env python3
"""Smoke test for the first-run quick setup (pick a provider, paste its API
key, the server checks the key and builds provider.yaml from what the
provider answers).

A fresh install has no provider.yaml, and typing a full YAML file on a phone or
a headless board is painful. `GET /api/config/quickstart` lists the
well-known providers; `POST /api/config/quickstart` takes `provider` +
`api_key`, asks the provider's `GET {api_url}/models` with that key (one
request: it checks the key and reads the model list), and only when the key is
accepted writes provider.yaml from the discovered models and applies it with
the same validate-then-swap path as an upload.

What this pins:

  * without a config, /api/health says config_loaded=false and setup is needed;
  * the provider list names the well-known ones (DeepSeek, MiniMax, Xiaomi
    MiMo, Aliyun Bailian, Tencent Hunyuan, opencode Go, opencode Zen, Ollama
    Cloud, ...) with a default endpoint and a key hint; Xiaomi MiMo leaves the
    endpoint to the key shape; opencode is two entries because Go (subscription,
    open-weight models only) and Zen (pay-as-you-go, free models too) are two
    different endpoints with different model lists;
  * the key really is checked against the provider: a key the provider rejects
    (HTTP 401) is a 400 `invalid_key`, a provider that fails or lists no model
    is a 502 `models_failed`, and in both cases NOTHING is written (no
    provider.yaml, still unconfigured);
  * the key is sent as `Authorization: Bearer <key>` to `{api_url}/models`;
  * an accepted key writes provider.yaml with the models the provider listed
    (context window / output limit / capabilities the provider reported),
    the provider's preferred model moved to the front (it is the default: the
    file has no default_model: and no roles:), and applies it without a
    restart;
  * the API key is never echoed back in any response;
  * the file is owner-only on POSIX (it holds a secret);
  * a key containing quotes/backslashes survives the YAML round trip (it is a
    single-quoted scalar, so it cannot inject mapping keys);
  * bad input is refused BEFORE any request is made and nothing is written:
    missing/blank key, control character in the key, unknown provider;
  * a second call replaces the config (this is not a one-shot);
  * MiniMax: the same path, preferred model MiniMax-M3.1-Flash, the generated
    config does **not** query the quota (supports_usage stays off - one key on
    a fleet asking for the remaining quota is the pattern that gets an account
    flagged), the commented-out lines say how to open it, and the console link
    is there; an explicit api_url still wins;
  * Xiaomi MiMo: preferred mimo-v2.6-flash, reasoning_content: keep, and the
    console link the key shape points at (tp-... -> plan-manage, sk-... ->
    usage);
  * an uploaded provider.yaml is left alone (its quota query stays on);
  * the default is still the first model of the first provider (reordering
    decides; default_model: does not).
"""

import http.client
import json
import os
import stat
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler
from harness import free_port, wait_health

try:
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""

        daemon_threads = True

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

seen = {"auth": [], "paths": []}
lock = threading.Lock()

# What the mock provider lists: a plain model, the DeepSeek preferred one, a
# vision one that reports its modalities, and the MiniMax / MiMo names (whose
# numbers come from tea_a2's own table when the provider lists none).
QUICK_MODELS = [
    {"id": "mock-base", "object": "model", "context_length": 32000,
     "max_completion_tokens": 4096, "supported_parameters": ["tools"]},
    {"id": "deepseek-flash", "object": "model", "context_length": 128000,
     "max_completion_tokens": 8192, "supported_parameters": ["tools", "reasoning"]},
    {"id": "mock-vision", "object": "model", "context_length": 64000,
     "modalities": ["text", "image"]},
    {"id": "MiniMax-M3.1-Flash", "object": "model"},
    {"id": "MiniMax-M3.1-Pro", "object": "model"},
    {"id": "mimo-v2.6-flash", "object": "model"},
    {"id": "mimo-v2.6-pro", "object": "model"},
]


def call(port, method, path, body=None, timeout=60):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {"Content-Type": "application/json"} if body is not None else {}
    conn.request(method, path, body=json.dumps(body) if body is not None else None,
                 headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    try:
        return resp.status, json.loads(raw or b"null"), raw.decode("utf-8", "replace")
    except ValueError:
        return resp.status, {"raw": raw.decode("utf-8", "replace")}, raw.decode("utf-8", "replace")


class Mock(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _send(self, code, payload):
        body = json.dumps(payload).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):  # noqa: N802
        with lock:
            seen["auth"].append(self.headers.get("Authorization", ""))
            seen["paths"].append(self.path)
        if self.path.startswith("/boom/"):
            self._send(500, {"error": "nope"})
            return
        if self.path.startswith("/empty/"):
            self._send(200, {"object": "list", "data": []})
            return
        token = self.headers.get("Authorization", "")
        if token.startswith("Bearer ") and "good" in token:
            self._send(200, {"object": "list", "data": QUICK_MODELS})
            return
        self._send(401, {"error": {"message": "invalid api key"}})


def main():
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    mock = ThreadingHTTPServer(("127.0.0.1", 0), Mock)
    mock.daemon_threads = True
    threading.Thread(target=mock.serve_forever, daemon=True).start()
    mock_base = "http://127.0.0.1:%d" % mock.server_address[1]
    mock_url = mock_base + "/v1"

    tmp = tempfile.mkdtemp(prefix="tea_quickstart_")
    port = free_port()
    home = os.path.join(tmp, "home")
    os.makedirs(home)
    config_path = os.path.join(home, "provider.yaml")

    proc = subprocess.Popen([
        binary, "--tea-home", home, "--host", "127.0.0.1", "--port", str(port),
        "--no-console", "--log-file", os.path.join(home, "logs", "tea_agent.log"),
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    try:
        if not wait_health(port):
            print("server did not become healthy")
            return 1

        # ---- the list of well-known providers ------------------------------
        status, cat, cat_text = call(port, "GET", "/api/config/quickstart")
        entries = (cat or {}).get("providers") or []
        by_id = {e.get("id"): e for e in entries}
        check("the provider list is served", status == 200 and len(entries) >= 7,
              (status, len(entries)))
        for want in ("deepseek", "minimax", "mimo", "aliyun", "tencent", "opencode",
                     "opencode-zen", "baidu", "ollama"):
            check("the list offers %s" % want, want in by_id, list(by_id))
        check("every entry has a name, a key hint and a hint",
              all(e.get("name") and e.get("key_hint") and e.get("hint") for e in entries),
              entries[:2])
        check("deepseek points at api.deepseek.com",
              (by_id.get("deepseek") or {}).get("api_url") == "https://api.deepseek.com",
              by_id.get("deepseek"))
        check("minimax points at api.minimax.cn",
              (by_id.get("minimax") or {}).get("api_url") == "https://api.minimax.cn/v1",
              by_id.get("minimax"))
        check("mimo leaves the endpoint to the key shape",
              (by_id.get("mimo") or {}).get("api_url") == ""
              and "tp-" in ((by_id.get("mimo") or {}).get("key_hint") or ""),
              by_id.get("mimo"))
        check("aliyun points at dashscope",
              (by_id.get("aliyun") or {}).get("api_url")
              == "https://dashscope.aliyuncs.com/compatible-mode/v1", by_id.get("aliyun"))
        check("tencent points at hunyuan",
              (by_id.get("tencent") or {}).get("api_url")
              == "https://api.hunyuan.cloud.tencent.com/v1", by_id.get("tencent"))
        check("opencode (Go) points at the Go endpoint",
              (by_id.get("opencode") or {}).get("api_url")
              == "https://opencode.ai/inference/go/openai/v1", by_id.get("opencode"))
        check("opencode-zen points at the Console/Zen endpoint",
              (by_id.get("opencode-zen") or {}).get("api_url")
              == "https://opencode.ai/inference/v1", by_id.get("opencode-zen"))
        check("the two opencode entries are named apart",
              "Go" in ((by_id.get("opencode") or {}).get("name") or "")
              and "Zen" in ((by_id.get("opencode-zen") or {}).get("name") or ""),
              [by_id.get("opencode"), by_id.get("opencode-zen")])
        check("baidu points at qianfan",
              (by_id.get("baidu") or {}).get("api_url") == "https://qianfan.baidubce.com/v2",
              by_id.get("baidu"))
        check("ollama cloud points at ollama.com",
              (by_id.get("ollama") or {}).get("api_url") == "https://ollama.com/v1",
              by_id.get("ollama"))
        check("the list carries no secret", "api_key" not in cat_text, cat_text[:200])

        # ---- the starting point -------------------------------------------
        _, health, _ = call(port, "GET", "/api/health")
        check("a fresh install has no config", health.get("config_loaded") is False, health)
        check("the tea home is reported for the setup gate",
              health.get("tea_home") == home, health.get("tea_home"))
        _, cfg, _ = call(port, "GET", "/api/config/status")
        check("setup is needed", cfg.get("needs_setup") is True, cfg)
        check("nothing was written yet", not os.path.exists(config_path), config_path)

        # ---- bad input changes nothing, before any request ------------------
        status, err, _ = call(port, "POST", "/api/config/quickstart", {})
        check("a missing key is refused",
              status == 400 and (err.get("error") or {}).get("code") == "missing_key",
              (status, err))
        status, err, _ = call(port, "POST", "/api/config/quickstart", {"api_key": "   "})
        check("a blank key is refused",
              status == 400 and (err.get("error") or {}).get("code") == "missing_key",
              (status, err))
        status, err, _ = call(port, "POST", "/api/config/quickstart",
                              {"provider": "nope", "api_key": "sk-good-x"})
        check("an unknown provider is refused",
              status == 400
              and (err.get("error") or {}).get("code") == "unsupported_provider", (status, err))
        msg = (err.get("error") or {}).get("message") or ""
        check("the refusal names the providers that are supported",
              all(p in msg for p in ("deepseek", "minimax", "mimo", "aliyun", "tencent",
                                     "opencode", "ollama")), err)
        status, err, _ = call(port, "POST", "/api/config/quickstart",
                              {"provider": "deepseek", "api_key": "sk-good\ndef",
                               "api_url": mock_url})
        check("a key with a control character is refused",
              status == 400 and (err.get("error") or {}).get("code") == "bad_key",
              (status, err))
        check("none of the refusals wrote a file", not os.path.exists(config_path), config_path)
        check("none of the refusals reached the provider", len(seen["paths"]) == 0,
              seen["paths"])

        # ---- a key the provider rejects ------------------------------------
        status, err, err_text = call(port, "POST", "/api/config/quickstart",
                                     {"provider": "deepseek", "api_key": "sk-bad-key",
                                      "api_url": mock_url})
        check("a rejected key is refused with invalid_key",
              status == 400 and (err.get("error") or {}).get("code") == "invalid_key",
              (status, err))
        check("the error says the provider rejected the key",
              "rejected" in ((err.get("error") or {}).get("message") or ""), err)
        check("the rejected key is not echoed back", "sk-bad-key" not in err_text,
              err_text[:200])
        check("a rejected key writes nothing", not os.path.exists(config_path), config_path)
        check("the key was really sent to the provider",
              seen["auth"] and seen["auth"][-1] == "Bearer sk-bad-key", seen["auth"][-1:])
        check("the model list was asked for at {api_url}/models",
              seen["paths"] and seen["paths"][-1] == "/v1/models", seen["paths"][-1:])
        _, health, _ = call(port, "GET", "/api/health")
        check("a rejected key leaves the agent unconfigured",
              health.get("config_loaded") is False, health)

        # ---- a provider that fails / lists nothing ---------------------------
        status, err, _ = call(port, "POST", "/api/config/quickstart",
                              {"provider": "deepseek", "api_key": "sk-good-key",
                               "api_url": mock_base + "/boom"})
        check("a broken model list is a 502 models_failed",
              status == 502 and (err.get("error") or {}).get("code") == "models_failed",
              (status, err))
        status, err, _ = call(port, "POST", "/api/config/quickstart",
                              {"provider": "deepseek", "api_key": "sk-good-key",
                               "api_url": mock_base + "/empty"})
        check("an empty model list is a 502 models_failed",
              status == 502 and (err.get("error") or {}).get("code") == "models_failed",
              (status, err))
        status, err, _ = call(port, "POST", "/api/config/quickstart",
                              {"provider": "deepseek", "api_key": "sk-good-key",
                               "api_url": "http://127.0.0.1:9/v1"})
        check("a provider that cannot be reached is a 502 models_failed",
              status == 502 and (err.get("error") or {}).get("code") == "models_failed",
              (status, err))
        check("a failed model list writes nothing", not os.path.exists(config_path),
              config_path)

        # ---- the one-key path ---------------------------------------------
        key = "sk-good-quickstart-1234567890"
        status, done, body_text = call(port, "POST", "/api/config/quickstart",
                                       {"provider": "deepseek", "api_key": key,
                                        "api_url": mock_url})
        check("quickstart succeeds", status == 200 and done.get("ok") is True, (status, done))
        check("it reports the generated provider", done.get("provider") == "deepseek", done)
        check("the preferred model is the default", done.get("model") == "deepseek-flash", done)
        check("the models are the ones the provider listed, preferred first",
              done.get("models") == ["deepseek-flash", "mock-base", "mock-vision",
                                     "MiniMax-M3.1-Flash", "MiniMax-M3.1-Pro",
                                     "mimo-v2.6-flash", "mimo-v2.6-pro"],
              done.get("models"))
        check("provider.yaml exists", os.path.isfile(config_path), config_path)
        text = open(config_path, encoding="utf-8").read()
        check("the key is in the file", key in text, text[:200])
        check("the file points at the endpoint that was asked",
              mock_url in text, text[:300])
        check("the provider is the one that was picked",
              "deepseek:" in text, text[:300])
        # The first model in the list is the default; there is no default_model:
        # key to disagree with it.
        check("the preferred model is the first model in the file",
              text.index("models:") < text.index("deepseek-flash:"), text[-600:])
        check("the discovered context window is in the file",
              "max_context_tokens: 128000" in text, text[-600:])
        check("the discovered output limit is in the file",
              "max_output_tokens: 8192" in text, text[-600:])
        check("the discovered reasoning capability is in the file",
              "supports_reasoning: true" in text, text[-600:])
        check("the discovered vision capability is in the file",
              "supports_vision: true" in text, text[-600:])
        # Line-anchored: the trailing comment may mention the key by name.
        check("the file needs no default_model: key",
              not any(line.strip().startswith("default_model:") for line in text.splitlines()),
              text)
        check("the generated file uses neither roles: nor default:",
              "roles:" not in text and "\ndefault:" not in text, text[-200:])
        check("the secret is not echoed back by the API", key not in body_text,
              body_text[:200])
        check("the provider got the key as a bearer token",
              seen["auth"] and seen["auth"][-1] == "Bearer " + key, seen["auth"][-1:])
        if os.name == "posix":
            mode = stat.S_IMODE(os.stat(config_path).st_mode)
            check("the file is owner-only", mode == 0o600, oct(mode))

        # ---- applied immediately ------------------------------------------
        _, health, _ = call(port, "GET", "/api/health")
        check("the config is live without a restart",
              health.get("config_loaded") is True and health.get("provider") == "deepseek"
              and health.get("model") == "deepseek-flash", health)
        _, cfg, _ = call(port, "GET", "/api/config/status")
        check("setup mode is over", cfg.get("loaded") is True, cfg)
        _, prov, _ = call(port, "GET", "/api/providers")
        names = [p.get("name") for p in prov.get("providers") or []]
        check("the provider list has exactly deepseek", names == ["deepseek"], names)
        models = (prov.get("providers") or [{}])[0].get("models") or []
        check("the model catalogue is exposed",
              set(models) == {"deepseek-flash", "mock-base", "mock-vision",
                              "MiniMax-M3.1-Flash", "MiniMax-M3.1-Pro",
                              "mimo-v2.6-flash", "mimo-v2.6-pro"}, models)
        info = (prov.get("providers") or [{}])[0].get("model_info") or {}
        check("the model carries the discovered context window",
              (info.get("deepseek-flash") or {}).get("max_context_tokens") == 128000, info)
        check("the API key is never returned by /api/providers", key not in json.dumps(prov),
              "leaked")

        # ---- an awkward key survives the YAML round trip -------------------
        tricky = "sk-good-a'b\\c\"d"
        status, done, _ = call(port, "POST", "/api/config/quickstart",
                               {"provider": "deepseek", "api_key": tricky,
                                "api_url": mock_url})
        check("a key with quotes/backslashes is accepted", status == 200 and done.get("ok"), done)
        text = open(config_path, encoding="utf-8").read()
        check("the key is emitted as a single-quoted scalar",
              "api_key: 'sk-good-a''b\\c\"d'" in text, text)
        _, health, _ = call(port, "GET", "/api/health")
        check("the awkward key still parses into a working config",
              health.get("config_loaded") is True, health)
        check("the file is still owner-only",
              os.name != "posix" or stat.S_IMODE(os.stat(config_path).st_mode) == 0o600,
              oct(stat.S_IMODE(os.stat(config_path).st_mode)))

        # ---- it replaces, it is not one-shot ------------------------------
        status, done, _ = call(port, "POST", "/api/config/quickstart",
                               {"provider": "deepseek", "api_key": "sk-good-second",
                                "api_url": mock_url})
        check("a second call replaces the config", status == 200, (status, done))
        text = open(config_path, encoding="utf-8").read()
        check("the new key is in the file", "sk-good-second" in text, text[:300])
        check("the old key is gone", "sk-quickstart-1234567890" not in text, text[:300])
        _, health, _ = call(port, "GET", "/api/health")
        check("the replacement is live", health.get("config_loaded") is True, health)

        # ---- MiniMax: the same one-key path, M Plan flavour ---------------
        mm_key = "sk-cp-good-0123456789"
        status, done, body_text = call(port, "POST", "/api/config/quickstart",
                                       {"provider": "minimax", "api_key": mm_key,
                                        "api_url": mock_url})
        check("quickstart accepts minimax", status == 200 and done.get("ok") is True,
              (status, done))
        check("it reports the minimax provider", done.get("provider") == "minimax", done)
        check("the preferred model is the default",
              done.get("model") == "MiniMax-M3.1-Flash", done)
        text = open(config_path, encoding="utf-8").read()
        check("the key is in the file", mm_key in text, text[:200])
        # The generated file must not turn the quota query on: a fleet gets
        # this file on every device, and every device asking for the quota is
        # thousands of requests from one account. The commented-out lines in
        # the file are how an operator opens it on a single machine.
        active = "\n".join(l for l in text.splitlines() if not l.strip().startswith("#"))
        check("the generated config does not query the quota",
              ("supports_usage: true" not in active and "usage_type:" not in active
               and "minimax_token_plan" not in active), text[:600])
        check("the generated config says how to open it",
              "supports_usage: true" in text and "minimax_token_plan" in text, text[:600])
        _, prov2, _ = call(port, "GET", "/api/providers")
        mm2 = (prov2.get("providers") or [{}])[0]
        check("the provider reports no quota endpoint",
              mm2.get("supports_usage") is False, mm2.get("supports_usage"))
        check("the console link is still there (it sends no request)",
              mm2.get("usage_console_url"), mm2)
        check("the model carries the 1M window", "max_context_tokens: 1000000" in text, text)
        check("the minimax key is not echoed back", mm_key not in body_text, body_text[:200])
        _, prov, _ = call(port, "GET", "/api/providers")
        names = [p.get("name") for p in prov.get("providers") or []]
        check("the provider list has exactly minimax", names == ["minimax"], names)
        mm_provider = (prov.get("providers") or [{}])[0]
        check("the model catalogue is exposed",
              "MiniMax-M3.1-Flash" in (mm_provider.get("models") or []),
              mm_provider.get("models"))
        check("the minimax key is never returned by /api/providers",
              mm_key not in json.dumps(prov), "leaked")
        # an explicit endpoint still wins over the default one
        status, done, _ = call(port, "POST", "/api/config/quickstart",
                               {"provider": "minimax", "api_key": mm_key,
                                "api_url": mock_url + "/minimax"})
        text = open(config_path, encoding="utf-8").read()
        check("an explicit api_url wins over the default",
              status == 200 and (mock_url + "/minimax") in text, (status, text[:200]))

        # ---- Xiaomi MiMo: preferred model, reasoning, console link ---------
        tp_key = "tp-good-0123456789"
        status, done, body_text = call(port, "POST", "/api/config/quickstart",
                                       {"provider": "mimo", "api_key": tp_key,
                                        "api_url": mock_url})
        check("quickstart accepts mimo", status == 200 and done.get("ok") is True,
              (status, done))
        check("it reports the mimo provider", done.get("provider") == "mimo", done)
        check("the preferred model is the default",
              done.get("model") == "mimo-v2.6-flash", done)
        text = open(config_path, encoding="utf-8").read()
        check("the key is in the file", tp_key in text, text[:200])
        check("mimo-v2.6-flash is the first model in the file",
              text.index("models:") < text.index("mimo-v2.6-flash:"), text)
        # MiMo has no endpoint an API key can ask for the quota with, so the
        # generated file must not turn a quota query on - it only carries the
        # console link, which sends no request at all.
        active = "\n".join(l for l in text.splitlines() if not l.strip().startswith("#"))
        check("the generated config does not query the quota",
              ("supports_usage" not in active and "usage_type:" not in active
               and "usage_url:" not in active), text[:600])
        check("a Token Plan key gets the plan console link",
              "plan-manage" in text, text[:600])
        # The v2.6 models think by default and MiMo's docs ask for the
        # assistant's reasoning_content to be passed back on the next request
        # in thinking mode. The agent does that anyway; the file says it out
        # loud so the behaviour does not depend on the endpoint guess.
        check("the reasoning is echoed back to the provider",
              "reasoning_content: keep" in active, text[:600])
        check("the mimo key is not echoed back", tp_key not in body_text, body_text[:200])
        _, prov, _ = call(port, "GET", "/api/providers")
        names = [p.get("name") for p in prov.get("providers") or []]
        check("the provider list has exactly mimo", names == ["mimo"], names)
        mi_provider = (prov.get("providers") or [{}])[0]
        check("the provider reports no quota endpoint",
              mi_provider.get("supports_usage") is False, mi_provider.get("supports_usage"))
        check("the console link is offered (it sends no request)",
              mi_provider.get("usage_console_url"), mi_provider)
        check("the model catalogue is exposed",
              "mimo-v2.6-flash" in (mi_provider.get("models") or []),
              mi_provider.get("models"))
        check("the mimo key is never returned by /api/providers",
              tp_key not in json.dumps(prov), "leaked")

        # A pay-as-you-go key (sk-...) gets the pay-as-you-go console link.
        status, done, _ = call(port, "POST", "/api/config/quickstart",
                               {"provider": "mimo", "api_key": "sk-good-payg-0123456789",
                                "api_url": mock_url})
        text = open(config_path, encoding="utf-8").read()
        check("a pay-as-you-go key gets the usage console link",
              status == 200 and "/console/usage" in text, (status, text[:300]))

        # ---- an uploaded provider.yaml is left alone ------------------------
        # The restriction is on the *generated* file only: the operator wrote
        # this one, so it is applied as it is - including the quota query.
        uploaded = (
            "version: 1\n"
            "providers:\n"
            "  minimax:\n"
            "    api_url: http://127.0.0.1:9/v1\n"
            "    api_key: %s\n"
            "    supports_usage: true\n"
            "    usage_type: minimax_token_plan\n"
            "    models:\n"
            "      MiniMax-M3.1-Flash:\n"
            "        max_context_tokens: 1000000\n"
        ) % mm_key
        status, up, _ = call(port, "POST", "/api/config", {"yaml": uploaded})
        check("an uploaded provider.yaml is applied", status == 200 and up.get("ok") is True,
              (status, up))
        _, prov3, _ = call(port, "GET", "/api/providers")
        up_provider = (prov3.get("providers") or [{}])[0]
        check("an uploaded quota query stays on",
              up_provider.get("supports_usage") is True, up_provider.get("supports_usage"))

        # ---- the default is the first model of the first provider ----------
        # `default_model:` is deliberately NOT the switch: it used to disagree
        # with the visible order, which made "why is it using that model?"
        # unanswerable. Reordering the models list must move the default.
        os.makedirs(os.path.join(tmp, "order_ws"), exist_ok=True)
        order_cfg = os.path.join(tmp, "order.yaml")
        with open(order_cfg, "w", encoding="utf-8") as f:
            f.write('''version: 1
providers:
  first:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-a
    default_model: second-model
    models:
      first-model: {}
      second-model: {}
  later:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-b
    models:
      later-model: {}
''')
        order_port = free_port()
        order_proc = subprocess.Popen([
            binary, "--config", order_cfg, "--tea-home", os.path.join(tmp, "order_home"),
            "--host", "127.0.0.1", "--port", str(order_port), "--no-console",
            "--log-file", os.path.join(tmp, "order.log"),
            "--workspace", os.path.join(tmp, "order_ws"),
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            check("the ordering fixture comes up", wait_health(order_port), order_port)
            _, order_health, _ = call(order_port, "GET", "/api/health")
            check("the first provider wins over later ones",
                  order_health.get("provider") == "first", order_health.get("provider"))
            check("the first model wins over default_model",
                  order_health.get("model") == "first-model", order_health.get("model"))
        finally:
            try:
                order_proc.terminate()
                order_proc.wait(timeout=10)
            except Exception:
                order_proc.kill()
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()
        try:
            mock.shutdown()
        except Exception:
            pass

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
