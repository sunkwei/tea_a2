# -*- coding: utf-8 -*-
"""release_deploy.py must survive a network that cannot reach github.com.

Two things are pinned here:

  * **The attachment has a second route.** The browser download URL
    (github.com/.../releases/download/...) is unreachable on some customer
    networks -- measured on bj_a2: 90 seconds to timeout, while
    api.github.com answers in 0.7s. The API asset endpoint
    (assets/<id> with Accept: application/octet-stream) redirects to the
    same CDN and does work there. So the download must fall back instead of
    failing the whole update.

  * **A redirect to another host must not carry the token.** The API asset
    endpoint answers with a 302 to release-assets.githubusercontent.com; that
    URL carries its own signature. Sending "Authorization: token ..." along
    looks like two authentication mechanisms to the object store, which
    rejects it (400).

Local only: no GitHub, no network -- the tests talk to two throwaway HTTP
servers on localhost.

    python3 tests/smoke_release_deploy.py
"""
import importlib.util
import os
import shutil
import sys
import tempfile
import threading

from http.server import BaseHTTPRequestHandler, HTTPServer

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEPLOY_PY = os.path.join(REPO_ROOT, "sched", "release_deploy.py")

results = []


def check(name, ok, detail=""):
    results.append((name, ok))
    print(("PASS " if ok else "FAIL ") + name +
          (("  " + str(detail)) if (detail and not ok) else ""))


def _load():
    spec = importlib.util.spec_from_file_location("tea_a2_release_deploy",
                                                  DEPLOY_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


RD = _load()


# ---------------------------------------------------------------- 兜底路由


def test_browser_route_first():
    """The browser URL is the happy path and must be used when it works."""
    calls = []

    def fake_download(url, dest, token=None, timeout=120):
        calls.append(url)
        with open(dest, "wb") as fp:
            fp.write(b"PK")
        return dest, 2

    old = RD.download
    RD.download = fake_download
    try:
        tmp = tempfile.mkdtemp(prefix="a2_asset_")
        try:
            asset = {"browser_download_url": "https://github.com/x/y.zip",
                     "url": "https://api.github.com/repos/x/y/assets/1"}
            RD.download_asset(asset, os.path.join(tmp, "a.zip"))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        RD.download = old
    check("browser route is tried first", calls == ["https://github.com/x/y.zip"],
          calls)


def test_falls_back_to_api_endpoint():
    """Browser route dead => the API asset endpoint is used instead."""
    calls = []

    def fake_download(url, dest, token=None, timeout=120):
        calls.append(url)
        if "api.github.com" not in url:
            raise SystemExit("下载 %s 失败：超时" % url)
        with open(dest, "wb") as fp:
            fp.write(b"PK")
        return dest, 2

    old = RD.download
    RD.download = fake_download
    try:
        tmp = tempfile.mkdtemp(prefix="a2_asset_")
        try:
            asset = {"browser_download_url": "https://github.com/x/y.zip",
                     "url": "https://api.github.com/repos/x/y/assets/1"}
            RD.download_asset(asset, os.path.join(tmp, "a.zip"))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        RD.download = old
    check("falls back to the API asset endpoint",
          len(calls) == 2 and
          calls[0].startswith("https://github.com/") and
          calls[1].startswith("https://api.github.com/"), calls)


def test_connection_reset_falls_back_to_api_endpoint():
    """A connection that dies mid-flight must still reach the second route.

    urllib does not always wrap a dropped connection in URLError: a
    RemoteDisconnected / ConnectionResetError can surface as-is.  If
    download() lets that escape, the whole update dies instead of trying
    the API asset endpoint -- and some networks reset exactly the
    browser download URL (measured on the minimax box: github.com
    times out, api.github.com answers 206).
    """
    calls = []

    def fake_download(url, dest, token=None, timeout=120):
        calls.append(url)
        if "api.github.com" not in url:
            raise SystemExit("下载 %s 失败：Connection reset by peer" % url)
        with open(dest, "wb") as fp:
            fp.write(b"PK")
        return dest, 2

    old = RD.download
    RD.download = fake_download
    try:
        tmp = tempfile.mkdtemp(prefix="a2_asset_")
        try:
            asset = {"browser_download_url": "https://github.com/x/y.zip",
                     "url": "https://api.github.com/repos/x/y/assets/1"}
            RD.download_asset(asset, os.path.join(tmp, "a.zip"))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        RD.download = old
    check("a reset connection falls back to the API asset endpoint",
          len(calls) == 2 and
          calls[0].startswith("https://github.com/") and
          calls[1].startswith("https://api.github.com/"), calls)


def test_connection_error_becomes_a_refusal():
    """A dropped connection inside download() must read as a dead route.

    download_asset only falls back on SystemExit; a raw
    http.client.RemoteDisconnected would escape and kill the update.
    """
    import http.client

    class Dead(BaseHTTPRequestHandler):
        def do_GET(self):
            # Hang up without answering: the client sees the connection die.
            self.close_connection = True
            self.wfile.close()

        def log_message(self, *a):
            pass

    srv = _serve(Dead)
    detail = ""
    try:
        tmp = tempfile.mkdtemp(prefix="a2_dead_")
        try:
            try:
                RD.download("http://127.0.0.1:%d/x.zip" % srv.server_port,
                            os.path.join(tmp, "out"), timeout=10)
                ok = False
                detail = "no exception raised"
            except SystemExit:
                ok = True
            except http.client.HTTPException as exc:
                ok = False
                detail = "escaped as %r" % (exc,)
            except OSError as exc:
                ok = False
                detail = "escaped as %r" % (exc,)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        srv.shutdown()
    check("a dropped connection becomes a refusal", ok, detail)


def test_no_route_refuses():
    """No usable address => say so instead of guessing."""
    try:
        RD.download_asset({"name": "x.zip"}, "/tmp/never-written")
        ok = False
    except SystemExit:
        ok = True
    check("no download route is refused", ok)


def test_all_routes_fail_refuses():
    """Both routes dead => the update must fail, not half-install."""
    def fake_download(url, dest, token=None, timeout=120):
        raise SystemExit("下载 %s 失败：超时" % url)

    old = RD.download
    RD.download = fake_download
    try:
        tmp = tempfile.mkdtemp(prefix="a2_asset_")
        try:
            asset = {"browser_download_url": "https://github.com/x/y.zip",
                     "url": "https://api.github.com/repos/x/y/assets/1"}
            try:
                RD.download_asset(asset, os.path.join(tmp, "a.zip"))
                ok = False
            except SystemExit:
                ok = True
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        RD.download = old
    check("both routes dead => refuse", ok)


# ---------------------------------------------------------------- 跳转带不带 token


def _serve(handler):
    srv = HTTPServer(("127.0.0.1", 0), handler)
    t = threading.Thread(target=srv.serve_forever)
    t.daemon = True
    t.start()
    return srv


def test_redirect_to_other_host_drops_token():
    """A redirect to another host must not carry Authorization."""
    seen = {}

    class Target(BaseHTTPRequestHandler):
        def do_GET(self):
            seen["auth"] = self.headers.get("Authorization")
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b"OK")

        def log_message(self, *a):
            pass

    class Redirector(BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(302)
            self.send_header("Location",
                             "http://127.0.0.1:%d/target" % target_port)
            self.end_headers()

        def log_message(self, *a):
            pass

    target = HTTPServer(("127.0.0.1", 0), Target)
    target_port = target.server_port
    t = threading.Thread(target=target.serve_forever)
    t.daemon = True
    t.start()
    redir = _serve(Redirector)
    try:
        tmp = tempfile.mkdtemp(prefix="a2_redir_")
        try:
            RD.download("http://127.0.0.1:%d/x" % redir.server_port,
                        os.path.join(tmp, "out"), token="SECRET123", timeout=30)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        target.shutdown()
        redir.shutdown()
    check("redirect to another host drops the token",
          seen.get("auth") is None, "CDN saw %r" % seen.get("auth"))


def test_same_host_redirect_keeps_token():
    """Same host (api.github.com -> api.github.com) keeps the token."""
    seen = {}

    class SameHost(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/from":
                self.send_response(302)
                self.send_header("Location",
                                 "http://127.0.0.1:%d/to" % self.server.server_port)
                self.end_headers()
                return
            seen["auth"] = self.headers.get("Authorization")
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b"OK")

        def log_message(self, *a):
            pass

    srv = _serve(SameHost)
    try:
        tmp = tempfile.mkdtemp(prefix="a2_redir_")
        try:
            RD.download("http://127.0.0.1:%d/from" % srv.server_port,
                        os.path.join(tmp, "out"), token="SECRET123", timeout=30)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    finally:
        srv.shutdown()
    check("same-host redirect keeps the token",
          seen.get("auth") == "token SECRET123", seen.get("auth"))


def main():
    test_browser_route_first()
    test_falls_back_to_api_endpoint()
    test_connection_reset_falls_back_to_api_endpoint()
    test_connection_error_becomes_a_refusal()
    test_no_route_refuses()
    test_all_routes_fail_refuses()
    test_redirect_to_other_host_drops_token()
    test_same_host_redirect_keeps_token()

    failed = [n for n, ok in results if not ok]
    print("\n%d/%d passed" % (len(results) - len(failed), len(results)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
