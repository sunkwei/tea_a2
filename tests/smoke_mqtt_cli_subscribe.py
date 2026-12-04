# -*- coding: utf-8 -*-
"""The CLI must not mistake a message for the subscription acknowledgement.

The broker may push a message before the SUBACK arrives: a device that
registers right now, or one that was left in the socket buffer by the
previous subscription. The client has to keep those messages -- they may be
the answer we are waiting for -- and wait for the SUBACK instead of giving
up with "the broker did not acknowledge the subscription".

Local only: no broker, no network -- the client talks to a fake socket.

    python3 tests/smoke_mqtt_cli_subscribe.py
"""
import os
import socket
import struct
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "sched"))
from mqtt_cli import MqttClient, MqttError, frame, enc_str  # noqa: E402

results = []


def check(name, ok, detail=""):
    results.append((name, ok))
    print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if (detail and not ok) else ""))


class FakeSocket(object):
    """Hands out the bytes we prepared, then times out like a quiet peer."""

    def __init__(self, data=b""):
        self.data = data
        self.sent = b""

    def sendall(self, data):
        self.sent += data

    def recv(self, size):
        if not self.data:
            raise socket.timeout()
        chunk, self.data = self.data[:size], self.data[size:]
        return chunk

    def settimeout(self, value):
        pass

    def close(self):
        pass


def publish_packet(topic, payload):
    return frame(3, 0, enc_str(topic) + payload.encode("utf-8"))


def suback_packet(return_code=0):
    return frame(9, 0, struct.pack("!H", 1) + bytes([return_code]))


def client_with(data):
    client = MqttClient("broker.invalid", 1883, "op", "pw", "test-client")
    client.sock = FakeSocket(data)
    return client


# 1) a message arrives before the SUBACK: the subscription still works and
#    the message is kept for later.
client = client_with(publish_packet("mt_register/qdbot-31@10.0.0.1-abc", "{}")
                      + suback_packet())
try:
    client.subscribe(["mt_control/+/resp"])
    check("subscribe survives a message before the SUBACK", True)
except MqttError as exc:
    check("subscribe survives a message before the SUBACK", False, exc)

item = client.wait_publish(1.0)
check("the message before the SUBACK is not lost",
      item == ("mt_register/qdbot-31@10.0.0.1-abc", "{}"), item)
client.close()

# 2) the ordinary case still works, and nothing is left over.
client = client_with(suback_packet())
try:
    client.subscribe(["mt_control/+/resp"])
    check("a plain subscription is acknowledged", True)
except MqttError as exc:
    check("a plain subscription is acknowledged", False, exc)
check("nothing is buffered after a plain subscription",
      client.wait_publish(0.3) is None)
client.close()

# 3) a broker that refuses the subscription is still reported as such.
client = client_with(suback_packet(0x80))
try:
    client.subscribe(["mt_control/+/resp"])
    check("a refused subscription is reported", False, "no error raised")
except MqttError as exc:
    check("a refused subscription is reported", "refused" in str(exc), exc)
client.close()

# 4) a broker that says nothing at all is still an error.
client = client_with(b"")
try:
    client.subscribe(["mt_control/+/resp"])
    check("a silent broker is reported", False, "no error raised")
except MqttError as exc:
    check("a silent broker is reported", "did not acknowledge" in str(exc), exc)
client.close()

print("")
failed = [name for name, ok in results if not ok]
print("%d/%d passed" % (len(results) - len(failed), len(results)))
if failed:
    print("failed: %s" % ", ".join(failed))
sys.exit(1 if failed else 0)
