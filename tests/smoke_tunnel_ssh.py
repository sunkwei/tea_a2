#!/usr/bin/env python3
# Copyright (c) 2026 sunkwei
# SPDX-License-Identifier: GPL-3.0-or-later
"""Smoke test: the ssh target of a2_tunnel.

What it pins down:
  * "--role ssh" is not a side: it is a target, and the sidecar says so;
  * "--target ssh" fails at startup when nothing (or something else) answers;
  * "--target auto" falls back to the a2 and never fails;
  * the bytes of a real ssh session go through the tunnel (a fake sshd here,
    so the test does not need one installed).

    python3 tests/smoke_tunnel_ssh.py [build-dir]
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
import traceback

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# The shared platform gate: what this platform is, and how a test that does
# not apply to this machine says so instead of failing.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import skip  # noqa: E402


# A server that behaves like sshd for the part the tunnel cares about: it
# speaks first ("SSH-2.0-..."), then echoes. No keys, no crypto - the point is
# the byte path, not ssh itself.
FAKE_SSHD = """
import socket, sys, threading
port = int(sys.argv[1])
srv = socket.socket()
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", port))
srv.listen(8)
print("fake sshd on %d" % port, flush=True)

def serve(conn):
    try:
        conn.sendall(b"SSH-2.0-fake_sshd\\r\\n")
        while True:
            data = conn.recv(4096)
            if not data:
                break
            conn.sendall(data)
    finally:
        conn.close()

while True:
    conn, _ = srv.accept()
    threading.Thread(target=serve, args=(conn,), daemon=True).start()
"""

# The thing an a2 looks like on the wire: an HTTP server that answers an SSH
# banner with "400 Bad Request" (which is how the mix-up was found).
FAKE_A2 = """
import http.server, socketserver, sys
port = int(sys.argv[1])
class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b'{"ok":true,"who":"fake-a2"}'
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def log_message(self, *args):
        pass
socketserver.TCPServer.allow_reuse_address = True
with socketserver.TCPServer(("127.0.0.1", port), Handler) as server:
    server.serve_forever()
"""

CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%s %s%s" % ("ok  " if ok else "FAIL", name, "" if ok else "  [%s]" % detail[:300]))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_port(port, seconds=10.0):
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def wait_for_log(path, pattern, seconds=15.0):
    deadline = time.time() + seconds
    rx = re.compile(pattern)
    while time.time() < deadline:
        try:
            with open(path, encoding="utf-8", errors="replace") as handle:
                text = handle.read()
            if rx.search(text):
                return text
        except OSError:
            pass
        time.sleep(0.2)
    return ""


def find_binary(build, name):
    for folder in (os.path.join(build, "bin"), os.path.join(build, "tunnel", "bin")):
        for candidate in (name, name + ".exe"):
            path = os.path.join(folder, candidate)
            if os.path.exists(path):
                return path
    return ""


def find_build(argument):
    env = os.environ.get("TEA_TUNNEL_BUILD", "")
    if env:
        return env
    if argument:
        if os.path.isdir(argument):
            return argument
        parent = os.path.dirname(os.path.abspath(argument))
        if os.path.basename(parent) == "bin":
            return os.path.dirname(parent)
    return os.path.join(ROOT, "build")


def main():
    build = find_build(sys.argv[1] if len(sys.argv) > 1 else "")
    broker = find_binary(build, "a2_broker")
    sidecar = find_binary(build, "a2_tunnel")
    if not broker or not sidecar:
        skip("no a2_broker / a2_tunnel in %s" % build)

    work = tempfile.mkdtemp(prefix="smoke-tunnel-ssh-")
    home = os.path.join(work, "home")
    os.makedirs(home)
    env = dict(os.environ)
    env["HOME"] = home
    env["TEA_AGENT_HOME"] = home

    # Six ports have to be six DIFFERENT ports. free_port() binds to port 0
    # and closes, and the kernel may hand the same port out again on the next
    # call - so hold them all until they are all named.
    holders = []
    for _ in range(6):
        held = socket.socket()
        held.bind(("127.0.0.1", 0))
        holders.append(held)
    ports = [held.getsockname()[1] for held in holders]
    for held in holders:
        held.close()
    ssh_port, a2_port, dead_port, signal_port, stun_port, client_port = ports
    assert len(set(ports)) == 6, ports

    for name, source in (("fake_sshd.py", FAKE_SSHD), ("fake_a2.py", FAKE_A2)):
        with open(os.path.join(work, name), "w", encoding="utf-8") as handle:
            handle.write(source)
    sshd_log = os.path.join(work, "fake_sshd.out")
    a2_log = os.path.join(work, "fake_a2.out")
    with open(sshd_log, "wb") as handle:
        sshd = subprocess.Popen([sys.executable, os.path.join(work, "fake_sshd.py"), str(ssh_port)],
                                stdout=handle, stderr=subprocess.STDOUT)
    with open(a2_log, "wb") as handle:
        a2 = subprocess.Popen([sys.executable, os.path.join(work, "fake_a2.py"), str(a2_port)],
                              stdout=handle, stderr=subprocess.STDOUT)
    procs = [sshd, a2]

    def run_sidecar(args, seconds=12):
        """Run it until it exits (the interesting ones exit at startup)."""
        try:
            done = subprocess.run([sidecar] + args, env=env, cwd=work, timeout=seconds,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            return done.returncode, done.stdout.decode("utf-8", "replace")
        except subprocess.TimeoutExpired as expired:
            text = (expired.stdout or b"").decode("utf-8", "replace")
            return None, text

    try:
        # "A connect succeeded" is not proof that our server listens: on this
        # WSL2 box an unbound loopback port also accepts (something answers
        # for it). The server's own line is the proof.
        check("the fake sshd is up", bool(wait_for_log(sshd_log, r"fake sshd on %d" % ssh_port)),
              open(sshd_log, encoding="utf-8", errors="replace").read() if os.path.exists(sshd_log) else "")
        check("the fake a2 is up", wait_for_port(a2_port))

        # ---- 1. "--role ssh" is not a side ----------------------------------
        code, text = run_sidecar(["--role", "ssh"])
        check("--role ssh is refused", code not in (0, None), text)
        check("--role ssh points at the target spelling",
              "--role agent --target ssh" in text, text)

        code, text = run_sidecar(["--role", "foo"])
        check("an unknown role is refused", code not in (0, None), text)

        # ---- 2. "--target ssh" is strict ------------------------------------
        code, text = run_sidecar(["--role", "agent", "--target", "ssh",
                                  "--ssh-port", str(dead_port),
                                  "--broker", "127.0.0.1:1", "--wait-timeout", "1"])
        check("--target ssh fails when nothing listens", code not in (0, None), text)
        # Two honest wordings: "nothing is listening" where a refused connect is
        # refused, and "accepted but said nothing" where the kernel/proxy lets
        # the connect through to an unbound port (this happens on the WSL2 dev
        # box). Both name the address, and both stop the startup.
        check("...and says which address was silent",
              str(dead_port) in text
              and ("nothing is listening" in text or "said nothing" in text), text)

        code, text = run_sidecar(["--role", "agent", "--target", "ssh:%d" % a2_port,
                                  "--broker", "127.0.0.1:1", "--wait-timeout", "1"])
        check("--target ssh:<port> comes up on another port is checked too",
              code not in (0, None), text)
        check("...and names the service that answered instead of ssh",
              "not SSH" in text and ("400" in text or "HTML" in text), text)

        # ---- 3. "--target auto" never fails --------------------------------
        code, text = run_sidecar(["--role", "agent", "--target", "auto",
                                  "--ssh-port", str(dead_port),
                                  "--broker", "127.0.0.1:1", "--wait-timeout", "1"])
        # It must get PAST the probe (and on to the broker): that is the
        # difference between "auto" and "--target ssh".
        check("--target auto does not die when there is no sshd",
              ("nothing is listening" in text or "said nothing" in text)
              and "cannot reach the broker" in text, text)
        check("...it falls back to the a2 instead",
              re.search(r"carrying 127\.0\.0\.1:\d+ instead", text) is not None, text)
        check("...and says what it carries, for the machine that summoned it",
              "sidecar: target=127.0.0.1:" in text, text)

        code, text = run_sidecar(["--role", "agent", "--target", "auto",
                                  "--ssh-port", str(ssh_port),
                                  "--broker", "127.0.0.1:1", "--wait-timeout", "1"])
        check("--target auto picks the ssh server when one answers",
              "an SSH server answered" in text and "target=ssh" in text, text)
        check("an ssh target is not cut off for being idle",
              "--idle-timeout is 0" in text, text)

        # ---- 3b. "--target a2" is the a2, not a host named "a2" ------------
        code, text = run_sidecar(["--role", "agent", "--target", "a2",
                                  "--a2", "127.0.0.1:%d" % a2_port,
                                  "--broker", "127.0.0.1:1", "--wait-timeout", "1"])
        check("--target a2 carries the a2 that --a2 names",
              "sidecar: target=127.0.0.1:%d" % a2_port in text
              and "cannot reach the target a2" not in text, text)

        # ---- 4. the bytes go through ---------------------------------------
        broker_log = os.path.join(work, "broker.log")
        with open(broker_log, "wb") as handle:
            procs.append(subprocess.Popen(
                [broker, "--stun-port", str(stun_port), "--signal-port", str(signal_port),
                 "--signal-bind", "127.0.0.1", "--cert-name", "test-broker"],
                stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=work))
        wait_for_log(broker_log, r"fingerprint \(sha256\): [0-9a-f]{64}")
        with open(broker_log, "r", encoding="utf-8", errors="replace") as handle:
            pin = re.search(r"fingerprint \(sha256\): ([0-9a-f]{64})", handle.read())
        if not pin:
            check("the broker starts", False, "no fingerprint")
            return 1

        agent_log = os.path.join(work, "agent.log")
        with open(agent_log, "wb") as handle:
            procs.append(subprocess.Popen(
                [sidecar, "--role", "agent", "--target", "auto",
                 "--ssh-port", str(ssh_port),
                 "--broker", "127.0.0.1:%d" % signal_port,
                 "--stun", "127.0.0.1:%d" % stun_port,
                 "--turn", "127.0.0.1:%d" % stun_port,
                 "--tls-pin", pin.group(1), "--wait-timeout", "60"],
                stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=work))
        text = wait_for_log(agent_log, r"a2_tunnel --role client --session [0-9a-f]+")
        found = re.search(r"--session ([0-9a-f]+)", text)
        if not found:
            check("the agent side hands out a session", False, text[-300:])
            return 1
        session = found.group(1)
        check("the agent side hands out a session", True)
        check("the agent banner says it is ssh", "ssh, 127.0.0.1:%d" % ssh_port in text, text)

        client_log = os.path.join(work, "client.log")
        with open(client_log, "wb") as handle:
            procs.append(subprocess.Popen(
                [sidecar, "--role", "client", "--session", session,
                 "--broker", "127.0.0.1:%d" % signal_port,
                 "--stun", "127.0.0.1:%d" % stun_port,
                 "--turn", "127.0.0.1:%d" % stun_port,
                 "--tls-pin", pin.group(1), "--port", str(client_port)],
                stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=work))
        text = wait_for_log(client_log, r"the data channel is open", seconds=40)
        check("the client opens the data channel", "the data channel is open" in text,
              text[-300:])

        banner = ""
        deadline = time.time() + 25
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", client_port), timeout=3) as conn:
                    banner = conn.recv(64).decode("ascii", "replace")
                break
            except OSError:
                time.sleep(0.5)
        check("the ssh banner comes through the tunnel", banner.startswith("SSH-2.0-"),
              banner)

        text = wait_for_log(client_log, r"the other end is an SSH server", seconds=10)
        check("the client says the far end is ssh", "The far end is SSH" in text, text[-300:])
        check("...and gives the command to use", "ssh -p %d" % client_port in text, text)
    except Exception:
        check("no exception", False, traceback.format_exc())
    finally:
        for proc in procs:
            if proc.poll() is None:
                proc.terminate()
        for proc in procs:
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()

    passed = sum(1 for _, ok, _ in CHECKS if ok)
    print("\n%d/%d checks passed" % (passed, len(CHECKS)))
    return 0 if passed == len(CHECKS) else 1


if __name__ == "__main__":
    sys.exit(main())
