# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""TCP client for LuauFlow.Editor.DapLoopbackDebugging."""

import json
from pathlib import Path
import socket
import sys


def run(port, script, line, ready):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as client, client.makefile("rb") as stream:
        sequence = 0
        events = []

        def receive():
            header = stream.readline()
            assert header.startswith(b"Content-Length: "), header
            count = int(header.split(b":", 1)[1])
            assert stream.readline() == b"\r\n"
            return json.loads(stream.read(count))

        def request(command, **arguments):
            nonlocal sequence
            sequence += 1
            body = json.dumps({"seq": sequence, "type": "request", "command": command,
                               "arguments": arguments}).encode()
            header = f"Content-Length: {len(body)}\r\n\r\n".encode()
            client.sendall(header + body[:3])
            client.sendall(body[3:])
            while (response := receive())["type"] == "event":
                events.append(response)
            assert response["request_seq"] == sequence and response["success"], response
            return response.get("body", {})

        def event(name):
            while not events:
                events.append(receive())
            message = events.pop(0)
            assert message["type"] == "event" and message["event"] == name, message
            return message.get("body", {})

        def variable(reference, name):
            variables = request("variables", variablesReference=reference)["variables"]
            return next(entry for entry in variables if entry["name"] == name)

        capabilities = request("initialize", adapterID="luau", linesStartAt1=True, columnsStartAt1=True)
        assert capabilities["supportsConditionalBreakpoints"]
        request("attach")
        event("initialized")
        breakpoint = request("setBreakpoints", source={"path": str(script)},
                             breakpoints=[{"line": line, "condition": "ctx.bb.count == 41"}])["breakpoints"][0]
        assert breakpoint["verified"] and breakpoint["line"] == line, breakpoint
        request("configurationDone")
        ready.touch()
        assert event("stopped")["reason"] == "breakpoint"
        threads = request("threads")["threads"]
        assert len(threads) == 1
        thread = threads[0]["id"]
        frames = request("stackTrace", threadId=thread)["stackFrames"]
        assert len(frames) >= 2 and frames[0]["line"] == line, frames
        scopes = request("scopes", frameId=frames[0]["id"])["scopes"]
        ctx = variable(scopes[0]["variablesReference"], "ctx")
        bb = variable(ctx["variablesReference"], "bb")
        assert variable(bb["variablesReference"], "count")["value"] == "41"
        request("next", threadId=thread)
        event("continued")
        assert event("stopped")["reason"] == "step"
        request("continue", threadId=thread)
        event("continued")
        request("pause", threadId=thread)
        ready.with_suffix(".pause").touch()
        assert event("stopped")["reason"] == "pause"
        request("disconnect", terminateDebuggee=False)
        event("terminated")
        assert stream.read(1) == b""


if __name__ == "__main__":
    run(int(sys.argv[1]), Path(sys.argv[2]), int(sys.argv[3]), Path(sys.argv[4]))
