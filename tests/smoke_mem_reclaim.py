#!/usr/bin/env python3
"""Smoke test for the allocator tuning (mem_tune): freed heap goes back to the OS.

Parsing a session or a trajectory means an nlohmann::json tree - millions of
small allocations.  With glibc's default policy those pages stay in
per-thread arenas until the process exits (measured: one 8.5 MB session load
left a 43 MB arena resident forever).  `src/mem_tune.{h,cpp}` pins
M_ARENA_MAX / M_MMAP_THRESHOLD at startup, and the server calls
malloc_trim(0) where the big buffers die (after an HTTP answer, after a turn
iteration, after the recovery scan).

What this pins (Linux only - it reads /proc):
  * the steady RSS after startup and the recovery scan stays bounded;
  * a big session answer (plain and gzip) is given back once it is sent;
  * concurrent big answers do not leave per-thread arenas behind (at most
    one 64 MB-aligned glibc arena reservation; the serve thread pool grew
    to handle them);
  * the process's virtual size stays bounded (no 64 MB arena per thread).

Usage: python3 tests/smoke_mem_reclaim.py [path-to-tea_agent-binary]
"""

import http.client
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import call, free_port, wait_for_log, wait_health  # noqa: E402
from platform_gate import IS_LINUX, skip  # noqa: E402

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ARENA_ALIGN = 64 * 1024 * 1024
BIG_MESSAGES = 600
BIG_CHARS = 6000


def status_kb(pid, field):
    with open("/proc/%d/status" % pid, "r") as f:
        for line in f:
            if line.startswith(field + ":"):
                return int(line.split()[1])
    return -1


def arena_count(pid):
    """glibc per-thread arena reservations: 64 MB-aligned, anonymous, rw-p."""
    n = 0
    with open("/proc/%d/maps" % pid, "r") as f:
        for line in f:
            parts = line.split()
            if len(parts) < 2 or parts[1] != "rw-p":
                continue
            if len(parts) > 5:  # file-backed or [heap]/[stack]
                continue
            start, end = [int(x, 16) for x in parts[0].split("-")]
            if start % ARENA_ALIGN == 0 and (end - start) < 8 * 1024 * 1024:
                n += 1
    return n


def big_session():
    pad = "x" * BIG_CHARS
    msgs = []
    for i in range(BIG_MESSAGES):
        msgs.append({
            "role": "assistant" if i % 2 else "user",
            "content": "message %d %s" % (i, pad),
            "created_at": "2026-01-01T00:00:00Z",
        })
    return {
        "id": "s_big",
        "title": "big session",
        "created_at": "2026-01-01T00:00:00Z",
        "updated_at": "2026-01-01T00:00:00Z",
        "messages": msgs,
    }


def big_trajectory():
    """Two turns, one of them cut off (partial) so recovery logs a line we can
    wait for before measuring the steady RSS."""
    lines = []
    for i in range(2):
        steps = [{"kind": "tool", "output": "y" * 30000} for _ in range(40)]
        rec = {
            "turn_id": "t_big_%d" % i,
            "session_id": "s_big",
            "started_at": "2026-01-01T00:00:0%dZ" % i,
            "finished_at": "" if i == 1 else "2026-01-01T00:00:0%dZ" % i,
            "partial": i == 1,
            "ok": i == 0,
            "steps": steps,
        }
        lines.append(json.dumps(rec))
    return "\n".join(lines) + "\n"


def main():
    if not IS_LINUX:
        skip("reads /proc/<pid>/status and smaps; Linux only")
    binary = (sys.argv[1] if len(sys.argv) > 1
              else os.path.join(REPO_ROOT, "build", "bin", "tea_agent"))
    if not os.path.exists(binary):
        print("binary not found:", binary)
        return 1

    tmp = tempfile.mkdtemp(prefix="tea_mem_")
    home = os.path.join(tmp, "home")
    ws = os.path.join(tmp, "ws")
    run_dir = os.path.join(ws, ".tea_agent_run")
    sess_dir = os.path.join(run_dir, "sessions")
    traj_dir = os.path.join(run_dir, "trajectories")
    for d in (home, sess_dir, traj_dir):
        os.makedirs(d)

    config_path = os.path.join(tmp, "provider.yaml")
    with open(config_path, "w", encoding="utf-8") as f:
        f.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:1
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
        supports_tools: true
""")
    with open(os.path.join(sess_dir, "s_big.json"), "w", encoding="utf-8") as f:
        json.dump(big_session(), f)
    with open(os.path.join(sess_dir, "index.json"), "w", encoding="utf-8") as f:
        json.dump([{
            "id": "s_big", "title": "big session",
            "created_at": "2026-01-01T00:00:00Z",
            "updated_at": "2026-01-01T00:00:00Z",
            "message_count": BIG_MESSAGES,
        }], f)
    with open(os.path.join(traj_dir, "s_big.jsonl"), "w", encoding="utf-8") as f:
        f.write(big_trajectory())

    port = free_port()
    log_path = os.path.join(tmp, "tea_agent.log")
    proc = subprocess.Popen([
        binary, "--config", config_path, "--tea-home", home,
        "--host", "127.0.0.1", "--port", str(port), "--no-console",
        "--log-file", log_path, "--workspace", ws,
    ])
    failures = []
    checks = []

    def check(name, ok, detail=""):
        checks.append(name)
        print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if not ok else ""))
        if not ok:
            failures.append(name)

    def big_get(path, accept_gzip=False):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        try:
            headers = {"Accept-Encoding": "gzip"} if accept_gzip else {}
            conn.request("GET", path, headers=headers)
            resp = conn.getresponse()
            body = resp.read()
            return resp.status, len(body)
        finally:
            conn.close()

    def settle():
        time.sleep(0.4)
        return status_kb(proc.pid, "VmRSS")

    try:
        if not wait_health(port):
            print("server did not become healthy")
            return 1
        # The recovery scan runs on its own thread at startup; its log line is
        # the point at which it has parsed the trajectory and released it.
        if not wait_for_log(log_path, r"recovery: .*did not end normally", 15.0):
            print("the recovery scan did not log")
        base = settle()
        check("steady RSS after startup + recovery scan is bounded",
              base > 0 and base < 40 * 1024, "RSS %d kB" % base)
        check("no per-thread arena reservation", arena_count(proc.pid) <= 1,
              arena_count(proc.pid))

        # ---- one big answer, plain and gzipped -------------------------------
        status, size = big_get("/api/sessions/s_big")
        check("the big session is served whole", status == 200 and size > 3000000,
              (status, size))
        after = settle()
        check("a big plain answer is given back once sent",
              after <= base + 16 * 1024, "RSS %d -> %d kB" % (base, after))

        status, size = big_get("/api/sessions/s_big", accept_gzip=True)
        check("the big session is served gzipped", status == 200 and size > 0,
              (status, size))
        after = settle()
        check("a big gzip answer is given back once sent",
              after <= base + 16 * 1024, "RSS %d -> %d kB" % (base, after))

        # ---- several big answers at once (thread pool grows) -----------------
        threads = []
        results = []

        def one():
            results.append(big_get("/api/sessions/s_big"))

        for _ in range(4):
            t = threading.Thread(target=one)
            t.start()
            threads.append(t)
        for t in threads:
            t.join()
        check("four concurrent big answers all worked",
              len(results) == 4 and all(s == 200 for s, _ in results), results)
        after = settle()
        check("concurrent big answers are given back",
              after <= base + 24 * 1024, "RSS %d -> %d kB" % (base, after))
        check("concurrent answers did not create per-thread arenas",
              arena_count(proc.pid) <= 1, arena_count(proc.pid))
        vm = status_kb(proc.pid, "VmSize") // 1024
        check("virtual size stays bounded (no 64 MB arena per thread)", vm < 1024,
              "VmSize %d MB" % vm)

        # ---- a small request still answers -----------------------------------
        status, body = call(port, "GET", "/api/health")
        check("the agent is still healthy", status == 200 and body.get("ok"), body)
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:
            proc.kill()

    print()
    print("%d/%d checks passed" % (len(checks) - len(failures), len(checks)))
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
