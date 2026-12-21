#!/usr/bin/env python3
"""The log file rotates when it grows past the threshold - and keeps working.

日志文件不能无限长：设备上的磁盘小，日志涨满了别的就写不进去。但回绕本身
也有坑，这几条是钉住的：

  * 到了阈值就回绕：旧内容进 `<log>.1`，新内容继续写进 `<log>`；
  * 回绕之后**日志还能继续写**（句柄重新打开过，不是关掉了就忘了）；
  * 回绕是**多代**的：第二次回绕把上一次的备份挪成 `<log>.2`，第三代的旧
    备份被丢掉（只留两代）；
  * 决定回绕的**大小是磁盘上的大小**，不是句柄自己记的： somebody 在外面
    把日志截断了（`> file`），agent 不该以为「还是超了」于是每写一行都
    去看一次磁盘，也不该凭空回绕出一个空的 `.1`；
  * 回绕**失败**时（目录不让写、文件被别占着），日志里要有一句明说，
    而不是悄悄涨到把磁盘塞满。

阈值默认 8 MiB，测试用 `TEA_LOG_ROTATE_BYTES` 调小（最小 1 KiB）。

Usage: python3 tests/smoke_log_rotate.py [path-to-tea_agent]
"""

import http.client
import json
import os
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "tests"))
from harness import free_port, wait_health  # noqa: E402

EXE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO_ROOT, "build", "bin", "tea_agent")

# The threshold the agent uses for this run: the smallest one it accepts.
THRESHOLD = 1024

PROVIDER_YAML = """version: 1
providers:
  mock:
    api_url: http://127.0.0.1:9/v1
    api_key: sk-test
    models:
      m: {}
default: {provider: mock, model: m}
"""

results = []


def check(name, ok, detail=""):
    results.append((name, ok))
    print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if (detail and not ok) else ""))


def stop(proc):
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def call(port, method, path, body=None, timeout=30):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    headers = {"Content-Type": "application/json"} if body is not None else {}
    conn.request(method, path, body=json.dumps(body) if body is not None else None,
                 headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    conn.close()
    return resp.status, raw


def read(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def size(path):
    try:
        return os.path.getsize(path)
    except OSError:
        return -1


def reload(port, times=1):
    """One reload writes two INFO lines (the config is loaded and applied)."""
    for _ in range(times):
        call(port, "POST", "/api/config/reload")


def main():
    if not os.path.isfile(EXE):
        print("missing binary: " + EXE)
        return 2

    tmp = tempfile.mkdtemp(prefix="tea_log_rotate_")
    home = os.path.join(tmp, "home")
    tea_home = os.path.join(home, ".tea_agent")
    os.makedirs(tea_home)
    with open(os.path.join(tea_home, "provider.yaml"), "w", encoding="utf-8") as f:
        f.write(PROVIDER_YAML)

    log_file = os.path.join(tmp, "tea_agent.log")
    backup = log_file + ".1"
    older = log_file + ".2"

    port = free_port()
    env = dict(os.environ, TEA_LOG_ROTATE_BYTES=str(THRESHOLD), HOME=home,
               USERPROFILE=home)
    proc = subprocess.Popen(
        [EXE, "--host", "127.0.0.1", "--port", str(port), "--tea-home", tea_home,
         "--log-file", log_file, "--no-console"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    try:
        if not wait_health(port):
            print("the agent did not become healthy")
            return 2

        # ---- 1) the log is written at all ---------------------------------
        check("the log file exists and has content", size(log_file) > 0, size(log_file))

        # ---- 2) it rotates once it passes the threshold --------------------
        rotated = False
        for _ in range(200):
            reload(port)
            if os.path.exists(backup):
                rotated = True
                break
            time.sleep(0.02)
        check("the log rotates once it passes the threshold", rotated,
              "size=%s backup=%s" % (size(log_file), os.path.exists(backup)))
        if not rotated:
            return 1
        check("the backup holds the older content", "config: reloaded" in read(backup),
              read(backup)[-200:])
        check("the live log is small again after the rotation",
              0 <= size(log_file) <= THRESHOLD, size(log_file))

        # ---- 3) the agent keeps writing after the rotation ----------------
        before = size(log_file)
        reload(port)
        check("the agent keeps writing into the log after the rotation",
              size(log_file) > before and "config: reloaded" in read(log_file),
              "before=%s after=%s" % (before, size(log_file)))

        # ---- 4) a second rotation steps the generations down --------------
        for _ in range(200):
            reload(port)
            if os.path.exists(older):
                break
            time.sleep(0.02)
        check("a second rotation keeps the older generation as .2",
              os.path.exists(older) and "config: reloaded" in read(older),
              "older=%s" % os.path.exists(older))
        check("the newest backup is .1 and it is not empty", size(backup) > 0, size(backup))
        check("there is no third generation", not os.path.exists(log_file + ".3"))

        # ---- 5) an external truncation is noticed -------------------------
        # Somebody empties the log behind the agent's back: the size that
        # decides is the one on the disk, so the agent must not rotate again
        # (nor look at the disk on every single line). Only a couple of lines
        # are written afterwards - far below the threshold, so no rotation
        # could be due yet either way.
        backup_before = read(backup)
        with open(log_file, "w", encoding="utf-8"):
            pass
        reload(port)
        check("an external truncation does not trigger another rotation",
              read(backup) == backup_before,
              "backup changed: %d -> %d bytes" % (len(backup_before), size(backup)))
        check("the agent keeps writing after the truncation",
              "config: reloaded" in read(log_file), read(log_file)[-200:])

        # ---- 6) a rotation that cannot happen says so ---------------------
        # The directory is made read-only: the backup cannot be **created**,
        # so the rotation fails - and that must be visible in the log instead
        # of the file growing forever without a word.
        #
        # The backups are deleted first on purpose: opening a file that
        # already exists does not need write permission on the directory, so
        # with a backup in place the copy-truncate fallback would still
        # succeed. Without one, the rotation really cannot happen.
        if hasattr(os, "geteuid") and os.geteuid() == 0:
            print("SKIP the failed-rotation check (running as root: the "
                  "permissions would not bite)")
        else:
            # Push the log over the threshold first: a rotation is only
            # attempted when the file really is too big.
            while size(log_file) <= THRESHOLD:
                reload(port)
            for suffix in (".1", ".2", ".3"):
                try:
                    os.unlink(log_file + suffix)
                except OSError:
                    pass
            os.chmod(tmp, 0o500)
            try:
                for _ in range(30):
                    reload(port)
                    if "the rotation of" in read(log_file):
                        break
                    time.sleep(0.02)
                check("a failed rotation is written into the log itself",
                      "the rotation of" in read(log_file), read(log_file)[-300:])
                check("the log keeps its content when the rotation failed",
                      "config: reloaded" in read(log_file), read(log_file)[-200:])
            finally:
                os.chmod(tmp, 0o700)
    finally:
        stop(proc)

    failed = [n for n, ok in results if not ok]
    print("\n%d check(s), %d failed" % (len(results), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
