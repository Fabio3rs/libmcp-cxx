"""Compare modern HTTP dispatch and SSE worker costs over loopback on Linux."""

import argparse
import concurrent.futures
import http.client
import json
import math
from pathlib import Path
import selectors
import statistics
import subprocess
import threading
import time


VERSION = "2026-07-28"


def proc_status(pid):
    wanted = {"Threads", "VmRSS", "VmHWM", "VmSize"}
    contents = Path(f"/proc/{pid}/status").read_text()
    return {
        name: int(value.split()[0])
        for line in contents.splitlines()
        for name, _, value in (line.partition(":"),)
        if name in wanted
    }


def post(connection, method, params, name=None):
    params["_meta"] = {
        **params.get("_meta", {}),
        "io.modelcontextprotocol/protocolVersion": VERSION,
        "io.modelcontextprotocol/clientCapabilities": {},
    }
    headers = {
        "Accept": "application/json, text/event-stream",
        "Content-Type": "application/json",
        "MCP-Protocol-Version": VERSION,
        "Mcp-Method": method,
    }
    if name is not None:
        headers["Mcp-Name"] = name
    body = json.dumps({"jsonrpc": "2.0", "method": method, "id": 1, "params": params})
    connection.request("POST", "/mcp", body=body, headers=headers)
    return connection.getresponse()


def subscription(port):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        response = post(connection, "subscriptions/listen",
                        {"notifications": {"toolsListChanged": True}})
        if response.status != 200 or "text/event-stream" not in response.getheader("Content-Type", ""):
            raise RuntimeError(f"subscription failed with HTTP {response.status}: {response.read()!r}")
        while line := response.readline():
            if line.startswith(b"data:"):
                frame = json.loads(line[5:])
                if frame.get("method") == "notifications/subscriptions/acknowledged":
                    return connection, response
                raise RuntimeError(f"subscription failed: {frame!r}")
        raise RuntimeError("subscription ended before acknowledgement")
    except BaseException:
        connection.close()
        raise


def work(port, start, mode, calls):
    times = []
    depths = []
    reservations = []
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        start.wait(timeout=10)
        for _ in range(calls):
            params = {"name": "work"}
            if mode == "sse":
                params["_meta"] = {"progressToken": "benchmark"}
            beginning = time.perf_counter()
            response = post(connection, "tools/call", params, "work")
            data = response.read()
            if response.status != 200:
                raise RuntimeError(f"call failed with HTTP {response.status}: {data!r}")
            is_sse = "text/event-stream" in response.getheader("Content-Type", "")
            if is_sse != (mode == "sse"):
                raise RuntimeError("unexpected response transport")
            if is_sse:
                frames = [json.loads(line[5:]) for line in data.splitlines() if line.startswith(b"data:")]
                if len(frames) != 2 or frames[0].get("method") != "notifications/progress":
                    raise RuntimeError(f"missing SSE progress event: {frames!r}")
                payload = frames[-1]
            else:
                payload = json.loads(data)
            stack = payload["result"]["structuredContent"]
            times.append((time.perf_counter() - beginning) * 1000)
            if stack:
                depths.append(stack["stack_depth_at_sample"])
                reservations.append(stack["stack_reserved"])
        return times, depths, reservations
    finally:
        connection.close()


def run(args):
    command = [args.server]
    if args.serialized:
        command.append("--serialized")
    with subprocess.Popen(command, stdout=subprocess.PIPE) as server:
        subscriptions = []
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(server.stdout, selectors.EVENT_READ)
                if not selector.select(timeout=10):
                    raise RuntimeError("worker fixture did not start")
            port = int(server.stdout.readline())
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            try:
                discovery = post(connection, "server/discover", {})
                body = json.loads(discovery.read())
                if discovery.status != 200 or VERSION not in body["result"]["supportedVersions"]:
                    raise RuntimeError("fixture did not negotiate modern MCP")
                idle = proc_status(server.pid)
                connection.request("GET", "/thread-cost")
                response = connection.getresponse()
                if response.status != 200:
                    raise RuntimeError("thread cost probe failed")
                thread_cost = json.loads(response.read())
            finally:
                connection.close()

            for _ in range(args.subscriptions):
                subscriptions.append(subscription(port))
            subscribed = proc_status(server.pid)
            start = threading.Barrier(args.workers + 1)
            peak = subscribed.copy()
            with concurrent.futures.ThreadPoolExecutor(args.workers) as pool:
                futures = [pool.submit(work, port, start, args.mode, args.calls)
                           for _ in range(args.workers)]
                beginning = time.perf_counter()
                start.wait(timeout=10)
                while True:
                    for name, value in proc_status(server.pid).items():
                        peak[name] = max(peak[name], value)
                    if all(future.done() for future in futures):
                        break
                    time.sleep(0.005)
                elapsed = time.perf_counter() - beginning
                samples = [future.result() for future in futures]
            times, depths, reserved = [
                sorted(value for sample in samples for value in sample[index])
                for index in range(3)
            ]
            return {
                "mode": args.mode,
                "execution": "serialized" if args.serialized else "concurrent",
                "workers": args.workers,
                "subscriptions": args.subscriptions,
                "calls": len(times),
                "calls_per_second": len(times) / elapsed,
                "p50_ms": statistics.median(times),
                "p95_ms": times[math.ceil(len(times) * 0.95) - 1],
                "p99_ms": times[math.ceil(len(times) * 0.99) - 1],
                "max_ms": times[-1],
                "idle": idle,
                "after_subscriptions": subscribed,
                "sampled_peak": peak,
                "handler_stack_reserved_bytes": max(reserved, default=None),
                "handler_stack_depth_at_sample_bytes": max(depths, default=None),
                **thread_cost,
            }
        finally:
            for connection, response in subscriptions:
                response.close()
                connection.close()
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server")
    parser.add_argument("mode", choices=("json", "sse"))
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--subscriptions", type=int, default=0)
    parser.add_argument("--calls", type=int, default=32, help="Measured calls per worker")
    parser.add_argument("--serialized", action="store_true")
    args = parser.parse_args()
    if not 1 <= args.workers <= 8 or not 0 <= args.subscriptions <= 7 or args.calls < 1:
        parser.error("invalid worker, subscription or call count")
    print(json.dumps(run(args)))


if __name__ == "__main__":
    main()
