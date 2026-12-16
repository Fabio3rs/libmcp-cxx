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
measurements cover single-threaded server work. Transport and build measurements
and per-request allocation counts use the separate procedures below.

## RequestContext and legacy session copies

Use the static Release build above on Linux. The optional `--context` mode
keeps the regular benchmark CSV unchanged.

```sh
cmake --build build/perf --target mcp_server_bench mcp_server_alloc_bench
taskset -c 2-5 build/perf/mcp_server_bench --context 25 > build/perf/context.csv
taskset -c 2-5 build/perf/mcp_server_alloc_bench --context 25 > build/perf/context-alloc.csv
```

The alpha.3 changes were measured against base `a68b163` on a Ryzen 9 5900X,
Linux x86-64 6.14, GCC 14.2 and libstdc++, Ninja Release
(`-O3 -DNDEBUG`, static, HTTP off, nlohmann/json 3.12.0) in Native Lab.
The hypothesis was that sharing only clientInfo would leave session copy
cost proportional to the size of client capabilities. Before the change,
a ready session with a 64 KiB extension payload required 12 allocations
and 66,131 requested bytes per copy, without retaining clientInfo.

The fixture adds the indicated string length to **each** of clientInfo
and a capability extension. Zero uses just name, version and an empty
roots capability. Two control rows copy a session with the client pointer
cleared plus either both JSON objects or a shared info pointer and a JSON
capability object. The last column measures the actual initialized session
with shared immutable data. Each cell gives median ns/op and allocated
bytes/op. Times for sequential operations are percentiles of 25 batch
means after 100 warmups. Throughput uses the total measured batch time.

| Padding per object | Both JSON values | Only info shared | Both shared |
|---|---:|---:|---:|
| 0 | 185.21 / 513 | 75.10 / 192 | 12.34 / 0 |
| 128 B | 377.84 / 1,301 | 217.66 / 723 | 12.33 / 0 |
| 1 KiB | 380.56 / 3,093 | 219.35 / 1,619 | 12.25 / 0 |
| 16 KiB | 1,004.00 / 33,813 | 393.89 / 16,979 | 12.23 / 0 |
| 64 KiB | 2,323.45 / 132,117 | 1,680.36 / 66,131 | 11.99 / 0 |

The 64 KiB controls requested 22 and 12 allocations per copy. Large-copy
timings were sensitive to allocator state across runs. The selected design
pays for ownership at initialization and reference counting on copies.
Initialization rose from 1.98 µs and 2,865 allocated bytes at zero padding
to 4.65 µs and 134,469 bytes at 64 KiB. The fixture has no host callbacks
or long identity strings. Such session members can still allocate on copy.

The combined views and stop check, name, version and extension lookup
all allocated zero bytes at every size. Inline view construction can be
optimized away. The typed snapshot copied the 16-character name with one
allocation of 17 bytes and ignored the extra field. Dispatch of an already
parsed modern call with and without clientInfo used 73 allocations and
4,150 bytes in both cases. Legacy dispatch used 58 and 3,291 bytes.
These counts cover C++ allocation requests, excluding parsing, transport,
allocator overhead and retained memory.

`concurrent_client_context` uses four workers with a shared ready session
and a concurrent tool. Each worker warms up 100 times then measures
500 × 25 individual calls, including a session copy and dispatch. Allocation
counters run separately in each worker. With 64 KiB padding the combined
throughput was 1.58 million calls/s and per-call p50/p95/p99 were
2.33/2.87/4.26 µs. Scheduling affects these local figures.

## Server metadata

Hypothesis: instructions only cost something in `initialize` and
`server/discover`, while every optional `serverInfo` field is paid by every
MCP 2026-07-28 response, because `_meta["io.modelcontextprotocol/serverInfo"]`
is repeated on each result. The `--metadata` mode measures in-process
dispatch of already parsed requests, with a fresh `Session` per operation:

```sh
cmake -S . -B build/perf -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DMCP_BUILD_BENCHMARKS=ON -DMCP_BUILD_TESTS=OFF -DMCP_ENABLE_HTTP=OFF
cmake --build build/perf --target mcp_server_bench mcp_server_alloc_bench
taskset -c 2-5 build/perf/mcp_server_bench --metadata 25 > build/perf/metadata.csv
taskset -c 2-5 build/perf/mcp_server_alloc_bench --metadata 5 > build/perf/metadata-alloc.csv
```

Measured on the working tree over `b927ae5`, Ryzen 9 5900X, Linux x86-64
6.14, Clang 23.1.2 with the GCC 13.3 libstdc++, Ninja Release (`-O3 -DNDEBUG`,
static, HTTP off, nlohmann/json 3.12.0). The first scenario of a cold run was
up to twice as slow; the reported runs followed a warm run. Time is the median of the p50 of three runs
(25 samples of 500 operations after 100 warmups). `_serialized` rows also
dump the response to text, as a transport would. Allocations count C++
allocation requests per operation.

| Scenario:operation | Response bytes | p50 µs | Allocations | Allocated bytes |
| --- | ---: | ---: | ---: | ---: |
| `none:initialize_legacy` | 160 | 2.03 | 62 | 2,704 |
| `none:discover_modern` | 249 | 1.82 | 58 | 2,749 |
| `none:tools_call_modern` | 217 | 2.42 | 65 | 3,910 |
| `none:tools_call_modern_serialized` | 217 | 3.15 | 71 | 4,909 |
| `instructions_1k:initialize_legacy` | 1,202 | 2.11 | 66 | 4,033 |
| `instructions_1k:discover_modern` | 1,291 | 1.97 | 61 | 3,886 |
| `instructions_1k:tools_call_modern_serialized` | 217 | 3.18 | 71 | 4,909 |
| `instructions_16k:initialize_legacy` | 16,562 | 5.95 | 66 | 19,393 |
| `instructions_16k:discover_modern` | 16,651 | 2.40 | 61 | 19,246 |
| `instructions_16k:tools_call_modern_serialized` | 217 | 3.13 | 71 | 4,909 |
| `server_info_url_icons:discover_modern` | 541 | 2.50 | 91 | 4,291 |
| `server_info_url_icons:tools_call_modern` | 509 | 3.12 | 98 | 5,452 |
| `server_info_url_icons:tools_call_modern_serialized` | 509 | 4.63 | 106 | 7,893 |
| `server_info_data_uri_100k:discover_modern` | 102,737 | 3.76 | 69 | 105,676 |
| `server_info_data_uri_100k:tools_call_modern` | 102,705 | 4.38 | 76 | 106,837 |
| `server_info_data_uri_100k:tools_call_modern_serialized` | 102,705 | 274.96 | 91 | 425,176 |
| `server_info_data_uri_100k_discovery_only:discover_modern` | 102,737 | 3.91 | 69 | 105,676 |
| `server_info_data_uri_100k_discovery_only:tools_call_modern` | 136 | 2.14 | 55 | 3,203 |
| `server_info_data_uri_100k_discovery_only:tools_call_modern_serialized` | 136 | 2.62 | 61 | 4,202 |

Instructions did not change `tools/call`: same bytes, allocations and time
as the scenario without metadata. Title, description, site and two icons by
URL added 292 bytes and 33 allocations to every modern call, +47% serialized
time for this trivial tool. A single 100 KiB data URI icon made every modern
call carry about 100 KiB and serialize in about 275 µs, roughly 87 times the
baseline. Prefer icon URLs. With
`PublishServerInfo{ServerInfoPublication::discovery_only}`, allowed by the
2026-07-28 SHOULD, the same icon stays in `server/discover` and each modern
call drops to 136 bytes and 2.62 µs serialized, below the scenario without
metadata, which still sends name and version. The `discovery_only` rows come
from three later runs of the same build, where `none` serialized `tools/call`
measured 3.04–3.10 µs.

### Comparison with alpha.3

The same program, a server without metadata dispatching and serializing
each request, was compiled against `b927ae5` and against the working tree
with `g++ -O3 -DNDEBUG` and linked to each Release `libmcp_core.a`. Medians
of 40 samples of 2,000 operations, three alternating runs (µs):

| Operation | b927ae5 | Working tree |
| --- | --- | --- |
| `initialize` 2025-11-25 | 2.46–2.52 | 2.52–2.60 |
| `server/discover` 2026-07-28 | 2.73–2.85 | 2.64–2.74 |
| `tools/call` 2026-07-28 | 3.27–3.36 | 3.10–3.18 |

Modern responses copy the prebuilt `serverInfo` object instead of building
it per response, which was slightly faster in this run. Legacy `initialize`
stayed within about 3%, consistent with run-to-run variation.

## Consolidation baseline

Compared `a8f21eb` and `d04a7a6` on an AMD Ryzen 9 5900X, Linux x86-64
6.14, GCC 14.2.0 with libstdc++, and Ninja Release (`-O3 -DNDEBUG`).
Both builds used static libraries, HTTP without mTLS, examples and benchmarks,
with SDK tests disabled and the same local JSON and cpp-httplib headers.
The in-process benchmark ran ten samples pinned to logical CPU 2.
The transport driver ran in the Native Lab on CPUs 2–3, with one session and
250 measured calls per workload. The current HTTP benchmark explicitly
opts into unauthenticated local development and binds to loopback.

| In-process round trip | Old p50/p95 (µs) | Current p50/p95 (µs) | Allocations old/current | Allocated bytes old/current |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 3.84 / 3.96 | 4.18 / 4.86 | 87 / 87 | 5,288 / 5,376 |
| Small | 6.77 / 7.03 | 7.46 / 7.89 | 142 / 142 | 8,008 / 8,096 |
| Medium | 66.99 / 71.39 | 70.98 / 71.44 | 1,274 / 1,274 | 75,150 / 75,238 |
| Large | 1,181.15 / 1,410.04 | 1,104.17 / 1,205.45 | 18,574 / 18,574 | 1,144,058 / 1,144,146 |

Large dispatch p50 moved from 1,033 to 606 µs. Isolated large parse
increased from 331 to 345 µs and result serialization from 390 to 441 µs.
Trivial dispatch increased from 1.98 to 2.23 µs. These rows time separate
operations and their figures cannot be added to recover the round trip.

| Transport | Trivial p50 old/current (µs) | Trivial calls/s old/current | Startup old/current (ms) | Peak server RSS old/current (KiB) |
| --- | ---: | ---: | ---: | ---: |
| Stdio | 53.78 / 57.20 | 17,172 / 15,684 | 1.77 / 1.63 | 5,072 / 5,512 |
| HTTP | 98.04 / 105.90 | 9,410 / 9,034 | 3.13 / 3.15 | 5,668 / 6,288 |

| Unstripped artifact | Old bytes | Current bytes |
| --- | ---: | ---: |
| `mcp_minimal_stdio` | 425,760 | 1,827,584 |
| `mcp_typed_stdio` | 593,744 | 1,998,136 |
| `mcp_http_server` | 1,192,544 | 2,622,784 |
| `libmcp_core.a` | 831,242 | 3,601,862 |

The baseline minimal stdio executable contained client symbols. The
static stdio archive placed both transports in one object, and inspecting
the core archive's undefined symbols identified a second link dependency
from MCP Apps' resource reader to `Client::read_resource_typed`.
Separating the server-side entry points from client I/O in both components
reduced the minimal executable from 1,827,584 to 1,257,072 bytes (31.2%)
and the typed server from 1,998,136 to 1,428,120 bytes (28.5%) in the same
Release build. The minimal executable's symbol table no longer contains
`mcp::Client::` symbols.

One transport run per configuration is insufficient to characterize small
timing deltas. The build comparison uses separate fresh trees below.

The existing concurrent registry benchmark also ran with the same
toolchain and static configuration. Workers were pinned to CPUs 2–9
with 20,000 calls per worker and nine samples. Median throughput at
1, 2, 4 and 8 workers was 539k, 980k, 1.92M and 3.10M calls/s for
`a8f21eb` and 446k, 850k, 1.68M and 2.68M calls/s for the consolidation
worktree. The measurement covers dispatch of already parsed requests
with a dedicated tool per worker.

### Build and installed consumer

Native Lab on the same Ryzen 9 5900X and kernel 6.14.0-1020-oem.
GCC 14.2.0 with libstdc++ 20240908, CMake 4.5.1 and Ninja 1.11.1,
Release (`-O3 -DNDEBUG`), pinned to logical CPUs 2–9. The sources were
the `a8f21eb` archive and the consolidation worktree on `d04a7a6`
(manifest digest at measurement start `c15d3ab6c6d5f1952`).
Both configurations used static libraries, HTTP without mTLS, tests
enabled, examples and benchmarks disabled, and the same local
nlohmann/json 3.12.0 and cpp-httplib 0.65.0 trees. Each run used a new
build directory. The order was baseline, consolidation, consolidation,
baseline.

Build the three library targets with `--parallel 2`. Remove only
`CMakeFiles/mcp_core.dir/src/server.cpp.o` with `ninja -t clean` and
build the same targets again to measure a single-source incremental
rebuild. Then build `mcp_protocol_tests` with one job. This test build
starts with all library objects already present.

Install each SDK and move its prefix before configuring the external
consumer with `CONSUMER_WITH_HTTP=ON` and `CMAKE_PREFIX_PATH` set to the
moved prefix. Both use the same `a8f21eb` consumer source with a
compile-time check that sets `Access::InsecureLocalDevelopment` when the
option is available. Build it with one job and run the executable.
The consumer configuration and compilation are measured independently.
GNU `time` reports wall time and maximum
RSS of a process in the command tree. The library build RSS does not
sum concurrently running compiler processes.

| Step | Baseline wall (s) | Consolidation wall (s) | Baseline max RSS (MiB) | Consolidation max RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| Configure SDK | 0.27 | 0.27 | 23.6 | 24.0 |
| Build three libraries | 21.56 | 58.71 | 776.6 | 1,063.7 |
| Recompile `server.cpp` and archive core | 5.81 | 14.76 | 500.7 | 874.4 |
| Build protocol test executable | 15.05 | 37.32 | 716.7 | 1,659.2 |
| Configure installed consumer | 0.26 | 0.26 | 23.8 | 23.7 |
| Compile and link installed consumer | 11.79 | 12.41 | 779.1 | 790.9 |

The table reports medians of two runs. All four consumer executables
ran successfully. At the time of this comparison, the protocol tests
had independent CTest entry points in a single translation unit, which
grew from 1,077 to 6,654 lines. Compiling that unit used about 2.3
times the previous peak RSS. The internal build figures include the
additional SDK functionality and test coverage. The identical external
consumer provides a separate comparison for downstream compilation.

### Separate Tasks and MRTR test builds

The Tasks and MRTR cases now compile in their own translation units
and link into the existing aggregate executable. Using the same Release
build, CPU affinity and dependencies above, two serial rebuilds per row
removed only the listed test objects and retained the compiled SDK
libraries. Each time includes the final link.

| Protocol test objects rebuilt | Median wall (s) | Median max RSS (MiB) |
| --- | ---: | ---: |
| Original single unit | 37.32 | 1,659.2 |
| All three units | 51.54 | 1,422.0 |
| MRTR unit | 9.55 | 690.4 |
| Tasks unit | 9.92 | 725.2 |

Local edits in either extracted domain rebuild in about one quarter of
the original time. Rebuilding all units serially takes 38% longer and
reduces the maximum RSS of an individual process by 14%. This measurement
does not estimate aggregate memory for parallel builds.

### Minimal server profiles

The seven `mcp_profile_*` targets build separate two-tool executables.
`raw` uses direct JSON handlers and `typed` infers contracts from
the handlers. The HTTP variants run the same typed scalar workload
over loopback. The authenticated variant checks a synthetic bearer
credential locally, with no provider network calls or TLS. The
subscription variant keeps one acknowledged SSE listener open and
idle during the calls. The Tasks variant completes a Task in the
starter and the client polls for the result. The multimodal variant
creates and Base64-encodes a synthetic 64 KiB image per call.

```sh
cmake --build build/perf --target mcp_profile_raw mcp_profile_typed \
  mcp_profile_http mcp_profile_auth mcp_profile_tasks \
  mcp_profile_subscriptions mcp_profile_multimodal
taskset -c 2-3 python3 benchmarks/profiles.py build/perf --trials 7
```

Native Lab, Ryzen 9 5900X, GCC 14.2/libstdc++, Ninja Release,
static libraries, HTTP enabled without mTLS. The worktree was based
on `d04a7a6`. Each profile used seven fresh processes with 15 warmup
calls and 120 measured calls per process, one request at a time.
Startup includes the `server/discover` round trip. The idle sample
for the subscription profile is taken after acknowledgement. RSS
comes from `/proc`, and the peak is sampled after the batch.
Latency includes transport and response decoding in the Python client.
The table reports the median of each per-process statistic.

| Profile | Startup (ms) | Call p50 / p95 (µs) | Idle / peak RSS (KiB) | Idle threads | Unstripped bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Stdio direct JSON | 1.27 | 40.28 / 62.18 | 4,240 / 4,240 | 1 | 1,213,576 |
| Stdio typed | 1.23 | 38.74 / 52.22 | 4,292 / 4,312 | 1 | 1,250,176 |
| HTTP loopback | 1.73 | 157.13 / 208.26 | 5,164 / 5,276 | 9 | 1,942,160 |
| HTTP authenticated | 1.78 | 160.39 / 216.19 | 5,168 / 5,260 | 9 | 1,947,072 |
| Stdio Tasks | 1.35 | 56.28 / 94.15 | 4,540 / 5,020 | 2 | 1,246,072 |
| HTTP with subscription | 1.82 | 156.15 / 213.06 | 5,248 / 5,396 | 10 | 1,942,160 |
| Stdio multimodal | 1.30 | 619.99 / 825.81 | 4,300 / 4,872 | 1 | 1,326,064 |

The Task row times creation and immediate completion. Its separate
`tasks/get` round trip took 41.83 µs p50. Completed Task results
remain in the store until expiry, so the batch includes retained
payloads. The expiry worker appears only when a store is configured.
The three stdio profiles without Tasks used one thread. An idle SSE
listener adds one worker in this workload. The
[HTTP worker measurements](#http-workers-and-long-lived-streams)
cover the contention that arises with concurrent callers.
These samples bound the observed startup and memory footprint of the
disabled paths. Small latency differences and allocator-level costs
need dedicated measurements.

### HTTP workers and long-lived streams

`mcp_http_worker_bench` fixes the cpp-httplib listener pool at eight
workers and serves one MCP 2026-07-28 tool that waits 20 ms. The driver
compares JSON replies with SSE progress replies. In the subscription runs,
two idle listeners stay connected after their acknowledgement for the whole
batch. Each caller reuses one HTTP connection. The benchmark registers the
tool for concurrent execution. Pass `--serialized` to measure the default
per-tool serialization as a control.

```sh
cmake --build build/perf --target mcp_http_worker_bench
taskset -c 2-9 python3 benchmarks/http_workers.py \
  build/perf/mcp_http_worker_bench sse --workers 8 --subscriptions 2 --calls 16
```

The driver samples server thread count, RSS, high-water RSS and virtual
memory every 5 ms. The tool samples its own reserved stack and depth at
handler entry on Linux x86-64 and AArch64. The latter is the distance
from the top of the stack to a local variable. It measures one handler
position. An independent loop measures 200 create-and-join operations
with an empty thread body.

Native Lab, Linux x86-64, eight CPUs of affinity, three runs per combination
and 16 calls per caller. The table shows medians across the three runs.

| Callers | Idle subscriptions | JSON calls/s | SSE calls/s | JSON p99 (ms) | SSE p99 (ms) | Peak threads |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 0 | 48.6 | 48.6 | 20.5 | 20.5 | 10 |
| 1 | 2 | 48.6 | 48.6 | 20.5 | 20.5 | 12 |
| 4 | 0 | 193.8 | 193.8 | 21.2 | 21.2 | 13 |
| 4 | 2 | 193.7 | 193.8 | 21.3 | 21.4 | 15 |
| 8 | 0 | 386.9 | 386.8 | 22.0 | 22.5 | 17 |
| 8 | 2 | 195.5 | 195.5 | 347.2 | 346.2 | 17 |

The server held nine idle threads and eleven with two subscriptions.
Each subscription occupies one of the existing listener workers and
adds one stream worker. At eight callers with two subscriptions, six
listener workers are available for calls. Persistent connections can
hold those workers across calls, so the queueing delay is concentrated
in the tail. The single serialized control at eight callers and zero
subscriptions reached 49.7 calls/s and 160.9 ms p95.

Median sampled peak RSS across scenarios ranged from 5.2 to 5.7 MiB.
Comparing the warmed measurements with zero and two subscriptions gave
92–168 KiB additional process RSS. This comparison includes allocator
and process effects. Each sampled tool thread reserved 8 MiB of virtual
stack space. The handler depth samples were about 22 KiB for JSON and
13 KiB for SSE. Thread creation plus join typically took about 28 µs
at p50 and 34 µs at p95.

A dispatch executor could amortize thread creation. The contention
observed here comes from occupied listener workers, which remain
occupied while serving a stream. The host can size the listener pool
and use HTTP admission limits to cap concurrent work.

### Large catalogs

`mcp_catalog_bench` uses the public client with an in-process transport and
MCP 2026-07-28. The flat fixture has two scalar properties. The nested
fixture has 12 properties with three nested object levels. Each has a typed
tool sorted last, and the scoped fixture hides every second raw tool from
an authenticated caller. Pages are capped at 100 tools and 256 KiB of JSON.
Registration includes schema copies and sealing in the immutable mode.
Listing includes client decoding and an explicit serialization of each
response to measure wire bytes. Discovery measures the handshake separately.

```sh
cmake --build build/perf --target mcp_catalog_bench mcp_multimodal_bench
/usr/bin/time -f '%M' taskset -c 2 build/perf/mcp_catalog_bench 10000 nested dynamic scoped
/usr/bin/time -f '%M' taskset -c 2 build/perf/mcp_multimodal_bench 2097152 deferred
```

Five fresh processes per configuration, pinned to CPU 2 under the same
GCC 14.2.0 static Release setup above. The figures below use the consolidation
worktree based on `d04a7a6`. RSS delta is the median of each process's
RSS change across registration and includes allocator overhead. Peak RSS
also includes clients, transient JSON and cursor state.

| Tools | Profile | Pages | Register (ms) | List (ms) | Bind (ms) | Registration RSS delta (MiB) | Peak RSS (MiB) |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 10 | Flat, immutable, anonymous | 1 | 0.03 | 0.10 | 0.07 | 0.36 | 4.96 |
| 100 | Flat, immutable, anonymous | 1 | 0.17 | 0.59 | 0.41 | 0.52 | 5.51 |
| 1,000 | Flat, immutable, anonymous | 10 | 1.54 | 4.66 | 3.96 | 2.18 | 7.21 |
| 10,000 | Flat, immutable, anonymous | 100 | 15.90 | 47.49 | 43.33 | 18.80 | 23.89 |
| 10 | Nested, dynamic, scoped | 1 | 0.17 | 0.33 | 0.23 | 0.54 | 5.32 |
| 100 | Nested, dynamic, scoped | 1 | 1.50 | 3.13 | 2.08 | 2.57 | 9.47 |
| 1,000 | Nested, dynamic, scoped | 6 | 14.92 | 26.39 | 20.93 | 22.86 | 31.96 |
| 10,000 | Nested, dynamic, scoped | 51 | 149.76 | 243.55 | 210.00 | 225.76 | 234.84 |

The full factorial at 1,000 tools isolates the effects of schema shape,
scope and registry mode. For anonymous immutable catalogs, the nested
schema raised median listing from 4.66 to 49.92 ms. Adding the scoped
filter to the nested immutable fixture brought listing to 26.06 ms.
With the same anonymous nested schema, dynamic mode listed in 49.57 ms.
At 10,000 nested tools with the scoped reader, listing included 85.10 ms
of server dispatch and 33.67 ms of explicit serialization. Discovery
took 43 µs and a bound call averaged 6.7 µs. Binding requested all 51
pages again, even after an explicit listing. Any reuse policy needs to
account for scope, request metadata and registry changes.

### Multimodal payloads

`mcp_multimodal_bench` uses synthetic image bytes. It times Base64
conversion, result construction, JSON projection, dump and parse,
then an in-memory stdio exchange. Immediate mode calls a tool that
returns the result. Deferred mode first completes and reads a TaskStore
entry, then serves the completed snapshot through `tasks/get`.
Both modes verify the bytes and wire content. The fixture raises the
stdio response budget to 8 MiB for large frames.

| Binary payload | Immediate stdio (ms) | Task completion (ms) | Deferred stdio (ms) | Immediate peak RSS (MiB) | Deferred peak RSS (MiB) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 KiB | 0.36 | 0.41 | 0.41 | 5.50 | 5.70 |
| 512 KiB | 2.49 | 2.53 | 2.52 | 11.98 | 12.59 |
| 2 MiB | 9.58 | 10.68 | 11.03 | 34.80 | 36.57 |
| 4 MiB | 22.85 | 22.74 | 21.15 | 63.12 | 72.68 |

At 2 MiB, Base64 encoding and decoding in immediate mode took 4.45 and
2.04 ms. Moving the encoded image into the result took 6 µs, JSON
projection took 1.16 ms and dumping the projected value took 8.20 ms.
The instrumented 2 MiB runs allocated 72.6 MiB in immediate mode and
73.6 MiB in deferred mode across all measured phases and fixture checks.
These cumulative C++ allocation counts include repeated materialization
and serialization. Peak RSS includes all live fixture buffers. Each row
is a median of five processes. The 4 MiB timings varied across runs, so
small differences between the two transport paths need more samples.

### JSON processing on the consolidation worktree

The current static Release benchmark ran on GCC 14.2/libstdc++ in
Native Lab, pinned to CPU 2, with seven timed samples per operation
and one allocation-instrumented sample. It used the consolidation
worktree on `d04a7a6`. The large fixture has 512 items and a
24,073-byte request. Timings below are median nanoseconds per
operation converted to microseconds. The serialization rows reuse
the same response DOM and verify that the bounded writer produces
the same bytes as `dump()`.

| Operation | p50 (µs) | C++ allocations | Allocated bytes |
| --- | ---: | ---: | ---: |
| DOM parse + typed decode | 536.22 | 8,741 | 398,751 |
| SAX tape + typed decode | 414.31 | 6,185 | 915,103 |
| Typed encode + DOM dump | 329.55 | 7,199 | 390,950 |
| Direct JSON text writer | 143.61 | 4,109 | 181,277 |
| Build result DOM then text | 323.89 | 7,199 | 390,950 |
| Build result text then DOM | 482.34 | 8,239 | 423,308 |
| Dump existing response DOM | 124.78 | 12 | 141,915 |
| Serialize response with byte limit | 200.19 | 12 | 141,915 |
| Count serialized response bytes with limit | 163.59 | 2 | 545 |
| In-process parse, dispatch and dump | 1,040.93 | 18,574 | 1,144,146 |

`perf` recorded 879 cycle samples with zero lost samples over the
full benchmark. JSON serialization accounted for 9.66% of self
samples in its most active serializer entry. These samples combine
all operation rows. The typed readers include codec validation on
valid payloads. Schema compatibility checks used during binding
are part of the separate catalog comparison.

The SAX tape still trades lower decode latency for more total
allocated bytes in the large fixture. DOM-first remains the
lower-cost projection when both DOM and text are required. The
bounded writer charges its enforcement cost on each response,
while the count-only mode avoids allocating the serialized text
when checking a retained-byte budget. The default Reader and
Writer paths remain in place.

## Dual-era development baseline

Commit `a8f21eb`, GCC 14.2, Linux x86-64, Ninja Release, static libraries,
HTTP, examples, SDK tests and benchmarks enabled. The first full build with
six parallel jobs took 55.16 seconds excluding configure. Unstripped sizes
were 593,744 bytes for `mcp_typed_stdio`, 1,192,544 for `mcp_http_server`
and 831,242 for `libmcp_core.a`.

Each executable ran ten samples per workload. The rows measure a complete
in-process tools/call from request bytes to response bytes.

| Workload | p50 (µs) | p95 (µs) | Allocations/call | Bytes/call |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 3.81 | 3.87 | 87 | 5,288 |
| Small | 6.83 | 6.90 | 142 | 8,008 |
| Medium | 67.87 | 70.33 | 1,274 | 75,150 |
| Large | 1,033.01 | 1,040.44 | 18,574 | 1,144,058 |

### Producing both result projections

The server returns a structured DOM and a text block containing the same JSON.
Two benchmark rows produce both from one invocation of the typed codec. The
DOM-first row dumps the DOM. The text-first row uses the direct writer and
parses its bytes with the transport parser. GCC 14.2 Release, seven samples
per workload in Native Lab. Times are p50 batch means in microseconds.

| Workload | DOM then text (µs) | Text then DOM (µs) | Allocations, DOM then text | Allocations, text then DOM |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 0.48 | 0.85 | 6 | 11 |
| Small | 2.52 | 3.14 | 30 | 39 |
| Medium | 42.33 | 74.81 | 471 | 547 |
| Large | 715.19 | 1,129.41 | 7,199 | 8,239 |

The SDK uses the DOM-first path for structured tool results. The direct writer
remains available for consumers whose output is JSON text.

## Native Lab profiling

The Release benchmark with GCC 14 and static libraries was profiled using
the existing `mcp_server_bench 1` workload. It executes all benchmark rows,
including the workload checks and warmup for each row.

```sh
export PERF_BIN=/usr/lib/linux-tools/6.14.0-37-generic/perf
bench=build/perf/mcp_server_bench
"$PERF_BIN" stat -r 3 -e task-clock,cycles,instructions -- "$bench" 1
"$PERF_BIN" record -F 999 --call-graph dwarf -o build/perf/perf.data -- "$bench" 1
"$PERF_BIN" report --stdio --no-children -i build/perf/perf.data
valgrind --tool=callgrind --callgrind-out-file=build/perf/callgrind.out "$bench" 1
callgrind_annotate --inclusive=no build/perf/callgrind.out
valgrind --tool=dhat --dhat-out-file=build/perf/dhat.json "$bench" 1
```

Three runs averaged 686 ms of task-clock, 3.20 billion cycles and
10.55 billion instructions. The recording captured 708 cycle samples
with no lost samples. JSON value destruction accounted for 8.7% of
self samples, while `malloc` and `_int_free` accounted for 6.9% and
6.3%. Kernel symbol resolution was restricted in the Native Lab. These
are aggregate measurements across rows, so they do not assign costs to
an individual request or transport.

Callgrind 3.22.0 counted 10.68 billion instruction references on the same
workload. `_int_free` and `malloc` accounted for 8.9% and 6.7% of
exclusive instruction references. Use Valgrind reports for attribution
and allocation accounting. The native elapsed times above came from
`perf stat`.

DHAT counted 1,313,296,552 bytes over 15,977,095 allocations across the
whole run. At the global heap peak, 1,208,928 bytes were live in 16,063
blocks. No blocks remained live at process exit. These counts include
benchmark setup and warmup. The instrumented per-operation counts below
use a separate measurement boundary.

## Formatting diagnostic paths

The JSON value reader and writer now append unescaped ASCII member names
directly to diagnostic paths. Names with quotes, backslashes, control bytes
or non-ASCII bytes still use the JSON serializer to quote and validate them.

Native Lab, GCC 14 Release, static libraries and the same dependencies as
the profiling run. Timings are medians of the p50 and p95 results from three
alternating before/after pairs with 15 samples per row. C++ allocation counts
use one instrumented run per version with 10 samples per row.

| Round-trip workload | Before p50 / p95 (µs) | After p50 / p95 (µs) | Allocations per call | Requested bytes per call |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 4.70 / 4.82 | 4.45 / 4.87 | 115 → 109 | 7,666 → 6,512 |
| Small | 8.76 / 9.20 | 7.79 / 7.87 | 198 → 172 | 14,325 → 9,593 |
| Medium | 94.31 / 97.96 | 73.91 / 75.85 | 1,919 → 1,459 | 166,168 → 86,336 |
| Large | 1,428.44 / 1,470.56 | 1,144.41 / 1,170.87 | 28,339 → 21,159 | 2,546,024 → 1,304,456 |

Large-payload decode alone went from 331.04 to 203.88 µs p50 and
from 7,689 to 4,611 allocations per operation. Across the mixed benchmark,
the median `perf stat` count dropped from 110.72 to 98.35 billion instructions.
The fixtures have unescaped ASCII keys. These results quantify that case.

## Building the JSON DOM from SAX events

The parser now uses the nlohmann/json SAX interface to build the existing
wire DOM. Insertion into the destination object detects duplicate keys,
eliminating the second per-object key set used by the callback parser.
UTF-8 and numbers still pass through the same library lexer. The fuzz
target compares acceptance and serialized results against the previous
callback parser. It passed 50,000 input runs with ASan and UBSan.

Native Lab, GCC 14 Release, static libraries. Timings are the median
p50 across three alternating before/after runs with ten samples per row.
Allocation counts use the separate instrumented benchmark.

| Workload | Parse p50 (µs) | Parse allocations | Round-trip p50 (µs) |
| --- | ---: | ---: | ---: |
| Trivial | 1.70 → 1.08 | 46 → 24 | 4.49 → 3.74 |
| Small | 2.79 → 1.91 | 67 → 38 | 7.79 → 6.71 |
| Medium | 25.51 → 19.31 | 478 → 294 | 74.33 → 66.20 |
| Large | 448.64 → 325.63 | 6,726 → 4,142 | 1,130.83 → 991.40 |

The DOM still holds fields until the dispatcher selects a tool. A direct
typed reader would need an indexing or buffering strategy for arguments
that arrive before the tool name, including when their keys appear in any
order. The measured change keeps the same dispatch interface and arbitrary
JSON extension payloads.

### Reading typed payloads from a SAX tape

The benchmark now compares `decode_json_dom` (parse into the DOM, then
decode) and `decode_json_sax` (buffer SAX events in a flat tape, then
decode through the same Reader contract). Both start with the same payload
bytes outside the JSON-RPC envelope. The experimental reader supports the
fixture's objects, sequences, strings, and integers. It checks duplicate
keys and depth during SAX parsing. The benchmark compares valid results
and rejection of malformed UTF-8, invalid numbers, repeated keys,
trailing content, and excessive nesting.

Native Lab, GCC 14 Release, static libraries. Timings use 15 samples
per row. Allocation counts use the separate instrumented run with ten
samples per row.

| Workload | DOM p50 / p95 (µs) | SAX tape p50 / p95 (µs) | Allocations, DOM → tape | Requested bytes, DOM → tape |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 0.38 / 0.39 | 0.40 / 0.41 | 11 → 13 | 215 → 663 |
| Small | 1.77 / 1.82 | 1.77 / 1.78 | 38 → 32 | 1,385 → 2,977 |
| Medium | 32.47 / 37.03 | 30.49 / 33.27 | 573 → 409 | 25,311 → 74,215 |
| Large | 541.56 / 564.48 | 663.12 / 691.17 | 8,741 → 6,173 | 398,751 → 1,177,255 |

For the large payload the flat tape reduced the number of allocations
by 29%, while cumulative requested bytes nearly tripled and p50 rose
by 22%. The tape uses fixed-size records for every value or member name,
including scalars, and grows its buffer as it receives events. These
measurements support keeping the existing DOM backend for protocol traffic.
The tape reader remains an experiment compiled only with the benchmarks.

A second experiment moves strings into a separate vector. Each event then
stores only a scalar or an index, and vector growth copies smaller records.
The same GCC 14 fixtures were timed in three alternating pairs of runs
with ten samples per row. The table reports the median of the run p50s.

| Workload | DOM p50 (µs) | Original tape p50 (µs) | Compact tape p50 (µs) | Tape requested bytes, original → compact |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 0.39 | 0.40 | 0.39 | 663 → 527 |
| Small | 1.79 | 1.74 | 1.61 | 2,977 → 2,713 |
| Medium | 32.29 | 30.86 | 26.17 | 74,215 → 57,823 |
| Large | 527.36 | 661.81 | 397.98 | 1,177,255 → 915,103 |

The compact tape improved large-payload decode p50 by about 25% compared
with the DOM run. It still requested 2.3 times the DOM's cumulative bytes
for that payload. These measurements cover typed payload decoding. They
leave envelope dispatch and arbitrary JSON values on the existing path.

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

## Transport benchmark

The optional executable can serve the same fixtures over stdio or loopback
Streamable HTTP. Build with `-DMCP_ENABLE_HTTP=ON` to enable both modes.
The driver uses the Python standard library.

```sh
python3 benchmarks/transport.py stdio build/perf/mcp_server_bench > build/perf/stdio.json
python3 benchmarks/transport.py http build/perf/mcp_server_bench > build/perf/http.json
```

Each invocation launches one server, initializes one MCP session, and checks
a ping before measuring calls. It verifies the echoed object and request ID
for every warmup and timed call. HTTP uses a persistent loopback connection,
JSON responses and TCP_NODELAY on the server. Calls are sequential. Defaults
are 25 warmup and 250 measured calls per workload, with options for both.

Per-call latency includes the client's transport round trip and JSON response
parsing. Throughput uses the wall time for the full measured batch, including
reply verification. Requests are encoded before timing. Startup measures from
process launch through initialization and the first ping. On Linux, the
driver reads RSS and peak RSS for the server process from `/proc`; the peak
covers startup and all workloads in that invocation. The executable size is
the file size on disk, including optional HTTP code when enabled.

### Initial transport results

Native Lab on the hardware above, GCC 13.3.0 Release, static libraries,
nlohmann/json 3.12.0, cpp-httplib 0.20.1, and Python 3.12.3. These are single
runs per transport with no CPU affinity. The benchmark executable containing
both transports was 1,023,928 bytes on disk.

| Workload | stdio calls/s | stdio p50 / p95 (µs) | HTTP calls/s | HTTP p50 / p95 (µs) |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 17,046 | 55.7 / 70.8 | 7,877 | 115.6 / 177.1 |
| Small | 14,551 | 63.5 / 84.5 | 7,160 | 128.5 / 179.1 |
| Medium | 4,317 | 219.6 / 279.4 | 3,939 | 241.8 / 287.0 |
| Large | 406 | 2,327.6 / 2,860.8 | 465 | 2,008.3 / 2,484.5 |

| Transport | Startup to first ping (ms) | Initial RSS (KiB) | Peak RSS (KiB) |
| --- | ---: | ---: | ---: |
| stdio | 1.56 | 4,236 | 4,996 |
| HTTP | 3.28 | 4,864 | 5,636 |

### Installed consumer build

Configure the existing consumer example in a fresh build directory against
the installed shared package, then measure the single-job compilation and link.

```sh
cmake -S examples/consumer -B build/perf-consumer -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$stage" -DCONSUMER_WITH_HTTP=ON
/usr/bin/time -f 'wall_seconds=%e peak_kib=%M' cmake --build build/perf-consumer -j1
stat -c 'consumer_bytes=%s' build/perf-consumer/mcp_consumer
build/perf-consumer/mcp_consumer
```

The first Native Lab build with GCC 13.3.0 took 8.73 seconds and reported
659,616 KiB maximum RSS for the build command. The resulting 606,096-byte
consumer linked to the installed package and ran successfully.

## Allocations and structured-result copies

On Linux with static SDK libraries, the optional
`mcp_server_alloc_bench` target runs the same fixtures and counts successful
C++ allocations and requested bytes on the calling thread. It replaces the
ordinary and aligned global allocation functions in the benchmark executable.
The counts exclude direct C allocator calls, allocator overhead, and other
threads. Requested bytes are cumulative over an operation, independently of
when an allocation is freed. The timing executable keeps the normal allocator.

```sh
cmake --build build/perf --target mcp_server_alloc_bench mcp_server_bench
build/perf/mcp_server_alloc_bench 10 > build/perf/allocations.csv
build/perf/mcp_server_bench 25 > build/perf/timing.csv
```

Constructing a single text item by emplacement moves the string into the
content vector. In the GCC 14 Release benchmark, small, medium, and large
round trips each used one fewer allocation. Requested bytes per large
round trip fell from 1,304,456 to 1,280,466. The trivial fixture's counts
were unchanged. Across three alternating pairs of runs with ten samples
per row, median large round-trip p50 was 1,144 µs before and 1,150 µs
after. The isolated large `serialize_result` p95 went from 400 to 444 µs.
The allocation saving was measurable, while these timing runs did not
establish a latency improvement.

Compare `dispatch_call` for calls starting from a parsed request, and
`round_trip` for JSON bytes parsed, dispatched and dumped to response bytes
in-process. The dispatcher can consume a result whose state is uniquely owned.
It moves that result's `structuredContent` into the wire object. If a
callback holds another copy of the result, dispatch preserves that copy and
its cached projection.

The comparison below used the same GCC 13.3.0 Release setup and 10 batches
per allocation row. Each number is per operation.

| Workload | Dispatch allocations | Dispatch bytes | Round-trip allocations | Round-trip bytes |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 66 → 63 | 4,444 → 4,300 | 118 → 115 | 7,810 → 7,666 |
| Small | 140 → 125 | 10,745 → 9,913 | 213 → 198 | 15,157 → 14,325 |
| Medium | 1,637 → 1,433 | 144,546 → 131,258 | 2,123 → 1,919 | 179,456 → 166,168 |
| Large | 24,689 → 21,601 | 2,233,998 → 2,024,870 | 31,427 → 28,339 | 2,755,152 → 2,546,024 |

Separate sequential runs with the ordinary allocator used 25 samples per row.
p50 / p95 are in microseconds per operation.

| Workload | Dispatch before | Dispatch after | Round trip before | Round trip after |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 2.65 / 3.77 | 2.26 / 2.31 | 5.29 / 5.58 | 4.71 / 4.90 |
| Small | 5.24 / 5.41 | 4.74 / 4.85 | 9.75 / 12.79 | 9.01 / 9.69 |
| Medium | 69.17 / 80.31 | 58.30 / 63.20 | 104.96 / 106.19 | 94.47 / 105.85 |
| Large | 995.84 / 1,031.25 | 879.62 / 943.32 | 1,590.64 / 1,683.94 | 1,446.63 / 1,537.82 |

The transport rerun used one process per version and transport, with 250
measured calls per workload. The following rows report the large workload.
Peak RSS is for the entire server run. Transport timings include the Python
driver and varied by workload. The medium workload was slower in both
transports in this run.

| Transport | Large calls/s | Large p50 / p95 (µs) | Peak RSS (KiB) |
| --- | ---: | ---: | ---: |
| stdio | 399 → 397 | 2,358 / 2,872 → 2,284 / 3,400 | 4,996 → 4,812 |
| http | 443 → 510 | 2,068 / 2,662 → 1,855 / 2,191 | 5,632 → 5,468 |

## Publishing the immutable registry

The registry is protected during registration and published once at the
first dispatch or explicit seal. After publication, dispatch and listing
read the registry without taking its mutex. The per-tool mutex remains the
default for callbacks. The following single-worker comparison uses the same
GCC 13.3.0 Release setup, 25 samples per row, before and after the registry
change. p50 / p95 are in microseconds.

| Trivial operation | Before | After |
| --- | ---: | ---: |
| Dispatch call | 2.39 / 2.53 | 2.49 / 2.85 |
| Dispatch list | 2.22 / 2.51 | 2.36 / 3.09 |
| Round trip | 4.98 / 5.77 | 5.05 / 6.20 |

Single-worker latency increased in this run. The instrumented allocation
counts for these three operations were unchanged. The register-tool row
continued to allocate 71 times, with requested bytes decreasing from
4,228 to 4,212 per operation.

To measure registry contention across sessions:

```sh
cmake --build build/perf --target mcp_registry_bench
build/perf/mcp_registry_bench > build/perf/registry.csv
```

Each worker has a private session and invokes a distinct trivial tool, so
workers share the registry while their per-tool mutexes remain independent.
Each sample warms up 100 calls per worker before measuring 20,000 calls per
worker. The CSV reports median aggregate throughput across nine samples.

Native Lab, same Release environment, using the same benchmark source with
the core from `376fad7` and with the updated core:

| Workers | Calls/s before | Calls/s after |
| --- | ---: | ---: |
| 1 | 480,001 | 486,133 |
| 2 | 900,298 | 905,767 |
| 4 | 1,282,580 | 1,676,140 |
| 8 | 826,704 | 3,099,130 |

The one-worker throughput was close in this benchmark. Eight workers
reached 3.75 times the previous throughput in this run. Each worker used a
different tool. Throughput when workers target the same serialized callback
depends on how long that callback holds its mutex.

The protocol test exercised registration racing with publication, serialized
callbacks, and opt-in overlap across sessions. It passed ten repetitions with
Clang 18 ThreadSanitizer in the Native Lab.

### End-to-end comparison

The same transport driver ran against `376fad7` and `ae3bc3e` in the
Native Lab on a Ryzen 9 5900X. Both binaries used GCC 13.3.0, C++23
Release (`-O3 -DNDEBUG`), static libraries, nlohmann/json 3.12.0,
cpp-httplib 0.20.1, and the same benchmark server source. Python 3.12.3
ran three alternating before/after pairs per transport, with a fresh process
per run, 25 warmup calls, and 250 timed calls per workload. Each cell is
the median of the three corresponding run statistics.

| Transport | Workload | Calls/s before → after | p50 before → after (µs) | p95 before → after (µs) |
| --- | --- | ---: | ---: | ---: |
| stdio | Trivial | 16,387 → 16,929 | 55.2 → 55.8 | 80.1 → 73.0 |
| stdio | Small | 14,041 → 15,081 | 66.7 → 63.3 | 90.9 → 83.0 |
| stdio | Medium | 4,230 → 4,455 | 215.4 → 212.5 | 319.0 → 270.1 |
| stdio | Large | 420 → 434 | 2,226.0 → 2,162.4 | 2,792.2 → 2,690.9 |
| HTTP | Trivial | 7,972 → 8,250 | 118.6 → 113.9 | 167.2 → 141.3 |
| HTTP | Small | 7,616 → 7,358 | 123.0 → 126.0 | 160.4 → 170.6 |
| HTTP | Medium | 4,251 → 4,104 | 227.4 → 232.7 | 269.3 → 285.3 |
| HTTP | Large | 513 → 514 | 1,837.8 → 1,818.9 | 2,158.5 → 2,278.2 |

| Transport | Startup to first ping (ms) | Initial RSS (KiB) | Peak RSS (KiB) |
| --- | ---: | ---: | ---: |
| stdio | 1.70 → 1.80 | 4,208 → 4,240 | 4,780 → 4,812 |
| HTTP | 3.32 → 3.60 | 4,852 → 4,824 | 5,488 → 5,464 |

The executable containing both transports went from 1,029,240 to
1,028,312 bytes. HTTP throughput fell by about 3–4% for small and medium
payloads in this run, and large-payload HTTP p95 rose by about 6%. These
single-session measurements include client parsing and OS scheduling.
Three runs show the observed direction but do not establish the cause of
the small differences. The separate multi-worker benchmark above isolates
registry contention.

## Direct JSON text writer

Include `<mcp/json_text.hpp>` or import `mcp` and call
`mcp::encode_json_text(value)` to write a typed value directly to a JSON
string. The writer traverses the same descriptors and codecs as
`mcp::encode(value)`. Legacy JSON codecs still use a DOM for their subtree.
Object key order and numeric spelling can differ, so the benchmark checks
equivalence after parsing.

The direct writer validates UTF-8 for keys and values and shares the
reference writer's floating-point range and underflow checks. It expects
custom codecs to finish each child before the next and to emit unique keys
within an object. The normal RPC server still uses the DOM at its JSON-RPC
boundary. Its parser, duplicate-key checks, depth limits and recovery
semantics are unchanged by this opt-in encoder.

The in-process benchmark compares `encode_and_dump` with `encode_json_text`
on the same values. These timings and allocation counts cover encoding the
result value to bytes, outside JSON-RPC envelope construction and transport.

In the same Native Lab GCC 13.3.0 Release configuration, timing used 25 samples
and allocation counting used 10 samples. Times are p50 / p95 in microseconds.

| Workload | DOM then dump | Direct writer | C++ allocations | Requested bytes |
| --- | ---: | ---: | ---: | ---: |
| Trivial | 0.319 / 0.325 | 0.068 / 0.069 | 9 → 1 | 1,282 → 16 |
| Small | 1.580 / 1.650 | 0.457 / 0.480 | 42 → 13 | 4,180 → 495 |
| Medium | 27.636 / 28.277 | 9.337 / 9.510 | 669 → 265 | 63,268 → 11,353 |
| Large | 461.407 / 543.377 | 145.442 / 149.446 | 10,277 → 4,109 | 982,952 → 181,277 |

### Typed input UTF-8 checks

The typed input writer now checks object keys and string values before the
client sends the request. The direct text writer shares its multibyte
checks. It still escapes and validates in a single pass. Legacy codecs
retain responsibility for the JSON values they supply.

In a Native Lab GCC 14.2 Release microbenchmark, each `encode_input` call
encoded a vector containing 16 equal ASCII strings. Each of the 30 measured
samples averaged 300 calls after a warm-up sample. Times are per call and
cover creation of the argument DOM up to the point where the client can
send it.

| Bytes per string | Before p50 / p95 (µs) | With validation p50 / p95 (µs) |
| --- | ---: | ---: |
| 16 | 1.01 / 1.08 | 1.09 / 1.24 |
| 4,096 | 2.62 / 3.46 | 3.69 / 4.64 |

A bytewise implementation took about 17 µs p50 on the larger case.
Checking ASCII in blocks reduces that cost and leaves multibyte sequences
to the same validator used by the text writer.
