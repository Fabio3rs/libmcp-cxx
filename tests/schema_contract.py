#!/usr/bin/env python3
"""Independent Draft 2020-12 check of schemas and actual wire results.

Optional dev dependency: jsonschema. It is not needed to build/use the C++ SDK.
"""
import json
import math
import subprocess
import sys
from jsonschema import Draft202012Validator


def verify_container_schemas(executable):
    schemas = json.loads(subprocess.check_output([executable, "--codec-schemas"], text=True))
    float_half_subnormal = math.ldexp(1.0, -150)
    float_first_nonzero = math.nextafter(float_half_subnormal, math.inf)
    cases = {
        "tuple": [([1, "s", None], True), ([1, "s"], False),
                  ([1, "s", None, 9], False), ([1, False, None], False)],
        "pair": [([1, "s"], True), ([1], False), ({"0": 1, "1": "s"}, False)],
        "empty_tuple": [([], True), ([1], False)],
        "directional_default": [({}, True), ({"record": {"input": 7}}, True),
                                ({"record": {"input": 7, "output": 42}}, False)],
        "map": [({"λ": None, "x": 2.0}, True), ({"x": True}, False), ([], False)],
        "unordered_map": [({"x": [1, 2]}, True), ({"x": [1]}, False),
                          ({"x": [1, 2, 3]}, False), ({"x": [1, "s"]}, False)],
        "enum": [("fast", True), ("reliable", True), (0, False), ("unknown", False)],
        "variant": [(["left", 1], True), (["right", 1], True), (["mode", "reliable"], True),
                    (["empty", None], True), (["right"], False), (["mode", 1], False),
                    (["empty", None, 0], False), (["unknown", 1], False), (["right", True], False)],
        "untagged": [(1, True), ("example", True), (1.5, False), (True, False)],
        "untagged_overlap": [(1, False), (1.0, False), (1.5, True), (True, False)],
        "untagged_floating": [(1e-50, True), (-1e-50, True), (0.0, False),
                              (float_half_subnormal, True), (float_first_nonzero, False),
                              (-float_half_subnormal, True), (-float_first_nonzero, False),
                              (1.0, False), (1e100, True), (True, False)],
        "recursive": [({"children": []}, True),
                      ({"children": [{"children": [{"children": []}]}]}, True),
                      ({"children": [{}]}, False)],
        "mutual": [({"children": [{"parents": [{"children": []}]}]}, True),
                   ({"children": [{"parents": [{"parents": []}]}]}, False)],
        "forest": [({"primary": {"children": []}, "secondary": {"children": []}}, True),
                   ({"primary": {"children": []}, "secondary": {"children": [{}]}}, False)],
        "recursive_arguments": [({"root": {"children": [{"children": []}]}}, True),
                                ({"root": {"children": [False]}}, False)],
        "recursive_result": [({"value": [{"children": [{"children": []}]}]}, True),
                             ({"value": [{"children": [{}]}]}, False)],
    }
    for name, values in cases.items():
        schema = schemas[name]
        Draft202012Validator.check_schema(schema)
        validator = Draft202012Validator(schema)
        for value, valid in values:
            assert validator.is_valid(value) == valid, (name, value, valid)
    record = schemas["directional_default"]["properties"]["record"]
    assert record["default"] == {"count": 3, "input": 7}
    Draft202012Validator(record).validate(record["default"])
    print(f"schema contract: {len(schemas)} codec schemas passed")


def main():
    if len(sys.argv) > 3:
        verify_container_schemas(sys.argv[3])
    definitions = json.loads(subprocess.check_output([sys.argv[1]], text=True))["tools"]
    tools = {tool["name"]: tool for tool in definitions}
    for tool in definitions:
        Draft202012Validator.check_schema(tool["inputSchema"])
        if "outputSchema" in tool:
            Draft202012Validator.check_schema(tool["outputSchema"])
    cases = [
        ("sum", {"a": 20, "b": 22}, True),
        ("sum", {"a": 2.0, "b": 3}, True),
        ("sum", {"a": 2147483647, "b": 2147483647}, True),
        ("sum", {"a": True, "b": 1}, False),
        ("sum", {"a": 1.5, "b": 1}, False),
        ("sum", {"a": 2147483648, "b": 0}, False),
        ("sum", {"a": "2", "b": 1}, False),
        ("search", {"query": "c"}, True),
        ("search", {"q": "c", "max_results": 1}, True),
        ("search", {"q": "c", "max_results": None}, True),
        ("search", {"query": "c", "q": "c"}, False),
        ("search", {"q": "c", "max_results": 1, "limit": 1}, False),
        ("search", {"max_results": 1}, False),
        ("search", {"q": "c", "max_results": -1}, False),
        ("search", {"query": "", "limit": None}, True),
        ("search", {"query": "", "limit": 0}, True),
        ("search", {"query": "C", "case_sensitive": True, "limit": 1}, True),
        ("search", {"query": "", "limit": -1}, False),
        ("search", {"query": "", "case_sensitive": None}, False),
        ("search", {"limit": 1}, False),
        ("search", {"query": "", "unknown": 1}, False),
        ("validate_percent", {"value": 100}, True),
        ("validate_percent", {"value": 100.0}, True),
        ("validate_percent", {"value": 101}, False),
        ("validate_percent", {"value": -1}, False),
        ("echo", {"message": "hi"}, True),
        ("echo", {"message": 7}, False),
        ("count_calls", {}, True),
    ]
    messages = [
        {"jsonrpc": "2.0", "id": 0, "method": "initialize", "params": {
            "protocolVersion": "2025-11-25", "capabilities": {},
            "clientInfo": {"name": "schema-contract", "version": "1"}}},
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
    ]
    for i, (name, args, valid) in enumerate(cases, start=1):
        accepted_by_schema = Draft202012Validator(tools[name]["inputSchema"]).is_valid(args)
        assert accepted_by_schema == valid, (name, args, "input schema disagrees")
        messages.append({"jsonrpc": "2.0", "id": i, "method": "tools/call",
                         "params": {"name": name, "arguments": args}})
    proc = subprocess.run([sys.argv[2]], input="".join(json.dumps(m) + "\n" for m in messages),
                          text=True, capture_output=True, check=True, timeout=15)
    responses = {r["id"]: r for r in map(json.loads, proc.stdout.splitlines())}
    assert len(responses) == len(cases) + 1
    for i, (name, args, valid) in enumerate(cases, start=1):
        result = responses[i]["result"]
        assert bool(result.get("isError", False)) == (not valid), (name, args, result)
        if valid and "outputSchema" in tools[name]:
            Draft202012Validator(tools[name]["outputSchema"]).validate(result["structuredContent"])
            assert json.loads(result["content"][0]["text"]) == result["structuredContent"]
    print(f"schema contract: {len(tools)} schemas and {len(cases)} wire cases passed")


if __name__ == "__main__":
    main()
