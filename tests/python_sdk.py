#!/usr/bin/env python3
"""Exercise the same typed tool contracts through both official SDK transports."""
import argparse
import asyncio
import os
import struct
import sys
from contextlib import asynccontextmanager
from importlib.metadata import version

from anyio.from_thread import start_blocking_portal
from hypothesis import example, given, seed, settings, strategies as st
from jsonschema import Draft202012Validator
from mcp import ClientSession, StdioServerParameters, types
from mcp.client.stdio import stdio_client
from mcp.client.streamable_http import streamable_http_client

INT32_MIN = -(2**31)
INT32_MAX = 2**31 - 1
UINT64_MAX = 2**64 - 1
SDK_VERSION = "2.3.0"
PROFILES = {"quick": 100, "normal": 1_000, "extended": 10_000, "release": 10_000}
CATALOG = ("CMake", "Conan", "cpp-httplib", "cxx_execute", "GambiarraORM", "pkg-config")
ASCII_LOWER = str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz")


def is_json_integer(value):
    return type(value) is int or (type(value) is float and value.is_integer())


@st.composite
def search_arguments(draw):
    query_name = draw(st.sampled_from(("query", "q")))
    limit_name = draw(st.sampled_from(("limit", "max_results")))
    query = draw(st.one_of(st.sampled_from(("", "C", "CMAKE", "pkg-", "ORM")),
                           st.text(max_size=16)))
    arguments = {query_name: query}
    if draw(st.booleans()):
        arguments[limit_name] = draw(st.one_of(
            st.none(), st.integers(0, 65535), st.integers(0, 65535).map(float),
        ))
    if draw(st.booleans()):
        arguments["case_sensitive"] = draw(st.booleans())

    mutation = draw(st.sampled_from((
        None, None, "missing-query", "duplicate-query", "duplicate-limit",
        "invalid-limit", "invalid-case", "unknown-property",
    )))
    if mutation == "missing-query":
        del arguments[query_name]
    elif mutation == "duplicate-query":
        arguments["q" if query_name == "query" else "query"] = query
    elif mutation == "duplicate-limit":
        arguments["limit"] = arguments["max_results"] = 1
    elif mutation == "invalid-limit":
        arguments[limit_name] = draw(st.sampled_from((-1, 65536, False, 1.5, "1")))
    elif mutation == "invalid-case":
        arguments["case_sensitive"] = draw(st.sampled_from((None, 0, 1, "true")))
    elif mutation == "unknown-property":
        arguments["unknown"] = None

    expected = None
    if mutation is None:
        limit = arguments.get(limit_name)
        sensitive = arguments.get("case_sensitive", False)
        needle = query if sensitive else query.translate(ASCII_LOWER)
        matches = [item for item in CATALOG
                   if needle in (item if sensitive else item.translate(ASCII_LOWER))]
        if limit is not None:
            matches = matches[:int(limit)]
        expected = {"matches": matches, "count": len(matches)}
    return arguments, expected


async def drain_stderr(stream):
    while chunk := await stream.read(4096):
        sys.stderr.buffer.write(chunk)
        sys.stderr.buffer.flush()


@asynccontextmanager
async def http_streams(executable, path=None):
    command = [executable, "0"]
    if path is not None:
        command.append(path)
    server = await asyncio.create_subprocess_exec(
        *command, stdout=asyncio.subprocess.DEVNULL,
        stderr=asyncio.subprocess.PIPE,
    )
    stderr_task = None
    try:
        line = await asyncio.wait_for(server.stderr.readline(), 10)
        stderr_task = asyncio.create_task(drain_stderr(server.stderr))
        prefix, _, port = line.partition(b"=")
        assert prefix == b"MCP_HTTP_PORT", line
        async with streamable_http_client(f"http://127.0.0.1:{int(port)}{path or '/mcp'}") as streams:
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
        if stderr_task is not None:
            await stderr_task


async def call(session, name, arguments=None):
    result = await session.call_tool(name, arguments)
    assert isinstance(result, types.CallToolResult), result
    return result


async def matrix(session):
    tools = {tool.name: tool for tool in (await session.list_tools()).tools}
    assert set(tools) == {"sum", "search", "validate_percent", "echo", "count_calls"}
    assert set(tools["sum"].input_schema["required"]) == {"a", "b"}
    assert tools["sum"].output_schema["properties"]["value"]["type"] == "integer"
    assert tools["sum"].title == "Sum"
    assert tools["sum"].annotations is not None
    assert tools["sum"].annotations.read_only_hint is True
    assert tools["sum"].annotations.open_world_hint is False

    for tool in tools.values():
        Draft202012Validator.check_schema(tool.input_schema)
        if tool.output_schema is not None:
            Draft202012Validator.check_schema(tool.output_schema)
    for arguments in ({"a": 1}, {"a": 1, "b": 2, "third": 3}):
        result = await call(session, "sum", arguments)
        assert result.is_error and result.structured_content is None

    search_validator = Draft202012Validator(tools["search"].input_schema)
    alias_cases = (
        ({"q": "CMAKE"}, True),
        ({"q": "CMAKE", "max_results": None}, True),
        ({"q": "CMAKE", "max_results": 1}, True),
        ({"query": "CMAKE", "q": "CMAKE"}, False),
        ({"q": "CMAKE", "limit": None, "max_results": 1}, False),
        ({"max_results": 1}, False),
    )
    for arguments, valid in alias_cases:
        assert search_validator.is_valid(arguments) == valid
        result = await call(session, "search", arguments)
        assert bool(result.is_error) == (not valid)
        assert result.structured_content == ({"matches": ["CMake"], "count": 1} if valid else None)

    for limit in ({}, {"limit": None}, {"limit": 1}, {"limit": 0}):
        result = await call(session, "search", {"query": "CMAKE", **limit})
        matches = [] if limit.get("limit") == 0 else ["CMake"]
        assert not result.is_error
        assert result.structured_content == {"matches": matches, "count": len(matches)}
    for limit in (65535, 65535.0, 65536, -1, False, 1.5):
        result = await call(session, "search", {"query": "CMake", "limit": limit})
        valid = is_json_integer(limit) and 0 <= limit <= 65535
        assert bool(result.is_error) == (not valid)
        assert result.structured_content == ({"matches": ["CMake"], "count": 1} if valid else None)
    for value in (0, 100, 0.0, 100.0, -1, 101, True, 1.25):
        result = await call(session, "validate_percent", {"value": value})
        valid = is_json_integer(value) and 0 <= value <= 100
        assert bool(result.is_error) == (not valid)
        assert result.structured_content == ({"value": value} if valid else None)
    for count in (1, 2):
        result = await call(session, "count_calls")
        assert not result.is_error
        assert result.structured_content == {"value": count}

    concurrent = await asyncio.gather(*(call(session, "count_calls") for _ in range(8)))
    assert all(not result.is_error for result in concurrent)
    assert sorted(result.structured_content["value"] for result in concurrent) == list(range(3, 11))


@asynccontextmanager
async def open_session(connection):
    async with connection as streams:
        async with ClientSession(*streams, read_timeout_seconds=5) as session:
            async with asyncio.timeout(15):
                initialized = await session.initialize()
                assert initialized.protocol_version == "2025-11-25"
                assert initialized.capabilities.tools is not None
                await session.send_ping()
            yield session, initialized


async def check_stdio_progress(connection, modern):
    updates = []

    async def receive(progress, total, message):
        updates.append((progress, total, message))

    async with connection as streams:
        async with ClientSession(*streams, read_timeout_seconds=5) as session:
            if modern:
                await session.discover()
            else:
                await session.initialize()
            result = await session.call_tool("measure_progress", progress_callback=receive)
            assert not result.is_error
            assert result.structured_content == (42 if modern else {"value": 42})
            assert updates == [(0, 2, "starting"), (2, 2, "finished")]


async def check_prompts(connection, modern):
    async with connection as streams:
        async with ClientSession(*streams, read_timeout_seconds=5) as session:
            info = await session.discover() if modern else await session.initialize()
            assert info.capabilities.prompts is not None
            assert not info.capabilities.prompts.list_changed
            page = await session.list_prompts()
            assert page.next_cursor is None
            if modern:
                assert page.ttl_ms == 0 and page.cache_scope == "private"
            review, = (p for p in page.prompts if p.name == "review")
            assert [(arg.name, arg.required) for arg in review.arguments] == [("file", True), ("focus", False)]
            for arguments, expected in [({"file": "main.cpp"}, "main.cpp: general"),
                                        ({"file": "a", "focus": ""}, "a: ")]:
                result = await session.get_prompt("review", arguments)
                assert result.description == review.description
                msg, = result.messages
                assert msg.role == "user" and msg.content.text == expected
            reference = await session.get_prompt("reference")
            assert reference.description == "Project guide"
            user, assistant = reference.messages
            assert user.role == "user" and user.content.type == "text"
            assert assistant.role == "assistant" and assistant.content.type == "resource_link"
            assert str(assistant.content.uri) == "memory://guide"


async def modern_tools(connection):
    async with connection as streams:
        async with ClientSession(*streams, read_timeout_seconds=5) as session:
            discovery = await session.discover()
            assert "2026-07-28" in discovery.supported_versions
            assert discovery.instructions.startswith("\n# Typed tools\n")
            server_info = discovery.meta["io.modelcontextprotocol/serverInfo"]
            assert server_info["title"].startswith("Typed ")
            listing = await session.list_tools()
            tool = next(item for item in listing.tools if item.name == "sum")
            assert tool.output_schema["type"] == "integer"
            result = await call(session, "sum", {"a": 19, "b": 23})
            assert result.structured_content == 42
            assert result.content[0].text == "42"


async def run_matrix(connection):
    async with open_session(connection) as (session, initialized):
        assert initialized.instructions.startswith("\n# Typed tools\n")
        assert initialized.server_info.title.startswith("Typed ")
        await matrix(session)


@st.composite
def compound_arguments(draw):
    signed = st.integers(-32768, 32767)
    unsigned = st.integers(0, 65535)
    optional_unsigned = st.one_of(st.none(), unsigned)
    values = {
        "amplitude": draw(st.floats(width=32, allow_nan=False, allow_infinity=False)),
        "position": [draw(st.sampled_from(("exact", "rounded"))), draw(st.lists(signed, max_size=6))],
        "channels": draw(st.dictionaries(st.text(max_size=8),
                                         st.lists(optional_unsigned, min_size=2, max_size=2), max_size=4)),
        "detail": draw(st.one_of(st.integers(0, 2**32 - 1).map(lambda value: ["number", value]),
                                 st.text(max_size=16).map(lambda value: ["text", value]))),
        "flags": draw(st.dictionaries(st.text(max_size=8),
                                      st.tuples(signed, st.booleans()).map(list), max_size=4)),
        "selector": draw(st.one_of(st.integers(0, UINT64_MAX), st.booleans())),
    }
    mutation = draw(st.sampled_from(
        (None, None, "enum", "signed", "array", "unsigned", "tag", "float-bool", "pair", "selector"),
    ))
    if mutation == "enum":
        values["position"][0] = "unknown"
    elif mutation == "signed":
        values["position"][1].append(draw(st.sampled_from((-32769, 32768, True, 0.5))))
    elif mutation == "array":
        values["channels"]["test"] = [None]
    elif mutation == "unsigned":
        values["channels"]["test"] = [None, draw(st.sampled_from((-1, 65536, False)))]
    elif mutation == "tag":
        values["detail"] = draw(st.sampled_from((["missing", 1], ["number", 2**32], ["text", 1])))
    elif mutation == "float-bool":
        values["amplitude"] = False
    elif mutation == "pair":
        values["flags"]["test"] = draw(st.sampled_from(([1], [1, 0], [1, True, False])))
    elif mutation == "selector":
        values["selector"] = draw(st.sampled_from((-1, UINT64_MAX + 1, None, "true")))
    return values, mutation is None


def fuzz_compound_codecs(connect, hypothesis_settings, run_seed):
    @hypothesis_settings
    @given(case=compound_arguments())
    def exercise(case):
        arguments, valid = case
        assert input_schema.is_valid(arguments) == valid, arguments
        result = portal.call(call, session, "echo_values", arguments)
        assert bool(result.is_error) == (not valid), arguments
        assert result.structured_content == (arguments if valid else None), arguments
        if valid:
            output_schema.validate(result.structured_content)

    async def check_float_boundaries(session):
        arguments = {"amplitude": 0.1, "position": ["exact", [-32768, 32767]],
                     "channels": {"λ\x00": [None, 65535]}, "detail": ["number", 2**32 - 1],
                     "flags": {"max": [32767, True]}, "selector": UINT64_MAX}
        rounded, = struct.unpack("f", struct.pack("f", arguments["amplitude"]))
        result = await call(session, "echo_values", arguments)
        assert not result.is_error and result.structured_content == (arguments | {"amplitude": rounded})
        overflow = arguments | {"selector": UINT64_MAX + 1}
        assert not input_schema.is_valid(overflow)
        assert (await call(session, "echo_values", overflow)).is_error
        assert (await call(session, "echo_values", arguments | {"amplitude": 1e39})).is_error
        underflow = arguments | {"amplitude": 1e-50}
        assert not input_schema.is_valid(underflow)
        assert (await call(session, "echo_values", underflow)).is_error

    if run_seed is not None:
        exercise = seed(run_seed)(exercise)
    with start_blocking_portal() as portal:
        with portal.wrap_async_context_manager(open_session(connect())) as (session, _):
            tool, = (tool for tool in portal.call(session.list_tools).tools
                     if tool.name == "echo_values")
            assert tool.name == "echo_values"
            Draft202012Validator.check_schema(tool.input_schema)
            Draft202012Validator.check_schema(tool.output_schema)
            input_schema = Draft202012Validator(tool.input_schema)
            output_schema = Draft202012Validator(tool.output_schema)
            portal.call(check_float_boundaries, session)
            exercise()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("transport", choices=("stdio", "http"))
    parser.add_argument("executable")
    parser.add_argument("--profile", choices=PROFILES,
                        default=os.environ.get("MCP_PYTHON_TEST_PROFILE", "quick"))
    parser.add_argument("--seed", type=int)
    parser.add_argument("--codec-fixture", action="store_true")
    parser.add_argument("--http-path")
    args = parser.parse_args()
    if args.http_path is not None and (args.transport != "http" or not args.http_path.startswith("/")):
        parser.error("--http-path requires HTTP and a path beginning with /")
    assert version("mcp") == SDK_VERSION, f"Expected official MCP SDK {SDK_VERSION}"

    def connect():
        if args.transport == "stdio":
            return stdio_client(StdioServerParameters(command=args.executable))
        return http_streams(args.executable, args.http_path)

    deterministic = args.profile == "quick" and args.seed is None
    database = {"database": None} if deterministic or args.seed is not None else {}
    hypothesis_settings = settings(max_examples=PROFILES[args.profile], deadline=None, print_blob=True,
                                   derandomize=deterministic, **database)
    if args.codec_fixture:
        for modern in (False, True):
            asyncio.run(check_prompts(connect(), modern))
            if args.transport == "stdio":
                asyncio.run(check_stdio_progress(connect(), modern))
        fuzz_compound_codecs(connect, hypothesis_settings, args.seed)
        print(f"{args.transport}: official SDK compound codec properties passed")
        return

    asyncio.run(run_matrix(connect()))
    asyncio.run(modern_tools(connect()))

    operands = st.one_of(
        st.integers(INT32_MIN - 1024, INT32_MIN - 1),
        st.integers(INT32_MAX + 1, INT32_MAX + 1024),
        st.integers(INT32_MIN, INT32_MAX).map(float),
        st.booleans(),
        st.none(),
        st.floats(allow_nan=False, allow_infinity=False),
        st.text(max_size=12),
    )

    def advertised_integer(name):
        field = sum_schema.schema["properties"][name]
        assert field["type"] == "integer"
        return st.integers(min_value=field["minimum"], max_value=field["maximum"])

    @hypothesis_settings
    @example(a=INT32_MIN, b=INT32_MAX, message="",
             search=({"q": "", "limit": 0}, {"matches": [], "count": 0}))
    @example(a=float(INT32_MIN), b=float(INT32_MAX), message="a\x00\n😀",
             search=({"q": "CMAKE", "max_results": 65535.0}, {"matches": ["CMake"], "count": 1}))
    @example(a=INT32_MAX + 1, b=0, message="overflow", search=({"query": "C", "limit": 65536}, None))
    @example(a=INT32_MIN - 1, b=0, message="underflow", search=({"query": "C", "limit": -1}, None))
    @example(a=True, b=2, message="boolean", search=({"query": "C", "limit": False}, None))
    @given(
        a=st.one_of(st.deferred(lambda: advertised_integer("a")), operands),
        b=st.one_of(st.deferred(lambda: advertised_integer("b")), operands),
        message=st.text(max_size=64),
        search=search_arguments(),
    )
    def fuzz_tools(a, b, message, search):
        arguments, expected = search
        assert search_schema.is_valid(arguments) == (expected is not None)

        async def exercise(session):
            sum_arguments = {"a": a, "b": b}
            valid = all(is_json_integer(value) and INT32_MIN <= value <= INT32_MAX
                        for value in sum_arguments.values())
            assert sum_schema.is_valid(sum_arguments) == valid
            result, echoed, found = await asyncio.gather(
                call(session, "sum", sum_arguments),
                call(session, "echo", {"message": message}),
                call(session, "search", arguments),
            )
            assert bool(result.is_error) == (not valid)
            assert result.structured_content == ({"value": int(a) + int(b)} if valid else None)

            assert not echoed.is_error
            assert len(echoed.content) == 1
            assert isinstance(echoed.content[0], types.TextContent)
            assert echoed.content[0].text == message
            assert bool(found.is_error) == (expected is None)
            assert found.structured_content == expected

        portal.call(exercise, session)

    if args.seed is not None:
        fuzz_tools = seed(args.seed)(fuzz_tools)
    with start_blocking_portal() as portal:
        with portal.wrap_async_context_manager(open_session(connect())) as (session, _):
            tools = {tool.name: tool for tool in portal.call(session.list_tools).tools}
            Draft202012Validator.check_schema(tools["sum"].input_schema)
            sum_schema = Draft202012Validator(tools["sum"].input_schema)
            search_schema = Draft202012Validator(tools["search"].input_schema)
            fuzz_tools()
    print(f"{args.transport}: official SDK matrix and Hypothesis checks passed")


if __name__ == "__main__":
    main()
