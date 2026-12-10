"""Connect the stdio C++ client to the C++ server and the official Python SDK."""

from contextlib import ExitStack
import os
from pathlib import Path
import subprocess
import sys


def python_server():
    from mcp.server.mcpserver import MCPServer

    server = MCPServer("official-python-sdk", version="1")

    @server.tool()
    def sum(a: int, b: int) -> dict[str, int]:
        return {"value": a + b}

    server.run(transport="stdio")


def verify(client, command):
    with ExitStack() as pipes:
        server_read_fd, client_write_fd = os.pipe()
        server_input = pipes.enter_context(os.fdopen(server_read_fd, "rb"))
        client_output = pipes.enter_context(os.fdopen(client_write_fd, "wb"))
        client_read_fd, server_write_fd = os.pipe()
        client_input = pipes.enter_context(os.fdopen(client_read_fd, "rb"))
        server_output = pipes.enter_context(os.fdopen(server_write_fd, "wb"))
        with subprocess.Popen(command, stdin=server_input, stdout=server_output) as server:
            try:
                with subprocess.Popen([client], stdin=client_input, stdout=client_output) as peer:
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


if __name__ == "__main__":
    if sys.argv[1:] == ["--server"]:
        python_server()
    else:
        client, cpp_server = [str(Path(arg).resolve()) for arg in sys.argv[1:]]
        verify(client, [cpp_server])
        verify(client, [sys.executable, __file__, "--server"])
