# Copyright (c) 2026 sunkwei
# SPDX-License-Identifier: GPL-3.0-or-later
"""Small helpers the scheduler scripts share: the throttled log line, the
one-shot JSON request, and the ThreadingHTTPServer spelling for 3.6."""

import json
import threading
import time
import urllib.error
import urllib.request

_LOG_LAST = {}
_LOG_LOCK = threading.Lock()


def log_throttled(key, message, interval=60.0, log_fn=print):
    """A line that would repeat on every attempt is written once per interval."""
    now = time.time()
    with _LOG_LOCK:
        last = _LOG_LAST.get(key)
        if last is not None and (now - last) < interval:
            return False
        _LOG_LAST[key] = now
    log_fn(message)
    return True


def http_json(url, method="GET", body=None, timeout=10, headers=None, token=None,
              ensure_ascii=True, snippet_limit=500, unreachable_error=True):
    """One JSON request -> (status, parsed). Never raises."""
    data = None
    head = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body, ensure_ascii=ensure_ascii).encode("utf-8")
        head["Content-Type"] = "application/json"
    if token:
        head["Authorization"] = "Bearer " + token
    if headers:
        head.update(headers)
    req = urllib.request.Request(url, data=data, headers=head, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "replace")
            status = resp.status
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", "replace")
        status = exc.code
    except urllib.error.URLError as exc:
        return 0, {"error": "cannot reach %s: %s" % (url, exc.reason)}
    except Exception as exc:  # noqa: BLE001 - socket timeouts and the like
        if not unreachable_error:
            return 0, {"error": str(exc)}
        return 0, {"error": "cannot reach %s: %s" % (url, exc)}
    try:
        return status, json.loads(raw)
    except ValueError:
        return status, {"error": raw[:snippet_limit]}


try:
    # Python 3.7+
    from http.server import ThreadingHTTPServer
except ImportError:  # Python 3.6
    from http.server import HTTPServer
    from socketserver import ThreadingMixIn

    class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
        """The 3.6 spelling of http.server.ThreadingHTTPServer."""

        daemon_threads = True
