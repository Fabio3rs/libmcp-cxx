#!/usr/bin/env python3
"""Exercise the same typed tool contracts through both official SDK transports."""
import argparse
import asyncio
from contextlib import asynccontextmanager

from hypothesis import given, settings, strategies as st
from mcp import ClientSession, StdioServerParameters, types
from mcp.client.stdio import stdio_client
from mcp.client.streamable_http import streamable_http_client

INT32_MIN = -(2**31)
INT32_MAX = 2**31 - 1


@asynccontextmanager
async def http_streams(executable):
    server = await asyncio.create_subprocess_exec(
        executable, "0", stdout=asyncio.subprocess.DEVNULL,
        stderr=asyncio.subprocess.PIPE,
    )
    try:
        line = await server.stderr.readline()
        prefix, _, port = line.partition(b"=")
        assert prefix == b"MCP_HTTP_PORT", line
        async with streamable_http_client(f"http://127.0.0.1:{int(port)}/mcp") as streams:
            yield streams
    finally:
        if server.returncode is None:
            try:
                server.terminate()
            except ProcessLookupError:
                pass
            try:
                await asyncio.wait_for(server.wait(), 5)
            except TimeoutError:
                server.kill()
                await server.wait()


async def call(session, name, arguments=None):
    result = await session.call_tool(name, arguments)
    assert isinstance(result, types.CallToolResult), result
    return result


async def matrix(session):
    tools = {tool.name: tool for tool in (await session.list_tools()).tools}
    assert set(tools) == {"sum", "search", "validate_percent", "echo", "count_calls"}
    assert set(tools["sum"].input_schema["required"]) == {"a", "b"}
    assert tools["sum"].output_schema["properties"]["value"]["type"] == "integer"

    for limit in ({}, {"limit": None}, {"limit": 1}, {"limit": 0}):
        result = await call(session, "search", {"query": "CMAKE", **limit})
        matches = [] if limit.get("limit") == 0 else ["CMake"]
        assert not result.is_error
        assert result.structured_content == {"matches": matches, "count": len(matches)}
    for value in (0, 100, -1, 101, True):
        result = await call(session, "validate_percent", {"value": value})
        valid = type(value) is int and 0 <= value <= 100
        assert bool(result.is_error) == (not valid)
        assert result.structured_content == ({"value": value} if valid else None)
    for count in (1, 2):
        result = await call(session, "count_calls")
        assert not result.is_error
        assert result.structured_content == {"value": count}


async def run(connection, exercise):
    async with asyncio.timeout(20):
        async with connection as streams:
            async with ClientSession(*streams, read_timeout_seconds=5) as session:
                initialized = await session.initialize()
                assert initialized.protocol_version == "2025-11-25"
                assert initialized.capabilities.tools is not None
                await session.send_ping()
                await exercise(session)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("transport", choices=("stdio", "http"))
    parser.add_argument("executable")
    args = parser.parse_args()

    def connect():
        if args.transport == "stdio":
            return stdio_client(StdioServerParameters(command=args.executable))
        return http_streams(args.executable)

    asyncio.run(run(connect(), matrix))

    operands = st.one_of(
        st.integers(INT32_MIN, INT32_MAX),
        st.integers(INT32_MIN - 1024, INT32_MIN - 1),
        st.integers(INT32_MAX + 1, INT32_MAX + 1024),
        st.booleans(),
        st.none(),
        st.floats(allow_nan=False, allow_infinity=False),
        st.text(max_size=12),
    )

    @settings(max_examples=30, deadline=None, derandomize=True)
    @given(
        a=operands,
        b=operands,
        message=st.text(max_size=64),
    )
    def fuzz_tools(a, b, message):
        async def exercise(session):
            result = await call(session, "sum", {"a": a, "b": b})
            valid = all(type(value) is int and INT32_MIN <= value <= INT32_MAX
                        for value in (a, b))
            assert bool(result.is_error) == (not valid)
            assert result.structured_content == ({"value": a + b} if valid else None)

            echoed = await call(session, "echo", {"message": message})
            assert not echoed.is_error
            assert len(echoed.content) == 1
            assert isinstance(echoed.content[0], types.TextContent)
            assert echoed.content[0].text == message

        asyncio.run(run(connect(), exercise))

    fuzz_tools()
    print(f"{args.transport}: official SDK matrix and Hypothesis checks passed")


if __name__ == "__main__":
    main()
