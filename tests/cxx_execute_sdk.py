"""Run the module server twice through a launcher and the official Python SDK."""

import asyncio
import os
import sys

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client


async def verify(command, args):
    launch = StdioServerParameters(command=command, args=args, env=dict(os.environ))
    async with asyncio.timeout(90):
        for _ in range(2):
            async with stdio_client(launch) as (read, write):
                async with ClientSession(read, write) as session:
                    initialized = await session.initialize()
                    assert initialized.protocol_version == "2025-11-25"
                    assert initialized.server_info.name == "cxx-execute-module"
                    assert [tool.name for tool in (await session.list_tools()).tools] == ["sum"]
                    result = await session.call_tool("sum", {"a": 20, "b": 22})
                    assert not result.is_error and result.structured_content == {"value": 42}


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: cxx_execute_sdk.py launcher [launcher-args ...]")
    asyncio.run(verify(sys.argv[1], sys.argv[2:]))
