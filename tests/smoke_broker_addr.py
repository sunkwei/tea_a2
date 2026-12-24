#!/usr/bin/env python3
"""--broker_addr：broker 声明「对端用哪个地址找到我」。

    python3 tests/smoke_broker_addr.py [build-dir]

覆盖三件事：

  1. 命令行：a2_broker 与 tea_a2 tunnel 都认 --broker_addr，坏值在启动时说清楚并以 2 退出；
  2. 横幅：不给就用本机默认路由地址 + 信令端口，给了就原样（可以是域名）；
  3. 真的能用：侧载用 --broker_addr 指向一个运行中的 broker，能拿到 session。

二进制不在就跳过（不是每个环境都编了隧道）。
"""

import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# The shared platform gate: what this platform is, and how a test that
# does not apply here says so instead of failing.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import skip  # noqa: E402
from harness import (find_binary, find_build, free_port, wait_for_log, wait_for_port, find_tunnel_command)
CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%s %s%s" % ("ok  " if ok else "FAIL", name,
                       "" if ok else "  [%s]" % detail[:300]))


def main():
    build = find_build(sys.argv[1] if len(sys.argv) > 1 else "")
    broker = find_binary(build, "a2_broker")
    sidecar = find_tunnel_command(build)
    if not broker or not sidecar:
        skip("no a2_broker / tea_a2 tunnel in %s" % build)

    work = tempfile.mkdtemp(prefix="smoke-broker-addr-")
    home = os.path.join(work, "home")
    os.makedirs(home)
    env = dict(os.environ)
    env["HOME"] = home
    env["TEA_AGENT_HOME"] = home
    procs = []

    def spawn(args, log_name):
        path = os.path.join(work, log_name)
        handle = open(path, "wb")
        proc = subprocess.Popen(args, stdout=handle, stderr=subprocess.STDOUT, env=env,
                                cwd=work)
        procs.append((proc, path))
        return proc, path

    def run_help(command):
        args = [command] if isinstance(command, str) else list(command)
        out = subprocess.run(args + ["--help"], capture_output=True, text=True, env=env)
        return out.stdout + out.stderr

    def run_broker(extra, seconds=6.0):
        """Start a broker, keep what it printed, stop it."""
        args = [broker, "--stun-port", str(free_port()), "--signal-port", str(free_port()),
                "--relay-begin", "49200", "--relay-end", "49210", "--max-peer-pair", "4",
                "--turn-db", os.path.join(work, "probe.db")] + extra
        proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, env=env, cwd=work)
        try:
            out, _ = proc.communicate(timeout=seconds)
        except subprocess.TimeoutExpired:
            proc.send_signal(signal.SIGTERM)
            out, _ = proc.communicate()
        return proc.returncode, out

    try:
        # ---- the flags exist -------------------------------------------------
        check("a2_broker --help knows --broker_addr", "--broker_addr" in run_help(broker))
        check("tea_a2 tunnel --help knows --broker_addr", "--broker_addr" in run_help(sidecar))

        # ---- what the broker advertises --------------------------------------
        rc, out = run_broker(["--broker_addr", "tunnel.example.com:9000"])
        check("an explicit address is printed as given",
              "peers reach this broker at tunnel.example.com:9000" in out, out[-300:])

        signal_port = free_port()
        rc, out = run_broker(["--signal-port", str(signal_port), "--broker_addr",
                              "tunnel.example.com"])
        check("a bare host takes the signalling port",
              "peers reach this broker at tunnel.example.com:%d" % signal_port in out,
              out[-300:])

        rc, out = run_broker([])
        check("without the flag the host's own address is used",
              re.search(r"peers reach this broker at \d+\.\d+\.\d+\.\d+:\d+", out) is not None,
              out[-300:])
        check("a private address carries a hint about NAT",
              "private address" in out, out[-300:])

        # ---- bad values are refused at startup -------------------------------
        for bad, why in ((":8382", "empty host"),
                         ("broker.example.com:notaport", "non-numeric port"),
                         ("broker.example.com:99999", "port out of range"),
                         ("[::1", "unterminated IPv6")):
            rc, out = run_broker(["--broker_addr", bad])
            check("a bad --broker_addr (%s) exits 2 with a reason" % why,
                  rc == 2 and "--broker_addr" in out, "rc=%s %s" % (rc, out[-200:]))

        # An IPv6 address is a valid advertised address too (bracketed form);
        # the broker prints it back in the same [address]:port shape.
        signal_port = free_port()
        rc, out = run_broker(["--signal-port", str(signal_port), "--broker_addr",
                              "[::1]:%d" % signal_port])
        check("an IPv6 --broker_addr is printed as given",
              "peers reach this broker at [::1]:%d" % signal_port in out, out[-300:])

        # ---- a sidecar really follows it -------------------------------------
        signal_port = free_port()
        stun_port = free_port()
        broker_proc, broker_log = spawn(
            [broker, "--stun-port", str(stun_port), "--signal-port", str(signal_port),
             "--signal-bind", "127.0.0.1", "--cert-name", "test-broker",
             "--relay-begin", "49200", "--relay-end", "49210", "--max-peer-pair", "4",
             "--turn-db", os.path.join(work, "a2_broker.db"),
             "--broker_addr", "localhost:%d" % signal_port], "broker.log")
        # Wait for the *signalling* line, not for the port: a bare TCP probe
        # during startup made the broker's TLS handshake fail here, and the
        # account book is still being written at that moment.
        up = wait_for_log(broker_log, r"signalling on tcp/%d \(TLS" % signal_port, 25)
        if not up:
            raise RuntimeError("the broker did not listen: " + open(broker_log).read()[-300:])
        check("the broker runs with a name in --broker_addr",
              "peers reach this broker at localhost:%d" % signal_port in up, up[-300:])

        sidecar_log = os.path.join(work, "sidecar.log")
        spawn(sidecar + ["--role", "agent", "--broker_addr", "localhost:%d" % signal_port,
               "--target", "127.0.0.1:1", "--wait-timeout", "60"], "sidecar.log")
        text = wait_for_log(sidecar_log, r"tea_a2 tunnel --role client --session [0-9a-f]+", 30)
        if not text:
            try:
                text = open(sidecar_log, encoding="utf-8", errors="replace").read()
            except OSError:
                text = "(no log file)"
        check("a sidecar reaches the broker through --broker_addr (a name)",
              re.search(r"tea_a2 tunnel --role client --session [0-9a-f]+", text) is not None,
              text[-600:])
    except Exception as error:  # noqa: BLE001 - the report is the point
        check("no exception", False, str(error))
    finally:
        for proc, _ in procs:
            try:
                proc.send_signal(signal.SIGTERM)
            except OSError:
                pass
        for proc, _ in procs:
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(work, ignore_errors=True)

    passed = sum(1 for _, ok, _ in CHECKS if ok)
    print("\n%d/%d checks passed" % (passed, len(CHECKS)))
    return 0 if passed == len(CHECKS) else 1


if __name__ == "__main__":
    sys.exit(main())
