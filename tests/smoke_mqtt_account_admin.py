# -*- coding: utf-8 -*-
"""The MQTT account commands of a2_broker: create, remove, change, list.

The accounts live in the broker's account book (a2_broker.db). They used to
be managed with hand-written SQL, which is how an operator once lost an
account by typing a column that does not exist. The four commands are now
the way in, and this pins down what each of them does - and what it refuses:

  * ``list_users`` lists every account; ``--role`` narrows it to one role;
  * the listing shows where the password is kept, never the password or
    its hash;
  * listing and removing never make an account book: a path that is not
    there is an error, not an empty result;
  * ``rm_user`` removes the account, and the account cannot log in any more
    (the broker reads the book on every CONNECT, so nothing is restarted);
  * ``rm_user`` refuses an account that is not there;
  * ``rm_user`` refuses the last operator account, and an operator account
    that still has devices in its zone, unless ``--force``;
  * ``rm_user`` works on a book no broker of this build prepared: removing
    an account cannot open the door an emptied password would;
  * the role of an account cannot be changed - ``ch_pass`` refuses a role
    and ``add_user`` refuses an account that exists;
  * ``ch_pass`` still changes the password, and only the hash is stored.

    python3 tests/smoke_mqtt_account_admin.py [build-dir | a2_broker binary]

Local only: throwaway books in a temp directory and one throwaway broker
for the login checks. No TURN traffic.
"""
import hashlib
import os
import random
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "sched"))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mqtt_cli import MqttClient, MqttError  # noqa: E402  (the CLI's own client)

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


def resolve_binary(argument):
    """A path that names the broker itself is taken as it is (that is how a
    baseline run points at the binary of an older build)."""
    if argument and os.path.isfile(argument) and os.path.basename(argument).startswith("a2_broker"):
        return os.path.abspath(argument)
    return find_binary(find_build(argument) if argument else os.path.join(REPO_ROOT, "build"),
                       "a2_broker")


def free_port(low, high):
    for _ in range(200):
        port = random.randint(low, high)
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


def md5(text):
    return hashlib.md5(text.encode("utf-8")).hexdigest()


def make_book(path, accounts, version=1, hashed=True, devices=None):
    """An account book as a broker of this build leaves it: the passwords
    are hashes, the version is recorded. `hashed=False` writes the book an
    older broker wrote (no hash column, plain passwords, version 0)."""
    conn = sqlite3.connect(path)
    try:
        if hashed:
            conn.execute(
                "create table mqtt_accounts ("
                " id INTEGER PRIMARY KEY, user TEXT NOT NULL UNIQUE, pass TEXT NOT NULL,"
                " hash_pass TEXT, role TEXT NOT NULL, device_name TEXT,"
                " enabled INTEGER NOT NULL DEFAULT 1, note TEXT, created_at TEXT)")
        else:
            conn.execute(
                "create table mqtt_accounts ("
                " id INTEGER PRIMARY KEY, user TEXT NOT NULL UNIQUE, pass TEXT NOT NULL,"
                " role TEXT NOT NULL, device_name TEXT,"
                " enabled INTEGER NOT NULL DEFAULT 1, note TEXT, created_at TEXT)")
        for user, password, role in accounts:
            if hashed:
                conn.execute(
                    "insert into mqtt_accounts(user, pass, hash_pass, role, enabled, created_at)"
                    " values(?, '', ?, ?, 1, '2026-12-11T00:00:00Z')",
                    (user, md5(password), role))
            else:
                conn.execute(
                    "insert into mqtt_accounts(user, pass, role, enabled, created_at)"
                    " values(?, ?, ?, 1, '2026-12-11T00:00:00Z')",
                    (user, password, role))
        if devices is not None:
            conn.execute(
                "create table mqtt_devices ("
                " client_id TEXT PRIMARY KEY, account TEXT, ip TEXT, mac TEXT, version TEXT,"
                " port INTEGER, oper_name TEXT, online INTEGER NOT NULL DEFAULT 0,"
                " first_seen TEXT, last_seen TEXT)")
            for client_id, account, oper_name in devices:
                conn.execute(
                    "insert into mqtt_devices(client_id, account, oper_name)"
                    " values(?, ?, ?)", (client_id, account, oper_name))
        conn.execute("PRAGMA user_version = %d" % version)
        conn.commit()
    finally:
        conn.close()


def has_hash_column(db):
    """Does the book have the hash column? An old book does not."""
    conn = sqlite3.connect(db)
    try:
        rows = conn.execute("PRAGMA table_info(mqtt_accounts)").fetchall()
    finally:
        conn.close()
    return any(row[1] == "hash_pass" for row in rows)


def read_row(db, user):
    """The account row as it is on disk. A book an older broker wrote has no
    hash column at all, so the query follows the shape the book has."""
    conn = sqlite3.connect(db)
    try:
        if has_hash_column(db):
            return conn.execute(
                "select pass, COALESCE(hash_pass, ''), role, enabled from mqtt_accounts"
                " where user = ?", (user,)).fetchone()
        return conn.execute(
            "select pass, '', role, enabled from mqtt_accounts where user = ?",
            (user,)).fetchone()
    finally:
        conn.close()


def read_users(db):
    conn = sqlite3.connect(db)
    try:
        return [row[0] for row in conn.execute("select user from mqtt_accounts order by user")]
    finally:
        conn.close()


def run_cli(binary, args, cwd):
    proc = subprocess.Popen([binary] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            cwd=cwd)
    out, _ = proc.communicate(timeout=60)
    return proc.returncode, out.decode("utf-8", "replace")


class Broker(object):
    """A throwaway broker on ports of its own."""

    def __init__(self, binary, db, home, work):
        self.binary = binary
        self.db = db
        self.home = home
        self.work = work
        self.port = free_port(20000, 32000)
        self.stun_port = free_port(20000, 32000)
        self.relay = free_port(49200, 65400)
        self.log_path = os.path.join(work, "broker-%d.log" % self.port)
        self.proc = None

    def start(self):
        env = dict(os.environ)
        env["HOME"] = self.home
        env["TEA_AGENT_HOME"] = self.home
        handle = open(self.log_path, "wb")
        self.proc = subprocess.Popen(
            [self.binary, "--mqtt", "--signal-port", str(self.port),
             "--stun-port", str(self.stun_port), "--max-peer-pair", "4",
             "--relay-begin", str(self.relay), "--relay-end", str(self.relay + 16),
             "--turn-db", self.db],
            stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=self.work)
        deadline = time.time() + 25
        while time.time() < deadline:
            if self.proc.poll() is not None:
                return False
            if "signalling on tcp/%d" % self.port in self.log():
                return True
            time.sleep(0.3)
        return False

    def log(self):
        try:
            with open(self.log_path, "r", encoding="utf-8", errors="replace") as handle:
                return handle.read()
        except (IOError, OSError):
            return ""

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=10)

    def login(self, user, password, client_id="probe"):
        """Connect and report what the broker answered."""
        try:
            client = MqttClient("127.0.0.1", self.port, user, password, client_id)
            client.connect()
            client.close()
            return 0, ""
        except MqttError as exc:
            return -1, str(exc)


def main():
    binary = resolve_binary(sys.argv[1] if len(sys.argv) > 1 else "")
    if not binary:
        print("FAIL no a2_broker binary (pass the build dir or the binary)")
        return 1
    print("broker binary: %s" % binary)

    work = tempfile.mkdtemp(prefix="mqtt-account-admin-")
    home = os.path.join(work, "home")
    os.makedirs(home)
    brokers = []
    try:
        # ---- 1. list_users: every account, and --role narrows it -----------
        db = os.path.join(work, "list.db")
        make_book(db, [("zonekey", "zkpw", "operator"), ("va", "vapw", "device"),
                       ("sunkw", "skpw", "operator")])
        code, out = run_cli(binary, ["list_users", "--turn-db", db], work)
        check("list_users lists every account",
              code == 0 and "zonekey" in out and "va" in out and "sunkw" in out, (code, out))
        check("list_users shows the roles",
              "operator" in out and "device" in out, out)
        check("list_users never shows the password or its hash",
              "zkpw" not in out and md5("zkpw") not in out and "vapw" not in out, out)
        check("list_users says where the password is kept", "md5" in out, out)

        code, out = run_cli(binary, ["list_users", "--role", "device", "--turn-db", db], work)
        check("--role device lists only the device accounts",
              code == 0 and "va" in out and "zonekey" not in out and "sunkw" not in out,
              (code, out))
        code, out = run_cli(binary, ["list_users", "--role", "operator", "--turn-db", db], work)
        check("--role operator lists only the operator accounts",
              code == 0 and "zonekey" in out and "sunkw" in out and "va" not in out, (code, out))
        code, out = run_cli(binary, ["list_users", "--role=operator", "--turn-db", db], work)
        check("--role=operator works too", code == 0 and "sunkw" in out, (code, out))
        code, out = run_cli(binary, ["list_users", "--role", "admin", "--turn-db", db], work)
        check("an unknown role is refused", code == 2 and "role" in out, (code, out))

        # ---- 2. listing never makes a book --------------------------------
        missing = os.path.join(work, "no-such-book.db")
        code, out = run_cli(binary, ["list_users", "--turn-db", missing], work)
        check("listing a path that is not there is an error",
              code == 1 and "no account book" in out, (code, out))
        check("listing did not create the file", not os.path.exists(missing))

        empty = os.path.join(work, "empty.db")
        open(empty, "wb").close()
        code, out = run_cli(binary, ["list_users", "--turn-db", empty], work)
        check("a file without the accounts table lists nothing",
              code == 0 and "no MQTT accounts" in out, (code, out))

        # ---- 3. create, and the role cannot be changed --------------------
        db = os.path.join(work, "create.db")
        make_book(db, [("zonekey", "zkpw", "operator")])
        code, out = run_cli(binary, ["add_user", "va", "vapw", "device", "--turn-db", db], work)
        row = read_row(db, "va")
        check("add_user creates the account with its role",
              code == 0 and row is not None and row[2] == "device" and row[0] == "", (code, row))
        check("add_user stores only the hash", row is not None and row[1] == md5("vapw"), row)

        code, out = run_cli(binary, ["add_user", "va", "other", "operator", "--turn-db", db], work)
        row = read_row(db, "va")
        check("add_user refuses an account that exists (no role change)",
              code == 1 and "exists already" in out and row[2] == "device" and row[1] == md5("vapw"),
              (code, out, row))

        code, out = run_cli(binary, ["ch_pass", "va", "newpw", "--turn-db", db], work)
        row = read_row(db, "va")
        check("ch_pass changes the password",
              code == 0 and row[1] == md5("newpw") and row[0] == "", (code, row))

        code, out = run_cli(binary, ["ch_pass", "va", "third", "operator", "--turn-db", db], work)
        row = read_row(db, "va")
        check("ch_pass refuses a role argument",
              code == 2 and "role" in out and row[1] == md5("newpw") and row[2] == "device",
              (code, out, row))
        code, out = run_cli(binary, ["ch_pass", "va", "third", "--role", "operator",
                                     "--turn-db", db], work)
        row = read_row(db, "va")
        check("ch_pass refuses --role",
              code == 2 and "role" in out and row[1] == md5("newpw"), (code, out, row))

        # ---- 4. rm_user: removes, and refuses what is not there -----------
        code, out = run_cli(binary, ["rm_user", "va", "--turn-db", db], work)
        check("rm_user removes the account", code == 0 and read_row(db, "va") is None, (code, out))
        check("rm_user says what it removed", "removed" in out and "device" in out, out)
        code, out = run_cli(binary, ["rm_user", "va", "--turn-db", db], work)
        check("rm_user refuses an account that is not there",
              code == 1 and "no MQTT account" in out, (code, out))

        missing = os.path.join(work, "no-such-book-2.db")
        code, out = run_cli(binary, ["rm_user", "va", "--turn-db", missing], work)
        check("removing from a path that is not there is an error",
              code == 1 and "no account book" in out, (code, out))
        check("removing did not create the file", not os.path.exists(missing))

        # ---- 5. rm_user: the guards --------------------------------------
        db = os.path.join(work, "guards.db")
        make_book(db, [("zonekey", "zkpw", "operator"), ("sunkw", "skpw", "operator"),
                       ("va", "vapw", "device")],
                  devices=[("va@10.0.0.5", "va", "sunkw"), ("old@10.0.0.9", "va", "zonekey")])
        code, out = run_cli(binary, ["rm_user", "sunkw", "--turn-db", db], work)
        check("rm_user refuses an operator that still has devices in its zone",
              code == 1 and "refusing" in out and "zone" in out, (code, out))
        check("the refused account is still there", read_row(db, "sunkw") is not None)
        code, out = run_cli(binary, ["rm_user", "sunkw", "--force", "--turn-db", db], work)
        check("--force removes it anyway",
              code == 0 and read_row(db, "sunkw") is None, (code, out))
        check("the forced removal says what the zone loses", "zone" in out, out)

        db = os.path.join(work, "last.db")
        make_book(db, [("zonekey", "zkpw", "operator"), ("va", "vapw", "device")],
                  devices=[("va@10.0.0.5", "va", "zonekey")])
        code, out = run_cli(binary, ["rm_user", "zonekey", "--turn-db", db], work)
        check("rm_user refuses the last operator account",
              code == 1 and "last operator" in out, (code, out))
        check("the last operator is still there", read_row(db, "zonekey") is not None)
        code, out = run_cli(binary, ["rm_user", "zonekey", "--force", "--turn-db", db], work)
        check("--force removes the last operator too",
              code == 0 and read_row(db, "zonekey") is None, (code, out))

        code, out = run_cli(binary, ["rm_user", "va", "--turn-db", db], work)
        check("a device account is removed without a guard",
              code == 0 and read_row(db, "va") is None, (code, out))

        # ---- 6. rm_user on a book no broker of this build prepared -------
        db = os.path.join(work, "old.db")
        make_book(db, [("zonekey", "zkpw", "operator"), ("va", "vapw", "device")],
                  version=0, hashed=False)
        code, out = run_cli(binary, ["ch_pass", "va", "newpw", "--turn-db", db], work)
        check("ch_pass still refuses a book it did not prepare",
              code == 1 and "not prepared by this build" in out, (code, out))
        code, out = run_cli(binary, ["rm_user", "va", "--turn-db", db], work)
        check("rm_user works on such a book (removing cannot empty a password)",
              code == 0 and read_row(db, "va") is None, (code, out))
        code, out = run_cli(binary, ["list_users", "--turn-db", db], work)
        check("list_users reads such a book too",
              code == 0 and "zonekey" in out and "clear" in out, (code, out))

        # ---- 7. the broker sees it without a restart ---------------------
        db = os.path.join(work, "live.db")
        make_book(db, [("zonekey", "zkpw", "operator"), ("va", "vapw", "device")])
        broker = Broker(binary, db, home, work)
        brokers.append(broker)
        started = broker.start()
        check("the throwaway broker starts", started, broker.log()[-800:])
        if started:
            code, detail = broker.login("va", "vapw")
            check("the account logs in while it exists", code == 0, detail)

            code, out = run_cli(binary, ["rm_user", "va", "--turn-db", db], work)
            check("rm_user works while the broker runs", code == 0, (code, out))
            code, detail = broker.login("va", "vapw", client_id="probe2")
            check("the removed account cannot log in any more (no restart)", code != 0, detail)

            code, out = run_cli(binary, ["add_user", "vb", "vbpw", "device", "--turn-db", db], work)
            check("add_user works while the broker runs", code == 0, (code, out))
            code, detail = broker.login("vb", "vbpw", client_id="probe3")
            check("the new account logs in at once", code == 0, detail)

            code, out = run_cli(binary, ["ch_pass", "vb", "changed", "--turn-db", db], work)
            check("ch_pass works while the broker runs", code == 0, (code, out))
            code, detail = broker.login("vb", "changed", client_id="probe4")
            check("the new password works at once", code == 0, detail)
            code, detail = broker.login("vb", "vbpw", client_id="probe5")
            check("the old password no longer works", code != 0, detail)
            broker.stop()
    finally:
        for broker in brokers:
            broker.stop()

    failed = [name for name, ok in results if not ok]
    print("\n%d/%d passed" % (len(results) - len(failed), len(results)))
    if failed:
        print("failed: " + ", ".join(failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
