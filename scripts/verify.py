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
import tempfile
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


def read_cache(cache):
    entries = {}
    for line in cache.read_text(encoding="utf-8").splitlines():
        key, separator, value = line.partition("=")
        name = key.partition(":")[0]
        if separator:
            entries[name] = value
    return entries


def consumer_toolchain(entries):
    generator_options = (("CMAKE_GENERATOR_PLATFORM", "-A"), ("CMAKE_GENERATOR_TOOLSET", "-T"))
    configure = ["-G", entries["CMAKE_GENERATOR"]]
    for name, option in generator_options:
        if entries.get(name):
            configure.extend((option, entries[name]))
    visual_studio = entries["CMAKE_GENERATOR"].startswith("Visual Studio ")
    if visual_studio:
        if instance := entries.get("CMAKE_GENERATOR_INSTANCE"):
            configure.append(f"-DCMAKE_GENERATOR_INSTANCE={instance}")
        compiler = None
    else:
        compiler = entries["CMAKE_CXX_COMPILER"]
        configure.append(f"-DCMAKE_CXX_COMPILER={compiler}")
    compiler_arg = entries.get("CMAKE_CXX_COMPILER_ARG1", "")
    if compiler is not None and compiler_arg:
        configure.append(f"-DCMAKE_CXX_COMPILER_ARG1={compiler_arg}")
    flags_keys = ("CMAKE_CXX_FLAGS", "CMAKE_CXX_FLAGS_RELEASE",
                  "CMAKE_EXE_LINKER_FLAGS", "CMAKE_EXE_LINKER_FLAGS_RELEASE")
    runtime_path = entries.get("CMAKE_BUILD_RPATH", "")
    for key in (*flags_keys, "CMAKE_BUILD_RPATH"):
        if key in entries:
            configure.append(f"-D{key}={entries[key]}")

    if compiler is None:
        return configure, []
    command = [compiler, *shlex.split(compiler_arg, posix=os.name != "nt")]
    # The direct pkg-config consumer also needs the SDK's compiler ABI and
    # runtime settings. CMake applies these itself for the other consumers.
    if os.name != "nt":
        for key in flags_keys:
            command.extend(shlex.split(entries.get(key, "")))
        command.extend(f"-Wl,-rpath,{path}" for path in runtime_path.split(";") if path)
    return configure, command


def verify_consumer(root, build, relocated, suffix, *, toolchain, http, mtls, shared, modules, jobs,
                    package_config=None):
    compiler_options, compiler = toolchain
    consumer_build = build / ("consumer-" + suffix)
    configure = ["cmake", "-S", root / "examples/consumer", "-B", consumer_build,
                 *compiler_options,
                 "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCONSUMER_WITH_MTLS={'ON' if mtls else 'OFF'}",
                 f"-DCONSUMER_WITH_HTTP={'ON' if http else 'OFF'}",
                 f"-DCONSUMER_WITH_MODULE={'ON' if modules else 'OFF'}"]
    if package_config is None:
        configure.append(f"-DCMAKE_PREFIX_PATH={relocated}")
    else:
        configure.append(f"-Dmcp_cpp_DIR={package_config.parent}")
    run(configure)
    run(["cmake", "--build", consumer_build, "--config", "Release", "--parallel", jobs])
    environment = os.environ.copy()
    if os.name == "nt" and shared:
        bin_dir = relocated / "bin"
        if package_config is not None:
            bin_dir = next(relocated.rglob("*mcp_core.dll")).parent
        environment["PATH"] = str(bin_dir) + os.pathsep + environment.get("PATH", "")
    run([executable(consumer_build, "mcp_consumer")], env=environment)
    if modules:
        run([executable(consumer_build, "mcp_module_consumer")], env=environment)
    if os.name != "nt" and shutil.which("pkg-config"):
        pc_dir = next(relocated.rglob("mcp-stdio.pc")).parent
        environment["PKG_CONFIG_PATH"] = str(pc_dir) + os.pathsep + environment.get("PKG_CONFIG_PATH", "")
        packages = ["mcp-stdio"]
        consumer_flags = []
        if http:
            packages.append("mcp-http")
            consumer_flags.append("-DMCP_CONSUMER_HTTP")
        flags = shlex.split(subprocess.check_output(
            ["pkg-config", "--cflags", "--libs", "--static", *packages], env=environment, text=True))
        binary = build / ("pkgconfig-consumer-" + suffix)
        link_flags = []
        if shared:
            libdir = subprocess.check_output(["pkg-config", "--variable=libdir", "mcp-core"],
                                             env=environment, text=True).strip()
            link_flags.append("-Wl,-rpath," + libdir)
        source = root / "examples/consumer/main.cpp"
        if mtls:
            consumer_flags.append("-DMCP_TEST_EXPECT_MTLS")
            source = root / "test_package/main.cpp"
        run([*compiler, "-std=c++23", *consumer_flags, source,
             "-o", binary, *flags, *link_flags], env=environment)
        run([binary], env=environment)


def verify_subproject(root, build, relocated, suffix, *, toolchain, http, mtls, shared, modules, jobs):
    consumer = build / ("subproject-" + suffix)
    headers = next(relocated.rglob("mcp_cpp/vendor"), None)
    configure = ["cmake", "-S", root / "examples/consumer", "-B", consumer,
                 *toolchain[0],
                 "-DCMAKE_BUILD_TYPE=Release", f"-DCONSUMER_MCP_SOURCE={root}",
                 "-DMCP_FETCH_DEPENDENCIES=OFF",
                 f"-DMCP_BUILD_SHARED={'ON' if shared else 'OFF'}",
                 f"-DCONSUMER_WITH_MTLS={'ON' if mtls else 'OFF'}",
                 f"-DCONSUMER_WITH_HTTP={'ON' if http else 'OFF'}",
                 f"-DCONSUMER_WITH_MODULE={'ON' if modules else 'OFF'}"]
    if headers is not None:
        configure.append(f"-DCONSUMER_DEPENDENCY_HEADERS={headers}")
    run(configure)
    run(["cmake", "--build", consumer, "--config", "Release", "--parallel", jobs])
    environment = os.environ.copy()
    if os.name == "nt" and shared:
        core_dll = next(consumer.rglob("*mcp_core.dll"))
        environment["PATH"] = str(core_dll.parent) + os.pathsep + environment.get("PATH", "")
    run([executable(consumer, "mcp_consumer")], env=environment)
    if modules:
        run([executable(consumer, "mcp_module_consumer")], env=environment)


def verify_archives(root, build, output, *, toolchain, http, mtls, shared, modules, jobs):
    session = uuid.uuid4().hex[:8]
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="binary-", dir=output) as workspace:
        generated = Path(workspace)
        run(["cpack", "--config", build / "CPackConfig.cmake",
             "-C", "Release", "-B", generated, "-G", "TGZ;ZIP"])
        archives = []
        for extension, format_name in ((".tar.gz", "tgz"), (".zip", "zip")):
            archive, = generated.glob("*" + extension)
            tag = session + "-" + format_name
            unpacked = build / ("archive-" + tag)
            unpacked.mkdir()
            run(["cmake", "-E", "tar", "xf", archive], cwd=unpacked)
            package_config, = unpacked.rglob("mcp_cppConfig.cmake")
            verify_consumer(root, build, unpacked, tag, http=http, mtls=mtls, shared=shared,
                            modules=modules, jobs=jobs, toolchain=toolchain, package_config=package_config)
            archives.append(archive)
        for archive in archives:
            archive.replace(output / archive.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python-sdk", action="store_true",
                        help="Enable tests against the official Python SDK and Hypothesis")
    parser.add_argument("--offline", action="store_true", help="Require dependencies available locally")
    parser.add_argument("--http", action="store_true")
    parser.add_argument("--mtls", action="store_true", help="Verify installed HTTP with OpenSSL")
    parser.add_argument("--shared", action="store_true")
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--subproject", action="store_true",
                        help="Build a parent project that owns the dependency targets")
    parser.add_argument("--archives-dir", type=Path,
                        help="Create CPack TGZ and ZIP archives and run consumers from both")
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    if args.mtls and not args.http:
        parser.error("--mtls requires --http")
    root = Path(__file__).resolve().parents[1]
    build = (args.build_dir or root / "build" / ("verify-shared" if args.shared else "verify")).resolve()
    configure = ["cmake", "-S", root, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                 "-DMCP_BUILD_TESTS=ON", "-DMCP_BUILD_EXAMPLES=ON", "-DMCP_INSTALL=ON",
                 f"-DMCP_FETCH_DEPENDENCIES={'OFF' if args.offline else 'ON'}",
                 f"-DMCP_ENABLE_HTTP={'ON' if args.http else 'OFF'}",
                 f"-DMCP_ENABLE_HTTP_MTLS={'ON' if args.mtls else 'OFF'}",
                 f"-DMCP_BUILD_SHARED={'ON' if args.shared else 'OFF'}"]
    if args.python_sdk:
        configure += ["-DMCP_TEST_PYTHON_SDK=ON", f"-DPython3_EXECUTABLE={sys.executable}"]
    if shutil.which("ninja") and not (build / "CMakeCache.txt").exists():
        configure += ["-G", "Ninja"]
    run(configure)
    cache = read_cache(build / "CMakeCache.txt")
    toolchain = consumer_toolchain(cache)
    module_option = cache.get("MCP_ENABLE_MODULES", "").upper()
    modules = module_option not in {
        "", "OFF", "FALSE", "NO", "N", "0", "IGNORE", "NOTFOUND"
    } and not module_option.endswith("-NOTFOUND")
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
    verify_consumer(root, build, relocated, suffix, http=args.http, mtls=args.mtls, shared=args.shared,
                    modules=modules, jobs=args.jobs, toolchain=toolchain)
    if args.subproject:
        verify_subproject(root, build, relocated, suffix, http=args.http, mtls=args.mtls, shared=args.shared,
                          modules=modules, jobs=args.jobs, toolchain=toolchain)
    if args.archives_dir:
        verify_archives(root, build, args.archives_dir.resolve(),
                        http=args.http, mtls=args.mtls, shared=args.shared, modules=modules, jobs=args.jobs, toolchain=toolchain)
    print("PASS: build, protocol, installed package and relocation checks")


if __name__ == "__main__":
    main()
