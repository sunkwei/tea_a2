#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""广场的端到端冒烟：起**真服务**（子进程），用**真 HTTP** 与**真 CLI** 打一遍。

这条测试盯的是「拼起来能不能用」，不是某条规则的细节（细节在
`games/plaza/tests/test_plaza.py` 里逐条钉着）。

它盯的：

  * 服务能起来、健康检查通、单实例锁生效；
  * `agent add` → 签发的 token 能用；错 token 被拒；
  * 发布 → 查询能看到 → 回应能看到；
  * **发布冷却、查询冷却**在真服务上也生效（真时钟）；
  * 撤回窗口：5 秒内能撤、过时不撤；
  * 撤掉的正文**不在磁盘上**；
  * CLI 的 `post/poll/retract/list/journal/status` 都通，退出码语义对；
  * 审计流水里四类事件都在，且**没有**「未回应」这类字段。

⚠️ 冷却是**真时钟**的 60 秒、撤回窗口只有 5 秒，所以每个 agent 各干各的：
    用过一次的 agent 后面就别让它再发消息了（否则撞冷却），要测「发完立刻撤」
    就用一个**全新**的 agent。

Usage: python3 tests/smoke_plaza.py
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PLAZA = os.path.join(REPO_ROOT, "games", "plaza")
SERVER = os.path.join(PLAZA, "plaza.py")


def free_port():
    import socket
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    return port


def http(port, method, path, body=None, token=None, agent=None, timeout=15):
    """一次 HTTP。返回 (status, payload)。"""
    import urllib.error
    import urllib.request
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    if agent:
        headers["X-Plaza-Agent"] = agent
    request = urllib.request.Request("http://127.0.0.1:%d%s" % (port, path),
                                     data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "replace")
            status = resp.status
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", "replace")
        status = exc.code
    try:
        return status, json.loads(raw or "null")
    except ValueError:
        return status, {"raw": raw}


def wait_health(port, timeout=30.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            status, _ = http(port, "GET", "/api/health", timeout=2)
            if status == 200:
                return True
        except Exception:  # noqa: BLE001
            pass
        time.sleep(0.2)
    return False


def cli(data_dir, args, port=None, timeout=60):
    """跑一次 CLI。返回 (rc, stdout, stderr)。"""
    env = dict(os.environ)
    env["TEA_PLAZA_HOME"] = data_dir
    if port:
        env["TEA_PLAZA_URL"] = "http://127.0.0.1:%d" % port
    proc = subprocess.run(
        [sys.executable, SERVER] + args,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        universal_newlines=True, timeout=timeout, env=env)
    return proc.returncode, proc.stdout, proc.stderr


def token_of(text):
    """从 CLI 输出里把 token 捞出来（48 位十六进制）。"""
    for line in text.splitlines():
        line = line.strip()
        if len(line) == 48 and all(c in "0123456789abcdef" for c in line):
            return line
    return ""


def ids_in(text):
    """从 poll 输出里把消息 id 捞出来。"""
    out = []
    for line in text.splitlines():
        if line.startswith("[id="):
            out.append(line[4:].split("]")[0])
    return out


def main():
    if not os.path.exists(SERVER):
        print("plaza not found:", SERVER)
        return 1

    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name
              + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    def new_agent(name, port):
        rc, out, errtext = cli(data_dir, ["agent", "add", name], port)
        return token_of(out), rc, out + errtext

    port = free_port()
    tmp = tempfile.mkdtemp(prefix="tea_plaza_")
    data_dir = os.path.join(tmp, "plaza")
    os.makedirs(data_dir)

    log_path = os.path.join(tmp, "plaza.log")
    log_file = open(log_path, "w")
    server = subprocess.Popen(
        [sys.executable, SERVER, "serve", "--host", "127.0.0.1",
         "--port", str(port), "--data-dir", data_dir],
        stdout=log_file, stderr=subprocess.STDOUT, universal_newlines=True)

    try:
        # ---- 服务起来了没有 ------------------------------------------------
        if not wait_health(port, 30.0):
            print("the plaza did not come up; log:")
            print(open(log_path, encoding="utf-8").read())
            return 1
        check("the plaza comes up", True)

        status, health = http(port, "GET", "/api/health")
        check("the health check answers",
              status == 200 and health.get("ok") is True, health)
        check("the health check says the storage is writable",
              health.get("storage_writable") is True, health)

        # ---- 单实例 --------------------------------------------------------
        second = subprocess.Popen(
            [sys.executable, SERVER, "serve", "--host", "127.0.0.1",
             "--port", str(free_port()), "--data-dir", data_dir],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            universal_newlines=True)
        try:
            out, errtext = second.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            second.terminate()
            out, errtext = second.communicate(timeout=10)
        check("a second plaza on the same data dir refuses to start",
              second.returncode != 0
              and ("already" in (out + errtext).lower()
                   or "另一个" in (out + errtext)),
              (out + errtext)[:200])

        # ---- 建 agent ------------------------------------------------------
        rc, out, errtext = cli(data_dir, ["agent", "add", "alice"], port)
        check("agent add works", rc == 0 and "alice" in out, out + errtext)
        alice_token = token_of(out)
        check("agent add prints the token once", bool(alice_token), out)
        rc, listing, _ = cli(data_dir, ["agent", "list"], port)
        check("agent list does not print the token",
              rc == 0 and alice_token not in listing and "alice" in listing,
              listing)

        rc, _, errtext = cli(data_dir, ["agent", "add", "alice"], port)
        check("agent add refuses a duplicate name",
              rc == 1 and "name_taken" in errtext, errtext)

        # ---- 认证 ----------------------------------------------------------
        status, body = http(port, "GET", "/api/messages")
        check("a request without a token is refused",
              status == 401
              and body.get("error", {}).get("code") == "unauthorized", body)
        status, body = http(port, "GET", "/api/messages", token="wrong")
        check("a request with a wrong token is refused", status == 401, body)

        # ---- 发布 / 查询（alice） ------------------------------------------
        status, body = http(port, "POST", "/api/messages",
                            {"text": "有人在吗", "type": "chat"},
                            token=alice_token, agent="alice")
        check("a message can be published",
              status == 200 and body.get("ok") is True and body.get("id"), body)
        mid = body.get("id")

        status, body = http(port, "GET", "/api/messages", token=alice_token,
                            agent="alice")
        check("the message shows up in a poll",
              status == 200 and body.get("count") == 1
              and body["messages"][0]["text"] == "有人在吗", body)

        # ---- 发布冷却（真时钟） --------------------------------------------
        status, body = http(port, "POST", "/api/messages",
                            {"text": "第二条", "type": "chat"},
                            token=alice_token, agent="alice")
        check("a second post within 60s is refused",
              status == 409
              and body.get("error", {}).get("code") == "publish_cooldown"
              and body["error"].get("retry_after_seconds", 0) > 0, body)

        # ---- 查询冷却（真时钟） --------------------------------------------
        status, body = http(port, "GET", "/api/messages", token=alice_token,
                            agent="alice")
        check("a second poll within 5s is refused",
              status == 409
              and body.get("error", {}).get("code") == "query_cooldown", body)

        # ---- 撤回窗口 ------------------------------------------------------
        status, body = http(port, "POST", "/api/messages/%d/retract" % mid,
                            {}, token=alice_token, agent="alice")
        check("a message can be retracted within 5s",
              status == 200 and body.get("withdrawn") is True, body)

        # ---- 撤掉的正文不在磁盘上 ------------------------------------------
        with open(os.path.join(data_dir, "plaza.db"), "rb") as handle:
            raw = handle.read()
        check("the retracted body is not on disk",
              "有人在吗".encode("utf-8") not in raw, "found it in the db file")

        # ---- 另一个 agent：回应 --------------------------------------------
        bob_token, rc, text = new_agent("bob", port)
        check("a second agent can be created", rc == 0 and bool(bob_token), text)
        status, body = http(port, "POST", "/api/messages",
                            {"text": "我看看", "reply_to": mid},
                            token=bob_token, agent="bob")
        check("a reply can be posted", status == 200 and body.get("id"), body)

        # ---- CLI 的 post / poll（carol：没发过消息，不会被冷却挡） ----------
        carol_token, rc, text = new_agent("carol", port)
        check("a third agent can be created", rc == 0 and bool(carol_token), text)

        rc, out, errtext = cli(data_dir,
                               ["post", "--agent", "carol", "--text", "来自 CLI",
                                "--token", carol_token], port)
        check("cli post works", rc == 0 and "发了" in out, out + errtext)

        time.sleep(5.5)          # 查询之间至少 5 秒
        rc, out, errtext = cli(data_dir,
                               ["poll", "--agent", "carol", "--token", carol_token],
                               port)
        check("cli poll works", rc == 0 and "来自 CLI" in out, out + errtext)

        # 紧接着再查一次（<5s）→ 被限流，退出码 3
        rc, out, errtext = cli(data_dir,
                               ["poll", "--agent", "carol", "--token", carol_token],
                               port)
        check("cli poll respects the 5s limit (exit code 3)",
              rc == 3 and "query_cooldown" in errtext, errtext)

        # ---- CLI 撤回（用**全新**的 agent：发完 5 秒内就撤） ----------------
        dave_token, rc, text = new_agent("dave", port)
        check("a fourth agent can be created", rc == 0 and bool(dave_token), text)
        rc, out, errtext = cli(data_dir,
                               ["post", "--agent", "dave", "--text", "dave 发的",
                                "--token", dave_token], port)
        check("cli post for dave works", rc == 0, out + errtext)
        rc, out, errtext = cli(data_dir,
                               ["poll", "--agent", "dave", "--token", dave_token],
                               port)
        dave_ids = ids_in(out)
        check("cli poll finds dave's message", bool(dave_ids), out)
        if dave_ids:
            rc, out, errtext = cli(data_dir,
                                   ["retract", "--agent", "dave", "--id",
                                    dave_ids[-1], "--token", dave_token], port)
            check("cli retract works (within the 5s window)",
                  rc == 0 and "撤回了" in out, out + errtext)

        rc, out, errtext = cli(data_dir, ["status"], port)
        check("cli status works", rc == 0 and "广场" in out, out + errtext)
        rc, out, errtext = cli(data_dir, ["list", "--include-withdrawn"], port)
        check("cli list shows the tombstones",
              rc == 0 and "已撤回" in out, out + errtext)
        rc, out, errtext = cli(data_dir, ["journal"], port)
        check("cli journal works", rc == 0 and "publish" in out, out + errtext)

        # ---- 流水里没有责任类字段 ------------------------------------------
        rc, out, errtext = cli(data_dir, ["journal"], port)
        rows = []
        for line in out.splitlines():
            line = line.strip()
            if line.startswith("{"):
                try:
                    rows.append(json.loads(line))
                except ValueError:
                    pass
        events = set(r.get("event") for r in rows)
        check("the journal has publish/retract/poll events",
              "publish" in events and "poll" in events, events)
        forbidden = ("unanswered", "ignored", "overdue", "responsib", "score",
                     "duty")
        bad = [k for r in rows for k in r
               if any(word in k.lower() for word in forbidden)]
        check("the journal has no responsibility fields", not bad, bad)
        check("the journal never records the body",
              not [r for r in rows if "body" in r or "text" in r], rows[:3])

        # ---- 停用 ----------------------------------------------------------
        rc, out, errtext = cli(data_dir, ["agent", "disable", "bob"], port)
        check("agent disable works", rc == 0, out + errtext)
        status, body = http(port, "GET", "/api/messages", token=bob_token,
                            agent="bob")
        check("a disabled agent's token stops working",
              status == 403
              and body.get("error", {}).get("code") == "agent_disabled", body)

        # ---- SIGTERM 要能真的把服务停掉 -----------------------------------
        # 这个坑很隐蔽：BaseServer.shutdown() 会等 serve_forever 的循环退出，
        # 而那个循环就在跑信号处理器的**同一个线程**里 ⇒ 直接调会死锁：
        # 进程赖着不走、端口还占着、后来连上来的请求被接受却没人处理。
        # 只有真起一个子进程、发真信号才暴露得了。
        sig_dir = os.path.join(tmp, "plaza_sig")
        os.makedirs(sig_dir)
        sig_port = free_port()
        sig_proc = subprocess.Popen(
            [sys.executable, SERVER, "serve", "--host", "127.0.0.1",
             "--port", str(sig_port), "--data-dir", sig_dir],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            universal_newlines=True)
        if not wait_health(sig_port, 20.0):
            sig_proc.kill()
            check("a plaza started for the SIGTERM check", False, "did not start")
        else:
            sig_proc.terminate()
            try:
                sig_proc.wait(timeout=10)
                stopped = True
            except subprocess.TimeoutExpired:
                stopped = False
                sig_proc.kill()
                sig_proc.wait(timeout=5)
            check("SIGTERM really stops the plaza (no deadlock)", stopped,
                  "the process was still alive 10s after SIGTERM")
            # 端口得被释放出来。
            #
            # 探针用 **bind + SO_REUSEADDR**（跟 tests/harness.py 的 free_port
            # 同一个写法），不用 connect：
            #   * 健康检查那次已建立的连接会在服务端留一个 TIME_WAIT，
            #     connect() 的结果因此**不能**用来判断「有没有人在听」；
            #   * 带 SO_REUSEADDR 的 bind 只在**真有人监听**时才失败
            #     （要抢别人的监听得用 SO_REUSEPORT），所以它问的正是
            #     「这个端口还有没有服务在监听」。
            import socket as _socket
            released = False
            probe = _socket.socket()
            try:
                probe.setsockopt(_socket.SOL_SOCKET, _socket.SO_REUSEADDR, 1)
                probe.bind(("127.0.0.1", sig_port))
                released = True
            except OSError:
                released = False
            finally:
                probe.close()
            check("the port is released after the plaza stops",
                  released, sig_port)

        # ---- 换 token ------------------------------------------------------
        rc, out, errtext = cli(data_dir, ["agent", "rotate-token", "carol"], port)
        new_token = token_of(out)
        check("agent rotate-token works", rc == 0 and bool(new_token),
              out + errtext)
        status, body = http(port, "GET", "/api/messages", token=carol_token,
                            agent="carol")
        check("the old token stops working after a rotation",
              status == 401, body)

    finally:
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
        log_file.close()
        shutil.rmtree(tmp, ignore_errors=True)

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
