#!/usr/bin/env python3
"""A mock MCP server with one tool that never comes back.

It exists to pin one behaviour: pressing 中断 while an MCP tool is running has
to end the turn *and* the tool. The call cannot be cancelled over the MCP
protocol, so the agent has to end the server process; the next tool call must
start a fresh one (that is what the `echo` tool below proves).

    wait  - sleeps for ten minutes (the tool the test interrupts)
    echo  - answers at once (used after the interrupt, to show the restart)

Speaks the same newline-delimited JSON-RPC over stdio the real servers do.
"""

import json
import sys
import time

PROTOCOL_VERSION = "2024-11-05"

TOOLS = [
    {
        "name": "wait",
        "description": "Never returns (until the process is killed).",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "echo",
        "description": "Echo the text back.",
        "inputSchema": {
            "type": "object",
            "properties": {"text": {"type": "string"}},
            "required": ["text"],
        },
    },
]


def send(message):
    sys.stdout.write(json.dumps(message) + "\n")
    sys.stdout.flush()


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            message = json.loads(line)
        except ValueError:
            continue
        if not isinstance(message, dict):
            continue
        method = message.get("method")
        msg_id = message.get("id")
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "mock-mcp-hang", "version": "1.0.0"},
            }})
        elif method == "tools/list":
            send({"jsonrpc": "2.0", "id": msg_id, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            params = message.get("params") or {}
            name = params.get("name")
            args = params.get("arguments") or {}
            if name == "wait":
                # The tool the test interrupts. Ten minutes: long enough that
                # the turn cannot end on its own inside the test.
                time.sleep(600)
                send({"jsonrpc": "2.0", "id": msg_id, "result": {
                    "content": [{"type": "text", "text": "the wait is over"}]}})
            elif name == "echo":
                text = args.get("text")
                send({"jsonrpc": "2.0", "id": msg_id, "result": {
                    "content": [{"type": "text",
                                 "text": "HANG-ECHO: %s" % (text if text is not None else "")}]}})
            else:
                send({"jsonrpc": "2.0", "id": msg_id, "error": {
                    "code": -32601, "message": "no such tool: %s" % name}})
        elif msg_id is not None:
            send({"jsonrpc": "2.0", "id": msg_id, "result": {}})
    return 0


if __name__ == "__main__":
    sys.exit(main())
