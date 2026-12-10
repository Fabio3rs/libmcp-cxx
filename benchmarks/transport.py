"""Measure sequential MCP calls in one stdio or loopback HTTP session."""

import argparse
import asyncio
import http.client
import json
import math
from pathlib import Path
import time


VERSION = "2025-11-25"
TIMEOUT = 10


def request(method, request_id=None, **params):
    message = {"jsonrpc": "2.0", "method": method, "params": params}
    if request_id is not None:
        message["id"] = request_id
    return json.dumps(message, separators=(",", ":")).encode()


def workloads():
    yield "trivial", "echo_number", {"value": 42}
    for label, count in [("small", 1), ("medium", 32), ("large", 512)]:
        yield label, "echo_batch", {
            "source": "sensor-array",
            "items": [{"name": f"sensor-{i}", "readings": [-1, 0, 1, 1000]} for i in range(count)],
        }


class HttpSession:
    def __init__(self, port):
        self.connection = http.client.HTTPConnection("127.0.0.1", port, timeout=TIMEOUT)
        self.headers = {
            "Accept": "application/json, text/event-stream",
            "Content-Type": "application/json",
            "MCP-Protocol-Version": VERSION,
        }

    async def exchange(self, payload, expected=200, method="POST"):
        self.connection.request(method, "/mcp", body=payload, headers=self.headers)
        response = self.connection.getresponse()
        raw = response.read()
        if response.status != expected:
            raise RuntimeError(f"expected HTTP {expected}, received {response.status}: {raw[:512]!r}")
        session = response.getheader("Mcp-Session-Id")
        if session:
            self.headers["Mcp-Session-Id"] = session
        return json.loads(raw) if raw else None

    async def close(self):
        try:
            if "Mcp-Session-Id" in self.headers:
                await self.exchange(None, expected=204, method="DELETE")
        finally:
            self.connection.close()


class StdioSession:
    def __init__(self, process):
        self.process = process

    async def exchange(self, payload, expected=200):
        self.process.stdin.write(payload + b"\n")
        await asyncio.wait_for(self.process.stdin.drain(), TIMEOUT)
        if expected == 202:
            return None
        raw = await asyncio.wait_for(self.process.stdout.readline(), TIMEOUT)
        if not raw:
            raise RuntimeError("benchmark server closed stdout before replying")
        return json.loads(raw)

    async def close(self):
        self.process.stdin.close()
        await self.process.stdin.wait_closed()


def resident_memory(pid):
    path = Path(f"/proc/{pid}/status")
    if not path.exists():
        return {}
    result = {}
    for line in path.read_text().splitlines():
        if line.startswith(("VmRSS:", "VmHWM:")):
            key, value, _unit = line.split()
            result[key[:-1]] = int(value)
    return result


async def sample(session, payload, request_id, arguments):
    started = time.perf_counter_ns()
    reply = await session.exchange(payload)
    elapsed = time.perf_counter_ns() - started
    if reply.get("id") != request_id or reply.get("result", {}).get("structuredContent") != arguments:
        raise RuntimeError(f"echo failed for request {request_id}")
    return elapsed


def percentile(values, ratio):
    return sorted(values)[math.ceil(ratio * len(values)) - 1] / 1000


async def measure(session, calls, warmup):
    rows = []
    next_id = 2
    for label, tool, arguments in workloads():
        payloads = [
            (i, request("tools/call", i, name=tool, arguments=arguments))
            for i in range(next_id, next_id + warmup + calls)
        ]
        next_id += len(payloads)
        for request_id, payload in payloads[:warmup]:
            await sample(session, payload, request_id, arguments)
        started = time.perf_counter_ns()
        latencies = [
            await sample(session, payload, request_id, arguments)
            for request_id, payload in payloads[warmup:]
        ]
        elapsed = (time.perf_counter_ns() - started) / 1e9
        rows.append({
            "workload": label,
            "request_bytes_min": min(len(payload) for _, payload in payloads[warmup:]),
            "request_bytes_max": max(len(payload) for _, payload in payloads[warmup:]),
            "calls": calls,
            "warmup": warmup,
            "calls_per_second": calls / elapsed,
            "p50_us": percentile(latencies, 0.50),
            "p95_us": percentile(latencies, 0.95),
        })
    return rows


async def run(args):
    http = args.transport == "http"
    started = time.perf_counter_ns()
    process = await asyncio.create_subprocess_exec(
        str(args.server.resolve()), f"--{args.transport}",
        stdin=asyncio.subprocess.DEVNULL if http else asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.DEVNULL if http else asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE, limit=1024 * 1024,
    )
    session = None
    try:
        if http:
            ready = await asyncio.wait_for(process.stderr.readline(), TIMEOUT)
            if not ready.startswith(b"MCP_HTTP_PORT="):
                raise RuntimeError(f"invalid HTTP readiness line: {ready!r}")
            session = HttpSession(int(ready.split(b"=", 1)[1]))
        else:
            session = StdioSession(process)
        reply = await session.exchange(request(
            "initialize", 1, protocolVersion=VERSION, capabilities={},
            clientInfo={"name": "transport-benchmark", "version": "1"},
        ))
        if reply.get("id") != 1 or reply.get("result", {}).get("protocolVersion") != VERSION:
            raise RuntimeError(f"initialize failed: {reply!r}")
        await session.exchange(request("notifications/initialized"), expected=202)
        ack = await session.exchange(request("ping", 0))
        if ack.get("id") != 0 or "result" not in ack:
            raise RuntimeError(f"startup ping failed: {ack!r}")
        startup_ms = (time.perf_counter_ns() - started) / 1e6
        idle = resident_memory(process.pid)
        rows = await measure(session, args.calls, args.warmup)
        memory = resident_memory(process.pid)
        return {
            "transport": args.transport,
            "protocol_version": VERSION,
            "startup_to_initialized_ms": startup_ms,
            "initial_rss_kib": idle.get("VmRSS"),
            "final_rss_kib": memory.get("VmRSS"),
            "peak_rss_kib": memory.get("VmHWM"),
            "executable_bytes": args.server.stat().st_size,
            "workloads": rows,
        }
    finally:
        try:
            if session is not None:
                await session.close()
        finally:
            if process.returncode is None:
                if http or session is None:
                    process.terminate()
                try:
                    await asyncio.wait_for(process.communicate(), TIMEOUT)
                except asyncio.TimeoutError:
                    process.kill()
                    await process.communicate()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("transport", choices=["stdio", "http"])
    parser.add_argument("server", type=Path)
    parser.add_argument("--calls", type=int, default=250)
    parser.add_argument("--warmup", type=int, default=25)
    args = parser.parse_args()
    if args.calls < 1 or args.warmup < 0:
        parser.error("calls must be positive and warmup cannot be negative")
    print(json.dumps(asyncio.run(run(args)), indent=2))


if __name__ == "__main__":
    main()
