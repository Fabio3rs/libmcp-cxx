"""Connect the stdio C++ client to the C++ server and the official Python SDK."""

import asyncio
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
    from mcp.server.mcpserver import MCPServer
    from pydantic import BaseModel, ConfigDict, Field

    server = MCPServer("official-python-sdk", version="1")
    Int32 = Annotated[int, Field(ge=-(2**31), le=2**31 - 1)]

    class SumOutput(BaseModel):
        model_config = ConfigDict(extra="forbid")
        value: int = Field(ge=-(2**32), le=2**32 - 2)

    @server.tool()
    def sum(a: Int32, b: Int32) -> SumOutput:
        return SumOutput(value=a + b)

    if mode == "stdio":
        server.run(transport="stdio")
    else:
        import uvicorn

        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            port = listener.getsockname()[1]
            app = server.streamable_http_app(json_response=mode == "json")
            print(f"MCP_HTTP_PORT={port}", file=sys.stderr, flush=True)
            uvicorn.Server(uvicorn.Config(app, log_level="warning")).run(sockets=[listener])


def verify(client, command, *client_args):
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
                        if peer.wait(timeout=15) != 0:
                            raise RuntimeError("C++ client rejected the server exchange")
                    finally:
                        if peer.poll() is None:
                            peer.kill()
                if server.wait(timeout=10) != 0:
                    raise RuntimeError("MCP server did not shut down cleanly")
            finally:
                if server.poll() is None:
                    server.kill()


async def verify_http(client, command):
    server = await asyncio.create_subprocess_exec(*command, stderr=asyncio.subprocess.PIPE)
    try:
        line = await asyncio.wait_for(server.stderr.readline(), timeout=15)
        if not line.startswith(b"MCP_HTTP_PORT="):
            raise RuntimeError(f"HTTP server did not publish its port: {line!r}")
        port = str(int(line.split(b"=", 1)[1]))
        await asyncio.to_thread(subprocess.run, [client, port], check=True, timeout=15)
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


async def verify_all_http(client, server):
    await verify_http(client, [server, "0"])
    for mode in ("json", "sse"):
        await verify_http(client, [sys.executable, __file__, "--server", mode])
    await asyncio.to_thread(verify_http_cap, client)


if __name__ == "__main__":
    if sys.argv[1] == "--server":
        python_server(*sys.argv[2:])
    elif sys.argv[1] == "--http":
        client, cpp_server = [str(Path(arg).resolve()) for arg in sys.argv[2:]]
        asyncio.run(verify_all_http(client, cpp_server))
    else:
        client, cpp_server = [str(Path(arg).resolve()) for arg in sys.argv[1:]]
        verify(client, [cpp_server])
        verify(client, [sys.executable, __file__, "--server"])
        verify(client, [cpp_server], "--dynamic")
        verify(client, [sys.executable, __file__, "--server"], "--dynamic")
