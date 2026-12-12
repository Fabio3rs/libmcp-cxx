"""Measure optional MCP server features against a two-tool baseline on Linux."""

import argparse
import asyncio
import contextlib
import http.client
import json
from pathlib import Path
import time

from http_workers import VERSION, proc_status, subscription
from transport import StdioSession, percentile, request


PROFILES = ("raw", "typed", "http", "auth", "tasks", "subscriptions", "multimodal")
HTTP_PROFILES = {"http", "auth", "subscriptions"}


async def measure(binary, profile, warmup, calls):
    uses_http = profile in HTTP_PROFILES
    start = time.perf_counter_ns()
    process = await asyncio.create_subprocess_exec(
        str(binary.resolve()),
        stdin=asyncio.subprocess.DEVNULL if uses_http else asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        limit=1024 * 1024,
    )
    with contextlib.ExitStack() as cleanup:
        try:
            if uses_http:
                port = int(await asyncio.wait_for(process.stdout.readline(), 10))
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
                cleanup.callback(connection.close)
                headers = {
                    "Accept": "application/json, text/event-stream",
                    "Content-Type": "application/json",
                    "MCP-Protocol-Version": VERSION,
                }
                if profile == "auth":
                    headers["Authorization"] = "Bearer loopback-profile"

                async def exchange(method, name, payload):
                    routing = {"Mcp-Method": method}
                    if name:
                        routing["Mcp-Name"] = name
                    connection.request("POST", "/mcp", body=payload, headers=headers | routing)
                    response = connection.getresponse()
                    data = response.read()
                    if response.status != 200:
                        raise RuntimeError(f"{method} failed: HTTP {response.status} {data[:256]!r}")
                    return json.loads(data)
            else:
                session = StdioSession(process)

                async def exchange(_method, _name, payload):
                    return await session.exchange(payload)

            meta = {
                "io.modelcontextprotocol/protocolVersion": VERSION,
                "io.modelcontextprotocol/clientCapabilities": {},
            }
            if profile == "tasks":
                meta["io.modelcontextprotocol/clientCapabilities"] = {
                    "extensions": {"io.modelcontextprotocol/tasks": {}},
                }

            async def call(method, request_id, route_name=None, **params):
                payload = request(method, request_id, _meta=meta, **params)
                before = time.perf_counter_ns()
                reply = await exchange(method, route_name, payload)
                elapsed = time.perf_counter_ns() - before
                if reply.get("id") != request_id or "result" not in reply:
                    raise RuntimeError(f"{method} failed: {str(reply)[:256]}")
                return reply["result"], elapsed

            discovery, _ = await call("server/discover", 1)
            startup_ms = (time.perf_counter_ns() - start) / 1e6
            if VERSION not in discovery["supportedVersions"]:
                raise RuntimeError("fixture did not negotiate modern MCP")
            if profile == "subscriptions":
                stream, response = subscription(port)
                cleanup.callback(stream.close)
                cleanup.callback(response.close)
            idle = proc_status(process.pid)

            latencies = []
            polls = []
            for i in range(warmup + calls):
                result, elapsed = await call("tools/call", 2 * i + 2, "probe",
                                             name="probe", arguments={})
                if profile == "tasks":
                    if result["resultType"] != "task":
                        raise RuntimeError("fixture did not return a Task")
                    snapshot, poll = await call("tasks/get", 2 * i + 3, taskId=result["taskId"])
                    if snapshot.get("status") != "completed":
                        raise RuntimeError("fixture Task did not complete")
                    result = snapshot["result"]
                    if i >= warmup:
                        polls.append(poll)
                if result.get("structuredContent") != 42:
                    raise RuntimeError("fixture returned the wrong value")
                if profile == "multimodal":
                    image = result["content"][0]
                    if image.get("type") != "image" or len(image["data"]) != 87384:
                        raise RuntimeError("fixture did not return the expected 64 KiB image")
                if i >= warmup:
                    latencies.append(elapsed)

            final = proc_status(process.pid)
            row = {
                "profile": profile, "startup_ms": startup_ms,
                "p50_us": percentile(latencies, 0.50), "p95_us": percentile(latencies, 0.95),
                "idle": idle, "after_calls": final,
                "executable_bytes": binary.stat().st_size,
            }
            if polls:
                row["poll_p50_us"] = percentile(polls, 0.50)
            return row
        finally:
            cleanup.close()
            if process.returncode is None:
                if uses_http:
                    process.terminate()
                else:
                    process.stdin.close()
                try:
                    await asyncio.wait_for(process.wait(), 10)
                except TimeoutError:
                    process.kill()
                    await process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--warmup", type=int, default=15)
    parser.add_argument("--calls", type=int, default=120)
    parser.add_argument("--trials", type=int, default=5)
    args = parser.parse_args()
    if min(args.calls, args.trials) < 1 or args.warmup < 0 or args.calls + args.warmup > 256:
        parser.error("use positive calls and trials, with 0–256 total calls including warmup")
    for trial in range(args.trials):
        profiles = PROFILES if trial % 2 == 0 else reversed(PROFILES)
        for profile in profiles:
            binary = args.build / f"mcp_profile_{profile}"
            print(json.dumps(asyncio.run(measure(binary, profile, args.warmup, args.calls))),
                  flush=True)


if __name__ == "__main__":
    main()
