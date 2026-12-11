# -*- coding: utf-8 -*-
"""A device may carry a description for people: --mqtt_show_name.

The registration name (<name>@<ipv4>-<mac>) stays what it is - the thing
the topics, the ACL and the zone are matched by. The description is free
text (Chinese included) and exists only so that an operator who lists the
devices can tell them apart.

What this pins down:

  * tea_agent takes --mqtt_show_name and puts it into the registration,
    and the registration name itself does not change;
  * a device that does not set it registers exactly as before (no field);
  * a description with a control character is refused;
  * the broker stores the description (mqtt_devices.show_name);
  * the record the broker publishes itself when a device goes away keeps
    the description (it replaces the retained registration);
  * mqtt_cli list prints it in a SHOW column and leaves that column empty
    for a device that has none; --json carries it too.

    python3 tests/smoke_mqtt_show_name.py [build-dir | a2_broker binary]

Local only: a throwaway broker, two throwaway device clients and one
throwaway agent in a temp directory. No TURN traffic.
"""
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "sched"))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from smoke_mqtt_account_admin import (Broker, free_port, make_book,  # noqa: E402
                                      resolve_binary)
from mqtt_cli import MqttClient  # noqa: E402  (the CLI's own client)

results = []

SHOW = "车间一号机（测试）"
AGENT_SHOW = "二车间 3 号机"
DEVICE_A = "va@10.0.0.5-aabbccddeeff"
DEVICE_B = "vb@10.0.0.6-001122334455"


def check(name, ok, detail=""):
    results.append((name, bool(ok)))
    print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if (detail and not ok) else ""))


def resolve_pair(argument):
    """The broker and the agent next to it (the suite hands one build)."""
    broker = resolve_binary(argument)
    if not broker:
        return "", ""
    directory = os.path.dirname(broker)
    for name in ("tea_agent", "tea_agent.exe"):
        candidate = os.path.join(directory, name)
        if os.path.isfile(candidate):
            return broker, candidate
    return broker, ""


def registration(client_id, show_name=None):
    data = {
        "name": client_id,
        "version": "1.2.3",
        "ip": "10.0.0.5",
        "mac": "aabbccddeeff",
        "port": 8383,
        "oper_name": "zonekey",
        "actions": ["tunnel.start", "tunnel.stop", "status"],
        "online": True,
        "ts": int(time.time()),
    }
    if show_name is not None:
        data["show_name"] = show_name
    return json.dumps(data, ensure_ascii=False)


def device_register(port, client_id, payload):
    """A device that logs in and keeps its retained registration."""
    client = MqttClient("127.0.0.1", port, "va", "vapw", client_id)
    client.connect()
    client.publish("mt_register/" + client_id, payload, qos=1, retain=True)
    time.sleep(1.0)
    return client


def read_show_name(db, client_id):
    """The stored description: None when the row is not there, the column is
    not there (an older broker) or the value is NULL."""
    conn = sqlite3.connect(db)
    try:
        row = conn.execute("select show_name from mqtt_devices where client_id = ?",
                           (client_id,)).fetchone()
        return row[0] if row else None
    except sqlite3.OperationalError:
        return None
    finally:
        conn.close()


def read_row_by_prefix(db, prefix):
    conn = sqlite3.connect(db)
    try:
        return conn.execute(
            "select client_id, show_name from mqtt_devices where client_id like ?",
            (prefix + "@%",)).fetchone()
    except sqlite3.OperationalError:
        return None
    finally:
        conn.close()


def run_list(port, extra=()):
    # --broker/--user/--pass belong to the main parser: they go before "list".
    cmd = [sys.executable, os.path.join(REPO_ROOT, "sched", "mqtt_cli.py"),
           "--broker", "127.0.0.1:%d" % port, "--user", "zonekey", "--pass", "zkpw", "list"]
    cmd += list(extra)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out, _ = proc.communicate(timeout=60)
    return proc.returncode, out.decode("utf-8", "replace")


def write_provider_config(work):
    config = os.path.join(work, "provider.yaml")
    with open(config, "w", encoding="utf-8") as handle:
        handle.write("""version: 1
providers:
  mock:
    api_url: http://127.0.0.1:1
    api_key: sk-test
    default_model: m
    models:
      m:
        max_context_tokens: 32768
        max_output_tokens: 4096
""")
    return config


def free_local_port():
    """A port the agent can listen on. Asking the kernel for one avoids the
    broker's own ports, which a wildcard probe with SO_REUSEADDR does not
    see."""
    import socket
    probe = socket.socket()
    try:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]
    finally:
        probe.close()


def start_agent(binary, home, work, broker_port, name, show_name=None):
    """Start an agent; retry with another port when it cannot listen."""
    proc = None
    log = os.path.join(work, "%s.log" % name)
    for _ in range(3):
        a2_port = free_local_port()
        args = [binary, "--config", write_provider_config(work), "--tea-home", home,
                "--host", "127.0.0.1", "--port", str(a2_port), "--no-console", "--log-file", log,
                "--mqtt", "127.0.0.1:%d" % broker_port, "--mqtt_user", "va", "--mqtt_pass", "vapw",
                "--mqtt_name", name, "--mqtt_oper_name", "zonekey",
                "--tunnel-broker", "127.0.0.1:%d" % broker_port, "--mqtt_idle_timeout", "30"]
        if show_name is not None:
            args += ["--mqtt_show_name", show_name]
        env = dict(os.environ)
        env["HOME"] = home
        env["TEA_AGENT_HOME"] = home
        handle = open(log, "wb")
        proc = subprocess.Popen(args, stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=work)
        time.sleep(2.5)
        with open(log, "r", encoding="utf-8", errors="replace") as reader:
            if "cannot listen" not in reader.read():
                return proc, log
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=10)
    return proc, log


def main():
    broker_binary, agent_binary = resolve_pair(sys.argv[1] if len(sys.argv) > 1 else "")
    if not broker_binary:
        print("FAIL no a2_broker binary (pass the build dir or the binary)")
        return 1
    print("broker binary: %s" % broker_binary)

    work = tempfile.mkdtemp(prefix="mqtt-show-name-")
    home = os.path.join(work, "home")
    os.makedirs(home)
    db = os.path.join(work, "a2_broker.db")
    make_book(db, [("zonekey", "zkpw", "operator"), ("va", "vapw", "device")])
    broker = Broker(broker_binary, db, home, work)
    devices = []
    agents = []
    try:
        started = broker.start()
        check("the throwaway broker starts", started, broker.log()[-800:])
        if not started:
            raise SystemExit(1)

        # ---- 1. a device with a description -------------------------------
        devices.append(device_register(broker.port, DEVICE_A, registration(DEVICE_A, SHOW)))
        stored = read_show_name(db, DEVICE_A)
        check("the broker stores the description", stored == SHOW, stored)

        code, out = run_list(broker.port)
        check("mqtt_cli list prints the SHOW column", code == 0 and "SHOW" in out, (code, out))
        check("mqtt_cli list shows the description",
              code == 0 and SHOW in out and DEVICE_A in out, (code, out))

        code, out = run_list(broker.port, ["--json"])
        try:
            listed = json.loads(out)
        except ValueError:
            listed = []
        entry = [d for d in listed if d.get("name") == DEVICE_A]
        check("--json carries the description",
              code == 0 and entry and entry[0].get("show_name") == SHOW, (code, out))

        # ---- 2. a device without one --------------------------------------
        devices.append(device_register(broker.port, DEVICE_B, registration(DEVICE_B)))
        stored = read_show_name(db, DEVICE_B)
        check("a device without a description stores none", stored in (None, ""), stored)
        code, out = run_list(broker.port, ["--json"])
        try:
            listed = json.loads(out)
        except ValueError:
            listed = []
        entry = [d for d in listed if d.get("name") == DEVICE_B]
        check("a device without a description lists with an empty one",
              code == 0 and entry and not entry[0].get("show_name"), (code, out))

        # ---- 3. the broker's own record when a device goes away ----------
        devices[0].close()
        time.sleep(1.5)
        code, out = run_list(broker.port, ["--all", "--json"])
        try:
            listed = json.loads(out)
        except ValueError:
            listed = []
        entry = [d for d in listed if d.get("name") == DEVICE_A]
        check("the offline record keeps the description",
              code == 0 and entry and entry[0].get("show_name") == SHOW, (code, out))
        check("the device is reported offline",
              code == 0 and entry and not entry[0].get("online"), (code, out))

        # ---- 4. tea_agent itself -----------------------------------------
        if not agent_binary:
            check("there is a tea_agent next to the broker", False, broker_binary)
        else:
            # The flag must not change the registration name.
            proc = subprocess.Popen(
                [agent_binary, "--config", write_provider_config(work), "--tea-home", home,
                 "--mqtt", "127.0.0.1:1", "--mqtt_user", "va", "--mqtt_pass", "vapw",
                 "--mqtt_name", "probe", "--mqtt_show_name", SHOW, "--print-registration"],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=dict(os.environ, HOME=home,
                                                                          TEA_AGENT_HOME=home),
                cwd=work)
            out, _ = proc.communicate(timeout=60)
            out = out.decode("utf-8", "replace")
            check("--print-registration still prints the plain registration name",
                  proc.returncode == 0 and out.strip().startswith("probe@"), (proc.returncode, out))
            check("the description never becomes part of the name", SHOW not in out, out)

            agent, log = start_agent(agent_binary, home, work, broker.port,
                                     "agentdev", AGENT_SHOW)
            agents.append((agent, log))
            deadline = time.time() + 30
            row = None
            while time.time() < deadline and agent.poll() is None:
                row = read_row_by_prefix(db, "agentdev")
                if row:
                    break
                time.sleep(0.4)
            check("tea_agent registers with its description",
                  row is not None and row[1] == AGENT_SHOW, (row, log and open(log).read()[-800:]))
            check("the agent's registration name is still <name>@<ip>-<mac>",
                  row is not None and row[0].startswith("agentdev@") and AGENT_SHOW not in row[0], row)
            agent.terminate()
            try:
                agent.wait(timeout=10)
            except subprocess.TimeoutExpired:
                agent.kill()
                agent.wait(timeout=10)

            # A description with a control character is refused.
            agent, log = start_agent(agent_binary, home, work, broker.port,
                                     "baddev", "bad\nname")
            agents.append((agent, log))
            time.sleep(6)
            agent.terminate()
            try:
                agent.wait(timeout=10)
            except subprocess.TimeoutExpired:
                agent.kill()
                agent.wait(timeout=10)
            with open(log, "r", encoding="utf-8", errors="replace") as handle:
                text = handle.read()
            check("a description with a control character is refused",
                  "error: --mqtt_show_name" in text, text[-600:])
            check("such a device does not register", read_row_by_prefix(db, "baddev") is None)
    finally:
        for client in devices:
            try:
                client.close()
            except Exception:
                pass
        for agent, _ in agents:
            if agent.poll() is None:
                agent.terminate()
                try:
                    agent.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    agent.kill()
        broker.stop()

    failed = [name for name, ok in results if not ok]
    print("\n%d/%d passed" % (len(results) - len(failed), len(results)))
    if failed:
        print("failed: " + ", ".join(failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
