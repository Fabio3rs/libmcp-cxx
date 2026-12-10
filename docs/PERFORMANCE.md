# Performance baseline

The optional C++ executable measures the server in-process. Build it in Release
with the same compiler, dependency provider, and build flags for each comparison.

```sh
cmake -S . -B build/perf -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DMCP_BUILD_BENCHMARKS=ON -DMCP_BUILD_TESTS=OFF -DMCP_BUILD_EXAMPLES=OFF
cmake --build build/perf --target mcp_server_bench
build/perf/mcp_server_bench 25 > build/perf/server.csv
```

An offline build can use `-DMCP_FETCH_DEPENDENCIES=OFF` and an existing
`-DMCP_JSON_SOURCE_DIR` containing `nlohmann/json.hpp`. The benchmark is off
by default and adds no dependencies to installed consumers.

| Workload | Arguments | Iterations per sample |
| --- | --- | ---: |
| Trivial | One integer | 4,000 |
| Small | One sensor with four readings | 2,000 |
| Medium | 32 sensors with four readings each | 500 |
| Large | 512 sensors with four readings each | 40 |

Each row reports elapsed nanoseconds per operation across repeated batches.
The p50 and p95 columns are nearest-rank percentiles of **batch means**.
Warmup runs up to 100 operations per row before timing. The CSV records the
full call request size, warmup count, iterations per sample, and sample count.
The separate trivial callback row measures a `std::move_only_function` over
100,000 inputs per sample and has no wire payload.

| Operation | Timed boundary |
| --- | --- |
| `schema_model` | Generate an input schema document |
| `schema_json` | Generate the input schema and project it to JSON |
| `register_tool` | Construct a fresh server and register one tool with both schemas |
| `parse` | Parse the complete call envelope, including duplicate-key and depth checks |
| `decode`, `encode` | Convert between the parsed arguments and the C++ type |
| `dispatch_call` | Dispatch an already parsed call through lookup, decode, callback and creation of a JSON response |
| `serialize_result` | Build a result from an encoded object, materialize wire JSON and dump it to bytes |
| `dispatch_list` | Dispatch an already parsed listing request to a registry with one tool |

The fixture verifies initialization and an echo round trip before timing. The
measurements cover single-threaded server work. Transport throughput,
individual call latency, allocation counts, RSS, startup, and build size and
time require separate measurements.

## Initial measurement

Native Lab, AMD Ryzen 9 5900X (24 logical CPUs visible), x86-64 Linux
6.14.0-1020-oem, GCC 13.3.0, CMake 3.30.1, Ninja, static core, C++23
Release with `-O3 -DNDEBUG`, and nlohmann/json 3.12.0 from the installed
header tree. No CPU affinity was set. The recorded run used 25 samples per
operation. Request sizes were 96, 164, 1,581, and 24,073 bytes respectively.

Values are p50 / p95 in microseconds per operation.

| Operation | Trivial | Small | Medium | Large |
| --- | ---: | ---: | ---: | ---: |
| `callback` | 0.001 / 0.001 | — | — | — |
| `schema_model` | 0.119 / 0.150 | 0.487 / 0.494 | 0.486 / 0.518 | 0.486 / 0.495 |
| `schema_json` | 0.900 / 0.917 | 2.778 / 3.255 | 2.823 / 3.046 | 2.751 / 2.859 |
| `register_tool` | 2.373 / 2.572 | 6.148 / 6.679 | 6.242 / 6.493 | 6.106 / 6.259 |
| `parse` | 1.710 / 1.743 | 2.763 / 3.283 | 26.325 / 26.734 | 455.163 / 459.775 |
| `decode` | 0.189 / 0.230 | 1.002 / 1.044 | 21.105 / 22.423 | 322.662 / 347.326 |
| `encode` | 0.210 / 0.243 | 1.154 / 1.383 | 23.036 / 23.514 | 396.319 / 421.183 |
| `dispatch_call` | 2.309 / 2.508 | 4.949 / 5.012 | 65.588 / 67.655 | 952.357 / 971.791 |
| `serialize_result` | 1.700 / 1.857 | 2.871 / 2.957 | 28.131 / 30.717 | 423.648 / 449.723 |
| `dispatch_list` | 2.137 / 2.329 | 3.417 / 3.506 | 3.525 / 4.809 | 3.453 / 3.577 |

In the large fixture, JSON parsing alone took 455 µs p50 and in-process
dispatch took 952 µs p50 with the parsed request already supplied.
Serializing a result from the pre-encoded object took 424 µs p50. These
boundaries overlap, so their timings should not be added to estimate end-to-end
latency. The separate trivial callback measured 1.23 ns p50.
