#!/usr/bin/env python3
"""Exercise the built stdio executable as an actual child process."""
import json
import subprocess
import sys


def main():
    def request(i, method, params=None):
        return {"jsonrpc": "2.0", "id": i, "method": method, "params": params or {}}

    messages = [
        request(1, "initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                  "clientInfo": {"name": "python-smoke", "version": "1"}}),
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        request(2, "tools/list"),
        request(3, "tools/call", {"name": "sum", "arguments": {"a": 20, "b": 22}}),
        request(4, "tools/call", {"name": "search", "arguments": {"query": "C"}}),
        request(5, "tools/call", {"name": "validate_percent", "arguments": {"value": 101}}),
        request(6, "tools/call", {"name": "echo", "arguments": {"message": "line1\nline2"}}),
        request(7, "tools/call", {"name": "count_calls"}),
        request(8, "tools/call", {"name": "count_calls"}),
        request(9, "tools/call", {"name": "sum", "arguments": {"a": 1.1, "b": 2}}),
        request(10, "tools/call", {"name": "search", "arguments": {"query": "", "limit": 0}}),
    ]
    payload = "\n".join(json.dumps(m) for m in messages) + "\n{broken json}\n"
    proc = subprocess.run([sys.argv[1]], input=payload, text=True, capture_output=True, timeout=15)
    if proc.returncode:
        raise RuntimeError(f"server failed: {proc.stderr}")
    responses = [json.loads(line) for line in proc.stdout.splitlines()]
    assert len(responses) == 11, responses
    by_id = {m["id"]: m for m in responses}
    assert by_id[1]["result"]["protocolVersion"] == "2025-11-25"
    assert len(by_id[2]["result"]["tools"]) == 5
    assert by_id[3]["result"]["structuredContent"] == {"value": 42}
    search = by_id[4]["result"]["structuredContent"]
    assert search["count"] == len(search["matches"]) and search["count"] > 0
    assert "internal_note" not in search
    assert by_id[5]["result"]["isError"] is True
    assert by_id[6]["result"]["content"][0]["text"] == "line1\nline2"
    assert by_id[7]["result"]["structuredContent"]["value"] == 1
    assert by_id[8]["result"]["structuredContent"]["value"] == 2
    assert by_id[9]["result"]["isError"] is True
    assert by_id[10]["result"]["structuredContent"] == {"matches": [], "count": 0}
    assert by_id[None]["error"]["code"] == -32700
    for response in responses:
        result = response.get("result", {})
        if "structuredContent" in result:
            assert json.loads(result["content"][0]["text"]) == result["structuredContent"]
    print("stdio: handshake, five tools, generated output, errors and EOF passed")


if __name__ == "__main__":
    main()
