#!/usr/bin/env python3
"""Build/test/install/relocate/consume, using the standard dependency resolver."""
import argparse
import importlib.util
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import uuid


def run(command, **kwargs):
    print("+ " + shlex.join(map(str, command)), flush=True)
    subprocess.run(list(map(str, command)), check=True, **kwargs)


def executable(build, name):
    suffix = ".exe" if os.name == "nt" else ""
    for candidate in (build / (name + suffix), build / "Release" / (name + suffix)):
        if candidate.exists():
            return candidate
    raise FileNotFoundError(name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python-sdk", action="store_true",
                        help="Enable tests against the official Python SDK and Hypothesis")
    parser.add_argument("--offline", action="store_true", help="Require dependencies available locally")
    parser.add_argument("--http", action="store_true")
    parser.add_argument("--shared", action="store_true")
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    build = (args.build_dir or root / "build" / ("verify-shared" if args.shared else "verify")).resolve()
    configure = ["cmake", "-S", root, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                 "-DMCP_BUILD_TESTS=ON", "-DMCP_BUILD_EXAMPLES=ON", "-DMCP_INSTALL=ON",
                 f"-DMCP_FETCH_DEPENDENCIES={'OFF' if args.offline else 'ON'}",
                 f"-DMCP_ENABLE_HTTP={'ON' if args.http else 'OFF'}",
                 f"-DMCP_BUILD_SHARED={'ON' if args.shared else 'OFF'}"]
    if args.python_sdk:
        configure += ["-DMCP_TEST_PYTHON_SDK=ON", f"-DPython3_EXECUTABLE={sys.executable}"]
    if shutil.which("ninja") and not (build / "CMakeCache.txt").exists():
        configure += ["-G", "Ninja"]
    run(configure)
    run(["cmake", "--build", build, "--config", "Release", "--parallel", args.jobs])
    run(["ctest", "--test-dir", build, "-C", "Release", "--output-on-failure"])
    if importlib.util.find_spec("jsonschema"):
        run([sys.executable, root / "tests/schema_contract.py",
             executable(build, "mcp_schema_demo"), executable(build, "mcp_typed_stdio"),
             executable(build, "mcp_typing_tests")])
    else:
        print("SKIP optional independent schema contract check: install Python jsonschema to enable")
    suffix = uuid.uuid4().hex[:8]
    original = build / ("stage-original-" + suffix)
    relocated = build / ("stage-relocated-" + suffix)
    run(["cmake", "--install", build, "--config", "Release", "--prefix", original])
    original.rename(relocated)
    consumer_build = build / ("consumer-" + suffix)
    run(["cmake", "-S", root / "examples/consumer", "-B", consumer_build,
         f"-DCMAKE_PREFIX_PATH={relocated}", "-DCMAKE_BUILD_TYPE=Release",
         f"-DCONSUMER_WITH_HTTP={'ON' if args.http else 'OFF'}"])
    run(["cmake", "--build", consumer_build, "--config", "Release", "--parallel", args.jobs])
    environment = os.environ.copy()
    if os.name == "nt" and args.shared:
        environment["PATH"] = str(relocated / "bin") + os.pathsep + environment.get("PATH", "")
    run([executable(consumer_build, "mcp_consumer")], env=environment)
    if os.name != "nt" and shutil.which("pkg-config"):
        pc_dir = next(relocated.rglob("mcp-stdio.pc")).parent
        environment["PKG_CONFIG_PATH"] = str(pc_dir) + os.pathsep + environment.get("PKG_CONFIG_PATH", "")
        flags = shlex.split(subprocess.check_output(
            ["pkg-config", "--cflags", "--libs", "--static", "mcp-stdio"], env=environment, text=True))
        binary = build / ("pkgconfig-consumer-" + suffix)
        compiler = shlex.split(environment.get("CXX", "c++"))
        link_flags = []
        if args.shared:
            libdir = subprocess.check_output(["pkg-config", "--variable=libdir", "mcp-core"],
                                             env=environment, text=True).strip()
            link_flags.append("-Wl,-rpath," + libdir)
        run([*compiler, "-std=c++23", root / "examples/consumer/main.cpp",
             "-o", binary, *flags, *link_flags], env=environment)
        run([binary], env=environment)
    print("PASS: build, protocol, installed package and relocation checks")


if __name__ == "__main__":
    main()
