"""Connect the stdio C++ client to the C++ server and the official Python SDK."""

import asyncio
import json
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
from pathlib import Path
import socket
import subprocess
import sys
import threading
from typing import Annotated


def python_server(mode="stdio"):
    from mcp.server.mcpserver import Context, MCPServer
    from pydantic import BaseModel, ConfigDict, Field

    server = MCPServer("official-python-sdk", version="1")
    Int32 = Annotated[int, Field(ge=-(2**31), le=2**31 - 1)]

    class SumOutput(BaseModel):
        model_config = ConfigDict(extra="forbid")
        value: int = Field(ge=-(2**32), le=2**32 - 2)

    @server.tool()
    def sum(a: Int32, b: Int32) -> SumOutput:
        return SumOutput(value=a + b)

    if mode == "subscriptions":
        @server.tool()
        async def publish(ctx: Context) -> str:
            await ctx.notify_tools_changed()
            return "published"

    if mode == "stdio":
        server.run(transport="stdio")
    else:
        import uvicorn

        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            port = listener.getsockname()[1]
            app = server.streamable_http_app(
                json_response=mode == "json", stateless_http=mode == "subscriptions"
            )
            print(f"MCP_HTTP_PORT={port}", file=sys.stderr, flush=True)
            uvicorn.Server(uvicorn.Config(app, log_level="warning")).run(sockets=[listener])


def verify(client, command, *client_args, expected_exit=0):
    with ExitStack() as pipes:
        server_read_fd, client_write_fd = os.pipe()
        server_input = pipes.enter_context(os.fdopen(server_read_fd, "rb"))
        client_output = pipes.enter_context(os.fdopen(client_write_fd, "wb"))
        client_read_fd, server_write_fd = os.pipe()
        client_input = pipes.enter_context(os.fdopen(client_read_fd, "rb"))
        server_output = pipes.enter_context(os.fdopen(server_write_fd, "wb"))
        with subprocess.Popen(command, stdin=server_input, stdout=server_output) as server:
            try:
                with subprocess.Popen([client, *client_args], stdin=client_input, stdout=client_output) as peer:
                    try:
                        for stream in (server_input, client_output, client_input, server_output):
                            stream.close()
                        if peer.wait(timeout=15) != expected_exit:
                            raise RuntimeError("C++ client rejected the server exchange")
                    finally:
                        if peer.poll() is None:
                            peer.kill()
                if server.wait(timeout=10) != 0:
                    raise RuntimeError("MCP server did not shut down cleanly")
            finally:
                if server.poll() is None:
                    server.kill()


def quiet_legacy_server(late):
    def request(method):
        message = json.loads(sys.stdin.readline())
        assert message["method"] == method, message
        return message

    def result(message, value):
        print(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": value}), flush=True)

    probe = request("server/discover")
    if late == "modern-error":
        print(json.dumps({"jsonrpc": "2.0", "id": probe["id"],
                          "error": {"code": -32022, "message": "Unsupported protocol version"}}), flush=True)
        assert sys.stdin.readline() == ""
        return
    init = request("initialize")
    assert init["id"] != probe["id"]
    assert "_meta" not in init["params"]
    rejection = {"jsonrpc": "2.0", "id": probe["id"], "error": {"code": -32601, "message": "Unknown method"}}
    if late == "init-error":
        print(json.dumps({**rejection, "id": init["id"]}), flush=True)
        assert sys.stdin.readline() == ""
        return
    print(json.dumps({"jsonrpc": "2.0", "id": "probe-ping", "method": "ping", "params": {}}), flush=True)
    assert json.loads(sys.stdin.readline()) == {"jsonrpc": "2.0", "id": "probe-ping", "result": {}}
    if late == "before":
        print(json.dumps(rejection), flush=True)
    result(init, {"protocolVersion": "2025-11-25", "serverInfo": {"name": "legacy", "version": "1"},
                  "capabilities": {"tools": {}}})
    request("notifications/initialized")
    listing = request("tools/list")
    if late == "after":
        print(json.dumps(rejection), flush=True)
    result(listing, {"tools": [{"name": "sum", "inputSchema": {"type": "object"}}]})
    call = request("tools/call")
    result(call, {"structuredContent": {"value": 42}, "content": []})
    assert sys.stdin.readline() == ""


async def verify_http(client, command, *client_args, verifier=None):
    server = await asyncio.create_subprocess_exec(*command, stderr=asyncio.subprocess.PIPE)
    try:
        line = await asyncio.wait_for(server.stderr.readline(), timeout=15)
        if not line.startswith(b"MCP_HTTP_PORT="):
            raise RuntimeError(f"HTTP server did not publish its port: {line!r}")
        port = str(int(line.split(b"=", 1)[1]))
        if verifier is None:
            await asyncio.to_thread(subprocess.run, [client, port, *client_args], check=True, timeout=15)
        else:
            await verifier(client, port)
    finally:
        if server.returncode is None:
            server.terminate()
        try:
            await asyncio.wait_for(server.communicate(), timeout=5)
        except asyncio.TimeoutError:
            server.kill()
            await server.communicate()


def verify_http_cap(client):
    class OversizedResponse(BaseHTTPRequestHandler):
        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            body = b" " * (1024 * 1024 + 1)
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    with HTTPServer(("127.0.0.1", 0), OversizedResponse) as server:
        listener = threading.Thread(target=server.serve_forever)
        listener.start()
        try:
            result = subprocess.run([client, str(server.server_port)], capture_output=True, timeout=15)
            if result.returncode != 1 or b"response exceeds configured byte limit" not in result.stderr:
                raise RuntimeError(f"C++ client did not reject an oversized reply: {result.stderr!r}")
        finally:
            server.shutdown()
            listener.join()


async def verify_subscriptions(client, port):
    from mcp import ClientSession
    from mcp.client.streamable_http import streamable_http_client

    peer = await asyncio.create_subprocess_exec(
        client, port, "--listen", stdout=asyncio.subprocess.PIPE
    )
    try:
        ready = await asyncio.wait_for(peer.stdout.readline(), timeout=6)
        if ready.strip() != b"Listening for tool changes":
            raise RuntimeError(f"C++ client did not acknowledge the subscription: {ready!r}")
        async with streamable_http_client(f"http://127.0.0.1:{port}/mcp") as (read, write):
            async with ClientSession(read, write) as session:
                await session.initialize()
                result = await session.call_tool("publish", {})
                if result.is_error:
                    raise RuntimeError(f"Python server did not publish the event: {result!r}")
        output, _ = await asyncio.wait_for(peer.communicate(), timeout=6)
        if peer.returncode != 0 or output.strip() != b"Tools list changed":
            raise RuntimeError(f"C++ client did not consume the Python event: {output!r}")
    finally:
        if peer.returncode is None:
            peer.kill()
            await peer.wait()


async def verify_all_http(client, server):
    await verify_http(client, [server, "0"])
    for mode in ("json", "sse"):
        await verify_http(client, [sys.executable, __file__, "--server", mode])
    await verify_http(client, [server, "0"], "--async")
    await verify_http(client, [sys.executable, __file__, "--server", "json"], "--async")
    await verify_http(client, [sys.executable, __file__, "--server", "subscriptions"],
                      verifier=verify_subscriptions)
    await asyncio.to_thread(verify_http_cap, client)


if __name__ == "__main__":
    if sys.argv[1] == "--server":
        python_server(*sys.argv[2:])
    elif sys.argv[1] == "--quiet-legacy":
        quiet_legacy_server(sys.argv[2])
    elif sys.argv[1] == "--http":
        client, cpp_server = [str(Path(arg).resolve()) for arg in sys.argv[2:]]
        asyncio.run(verify_all_http(client, cpp_server))
    else:
        client, cpp_server = [str(Path(arg).resolve()) for arg in sys.argv[1:]]
        verify(client, [cpp_server], "--auto")
        for timing in ("silent", "before", "after"):
            verify(client, [sys.executable, __file__, "--quiet-legacy", timing], "--auto")
        for failure in ("modern-error", "init-error"):
            verify(client, [sys.executable, __file__, "--quiet-legacy", failure], "--auto", expected_exit=1)
        verify(client, [cpp_server])
        verify(client, [sys.executable, __file__, "--server"])
        verify(client, [cpp_server], "--dynamic")
        verify(client, [sys.executable, __file__, "--server"], "--dynamic")
