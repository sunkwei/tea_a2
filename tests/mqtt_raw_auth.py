#!/usr/bin/env python3
"""Protocol-level check: can an empty password log into the broker?

The old broker had a hole here: an MQTT CONNECT without a password field
leaves out->password as "" and the comparison ``password == stored`` holds
when the book row says pass=''.  After the hash_pass migration the stored
value is a hash, so an empty password must be refused.

This speaks raw MQTT (no library) so the client side cannot paper over the
case we want to test.  Run it on the machine that owns the broker:

    python3 tests/mqtt_raw_auth.py 127.0.0.1 8382 zonekey [correct-password]

The broker counts the failures per user and backs off after five of them
(src/mqtt_server.cpp: the account is refused for 1<<n seconds), so the
correct-password case has to come FIRST: after the negative cases have run
the account is in backoff and even a good password is refused.  That is the
broker behaving as designed - it is also why this script is not a way to
lock a real account out.
"""
import socket
import ssl
import struct
import sys


def enc_str(text):
    data = text.encode("utf-8")
    return struct.pack("!H", len(data)) + data


def build_connect(client_id, user=None, password=None):
    flags = 0x02  # clean session
    payload = enc_str(client_id)
    if user is not None:
        flags |= 0x80
        payload += enc_str(user)
    if password is not None:
        flags |= 0x40
        payload += enc_str(password)
    # the flags byte lives in the variable header, so it is built last
    body = enc_str("MQTT") + bytes([4, flags]) + struct.pack("!H", 30) + payload
    header = bytes([0x10])
    length = len(body)
    while True:
        digit = length % 128
        length //= 128
        if length:
            digit |= 0x80
        header += bytes([digit])
        if not length:
            break
    return header + body


def try_connect(host, port, user, password, label):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    raw = socket.create_connection((host, port), timeout=10)
    sock = ctx.wrap_socket(raw, server_hostname=host)
    sock.sendall(build_connect("probe-" + label, user, password))
    sock.settimeout(5)
    try:
        data = sock.recv(16)
    except socket.timeout:
        data = b""
    finally:
        try:
            sock.close()
        except OSError:
            pass
    if not data:
        return label, "CLOSED", "the broker closed the connection (refused)"
    if data[0] != 0x20:
        return label, "NO-CONNACK", "got %r" % data[:4]
    code = data[3] if len(data) > 3 else -1
    names = {0: "ACCEPTED", 1: "bad protocol", 2: "id rejected",
             3: "unavailable", 4: "bad user/password", 5: "not authorized"}
    return label, names.get(code, "code %d" % code), "connack=%d" % code


def main(argv):
    host = argv[1] if len(argv) > 1 else "127.0.0.1"
    port = int(argv[2]) if len(argv) > 2 else 8382
    user = argv[3] if len(argv) > 3 else "zonekey"
    good = argv[4] if len(argv) > 4 else None

    # (label, password) - password=None means the CONNECT carries no
    # password field at all, which is the case the old broker let through.
    # The correct password goes first: the broker counts the failures per
    # user and backs off after five, so it must not be in backoff yet.
    cases = []
    if good is not None:
        cases.append(("correct-password", good))
    cases.extend([
        ("no-credentials", None),
        ("no-password-field", None),
        ("empty-password", ""),
        ("wrong-password", "definitely-wrong"),
    ])

    failed = 0
    for label, password in cases:
        if label == "no-credentials":
            who = None
        else:
            who = user
        name, verdict, detail = try_connect(host, port, who, password, label)
        print("%-18s -> %-14s (%s)" % (name, verdict, detail))
        if label == "correct-password":
            ok = verdict == "ACCEPTED"
        else:
            ok = verdict in ("CLOSED", "not authorized", "bad user/password")
        if not ok:
            failed += 1
    print("RESULT: %s" % ("PASS" if failed == 0 else "FAIL (%d case(s))" % failed))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
