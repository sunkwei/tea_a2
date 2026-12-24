#!/usr/bin/env python3
# Copyright (c) 2026 sunkwei
# SPDX-License-Identifier: GPL-3.0-or-later
"""a2 MQTT tools: list the devices that are online, wake a tunnel, read it back.

    python3 sched/mqtt_cli.py list [--all] [--json]
    python3 sched/mqtt_cli.py wake <device_name> [--reuse] [--wait-timeout 1800] [--timeout 60]
    python3 sched/mqtt_cli.py stop <device_name> --session <code>
    python3 sched/mqtt_cli.py status <device_name> [--session <code>]

A device may carry a description for people (--mqtt_show_name: any text,
Chinese included). `list` prints it in the SHOW column and leaves that column
empty for a device that has none.

A device may run several tunnels at the same time (four), so the session
code is the handle of a tunnel: `wake` makes a new one every time, `stop`
needs the session of the tunnel it should end, and `status` lists them all
unless it is given one.

The broker is ours by default (103.232.92.54:8382). Everything can be
overridden by flags or by the same names in the environment:

    TEA_MQTT_BROKER    host:port
    TEA_MQTT_USER      operator account
    TEA_MQTT_PASS      its password (keep it out of the command line)

One file, standard library only, Python 3.6+. It speaks the same small MQTT
3.1.1 subset the agent does: CONNECT/SUBSCRIBE/PUBLISH/PUBACK/PINGREQ.

TLS is encryption only: the broker's self-signed certificate is not verified
(no CA file, no pinning). The password is the gate. Use it on trusted
networks; a man in the middle could otherwise impersonate the broker.

The operator account must be the one the devices name: a device reports its
operator with --mqtt_oper_name (default zonekey), and only an operator
account with that name may list or command it. Another operator account sees
an empty list.
"""

import argparse
import json
import os
import random
import socket
import ssl
import struct
import sys
import time

DEFAULT_BROKER = "103.232.92.54:8382"
MAX_PACKET = 300 * 1024


# --------------------------------------------------------------------- mqtt
def frame(kind, flags, body):
    out = bytearray([(kind << 4) | flags])
    value = len(body)
    while True:
        byte = value % 128
        value //= 128
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            break
    out.extend(body)
    return bytes(out)


def enc_str(text):
    data = text.encode("utf-8")
    return struct.pack("!H", len(data)) + data


class MqttError(Exception):
    pass


class MqttClient(object):
    def __init__(self, host, port, user, password, client_id, connect_timeout=10):
        self.host = host
        self.port = port
        self.user = user
        self.password = password
        self.client_id = client_id
        self.connect_timeout = connect_timeout
        self.sock = None
        self.buffer = b""
        self.packet_id = 0
        self.next_ping = time.time() + 10
        # PUBLISH packets that arrived while we were waiting for a SUBACK.
        # They must not be thrown away: they may be the device registration we
        # are about to ask about.
        self.pending = []

    # -- plumbing
    def _next_id(self):
        self.packet_id = (self.packet_id % 65535) + 1
        return self.packet_id

    def _send(self, data):
        self.sock.sendall(data)

    def connect(self):
        try:
            raw = socket.create_connection((self.host, self.port), timeout=self.connect_timeout)
        except socket.timeout:
            raise MqttError("cannot reach %s:%d (timed out)" % (self.host, self.port))
        except OSError as exc:
            raise MqttError("cannot reach %s:%d (%s)" % (self.host, self.port, exc))
        # Encryption only, no certificate check: the broker is ours and the
        # password is what gates it. Keep this tool on trusted networks.
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        try:
            self.sock = context.wrap_socket(raw, server_hostname=self.host)
        except ssl.SSLError as exc:
            raw.close()
            raise MqttError("TLS failed: %s" % exc)
        self.sock.settimeout(1.0)

        flags = 0x02
        if self.user:
            flags |= 0x80
        if self.password:
            flags |= 0x40
        body = enc_str("MQTT") + bytes([4, flags]) + struct.pack("!H", 30)
        body += enc_str(self.client_id)
        if self.user:
            body += enc_str(self.user)
        if self.password:
            body += enc_str(self.password)
        self._send(frame(1, 0, body))
        packet = self._read_packet(10)
        if packet is None or packet[0] != 2:
            raise MqttError("the broker did not answer CONNECT")
        code = packet[2][1] if len(packet[2]) > 1 else 255
        if code != 0:
            if code == 4:
                raise MqttError("the broker rejected the credentials for user %r "
                                "(wrong user or password)" % self.user)
            if code == 5:
                raise MqttError("the broker refused the connection (not authorized)")
            raise MqttError("the broker refused the connection (CONNACK %d)" % code)

    def subscribe(self, filters):
        body = struct.pack("!H", self._next_id())
        for item in filters:
            body += enc_str(item) + bytes([1])
        self._send(frame(8, 2, body))
        # The SUBACK does not have to be the next packet: the broker may push
        # a message first (a device that registers right now, or one left in
        # the socket buffer from the previous subscription). Keep those and
        # wait for the SUBACK -- do not report a subscription that did work.
        deadline = time.time() + 5
        while True:
            packet = self._read_packet(max(0.1, deadline - time.time()))
            if packet is None:
                raise MqttError("the broker did not acknowledge the subscription")
            if packet[0] == 9:
                break
            if packet[0] == 3:
                self.pending.append(packet)
        if len(packet[2]) > 2 and packet[2][2] == 0x80:
            raise MqttError("the broker refused the subscription to %s" % ", ".join(filters))

    def publish(self, topic, payload, qos=1, retain=False):
        body = enc_str(topic)
        if qos:
            body += struct.pack("!H", self._next_id())
        body += payload.encode("utf-8")
        self._send(frame(3, (qos << 1) | (1 if retain else 0), body))

    def close(self):
        try:
            if self.sock:
                self._send(frame(14, 0, b""))
        except OSError:
            pass
        try:
            if self.sock:
                self.sock.close()
        except OSError:
            pass

    # -- reading
    def _take(self):
        if len(self.buffer) < 2:
            return None
        value = 0
        multiplier = 1
        index = 1
        while True:
            if index >= len(self.buffer):
                return None
            byte = self.buffer[index]
            index += 1
            value += (byte & 0x7F) * multiplier
            if not (byte & 0x80):
                break
            multiplier *= 128
            if index > 4:
                raise MqttError("malformed packet from the broker")
        if value > MAX_PACKET:
            raise MqttError("the broker sent a packet that is too large")
        if len(self.buffer) < index + value:
            return None
        kind = self.buffer[0] >> 4
        flags = self.buffer[0] & 0x0F
        body = self.buffer[index:index + value]
        self.buffer = self.buffer[index + value:]
        return kind, flags, body

    def _read_packet(self, timeout):
        deadline = time.time() + timeout
        while True:
            packet = self._take()
            if packet is not None:
                return packet
            if time.time() >= deadline:
                return None
            self._keepalive()
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError as exc:
                raise MqttError("connection lost (%s)" % exc)
            if not chunk:
                raise MqttError("the broker closed the connection")
            self.buffer += chunk

    def _keepalive(self):
        # The broker drops a silent client after 1.5 x keepalive (30 s).
        if time.time() >= self.next_ping:
            try:
                self._send(frame(12, 0, b""))
            except OSError:
                pass
            self.next_ping = time.time() + 10

    def _as_publish(self, packet):
        """A PUBLISH packet as (topic, payload), or None if it is not one."""
        kind, flags, body = packet
        if kind != 3 or len(body) < 2:
            return None
        length = struct.unpack("!H", body[:2])[0]
        if len(body) < 2 + length:
            return None
        topic = body[2:2 + length].decode("utf-8", "replace")
        index = 2 + length
        qos = (flags >> 1) & 3
        if qos:
            index += 2
        return topic, body[index:].decode("utf-8", "replace")

    def wait_publish(self, timeout):
        """One (topic, payload) from the broker, or None."""
        if self.pending:
            item = self._as_publish(self.pending.pop(0))
            if item is not None:
                return item
        deadline = time.time() + timeout
        while time.time() < deadline:
            packet = self._read_packet(max(0.1, deadline - time.time()))
            if packet is None:
                return None
            item = self._as_publish(packet)
            if item is not None:
                return item
        return None


# ------------------------------------------------------------------- config
def split_endpoint(text):
    if ":" not in text:
        raise SystemExit("error: --broker needs HOST:PORT (got %r)" % text)
    host, _, port = text.rpartition(":")
    try:
        return host, int(port)
    except ValueError:
        raise SystemExit("error: --broker needs HOST:PORT (got %r)" % text)


def build_client(args):
    endpoint = args.broker or os.environ.get("TEA_MQTT_BROKER") or DEFAULT_BROKER
    host, port = split_endpoint(endpoint)
    user = args.user or os.environ.get("TEA_MQTT_USER") or ""
    password = args.password or os.environ.get("TEA_MQTT_PASS") or ""
    if not user or not password:
        # No account is built into this tool on purpose: a helper that ships a
        # password is a password that leaks the moment it is copied around.
        raise SystemExit("error: --user and --pass are required (this tool has no built-in "
                         "account); or set TEA_MQTT_USER / TEA_MQTT_PASS")
    # Only an explicitly given CA is used: probing ~/.tea_agent would pick up
    # a stale certificate from an older broker and break the pinned default.
    client = MqttClient(host, port, user, password,
                        "mqtt-cli-%d-%04x" % (os.getpid(), random.randint(0, 0xFFFF)))
    return client


def now_iso(seconds):
    try:
        return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(seconds))
    except (ValueError, OSError):
        return "-"


def relative_age(seconds):
    if not seconds:
        return "-"
    age = max(0, int(time.time() - seconds))
    if age < 60:
        return "%ds" % age
    if age < 3600:
        return "%dm" % (age // 60)
    if age < 86400:
        return "%dh" % (age // 3600)
    return "%dd" % (age // 86400)


def collect_devices(client, window=2.0):
    """The retained registrations the broker hands over after SUBSCRIBE."""
    client.subscribe(["mt_register/#"])
    devices = {}
    deadline = time.time() + window
    while time.time() < deadline:
        item = client.wait_publish(max(0.05, deadline - time.time()))
        if not item:
            continue
        topic, payload = item
        if not topic.startswith("mt_register/"):
            continue
        name = topic[len("mt_register/"):]
        try:
            data = json.loads(payload)
        except ValueError:
            continue
        data["name"] = data.get("name") or name
        previous = devices.get(data["name"])
        if previous and not data.get("show_name") and previous.get("show_name"):
            # A record that carries no description (the broker's own offline
            # one, or an old device) must not erase the one we already saw.
            data["show_name"] = previous["show_name"]
        devices[data["name"]] = data
    return devices


# ------------------------------------------------------------------ actions
def cmd_list(args):
    client = build_client(args)
    try:
        client.connect()
        devices = collect_devices(client)
    finally:
        client.close()

    online = [d for d in devices.values() if d.get("online")]
    shown = devices.values() if args.all else online
    shown = sorted(shown, key=lambda d: d.get("name", ""))
    if args.json:
        print(json.dumps(shown, ensure_ascii=False, indent=2))
        return 0
    if not shown:
        print("no device is online" if not args.all else "no registration at all")
        return 0
    # The description goes last: the columns in front of it keep their place,
    # so a script that reads them by position keeps working.
    print("%-46s %-8s %-15s %-13s %-5s %-6s %s" %
          ("DEVICE", "VERSION", "IP", "MAC", "PORT", "SEEN", "SHOW"))
    print("-----------------------------------------------------------------------------------------------------------------")
    for device in shown:
        print("%-46s %-8s %-15s %-13s %-5s %-6s %s%s" % (
            device.get("name", "?"),
            device.get("version", "?"),
            device.get("ip", "?"),
            device.get("mac", "?"),
            device.get("port", "?"),
            relative_age(device.get("ts", 0)),
            device.get("show_name", ""),
            "" if device.get("online") else "  (offline)",
        ))
    if len(online) != len(devices) and not args.all:
        print("\n%d offline registration(s) hidden; --all shows them" %
              (len(devices) - len(online)))
    return 0


def find_online(client, name):
    devices = collect_devices(client)
    device = devices.get(name)
    if device is None:
        raise SystemExit('error: device "%s" is not online (no retained registration); '
                         'check the name with "list"' % name)
    if not device.get("online"):
        raise SystemExit('error: device "%s" is offline (last seen %s)' %
                         (name, now_iso(device.get("ts", 0))))
    return device


def wait_answer(client, name, command_id, timeout):
    """Follow the responses until a terminal state, printing the progress."""
    terminal = ("ready", "stopped", "failed", "rejected", "status")
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        item = client.wait_publish(max(0.05, deadline - time.time()))
        if not item:
            continue
        topic, payload = item
        if topic != "mt_control/%s/resp" % name:
            continue
        try:
            data = json.loads(payload)
        except ValueError:
            continue
        if data.get("id") != command_id:
            continue
        state = data.get("state", "?")
        if state != last:
            print("state   : %s" % state)
            last = state
        if state in terminal:
            return data
    raise SystemExit("error: no answer from %s within %ds (the device may have lost the "
                     "broker; check both ends)" % (name, timeout))


# What the device says, in words. The codes are the contract; this is only
# for the operator in front of the terminal.
ERROR_TEXT = {
    "too_many_tunnels": "the device already runs 4 tunnels; stop one of them first",
    "session_required": "the command needs a session",
    "unknown_session": "the device does not know that session",
    "not_allowed": "the device refused that target",
    "unsupported_action": "the device does not know that action",
    "expired": "the command was too old",
    "failed": "the device could not do it",
}


def describe_error(code):
    if not code:
        return "unknown error"
    return ERROR_TEXT.get(code, code)


def print_tunnel(data, ssh_user=None):
    session = data.get("session")
    target = data.get("target")
    user = ssh_user or "<account>"
    # The address the broker advertises (a2_broker --broker_addr); the older
    # "broker" field says what the device's sidecar used. The client side must
    # use the advertised one, or it cannot reach a broker behind a mapping.
    broker_addr = data.get("broker_addr") or data.get("broker")
    if session:
        print("session : %s" % session)
    if data.get("broker"):
        print("broker  : %s" % data["broker"])
    if data.get("broker_addr"):
        print("broker_addr : %s" % data["broker_addr"])
    if data.get("expires_in"):
        print("expires : %ss" % data["expires_in"])
    if target:
        print("target  : %s" % target)
    if data.get("note"):
        print("note    : %s" % describe_note(data["note"]))
    if session:
        # The client side listens locally: every tunnel needs its own port,
        # the default is 9931. --broker_addr is where THIS side reaches the
        # broker (ip or name).
        if broker_addr:
            print("next    : tea_a2 tunnel --role client --session %s --broker_addr %s --port 9931"
                  % (session, broker_addr))
        else:
            print("next    : tea_a2 tunnel --role client --session %s --port 9931" % session)
        print("          (every tunnel needs its own --port: 9931, 9932, ...)")
        if target == "ssh":
            # The far end is an ssh server: the client side's port is an ssh
            # port, not a web page. Say the three commands that matter.
            print("ssh     : ssh -p 9931 %s@127.0.0.1" % user)
            print("scp     : scp -P 9931 <file> %s@127.0.0.1:/tmp" % user)
            print("both    : ssh -p 9931 -L 18383:127.0.0.1:8383 %s@127.0.0.1"
                  "   (the a2 there is then on 127.0.0.1:18383)" % user)


def describe_note(note):
    return {
        "sshd_not_found": "no ssh server on that machine; the a2 is on the tunnel",
        "sidecar_too_old": "that device's tea_a2 is too old for ssh; the a2 is on the tunnel",
        "no_ssh_target": "no ssh target",
    }.get(note, note)


def print_tunnel_list(tunnels):
    if not tunnels:
        print("tunnels : none")
        return
    print("tunnels :")
    for item in tunnels:
        print("  %-34s %-9s expires in %ss" % (item.get("session", "?"),
                                                 item.get("state", "?"),
                                                 item.get("expires_in", "?")))


def cmd_wake(args):
    client = build_client(args)
    try:
        client.connect()
        device = find_online(client, args.device)
        print("device  : %s (%s, %s)" %
              (device["name"], device.get("version", "?"), now_iso(device.get("ts", 0))))
        # The operator account may subscribe "mt_control/+/resp" (not one
        # concrete topic); the name filter is done locally.
        client.subscribe(["mt_control/+/resp"])
        command_id = "wake-%d-%04x" % (int(time.time()), random.randint(0, 0xFFFF))
        # "auto" is left out of the command on purpose. An agent that
        # does not know the target names refuses every target it does not
        # recognise ("not_allowed"), and an empty target means the same
        # thing there: the a2 itself. A new agent reads the empty target as
        # "auto" as well, so the two read the command the same way.
        command_args = {"wait_timeout": args.wait_timeout, "reuse": bool(args.reuse)}
        if args.target != "auto":
            command_args["target"] = args.target
        payload = json.dumps({
            "id": command_id,
            "action": "tunnel.start",
            # Every wake makes a new tunnel; --reuse asks for one that is
            # already running instead.
            "args": command_args,
            "ts": int(time.time()),
            "ttl": 120,
        })
        client.publish("mt_control/%s/cmd" % args.device, payload)
        data = wait_answer(client, args.device, command_id, args.timeout)
        if args.json:
            print(json.dumps(data, ensure_ascii=False, indent=2))
        if data.get("state") != "ready":
            print("error   : %s" % describe_error(data.get("error", data.get("state"))))
            if data.get("tunnels"):
                print_tunnel_list(data["tunnels"])
            return 1
        if not args.json:
            print_tunnel(data, args.ssh_user)
        return 0
    finally:
        client.close()


def send_command(args, action, args_payload=None):
    """Sends one command and waits for its answer."""
    client = build_client(args)
    try:
        client.connect()
        find_online(client, args.device)
        # The operator account may subscribe "mt_control/+/resp" (not one
        # concrete topic); the name filter is done locally.
        client.subscribe(["mt_control/+/resp"])
        command_id = "%s-%d-%04x" % (action, int(time.time()), random.randint(0, 0xFFFF))
        payload = json.dumps({"id": command_id, "action": action,
                              "args": args_payload or {},
                              "ts": int(time.time()), "ttl": 120})
        client.publish("mt_control/%s/cmd" % args.device, payload)
        return wait_answer(client, args.device, command_id, args.timeout)
    finally:
        client.close()


def cmd_stop(args):
    # A device may run several tunnels: without the session there is no way
    # to say which one should end.
    if not args.session:
        print("error: --session is required: a device may run several tunnels, so the "
              "session says which one to stop", file=sys.stderr)
        return 1
    data = send_command(args, "tunnel.stop", {"session": args.session})
    if args.json:
        print(json.dumps(data, ensure_ascii=False, indent=2))
    if data.get("state") in ("failed", "rejected"):
        print("error   : %s" % describe_error(data.get("error", data.get("state"))))
        return 1
    if not args.json:
        print("stopped : %s" % args.session)
    return 0


def cmd_status(args):
    payload = {}
    if args.session:
        payload["session"] = args.session
    data = send_command(args, "status", payload)
    if args.json:
        print(json.dumps(data, ensure_ascii=False, indent=2))
        return 0
    if data.get("error") == "unknown_session":
        print("error   : %s" % describe_error("unknown_session"))
        return 1
    if data.get("tunnels") is not None:
        print_tunnel_list(data["tunnels"])
        return 0
    print("tunnel  : %s" % data.get("tunnel", "?"))
    if data.get("session"):
        print("session : %s" % data["session"])
    return 0


# --------------------------------------------------------------------- main
# Options that take a value, so the scan below does not mistake their value
# for the subcommand.
VALUE_OPTIONS = ("--broker", "--user", "--pass", "--fingerprint", "--ca")


def _normalize_command(argv):
    """Accept `lIst` as `list`. Only the subcommand is case-folded: device
    names are case-sensitive, and an option's value must not be touched."""
    out = list(argv)
    skip_next = False
    for index, token in enumerate(out):
        if skip_next:
            skip_next = False
            continue
        if token in VALUE_OPTIONS:
            skip_next = True
            continue
        if token.startswith("-"):
            continue
        out[index] = token.lower()
        break
    return out


def main(argv=None):
    argv = _normalize_command(sys.argv[1:] if argv is None else argv)
    parser = argparse.ArgumentParser(
        prog="mqtt_cli.py",
        description="list the devices an a2_broker knows, and wake a tunnel on one of them")
    parser.add_argument("--broker", help="host:port (default %s, or TEA_MQTT_BROKER)"
                        % DEFAULT_BROKER)
    parser.add_argument("--user", help="operator account (or TEA_MQTT_USER)")
    parser.add_argument("--pass", dest="password",
                        help="password (or TEA_MQTT_PASS; prefer the environment)")
    parser.add_argument("--json", action="store_true", help="machine-readable output")

    # --json is accepted both before and after the subcommand; SUPPRESS keeps
    # the second one from overwriting a value given before it.
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--json", action="store_true", default=argparse.SUPPRESS,
                        help="machine-readable output")

    sub = parser.add_subparsers(dest="command")

    list_parser = sub.add_parser("list", help="devices that are online", parents=[common])
    list_parser.add_argument("--all", action="store_true", help="include offline registrations")

    wake = sub.add_parser("wake", help="start a tunnel and wait for the session code",
                           parents=[common])
    wake.add_argument("device")
    wake.add_argument("--wait-timeout", type=int, default=1800,
                      help="how long the sidecar waits for the client side (default 1800)")
    wake.add_argument("--timeout", type=int, default=60,
                      help="how long to wait for the device to answer (default 60)")
    wake.add_argument("--reuse", action="store_true",
                      help="hand out a tunnel that is already running instead of a new one")
    wake.add_argument("--target", choices=["auto", "ssh", "a2"], default="auto",
                      help="what the tunnel should carry: auto (ssh if that machine has an "
                           "sshd, the a2 otherwise; the default), ssh, or a2")
    wake.add_argument("--ssh-user",
                      help="the account to print in the ssh command (it is the device's own; "
                           "the tunnel cannot know it)")

    stop = sub.add_parser("stop", help="stop one tunnel on a device", parents=[common])
    stop.add_argument("device")
    stop.add_argument("--session", help="the session code of the tunnel to stop (required)")
    stop.add_argument("--timeout", type=int, default=30)

    status = sub.add_parser("status", help="ask a device what its tunnels are doing",
                            parents=[common])
    status.add_argument("device")
    status.add_argument("--session",
                        help="ask about this tunnel only (default: every tunnel of the device)")
    status.add_argument("--timeout", type=int, default=30)

    args = parser.parse_args(argv)
    if not args.command:
        parser.print_help()
        return 2

    try:
        if args.command == "list":
            return cmd_list(args)
        if args.command == "wake":
            return cmd_wake(args)
        if args.command == "stop":
            return cmd_stop(args)
        if args.command == "status":
            return cmd_status(args)
    except MqttError as exc:
        print("error: %s" % exc, file=sys.stderr)
        return 1
    except ssl.SSLError as exc:
        print("error: TLS failed: %s" % exc, file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    sys.exit(main())
