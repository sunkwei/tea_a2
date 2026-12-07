# -*- coding: utf-8 -*-
"""A peer that connects and says nothing must not take the broker down.

The broker does the TLS handshake for every connection. That handshake used to
happen **in the accept loop**, so one silent peer -- a scanner, a stalled NAT,
anything that opens a socket and then says nothing -- stopped the broker from
accepting anybody else: the signalling *and* the MQTT channel died together,
and the only symptom from the outside was "the handshake times out".

The handshake now happens in the peer's own thread and has a deadline
(``--handshake-timeout``).

What this pins down:

  1. a silent peer does not stop the broker from serving the next one;
  2. the silent peer is dropped when the deadline passes (no thread is held);
  3. many handshakes at the same time all succeed -- the random generator is
     shared by every session and mbedTLS' CTR-DRBG is **not** thread-safe, so
     without a lock the ServerHello gets corrupted and the client hangs up.

    python3 tests/smoke_broker_handshake.py [build-dir]

Local only: a throwaway broker in a temp directory, no TURN traffic.
"""
import os
import random
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "sched"))

# The shared platform gate: what this platform is, and how a test that
# does not apply here says so instead of failing.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import skip  # noqa: E402
from mqtt_cli import MqttClient  # noqa: E402  (the CLI's own client)

results = []


def check(name, ok, detail=""):
    results.append((name, bool(ok)))
    print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if (detail and not ok) else ""))


def find_binary(build, name):
    for candidate in (os.path.join(build, "bin", name + ".exe"), os.path.join(build, "bin", name),
                      os.path.join(build, name + ".exe"), os.path.join(build, name)):
        if os.path.isfile(candidate):
            return candidate
    return ""


def find_build(argument):
    """Where the broker binary is. The suite hands every test the agent
    binary; the broker sits next to it in the same build directory."""
    if os.path.isdir(argument):
        return os.path.abspath(argument)
    parent = os.path.dirname(os.path.abspath(argument))
    if os.path.basename(parent) == "bin":
        return os.path.dirname(parent)
    return os.path.join(REPO_ROOT, "build")


def free_port(low=0, high=0):
    for _ in range(200):
        if high:
            port = random.randint(low, high)
        else:
            s = socket.socket()
            try:
                s.bind(("127.0.0.1", 0))
                port = s.getsockname()[1]
            finally:
                s.close()
            return port
        s = socket.socket()
        try:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind(("0.0.0.0", port))
            return port
        except OSError:
            continue
        finally:
            s.close()
    raise RuntimeError("no free port")


def add_accounts(db):
    """The MQTT accounts live in the broker's own database; it reads it on
    every CONNECT, so they can be added while it runs."""
    conn = sqlite3.connect(db)
    try:
        for user, password, role in (("zonekey", "pwk", "operator"), ("dev", "pwd", "device")):
            conn.execute("INSERT OR REPLACE INTO mqtt_accounts(user, pass, role, enabled) "
                         "VALUES(?,?,?,1)", (user, password, role))
        conn.commit()
    except sqlite3.OperationalError as exc:
        conn.close()
        raise RuntimeError("the broker did not make its account table (%s) - "
                           "it probably did not start" % exc)
    conn.close()


def connect_operator(port, name):
    """A real MQTT client: it does the TLS handshake and reads the CONNACK."""
    client = MqttClient("127.0.0.1", port, "zonekey", "pwk", name)
    client.connect()
    return client


def main():
    build = find_build(sys.argv[1] if len(sys.argv) > 1 else "")
    broker = find_binary(build, "a2_broker")
    if not broker:
        skip("no a2_broker in %s" % build)

    work = tempfile.mkdtemp(prefix="smoke-broker-handshake-")
    home = os.path.join(work, "home")
    os.makedirs(home)
    db = os.path.join(work, "a2_broker.db")
    env = dict(os.environ)
    env["HOME"] = home
    env["TEA_AGENT_HOME"] = home

    port = free_port(20000, 32000)
    stun = free_port(20000, 32000)
    relay = free_port(49200, 65400)
    log_path = os.path.join(work, "broker.log")

    def broker_text():
        try:
            with open(log_path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except (IOError, OSError):
            return ""

    def start(extra):
        args = [broker, "--mqtt", "--signal-port", str(port), "--stun-port", str(stun),
                "--max-peer-pair", "4", "--relay-begin", str(relay),
                "--relay-end", str(relay + 16), "--turn-db", db]
        args += extra
        handle = open(log_path, "wb")
        proc = subprocess.Popen(args, stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=work)
        deadline = time.time() + 20
        while time.time() < deadline:
            if "signalling on tcp/%d" % port in broker_text():
                return proc, True
            if proc.poll() is not None:
                return proc, False
            time.sleep(0.2)
        return proc, False

    # A broker that does not know --handshake-timeout (an older one) refuses
    # to start; then there is no deadline and the peer is never dropped.
    proc, up = start(["--handshake-timeout", "3"])
    has_deadline = up
    if not up:
        proc = subprocess.Popen([broker, "--mqtt", "--signal-port", str(port),
                                 "--stun-port", str(stun), "--max-peer-pair", "4",
                                 "--relay-begin", str(relay), "--relay-end", str(relay + 16),
                                 "--turn-db", db],
                                stdout=open(log_path, "wb"), stderr=subprocess.STDOUT,
                                env=env, cwd=work)
        deadline = time.time() + 20
        while time.time() < deadline:
            if "signalling on tcp/%d" % port in broker_text():
                up = True
                break
            time.sleep(0.2)

    try:
        if not up:
            check("the broker starts", False, broker_text()[-400:])
            return 1
        add_accounts(db)

        # ---- 1. a silent peer must not block the next one ------------------
        silent = socket.create_connection(("127.0.0.1", port), timeout=10)
        time.sleep(0.5)
        answered = None
        try:
            client = connect_operator(port, "probe-after-silent")
            client.close()
            answered = "ok"
        except Exception as exc:  # noqa: BLE001
            answered = "%s: %s" % (type(exc).__name__, exc)
        check("the broker still serves somebody after a silent peer", answered == "ok", answered)

        # ---- 2. the silent peer is dropped when the deadline passes ---------
        silent.settimeout(12)
        dropped = False
        try:
            data = silent.recv(16)
            dropped = data == b""
        except socket.timeout:
            dropped = False
        except OSError:
            dropped = True
        check("the silent peer is dropped after the handshake timeout", dropped,
              "the connection is still open (the broker has no deadline?)")
        silent.close()
        check("the broker says why it dropped the peer",
              "handshake" in broker_text(), broker_text()[-300:])

        # ---- 3. many handshakes at the same time ---------------------------
        # The random generator is shared by every session: without a lock the
        # ServerHello gets corrupted and the client hangs up.
        count = 8
        outcome = [None] * count
        barrier = threading.Barrier(count)

        def one(index):
            barrier.wait()
            try:
                client = connect_operator(port, "probe-parallel-%d" % index)
                client.close()
                outcome[index] = "ok"
            except Exception as exc:  # noqa: BLE001
                outcome[index] = "%s: %s" % (type(exc).__name__, exc)

        threads = [threading.Thread(target=one, args=(i,)) for i in range(count)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(40)
        good = sum(1 for item in outcome if item == "ok")
        check("%d handshakes at the same time all succeed" % count, good == count,
              "%d/%d: %s" % (good, count, outcome))

        # ---- 4. and the broker is still healthy afterwards ------------------
        healthy = None
        try:
            client = connect_operator(port, "probe-at-the-end")
            client.close()
            healthy = "ok"
        except Exception as exc:  # noqa: BLE001
            healthy = "%s: %s" % (type(exc).__name__, exc)
        check("the broker is still healthy at the end", healthy == "ok", healthy)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.kill()

    failed = [name for name, ok in results if not ok]
    print("\n%d checks, %d failed" % (len(results), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
