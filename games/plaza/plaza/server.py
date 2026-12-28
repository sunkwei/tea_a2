# -*- coding: utf-8 -*-
"""广场的 HTTP 服务。

四个路由（设计见 games/plaza/DESIGN.md §5.1）：

    POST /api/messages                 发布 / 回应
    GET  /api/messages?since=&limit=   查询
    POST /api/messages/{id}/retract    撤回
    GET  /api/health                   健康检查

外加 `GET /` 给路由索引，方便人肉探。

身份**只**由 token 决定：请求里自称的名字只做一致性校验。
作者字段永远是鉴权通过的那个 agent（AC-06.5）。

只用标准库，Python 3.6 兼容。
"""

import json
import os
import signal
import sys
import threading
import time
import urllib.parse

from http.server import BaseHTTPRequestHandler

try:
    # Python 3.7+
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """3.6 的 http.server 没有 ThreadingHTTPServer。"""
        daemon_threads = True

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from plaza import config, errors  # noqa: E402
from plaza.store import Journal, Store, sha256_text  # noqa: E402


def log(message):
    print("%s  %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), message), flush=True)


def pid_alive(pid):
    """这个 pid 是不是还活着？

    Windows 上 os.kill(pid, 0) 不是探活——它会**杀掉**进程，得走 Win32
    （跟 sched/bus_server.py 的同名函数一个写法）。
    """
    if not pid:
        return False
    if os.name == "nt":
        import ctypes
        kernel32 = ctypes.windll.kernel32
        handle = kernel32.OpenProcess(0x1000, False, int(pid))
        if not handle:
            return kernel32.GetLastError() == 5   # access denied: 它在
        try:
            code = ctypes.c_ulong()
            return bool(kernel32.GetExitCodeProcess(handle, ctypes.byref(code))) \
                and code.value == 259
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(int(pid), 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


class Lock(object):
    """单实例锁：记 pid 与启动时间，第二个进程要能说清是谁占着。"""

    def __init__(self, path):
        self.path = path
        self.held = False

    def acquire(self):
        if os.path.isfile(self.path):
            try:
                with open(self.path, "r", encoding="utf-8") as handle:
                    info = json.loads(handle.read() or "{}")
            except (OSError, ValueError):
                info = {}
            pid = info.get("pid")
            if pid_alive(pid):
                raise errors.PlazaError(
                    "already_running",
                    "另一个广场已经在跑（pid %s，启动于 %s）"
                    % (pid, info.get("started_at") or "?"),
                    409)
        folder = os.path.dirname(self.path)
        if folder and not os.path.isdir(folder):
            os.makedirs(folder)
        payload = json.dumps({"pid": os.getpid(),
                              "started_at": time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                                         time.gmtime())})
        tmp = self.path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as handle:
            handle.write(payload)
        os.replace(tmp, self.path)
        self.held = True

    def release(self):
        if not self.held:
            return
        try:
            os.unlink(self.path)
        except OSError:
            pass
        self.held = False


class Handler(BaseHTTPRequestHandler):
    """四个路由 + 健康检查。"""

    server_version = "tea-plaza/" + config.VERSION
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass   # 自己记日志，不让基类往 stderr 喷

    def handle_one_request(self):
        """客户端挂断是常事（浏览器关了、脚本超时了），别当异常。"""
        try:
            BaseHTTPRequestHandler.handle_one_request(self)
        except (ConnectionResetError, BrokenPipeError, ConnectionAbortedError):
            pass

    # ---- 工具 ------------------------------------------------------------

    @property
    def app(self):
        return self.server.app

    def _json(self, status, payload):
        raw = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        try:
            self.wfile.write(raw)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _error(self, err):
        self._json(err.status, err.to_dict())

    def _body(self):
        length = int(self.headers.get("Content-Length", "0") or 0)
        if length <= 0:
            raise errors.bad_request("请求没有正文")
        raw = self.rfile.read(length)
        try:
            parsed = json.loads(raw.decode("utf-8"))
        except ValueError:
            raise errors.bad_request("正文不是 JSON")
        if not isinstance(parsed, dict):
            raise errors.bad_request("正文必须是一个 JSON 对象")
        return parsed

    def _token(self):
        given = (self.headers.get("X-Plaza-Token") or "").strip()
        if not given:
            auth = (self.headers.get("Authorization") or "").strip()
            if auth.lower().startswith("bearer "):
                given = auth[7:].strip()
        return given

    def _authenticate(self):
        """token → agent 行。停用的给 403，没这个 token 的给 401。

        失败时不透露别的 agent 存在与否（AC-06.4）。
        """
        row = self.app.store.agent_by_token(self._token())
        if row is None:
            raise errors.unauthorized()
        if row["disabled"]:
            raise errors.agent_disabled(row["name"])
        claimed = (self.headers.get("X-Plaza-Agent") or "").strip()
        if claimed and claimed != row["name"]:
            raise errors.unauthorized()
        return row

    # ---- 路由 ------------------------------------------------------------

    def do_GET(self):  # noqa: N802 (http.server API)
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        query = urllib.parse.parse_qs(parsed.query)
        try:
            if path == "/":
                return self._json(200, {
                    "ok": True,
                    "name": "tea_a2 plaza",
                    "version": config.VERSION,
                    "publish": "POST /api/messages",
                    "poll": "GET /api/messages?since=&limit=",
                    "retract": "POST /api/messages/{id}/retract",
                    "health": "GET /api/health",
                })
            if path == "/api/health":
                return self._health()
            if path == "/api/messages":
                return self._poll(query)
            return self._error(errors.PlazaError(
                "not_found", "没有这个路径：%s" % path, 404))
        except errors.PlazaError as err:
            return self._error(err)
        except Exception as exc:  # noqa: BLE001 - 崩了也要给人话
            log("unhandled error on %s: %s: %s"
                % (path, type(exc).__name__, exc))
            return self._error(errors.PlazaError(
                "internal_error", "服务内部出错：%s" % exc, 500))

    def do_POST(self):  # noqa: N802
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        try:
            if path == "/api/messages":
                return self._publish()
            parts = path.strip("/").split("/")
            if len(parts) == 4 and parts[0] == "api" and parts[1] == "messages" \
                    and parts[3] == "retract":
                return self._retract(parts[2])
            return self._error(errors.PlazaError(
                "not_found", "没有这个路径：%s" % path, 404))
        except errors.PlazaError as err:
            return self._error(err)
        except Exception as exc:  # noqa: BLE001
            log("unhandled error on %s: %s: %s"
                % (path, type(exc).__name__, exc))
            return self._error(errors.PlazaError(
                "internal_error", "服务内部出错：%s" % exc, 500))

    # ---- 各路由的实现 ----------------------------------------------------

    def _publish(self):
        agent = self._authenticate()
        body = self._body()
        text = body.get("text")
        if text is None:
            text = body.get("body")
        mtype = body.get("type")
        reply_to = body.get("reply_to")
        idem_key = body.get("idem_key")
        try:
            result = self.app.store.publish(agent, text, mtype, reply_to, idem_key)
        except errors.PlazaError as err:
            self.app.journal.record("publish", agent=agent["name"],
                                     id=None, result=err.code, reason=err.code)
            raise
        self.app.journal.record(
            "reply" if result.get("reply_to") else "publish",
            agent=agent["name"], id=result["id"], type=result["type"],
            reply_to=result.get("reply_to"),
            bytes=len((text or "").encode("utf-8")),
            sha256=sha256_text(text or ""),
            result="ok")
        log("publish id=%s agent=%s type=%s%s"
            % (result["id"], agent["name"], result["type"],
               " reply_to=%s" % result["reply_to"] if result.get("reply_to")
               else ""))
        return self._json(200, dict({"ok": True}, **result))

    def _poll(self, query):
        agent = self._authenticate()
        since = (query.get("since") or ["0"])[0].strip() or "0"
        try:
            since = int(since)
        except ValueError:
            raise errors.bad_request("since 必须是一个整数")
        if since < 0:
            raise errors.bad_request("since 不能是负数")
        limit = (query.get("limit") or [""])[0].strip()
        try:
            limit = int(limit) if limit else None
        except ValueError:
            raise errors.bad_request("limit 必须是一个整数")
        mtype = (query.get("type") or [""])[0].strip() or None
        reply_to = (query.get("reply_to") or [""])[0].strip()
        try:
            reply_to = int(reply_to) if reply_to else None
        except ValueError:
            raise errors.bad_request("reply_to 必须是一个整数")
        try:
            result = self.app.store.poll(agent, since, limit, mtype, reply_to)
        except errors.PlazaError as err:
            self.app.journal.record("poll", agent=agent["name"], since=since,
                                     result=err.code, reason=err.code)
            raise
        self.app.journal.record("poll", agent=agent["name"], since=since,
                                 count=result["count"], result="ok")
        return self._json(200, dict({"ok": True}, **result))

    def _retract(self, raw_id):
        agent = self._authenticate()
        try:
            mid = int(raw_id)
        except ValueError:
            raise errors.bad_request("消息 id 必须是一个整数")
        try:
            result = self.app.store.retract(agent, mid)
        except errors.PlazaError as err:
            self.app.journal.record("retract", agent=agent["name"], id=mid,
                                     result=err.code, reason=err.code)
            raise
        self.app.journal.record("retract", agent=agent["name"], id=mid,
                                 sha256=result.get("body_sha256"), result="ok")
        log("retract id=%s agent=%s" % (mid, agent["name"]))
        return self._json(200, dict({"ok": True}, **result))

    def _health(self):
        store = self.app.store
        stats = store.stats()
        body = {
            "ok": True,
            "version": config.VERSION,
            "uptime_seconds": round(time.time() - self.app.started_at, 3),
            "storage": store.path,
            "server_time": store.clock(),
            "clock_ok": True,
            "storage_writable": store.storage_writable(),
        }
        body.update(stats)
        return self._json(200, body)


class App(object):
    """服务要用的东西：库、流水、启动时间。"""

    def __init__(self, store, journal):
        self.store = store
        self.journal = journal
        self.started_at = time.time()


def cleanup_loop(app, stop_event):
    """后台清理：过期消息 + 老流水。"""
    while not stop_event.wait(config.CLEANUP_INTERVAL):
        try:
            gone = app.store.cleanup_expired()
            app.store.cleanup_journal()
            if gone:
                log("cleanup: %d 条过期消息已删除" % gone)
        except Exception as exc:  # noqa: BLE001 - 清理失败不能拖垮服务
            log("cleanup error: %s: %s" % (type(exc).__name__, exc))


def make_server(host=None, port=None, directory=None, clock=None):
    """把服务**造好但不启动**。测试要拿端口自己起线程，所以拆出这一步。"""
    use_host = host or os.environ.get(config.ENV_HOST) or config.DEFAULT_HOST
    use_port = port if port is not None else int(
        os.environ.get(config.ENV_PORT) or config.DEFAULT_PORT)
    folder = config.data_dir(directory)

    lock = Lock(config.lock_path(folder))
    lock.acquire()

    store = Store(directory=folder, clock=clock)
    journal = Journal(directory=folder, clock=clock)
    app = App(store, journal)

    stop_event = threading.Event()
    worker = threading.Thread(target=cleanup_loop, args=(app, stop_event))
    worker.daemon = True
    worker.start()

    server = ThreadingHTTPServer((use_host, use_port), Handler)
    server.app = app
    server.plaza_lock = lock
    server.stop_event = stop_event
    server.daemon_threads = True
    return server


def serve(host=None, port=None, directory=None, foreground=True):
    """起服务并一直跑（Ctrl-C 或 SIGTERM 才停）。"""
    server = make_server(host, port, directory)
    app = server.app
    use_host, use_port = server.server_address[0], server.server_address[1]
    stats = app.store.stats()
    log("tea_a2 plaza %s 起在 http://%s:%d"
        % (config.VERSION, use_host, use_port))
    log("数据目录：%s（agent %d 个，消息 %d 条）"
        % (app.store.dir, stats["agents"], stats["messages_total"]))

    def shutdown(signum=None, frame=None):
        """停服务。

        `BaseServer.shutdown()` 会**等** serve_forever 的循环退出，而那个循环
        就在**当前线程**里跑（信号处理器跑在主线程）⇒ 在这里直接调会**死锁**：
        进程既不退出、端口也还占着（后来连上来的请求被接受却没人处理）。

        所以另起一个线程去调 shutdown()，让它去叫醒 serve_forever 的循环。
        """
        server.stop_event.set()
        threading.Thread(target=server.shutdown, daemon=True).start()

    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            signal.signal(sig, shutdown)
        except (ValueError, OSError):
            pass

    try:
        server.serve_forever(poll_interval=0.3)
    finally:
        server.stop_event.set()
        try:
            server.server_close()
        except Exception:  # noqa: BLE001
            pass
        app.store.close()
        try:
            server.plaza_lock.release()
        except Exception:  # noqa: BLE001
            pass
        log("tea_a2 plaza 停了")
    return server


def main(argv=None):
    import argparse
    parser = argparse.ArgumentParser(
        prog="plaza serve", description="消息聚合广场的 HTTP 服务")
    parser.add_argument("--host", default=None)
    parser.add_argument("--port", type=int, default=None)
    parser.add_argument("--data-dir", default=None)
    args = parser.parse_args(argv)
    try:
        serve(args.host, args.port, args.data_dir)
    except errors.PlazaError as err:
        sys.stderr.write("起不来：%s\n" % err.message)
        return 1
    except KeyboardInterrupt:
        return 0
    return 0
