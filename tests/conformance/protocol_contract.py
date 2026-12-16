#!/usr/bin/env python3
"""Independent contract check of wire messages against the pinned MCP schemas.

The C++ fixture captures messages written by the public Client and Server
APIs. This script:

1. verifies the vendored schema.json files against the pinned SHA-256;
2. validates every captured message with Draft 2020-12;
3. compares the property paths declared by each contract in
   coverage_manifest.json with the paths observed in the samples. Every
   declared path must be observed or classified in schema_gaps.json, and
   every gap must still be a gap (stale exceptions fail);
4. feeds schema-generated maximal results to the C++ client and checks that
   the typed public API exposes every modeled field, and that a wrong type
   in any of those fields is rejected.

Path coverage measures the fixtures, not the implementation: an unobserved
path is a missing scenario until a gap entry says otherwise.

Optional dev dependency: jsonschema. Exit code 77 means skipped, unless
MCP_REQUIRE_JSONSCHEMA=1 makes the missing dependency an error.
"""
import copy
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
GAP_STATES = {"unexercised", "unsupported", "passthrough", "not_applicable", "deferred"}


def escape(key):
    return key.replace("~", "~0").replace("/", "~1")


def pointer_get(document, pointer):
    value = document
    for part in pointer.split("/")[1:]:
        part = part.replace("~1", "/").replace("~0", "~")
        value = value[int(part)] if isinstance(value, list) else value[part]
    return value


def under(path, prefixes):
    return any(path == prefix or path.startswith(prefix + "/") for prefix in prefixes)


def resolve(defs, schema, stack):
    """Follows local $ref chains. Returns (schema, stack) or (None, stack) on a cycle."""
    while "$ref" in schema:
        name = schema["$ref"].rsplit("/", 1)[-1]
        if name in stack:
            return None, stack
        stack = stack | {name}
        schema = defs[name]
    return schema, stack


def schema_paths(defs, schema, prefix="", opaque=(), stack=frozenset()):
    """Property paths declared by a schema. Arrays use '*' for their items."""
    paths = set()
    schema, stack = resolve(defs, schema, stack)
    if schema is None:
        return paths
    for key in ("anyOf", "oneOf", "allOf"):
        for branch in schema.get(key, []):
            paths |= schema_paths(defs, branch, prefix, opaque, stack)
    if prefix in opaque:
        return paths
    for key, child in schema.get("properties", {}).items():
        path = f"{prefix}/{escape(key)}"
        paths.add(path)
        paths |= schema_paths(defs, child, path, opaque, stack)
    if isinstance(schema.get("items"), dict):
        path = f"{prefix}/*"
        paths.add(path)
        paths |= schema_paths(defs, schema["items"], path, opaque, stack)
    return paths


def observed_paths(value, prefix=""):
    paths = set()
    if isinstance(value, dict):
        for key, child in value.items():
            path = f"{prefix}/{escape(key)}"
            paths.add(path)
            paths |= observed_paths(child, path)
    elif isinstance(value, list):
        for child in value:
            paths.add(f"{prefix}/*")
            paths |= observed_paths(child, f"{prefix}/*")
    return paths


def example(defs, schema, path, opaque, overrides, stack=frozenset()):
    """A maximal instance: every declared property, one item per array."""
    if path in overrides:
        return copy.deepcopy(overrides[path])
    schema, stack = resolve(defs, schema, stack)
    if schema is None:
        return {}
    for key in ("anyOf", "oneOf"):
        if key in schema:
            return example(defs, schema[key][0], path, opaque, overrides, stack)
    if "const" in schema:
        return schema["const"]
    if "enum" in schema:
        return schema["enum"][0]
    kind = schema.get("type")
    if kind == "object" or "properties" in schema:
        if path in opaque:
            return {}
        return {key: example(defs, child, f"{path}/{escape(key)}", opaque, overrides, stack)
                for key, child in schema.get("properties", {}).items()}
    if kind == "array":
        return [example(defs, schema.get("items", {}), f"{path}/*", opaque, overrides, stack)]
    if kind == "string":
        if schema.get("format") == "uri":
            return "https://example.test" + path.replace("~1", "/").replace("*", "0")
        return "value" + path
    if kind == "integer" or kind == "number":
        return 1
    if kind == "boolean":
        return True
    return {}


def leaf_pointers(value, prefix=""):
    """Concrete JSON pointers of every member and array item."""
    pointers = []
    if isinstance(value, dict):
        for key, child in value.items():
            pointer = f"{prefix}/{escape(key)}"
            pointers.append(pointer)
            pointers += leaf_pointers(child, pointer)
    elif isinstance(value, list):
        for index, child in enumerate(value):
            pointer = f"{prefix}/{index}"
            pointers.append(pointer)
            pointers += leaf_pointers(child, pointer)
    return pointers


def pointer_set(document, pointer, value):
    parts = [part.replace("~1", "/").replace("~0", "~") for part in pointer.split("/")[1:]]
    target = document
    for part in parts[:-1]:
        target = target[int(part)] if isinstance(target, list) else target[part]
    last = parts[-1]
    if isinstance(target, list):
        target[int(last)] = value
    else:
        target[last] = value


class Checker:
    def __init__(self, fixture):
        from jsonschema import Draft202012Validator

        self.validator_class = Draft202012Validator
        self.fixture = fixture
        self.manifest = json.loads((ROOT / "coverage_manifest.json").read_text(encoding="utf-8"))
        self.gaps = json.loads((ROOT / "schema_gaps.json").read_text(encoding="utf-8"))["gaps"]
        self.errors = []
        self.schemas = {}
        for revision, pin in self.manifest["schemas"].items():
            data = (ROOT / "schemas" / revision / "schema.json").read_bytes()
            digest = hashlib.sha256(data).hexdigest()
            if digest != pin["sha256"]:
                raise SystemExit(f"{revision} schema.json hash {digest} does not match the pin")
            self.schemas[revision] = json.loads(data)

    def fail(self, message):
        self.errors.append(message)

    def validator(self, revision, type_name):
        defs = self.schemas[revision]["$defs"]
        if type_name not in defs:
            raise KeyError(f"{revision} has no $defs/{type_name}")
        return self.validator_class({"$ref": f"#/$defs/{type_name}", "$defs": defs})

    def samples(self):
        output = subprocess.check_output([self.fixture, "--samples"], text=True, timeout=30)
        return [json.loads(line) for line in output.splitlines() if line.strip()]

    def validate_samples(self, samples):
        for sample in samples:
            try:
                validator = self.validator(sample["revision"], sample["type"])
            except KeyError as error:
                self.fail(str(error))
                continue
            for error in validator.iter_errors(sample["message"]):
                self.fail(f"{sample['revision']} {sample['scenario']} {sample['type']}: "
                          f"{error.json_path}: {error.message}")
        print(f"protocol contract: {len(samples)} captured messages validated")

    def coverage(self, samples):
        rows = []
        known = set()
        for contract in self.manifest["write_contracts"]:
            key = (contract["revision"], contract["direction"], contract["type"])
            known.add(key)
            defs = self.schemas[contract["revision"]]["$defs"]
            opaque = tuple(contract.get("opaque", []))
            include = contract.get("include")
            declared = {path for path in schema_paths(defs, defs[contract["type"]], "", opaque)
                        if include is None or under(path, include)}
            matching = [sample for sample in samples
                        if (sample["revision"], sample["direction"], sample["type"]) == key]
            if not matching:
                self.fail(f"{key}: contract has no captured samples")
                continue
            observed = set().union(*(observed_paths(sample["message"]) for sample in matching))
            gaps = {gap["path"]: gap for gap in self.gaps
                    if (gap["revision"], gap["direction"], gap["type"]) == key}
            for path in sorted(declared):
                if path in observed:
                    state = "covered"
                    if path in gaps:
                        self.fail(f"{key} {path}: stale gap, the path is now observed")
                elif path in gaps:
                    state = gaps[path]["state"]
                else:
                    state = "unclassified"
                    self.fail(f"{key} {path}: declared by the schema but neither observed "
                              "nor listed in schema_gaps.json")
                rows.append((*key, path, state))
            for path in gaps:
                if path not in declared:
                    self.fail(f"{key} {path}: gap does not name a declared path")
        for gap in self.gaps:
            if gap["state"] not in GAP_STATES:
                self.fail(f"{gap['path']}: unknown gap state {gap['state']}")
            if not gap.get("reason") or not gap.get("reference"):
                self.fail(f"{gap['path']}: a gap needs a reason and a normative reference")
            if (gap["revision"], gap["direction"], gap["type"]) not in known:
                self.fail(f"{gap['path']}: gap for a contract not in the manifest")
        totals = {}
        for row in rows:
            totals[row[4]] = totals.get(row[4], 0) + 1
        print("protocol contract: write coverage " +
              ", ".join(f"{state}={count}" for state, count in sorted(totals.items())))
        if os.environ.get("MCP_CONTRACT_REPORT"):
            for row in rows:
                print("  " + " | ".join(row))

    def run_read(self, revision, result):
        process = subprocess.run([self.fixture, "--read", revision], input=json.dumps(result),
                                 capture_output=True, text=True, timeout=30)
        return process.returncode, process.stdout

    def read_contracts(self):
        checked = 0
        for contract in self.manifest["read_contracts"]:
            revision = contract["revision"]
            defs = self.schemas[revision]["$defs"]
            schema = defs[contract["type"]]
            instance = example(defs, schema, "", tuple(contract.get("opaque", [])),
                               contract.get("overrides", {}))
            for error in self.validator(revision, contract["type"]).iter_errors(instance):
                self.fail(f"{revision} generated {contract['type']} is invalid: {error.message}")
            code, output = self.run_read(revision, instance)
            if code != 0:
                self.fail(f"{revision} {contract['type']}: client rejected a maximal valid result")
                continue
            exposed = json.loads(output)
            for wire, public in contract["exposes"].items():
                try:
                    actual = pointer_get(exposed, public)
                except (KeyError, IndexError):
                    actual = None
                if actual != pointer_get(instance, wire):
                    self.fail(f"{revision} {contract['type']} {wire}: typed API exposes "
                              f"{json.dumps(actual)} instead of the wire value")
                checked += 1
            # A wrong type in any modeled field must fail the connection.
            for wire in contract["exposes"]:
                for pointer in [wire] + leaf_pointers(pointer_get(instance, wire), wire):
                    original = pointer_get(instance, pointer)
                    mutated = copy.deepcopy(instance)
                    pointer_set(mutated, pointer, "wrong" if not isinstance(original, str) else 7)
                    code, _ = self.run_read(revision, mutated)
                    if code == 0:
                        self.fail(f"{revision} {contract['type']} {pointer}: client accepted "
                                  "a value of the wrong type")
                    checked += 1
        print(f"protocol contract: {checked} read checks")


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: protocol_contract.py <mcp_protocol_contract_fixture>")
    try:
        import jsonschema  # noqa: F401
    except ImportError:
        if os.environ.get("MCP_REQUIRE_JSONSCHEMA") == "1":
            raise SystemExit("jsonschema is required (MCP_REQUIRE_JSONSCHEMA=1)")
        print("SKIP protocol contract: install Python jsonschema to enable")
        return 77
    checker = Checker(sys.argv[1])
    samples = checker.samples()
    checker.validate_samples(samples)
    checker.coverage(samples)
    checker.read_contracts()
    if checker.errors:
        for error in checker.errors:
            print("FAIL " + error, file=sys.stderr)
        return 1
    print("protocol contract: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
