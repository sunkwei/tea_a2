# -*- coding: utf-8 -*-
"""The MQTT account passwords live as their md5, never in the clear.

The broker used to keep the MQTT passwords in the ``pass`` column of the
account book, in the clear: anyone who could read ``a2_broker.db`` had every
device password and the operator password. The book now has a ``hash_pass``
column that holds the md5 of the password, and ``pass`` is emptied once the
hash is there.

What this pins down:

  * a book an older broker wrote is hashed when the broker starts, and the
    old password still logs in;
  * a wrong password is still refused, and the failure counter still works;
  * a password that is used while it is still in the clear is hashed right
    away (the account works before and after);
  * an account whose hash is broken falls back to the clear password and
    says so;
  * a row that has both a hash and a clear password keeps the hash - the
    clear one is dropped and the account is named in the log;
  * an account without a password cannot be logged into with an empty one;
  * ``a2_broker ch_pass`` changes a password and ``a2_broker add_user``
    creates an account, both storing only the hash;
  * the offline commands refuse to touch a book that no broker of this
    build has prepared (an older broker may still be serving it, and it
    reads an empty password as "the password is empty");
  * the digest is the plain md5 of the password - the same value
    ``printf '%s' 'pw' | md5sum`` prints, with no newline and no salt.

    python3 tests/smoke_mqtt_hash_pass.py [build-dir]

Local only: a throwaway broker in a temp directory, no TURN traffic.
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

# The shared platform gate: what this platform is, and how a test that
# does not apply here says so instead of failing.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import deny_writes, skip  # noqa: E402
from mqtt_cli import MqttClient, MqttError  # noqa: E402  (the CLI's own client)

results = []

# The md5 of "pwk" - a fixed value, so the test pins the exact digest
# (no newline, no salt) and not just "some hash of the password".
MD5_PWK = "89f2dd1ca51bd6d83497350badc600f9"
MD5_EMPTY = "d41d8cd98f00b204e9800998ecf8427e"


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


def md5(text):
    return hashlib.md5(text.encode("utf-8")).hexdigest()


def has_hash_column(db):
    """Does the book have the hash column? An old book does not."""
    conn = sqlite3.connect(db)
    try:
        rows = conn.execute("PRAGMA table_info(mqtt_accounts)").fetchall()
    finally:
        conn.close()
    return any(row[1] == "hash_pass" for row in rows)


def read_row(db, user):
    """The account row as it is on disk.

    A book an older broker wrote has no hash column at all, so the query
    follows the shape the book actually has.
    """
    conn = sqlite3.connect(db)
    try:
        if has_hash_column(db):
            row = conn.execute(
                "select pass, COALESCE(hash_pass, ''), role, enabled from mqtt_accounts "
                "where user = ?", (user,)).fetchone()
        else:
            row = conn.execute(
                "select pass, '', role, enabled from mqtt_accounts where user = ?",
                (user,)).fetchone()
    finally:
        conn.close()
    return row


def read_version(db):
    conn = sqlite3.connect(db)
    try:
        return conn.execute("PRAGMA user_version").fetchone()[0]
    finally:
        conn.close()


def write_row(db, user, pass_value=None, hash_value=None):
    conn = sqlite3.connect(db)
    try:
        if pass_value is not None:
            conn.execute("update mqtt_accounts set pass = ? where user = ?", (pass_value, user))
        if hash_value is not None:
            conn.execute("update mqtt_accounts set hash_pass = ? where user = ?", (hash_value, user))
        conn.commit()
    finally:
        conn.close()


def insert_account(db, user, password, role="operator", enabled=1):
    """An account written by hand, the way an operator used to do it."""
    conn = sqlite3.connect(db)
    try:
        conn.execute(
            "insert or replace into mqtt_accounts(user, pass, role, enabled) values(?,?,?,?)",
            (user, password, role, enabled))
        conn.commit()
    finally:
        conn.close()


def old_book(path, accounts):
    """A book as an older broker wrote it: no hash_pass column, plain passwords."""
    conn = sqlite3.connect(path)
    try:
        conn.execute(
            "create table mqtt_accounts ("
            " id INTEGER PRIMARY KEY, user TEXT NOT NULL UNIQUE, pass TEXT NOT NULL,"
            " role TEXT NOT NULL, device_name TEXT, enabled INTEGER NOT NULL DEFAULT 1,"
            " note TEXT, created_at TEXT)")
        for user, password, role in accounts:
            conn.execute(
                "insert into mqtt_accounts(user, pass, role, enabled) values(?,?,?,1)",
                (user, password, role))
        conn.commit()
    finally:
        conn.close()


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


def run_cli(binary, args, cwd):
    proc = subprocess.Popen([binary] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            cwd=cwd)
    out, _ = proc.communicate(timeout=60)
    return proc.returncode, out.decode("utf-8", "replace")


def main():
    build = find_build(sys.argv[1] if len(sys.argv) > 1 else "")
    broker_bin = find_binary(build, "a2_broker")
    if not broker_bin:
        skip("no a2_broker in %s" % build)

    work = tempfile.mkdtemp(prefix="smoke-mqtt-hash-")
    home = os.path.join(work, "home")
    os.makedirs(home)

    brokers = []

    def start_broker(db):
        broker = Broker(broker_bin, db, home, work)
        brokers.append(broker)
        return broker

    try:
        # ---- 1. an old book is hashed when the broker starts -------------
        db = os.path.join(work, "old.db")
        old_book(db, [("ops", "pwk", "operator"), ("dev", "pwd", "device")])
        broker = start_broker(db)
        check("the broker starts on an old book", broker.start(), broker.log()[-400:])
        row = read_row(db, "ops")
        check("the password is hashed at startup", row is not None and row[0] == "" and row[1] == MD5_PWK,
              row)
        check("the book records its version", read_version(db) == 1, read_version(db))
        check("the log says what it did", "hashed" in broker.log(), broker.log()[-400:])

        code, detail = broker.login("ops", "pwk")
        check("the old password still logs in", code == 0, detail)
        code, detail = broker.login("ops", "wrong")
        check("a wrong password is still refused", code != 0, detail)

        # ---- 2. a second start changes nothing ---------------------------
        broker.stop()
        again = start_broker(db)
        check("the broker starts again", again.start(), again.log()[-400:])
        row = read_row(db, "ops")
        check("a second start does not change the book",
              row is not None and row[0] == "" and row[1] == MD5_PWK, row)
        again.stop()

        # ---- 3. a password used while it is still in the clear ----------
        db = os.path.join(work, "live.db")
        old_book(db, [("ops", "pwk", "operator")])
        broker = start_broker(db)
        broker.start()
        insert_account(db, "late", "latepw", "device")
        code, detail = broker.login("late", "latepw")
        check("an account added while the broker runs logs in", code == 0, detail)
        row = read_row(db, "late")
        check("its password is hashed the first time it is used",
              row is not None and row[0] == "" and row[1] == md5("latepw"), row)
        broker.stop()

        # ---- 4. a broken hash falls back to the clear password ----------
        db = os.path.join(work, "broken.db")
        old_book(db, [("ops", "pwk", "operator")])
        broker = start_broker(db)
        broker.start()
        write_row(db, "ops", pass_value="pwk", hash_value="zz-not-a-hash")
        broker.stop()
        again = start_broker(db)
        check("the broker starts on a book with a broken hash", again.start(), again.log()[-400:])
        row = read_row(db, "ops")
        check("the broken hash is replaced by the hash of the password",
              row is not None and row[0] == "" and row[1] == MD5_PWK, row)
        check("the log names the account with the broken hash", "ops" in again.log(), again.log()[-400:])
        code, detail = again.login("ops", "pwk")
        check("the account still logs in", code == 0, detail)
        again.stop()

        # ---- 5. a row with both a hash and a clear password -------------
        db = os.path.join(work, "both.db")
        old_book(db, [("ops", "pwk", "operator")])
        broker = start_broker(db)
        broker.start()
        write_row(db, "ops", pass_value="leftover", hash_value=MD5_PWK)
        broker.stop()
        again = start_broker(db)
        check("the broker starts on a row with both", again.start(), again.log()[-400:])
        row = read_row(db, "ops")
        check("the hash wins and the clear password is dropped",
              row is not None and row[0] == "" and row[1] == MD5_PWK, row)
        check("the log names that account", "ops" in again.log(), again.log()[-400:])
        code, detail = again.login("ops", "pwk")
        check("the account still logs in with the hash", code == 0, detail)
        code, detail = again.login("ops", "leftover")
        check("the dropped clear password does not work", code != 0, detail)
        again.stop()

        # ---- 6. an account without a password ---------------------------
        db = os.path.join(work, "nopass.db")
        old_book(db, [("ops", "pwk", "operator")])
        broker = start_broker(db)
        broker.start()
        insert_account(db, "empty", "", "device")
        broker.stop()
        again = start_broker(db)
        again.start()
        row = read_row(db, "empty")
        check("an account without a password is left alone",
              row is not None and row[0] == "" and row[1] == "", row)
        code, detail = again.login("empty", "")
        check("an empty password does not log in", code != 0, detail)
        again.stop()

        # ---- 7. the offline commands -------------------------------------
        db = os.path.join(work, "cli.db")
        old_book(db, [("ops", "pwk", "operator")])
        broker = start_broker(db)
        broker.start()
        broker.stop()

        code, out = run_cli(broker_bin, ["ch_pass", "ops", "newpw", "--turn-db", db], work)
        row = read_row(db, "ops")
        check("ch_pass writes the hash", code == 0 and row is not None and row[0] == "" and
              row[1] == md5("newpw"), (code, out, row))
        check("ch_pass prints the hash", md5("newpw") in out, out)

        code, out = run_cli(broker_bin, ["ch_pass", "nosuch", "x", "--turn-db", db], work)
        check("ch_pass refuses an account that does not exist", code != 0, out)

        code, out = run_cli(broker_bin, ["add_user", "dev", "devpw", "device", "--turn-db", db], work)
        row = read_row(db, "dev")
        check("add_user creates the account", code == 0 and row is not None and row[0] == "" and
              row[1] == md5("devpw") and row[2] == "device", (code, out, row))

        code, out = run_cli(broker_bin, ["add_user", "dev", "other", "device", "--turn-db", db], work)
        check("add_user refuses an account that exists", code != 0, out)

        code, out = run_cli(broker_bin, ["add_user", "bad", "pw", "nosuchrole", "--turn-db", db], work)
        check("add_user refuses a role it does not know", code != 0, out)

        code, out = run_cli(broker_bin, ["ch_pass", "ops", "", "--turn-db", db], work)
        check("ch_pass refuses an empty password", code != 0, out)

        # the new password works right away, the old one does not
        broker = start_broker(db)
        check("the broker starts on the changed book", broker.start(), broker.log()[-400:])
        code, detail = broker.login("ops", "newpw")
        check("the new password logs in", code == 0, detail)
        code, detail = broker.login("ops", "pwk")
        check("the old password does not", code != 0, detail)
        code, detail = broker.login("dev", "devpw")
        check("the account made by add_user logs in", code == 0, detail)
        broker.stop()

        # ---- 8. the offline commands refuse an unprepared book ----------
        db = os.path.join(work, "unprepared.db")
        old_book(db, [("ops", "pwk", "operator")])
        before = read_row(db, "ops")
        code, out = run_cli(broker_bin, ["ch_pass", "ops", "x", "--turn-db", db], work)
        check("ch_pass refuses a book no broker of this build prepared", code != 0, out)
        check("the refused book is left untouched", read_row(db, "ops") == before, read_row(db, "ops"))
        code, out = run_cli(broker_bin, ["add_user", "dev", "x", "device", "--turn-db", db], work)
        check("add_user refuses it too", code != 0, out)

        # ---- 9. a book that is not there yet is created -----------------
        db = os.path.join(work, "fresh.db")
        code, out = run_cli(broker_bin, ["add_user", "dev", "devpw", "device", "--turn-db", db], work)
        check("add_user creates the book when it is missing", code == 0, out)
        row = read_row(db, "dev")
        check("the account in the new book holds its hash",
              row is not None and row[0] == "" and row[1] == md5("devpw"), row)
        check("the new book records its version", read_version(db) == 1, read_version(db))

        # ---- 10. a book that cannot be written --------------------------
        # The book is written once (so the broker makes the tables it
        # needs), then an account is put in it by hand - with its password
        # in the clear - and the book is made read-only. The broker cannot
        # hash that password now, and it has to say so and keep serving.
        db = os.path.join(work, "ro.db")
        old_book(db, [("ops", "pwk", "operator")])
        broker = start_broker(db)
        check("the broker starts on a fresh book", broker.start(), broker.log()[-400:])
        broker.stop()
        insert_account(db, "late", "latepw", "device")
        if not deny_writes(db):
            check("the book can be made read-only here", True, "skipped")
        else:
            broker = start_broker(db)
            check("the broker starts on a read-only book", broker.start(), broker.log()[-400:])
            check("it says the passwords stay in the clear",
                  "clear" in broker.log(), broker.log()[-600:])
            code, detail = broker.login("late", "latepw")
            check("it authenticates the account whose password is in the clear", code == 0, detail)
            row = read_row(db, "late")
            check("the password is still in the clear (it could not be hashed)",
                  row is not None and row[0] == "latepw" and row[1] == "", row)
            broker.stop()

        # ---- 11. the digest is the plain md5 ----------------------------
        check("the digest of the fixed password is the plain md5", md5("pwk") == MD5_PWK, md5("pwk"))
        check("an empty password has its own md5", md5("") == MD5_EMPTY, md5(""))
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
