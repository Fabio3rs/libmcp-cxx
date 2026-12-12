"""Run the official MCP conformance matrices against the C++ fixtures."""

import argparse
from http.client import HTTPConnection
import json
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
from urllib.parse import urlsplit


def check_stateful_mrtr(url, revision):
    """Exercise the two MRTR retries the pinned runner sends without state."""
    endpoint = urlsplit(url)
    headers = {
        "Accept": "application/json, text/event-stream",
        "Content-Type": "application/json",
        "MCP-Protocol-Version": revision,
        "Mcp-Method": "tools/call",
        "Mcp-Name": "test_input_required_result_elicitation",
    }
    params = {
        "name": headers["Mcp-Name"],
        "arguments": {},
        "_meta": {
            "io.modelcontextprotocol/protocolVersion": revision,
            "io.modelcontextprotocol/clientCapabilities": {"elicitation": {"form": {}}},
        },
    }

    def call(request_id, **continuation):
        message = {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": "tools/call",
            "params": {**params, **continuation},
        }
        connection = HTTPConnection("127.0.0.1", endpoint.port, timeout=5)
        try:
            connection.request("POST", endpoint.path, json.dumps(message), headers)
            response = connection.getresponse()
            body = json.load(response)
            if body.get("id") != request_id:
                raise RuntimeError("MRTR reply did not match the request ID")
            return body
        finally:
            connection.close()

    initial = call(1)["result"]
    token = initial["requestState"]
    keys = set(initial["inputRequests"])
    if initial["resultType"] != "input_required" or keys != {"user_name"}:
        raise RuntimeError("MRTR fixture did not request the name")
    unbound = call(2, inputResponses={})
    if unbound.get("error", {}).get("code") != -32602:
        raise RuntimeError("MRTR accepted input responses without the issued state")
    missing = call(3, requestState=token, inputResponses={})["result"]
    if (missing["resultType"] != "input_required" or missing["requestState"] != token
            or set(missing["inputRequests"]) != keys):
        raise RuntimeError("MRTR did not re-request the missing input")

    answers = {
        "user_name": {"action": "accept", "content": {"name": "Ada"}},
        "unexpected": {"action": "accept", "content": {}},
    }
    complete = call(4, requestState=token, inputResponses=answers)["result"]
    if (complete["resultType"] != "complete" or complete.get("isError")
            or complete["content"][0]["text"] != "Hello, Ada!"):
        raise RuntimeError("MRTR did not complete after ignoring the unexpected key")
    replay = call(5, requestState=token, inputResponses=answers)
    if replay.get("error", {}).get("code") != -32602:
        raise RuntimeError("MRTR accepted a consumed continuation")
    print("Stateful MRTR HTTP checks passed", flush=True)


def run_server(fixture, runner_args, revision, *, raw):
    mode = "server-subscriptions" if revision == "2026-07-28" else "server"
    with subprocess.Popen([fixture, mode], stdout=subprocess.PIPE, text=True) as peer:
        try:
            url = peer.stdout.readline().strip()
            if not url.startswith("http://127.0.0.1:"):
                raise RuntimeError("Conformance fixture did not publish its loopback URL")
            if revision == "2026-07-28" and not raw:
                check_stateful_mrtr(url, revision)
            return subprocess.run([*runner_args, "--url", url], check=False).returncode
        finally:
            if peer.poll() is None:
                peer.terminate()
                try:
                    peer.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    peer.kill()
                    peer.wait()


def requirements(runner, revision):
    # Use the YAML parser already installed with the pinned runner.
    script = """
        const fs = require("node:fs");
        const path = require("node:path");
        const load = require("node:module").createRequire(process.argv[1]);
        const directory = path.resolve(path.dirname(process.argv[1]), "../requirements");
        console.log(JSON.stringify(load("yaml").parse(
            fs.readFileSync(path.join(directory, process.argv[2] + ".yaml"), "utf8"))));
    """
    result = subprocess.check_output(["node", "-e", script, runner, revision], text=True)
    return json.loads(result)


def check_baseline(output, role, required, expected, expected_skips, status):
    results = {}
    for path in output.rglob("checks.json"):
        scenario = re.sub(
            r"-\d{4}-\d{2}-\d{2}T.*$", "", path.parent.relative_to(output).as_posix()
        )
        if role == "server":
            scenario = scenario.removeprefix("server-")
        if scenario in results:
            raise RuntimeError(f"Duplicate report for {scenario}")
        results[scenario] = json.loads(path.read_text(encoding="utf-8"))

    missing = set(required) - results.keys()
    invalid = {scenario for scenario in required if scenario in results and not results[scenario]}
    failures = {
        f"{scenario}:{check['id']}:{check['status']}"
        for scenario in required
        for check in results.get(scenario, [])
        if check["status"] in {"FAILURE", "WARNING"}
    }
    skips = {
        f"{scenario}:{check['id']}:{check['name']}"
        for scenario in required
        for check in results.get(scenario, [])
        if check["status"] == "SKIPPED"
    }
    extra = failures - set(expected)
    stale = set(expected) - failures
    unexpected_skips = skips - set(expected_skips)
    stale_skips = set(expected_skips) - skips
    for label, entries in (
        ("Missing reports", missing), ("Empty reports", invalid),
        ("Unexpected failures or warnings", extra), ("Stale baseline entries", stale),
        ("Unexpected skipped checks", unexpected_skips), ("Stale skipped checks", stale_skips),
    ):
        if entries:
            print(f"{label}\n  " + "\n  ".join(sorted(entries)), flush=True)
    if status not in (0, 1) or (status == 1 and not failures):
        print(f"Unexpected runner exit status {status}", flush=True)
        return False
    if missing or invalid or extra or stale or unexpected_skips or stale_skips:
        return False
    print(f"Baseline matched {len(required)} required scenarios "
          f"with {len(failures)} known failed or warning checks "
          f"and {len(skips)} known skips", flush=True)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--raw", action="store_true", help="Collect results without the baseline")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=args.output.resolve()))
    print(f"Conformance reports in {output}", flush=True)

    failed = False
    for revision in ("2025-11-25", "2026-07-28"):
        baseline_file = Path(__file__).with_name(f"{revision}.json")
        if not args.raw:
            expected = json.loads(baseline_file.read_text(encoding="utf-8"))
            required = requirements(str(args.runner.resolve()), revision)
        for role in ("server", "client"):
            print(f"=== {role} {revision} ===", flush=True)
            destination = output / revision / role
            command = [
                str(args.runner.resolve()), role, "--requirements", revision,
                "--output-dir", str(destination),
            ]
            fixture = str(args.fixture.resolve())
            if role == "server":
                status = run_server(fixture, command, revision, raw=args.raw)
            else:
                command += ["--command", shlex.join([fixture, "client"])]
                status = subprocess.run(command, check=False).returncode
            if args.raw:
                failed |= status != 0
            else:
                failed |= not check_baseline(
                    destination, role, required[role], expected[role],
                    expected["skipped"][role], status,
                )
                schema_scenario = (
                    "json-schema-2020-12" if role == "server"
                    else "json-schema-2020-12-preservation"
                )
                additional = [schema_scenario]
                if role == "server" and revision == "2026-07-28":
                    additional.extend((
                        "http-header-validation",
                        "http-custom-header-server-validation",
                    ))
                print("Checking schema preservation and HTTP routing scenarios", flush=True)
                failed |= not check_baseline(destination, role, additional, [], [], 0)
                if role == "server" and revision == "2026-07-28":
                    tasks_scenarios = (
                        "tasks-lifecycle",
                        "tasks-capability-negotiation",
                        "tasks-wire-fields",
                        "tasks-request-state-removal",
                        "tasks-mrtr-input",
                        "tasks-request-headers",
                        "tasks-dispatch-and-envelope",
                        "tasks-required-task-error",
                        "tasks-mrtr-composition",
                    )
                    print("Checking the Tasks extension scenarios", flush=True)
                    failed |= not check_baseline(
                        destination, role, tasks_scenarios, [], [], 0,
                    )
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
