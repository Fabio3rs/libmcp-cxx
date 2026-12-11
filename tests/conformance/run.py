"""Run the official MCP conformance matrices against the C++ fixtures."""

import argparse
import json
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


def run_server(fixture, runner_args):
    with subprocess.Popen([fixture, "server"], stdout=subprocess.PIPE, text=True) as peer:
        try:
            url = peer.stdout.readline().strip()
            if not url.startswith("http://127.0.0.1:"):
                raise RuntimeError("Conformance fixture did not publish its loopback URL")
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
        f"{scenario}:{check['id']}"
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
                status = run_server(fixture, command)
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
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
