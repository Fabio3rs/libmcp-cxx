#!/usr/bin/env python3
"""Real loopback HTTP smoke test. The server chooses its own free port."""
import http.client
import json
import queue
import subprocess
import sys
import threading


def main():
    command = [sys.argv[1], "0", *sys.argv[2:]]
    mcp_path = sys.argv[2] if len(sys.argv) > 2 else "/mcp"
    server = subprocess.Popen(command, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    startup = queue.Queue()
    stderr_lines = []

    def stderr_reader():
        for line in server.stderr:
            stderr_lines.append(line.rstrip())
            if line.startswith("MCP_HTTP_PORT="):
                startup.put(int(line.strip().split("=", 1)[1]))
        startup.put(None)

    thread = threading.Thread(target=stderr_reader, daemon=True)
    thread.start()
    try:
        port = startup.get(timeout=15)
        assert port, "Server failed: " + "\n".join(stderr_lines)
        session = None

        def send(method="POST", payload=None, headers=None, raw=None, use_session=True, path=mcp_path,
                 protocol_version="2025-11-25"):
            sent_headers = {"Accept": "application/json, text/event-stream",
                            "Content-Type": "application/json"}
            if protocol_version is not None:
                sent_headers["MCP-Protocol-Version"] = protocol_version
            if session and use_session:
                sent_headers["Mcp-Session-Id"] = session
            if headers:
                sent_headers.update(headers)
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                body = raw if raw is not None else json.dumps(payload) if payload is not None else None
                connection.request(method, path, body=body, headers=sent_headers)
                response = connection.getresponse()
                body = response.read()
                parsed = json.loads(body) if body else None
                return response.status, dict(response.getheaders()), parsed
            finally:
                connection.close()

        def request(method, request_id=1, **params):
            return {"jsonrpc": "2.0", "id": request_id, "method": method, "params": params}

        status, _, body = send(method="GET", path="/health")
        assert status == 200 and body == {"status": "ok"}

        modern = "2026-07-28"
        meta = {"io.modelcontextprotocol/protocolVersion": modern, "io.modelcontextprotocol/clientCapabilities": {}}
        modern_call = request("tools/call", name="sum", arguments={"a": 19, "b": 23}, _meta=meta)
        headers = {"Mcp-Method": "tools/call", "Mcp-Name": "sum"}
        status, response_headers, body = send(payload=modern_call, headers=headers, protocol_version=modern)
        assert status == 200 and body["result"]["structuredContent"] == 42
        assert all(key.lower() != "mcp-session-id" for key in response_headers)
        for change in ({"Mcp-Method": "tools/list"}, {"Mcp-Name": "other"}, {"MCP-Protocol-Version": "wrong"}):
            status, _, body = send(payload=modern_call, headers=headers | change, protocol_version=modern)
            assert status == 400 and body["error"]["code"] == -32020
        future = request("server/discover", _meta=meta | {"io.modelcontextprotocol/protocolVersion": "2099-01-01"})
        status, _, body = send(payload=future, headers={"Mcp-Method": "server/discover"}, protocol_version="2099-01-01")
        assert status == 400 and body["error"]["code"] == -32022

        initial = request("initialize", protocolVersion="2025-11-25", capabilities={},
                          clientInfo={"name": "http-smoke", "version": "1"})
        assert send(payload=initial, headers={"Origin": "https://untrusted.example"})[0] == 403
        assert send(payload=initial, headers={"Accept": "application/json"})[0] == 406
        assert send(payload=initial, headers={"Accept": "application/json, text/event-stream;q=0"})[0] == 406
        assert send(payload=initial, headers={"Content-Type": "text/plain"})[0] == 415
        assert send(payload=initial, headers={"MCP-Protocol-Version": "1999-01-01"})[0] == 400
        assert send(raw="{")[0] == 400
        assert send(raw=json.dumps(initial)[:-1] + ',"id":99}')[0] == 400

        future_initial = request("initialize", protocolVersion="2099-01-01", capabilities={},
                                 clientInfo={"name": "http-smoke", "version": "1"})
        status, response_headers, body = send(payload=future_initial, protocol_version=None)
        assert status == 200, (status, body)
        assert body["result"]["protocolVersion"] == "2025-11-25"
        session = next(value for key, value in response_headers.items() if key.lower() == "mcp-session-id")
        assert len(session) == 64

        # Session lifecycle and typed result over the actual adapter.
        initialized = {"jsonrpc": "2.0", "method": "notifications/initialized"}
        assert send(payload=initialized, protocol_version="2099-01-01")[0] == 400
        status, _, body = send(payload=initialized)
        assert (status, body) == (202, None)
        status, _, body = send(payload=request("tools/list", 2))
        assert status == 200 and any(tool["name"] == "sum" for tool in body["result"]["tools"])
        status, _, body = send(payload=request("tools/call", 3, name="sum", arguments={"a": 19, "b": 23}))
        assert status == 200 and body["result"]["structuredContent"]["value"] == 42, body
        assert body["result"]["isError"] is False
        status, _, body = send(payload=request("tools/call", 31, name="sum", arguments={"a": True, "b": 23}))
        assert status == 200 and body["result"]["isError"] is True, body
        assert "structuredContent" not in body["result"], body
        assert send(payload=request("ping", 4), use_session=False)[0] == 400
        assert send(payload=request("ping", 5), headers={"Mcp-Session-Id": "does-not-exist"})[0] == 404
        assert send(raw='"' + 'x' * (1024 * 1024) + '"')[0] == 413
        assert send(raw='[' * 80 + '0' + ']' * 80)[0] == 400
        assert send(method="GET")[0] == 405
        assert send(method="GET", headers={"Origin": "https://untrusted.example"})[0] == 403

        # A second transport session must complete its own initialization.
        status, second_headers, body = send(payload=initial, use_session=False)
        second = next(value for key, value in second_headers.items() if key.lower() == "mcp-session-id")
        assert status == 200 and second != session
        status, _, body = send(payload=request("tools/list", 6), headers={"Mcp-Session-Id": second})
        assert status == 200 and "error" in body, body

        assert send(method="DELETE")[0] == 204
        assert send(payload=request("ping", 7))[0] == 404
        print("HTTP smoke: lifecycle, typed invocation, isolation, headers and termination passed")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait(timeout=5)
        thread.join(timeout=1)
        server.stdout.close()
        server.stderr.close()


if __name__ == "__main__":
    main()
